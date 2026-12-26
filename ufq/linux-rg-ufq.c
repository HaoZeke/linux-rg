// SPDX-License-Identifier: GPL-2.0-only
/*
 * Loads, pins, inspects, and detaches the PFQ BPF policy for UFQ blk-mq.
 *
 *   linux-rg-ufq attach [--pin DIR] [--seat-cgroup PATH]...
 *       [--agent-cgroup PATH]... [--bg-depth N] [--bg-idle-depth N]
 *       [--fg-window-ms MS] [--starve-ms MS] [--seat-read-max BYTES]
 *       [--fg-burst N] [--wait]
 *   linux-rg-ufq detach [--pin DIR]
 *   linux-rg-ufq status [--pin DIR]
 *   linux-rg-ufq config [--bg-depth N] [--bg-idle-depth N]
 *       [--fg-window-ms MS] [--starve-ms MS] [--seat-read-max BYTES]
 *       [--fg-burst N]
 *
 * UFQ_CLI_ONLY builds CLI parsing, validation, and cgroup ID resolution
 * without libbpf, for host selftests without a kernel tree.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <unistd.h>
#include "ufq_common.h"

#ifndef CGROUP2_SUPER_MAGIC
#define CGROUP2_SUPER_MAGIC 0x63677270ULL
#endif

#ifndef UFQ_CLI_ONLY
#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include "pfq.skel.h"
#endif

#define MAX_CGROUP_ARGS 64

struct cgroup_rule {
	const char *path;
	uint32_t cls;
};

static volatile sig_atomic_t stop_waiting;

static void handle_stop_signal(int sig)
{
	(void)sig;
	stop_waiting = 1;
}

static void usage(FILE *out)
{
	fprintf(out,
		"usage:\n"
		"  linux-rg-ufq attach [--pin DIR] [--seat-cgroup PATH]...\n"
		"      [--agent-cgroup PATH]... [--bg-depth N] [--bg-idle-depth N]\n"
		"      [--fg-window-ms MS] [--starve-ms MS] [--seat-read-max BYTES]\n"
		"      [--fg-burst N] [--wait]\n"
		"  linux-rg-ufq detach [--pin DIR]\n"
		"  linux-rg-ufq status [--pin DIR]\n"
		"  linux-rg-ufq config [options]\n");
}

static int parse_u32(const char *s, uint32_t min_v, uint32_t max_v,
		     uint32_t *out)
{
	char *end = NULL;
	unsigned long val;

	if (!s || !*s)
		return -EINVAL;
	errno = 0;
	val = strtoul(s, &end, 10);
	if (errno || !end || *end != '\0')
		return -EINVAL;
	if (val < min_v || val > max_v)
		return -ERANGE;
	*out = (uint32_t)val;
	return 0;
}

static void default_config(struct pfq_config *cfg)
{
	cfg->bg_max_inflight_fg = PFQ_DEFAULT_BG_MAX_INFLIGHT_FG;
	cfg->bg_max_inflight_idle = PFQ_DEFAULT_BG_MAX_INFLIGHT_IDLE;
	cfg->fg_window_ms = PFQ_DEFAULT_FG_WINDOW_MS;
	cfg->bg_starve_ms = PFQ_DEFAULT_BG_STARVE_MS;
	cfg->seat_read_max_bytes = PFQ_DEFAULT_SEAT_READ_MAX_BYTES;
	cfg->fg_read_burst = PFQ_DEFAULT_FG_READ_BURST;
}

static int resolve_cgroup_id(const char *path, uint64_t *id_out)
{
	struct {
		struct file_handle fh;
		uint64_t cgid;
	} handle;
	struct stat st;
	struct statfs sfs;
	int mount_id = 0;

	if (stat(path, &st) != 0)
		return -errno;
	if (!S_ISDIR(st.st_mode))
		return -ENOTDIR;
	if (statfs(path, &sfs) != 0)
		return -errno;
	if ((uint64_t)sfs.f_type != CGROUP2_SUPER_MAGIC)
		return -EINVAL;

	memset(&handle, 0, sizeof(handle));
	handle.fh.handle_bytes = sizeof(handle.cgid);
	if (name_to_handle_at(AT_FDCWD, path, &handle.fh, &mount_id, 0) == 0 &&
	    handle.fh.handle_bytes == sizeof(handle.cgid)) {
		*id_out = handle.cgid;
		return 0;
	}

	*id_out = (uint64_t)st.st_ino;
	return 0;
}

static void print_config(const struct pfq_config *cfg)
{
	printf("bg_max_inflight_fg=%u\n", cfg->bg_max_inflight_fg);
	printf("bg_max_inflight_idle=%u\n", cfg->bg_max_inflight_idle);
	printf("fg_window_ms=%u\n", cfg->fg_window_ms);
	printf("bg_starve_ms=%u\n", cfg->bg_starve_ms);
	printf("seat_read_max_bytes=%u\n", cfg->seat_read_max_bytes);
	printf("fg_read_burst=%u\n", cfg->fg_read_burst);
}

#ifndef UFQ_CLI_ONLY
static int make_pin_path(char *buf, size_t sz, const char *dir,
			 const char *name)
{
	int n = snprintf(buf, sz, "%s/%s", dir, name);

	if (n < 0 || (size_t)n >= sz)
		return -ENAMETOOLONG;
	return 0;
}

static int unlink_pin_files(const char *pin_dir)
{
	static const char *const names[] = {
		"link", "config", "stats", "cg_class",
	};
	char path[PATH_MAX];
	size_t i;
	int removed = 0;

	for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		if (make_pin_path(path, sizeof(path), pin_dir, names[i]) != 0)
			continue;
		if (unlink(path) == 0)
			removed++;
		else if (errno != ENOENT) {
			fprintf(stderr, "linux-rg-ufq: unlink %s: %s\n",
				path, strerror(errno));
			return -errno;
		}
	}
	if (rmdir(pin_dir) != 0 && errno != ENOENT && errno != ENOTEMPTY) {
		fprintf(stderr, "linux-rg-ufq: rmdir %s: %s\n",
			pin_dir, strerror(errno));
		return -errno;
	}
	return removed;
}

static int libbpf_print_err(enum libbpf_print_level level, const char *fmt,
			    va_list args)
{
	if (level == LIBBPF_DEBUG)
		return 0;
	return vfprintf(stderr, fmt, args);
}

static int cmd_attach(const char *pin_dir, const struct pfq_config *cfg,
		      const struct cgroup_rule *rules, size_t nr_rules,
		      bool wait_mode)
{
	struct pfq_bpf *skel = NULL;
	struct bpf_link *link = NULL;
	uint64_t cgids[MAX_CGROUP_ARGS];
	char link_path[PATH_MAX];
	char cfg_path[PATH_MAX];
	char stats_path[PATH_MAX];
	char cg_path[PATH_MAX];
	bool created_dir = false;
	bool pinned_link = false;
	bool pinned_cfg = false;
	bool pinned_stats = false;
	bool pinned_cg = false;
	uint32_t key = 0;
	size_t i;
	int err = 0;

	/*
	 * Validate all cgroup2 paths and pin destinations before loading or
	 * touching any existing pinned link, so a failed attach never
	 * disrupts an already-active policy.
	 */
	for (i = 0; i < nr_rules; i++) {
		err = resolve_cgroup_id(rules[i].path, &cgids[i]);
		if (err) {
			fprintf(stderr, "linux-rg-ufq: cgroup %s: %s\n",
				rules[i].path,
				err == -EINVAL ? "not a cgroup2 directory"
					       : strerror(-err));
			return 1;
		}
	}

	if (!wait_mode) {
		if (make_pin_path(link_path, sizeof(link_path), pin_dir, "link") != 0 ||
		    make_pin_path(cfg_path, sizeof(cfg_path), pin_dir, "config") != 0 ||
		    make_pin_path(stats_path, sizeof(stats_path), pin_dir, "stats") != 0 ||
		    make_pin_path(cg_path, sizeof(cg_path), pin_dir, "cg_class") != 0) {
			fprintf(stderr, "linux-rg-ufq: pin path too long: %s\n",
				pin_dir);
			return 1;
		}
		if (access(link_path, F_OK) == 0) {
			fprintf(stderr,
				"linux-rg-ufq: policy already pinned at %s (run detach first)\n",
				link_path);
			return 1;
		}
	}

	libbpf_set_print(libbpf_print_err);

	skel = pfq_bpf__open();
	if (!skel) {
		fprintf(stderr, "linux-rg-ufq: failed to open PFQ skeleton\n");
		return 1;
	}

	err = pfq_bpf__load(skel);
	if (err) {
		fprintf(stderr, "linux-rg-ufq: failed to load PFQ BPF program: %s\n",
			strerror(-err));
		if (access("/sys/kernel/btf/ufq_iosched", F_OK) != 0)
			fprintf(stderr,
				"linux-rg-ufq: hint: /sys/kernel/btf/ufq_iosched is absent; load ufq_iosched or enable CONFIG_MQ_IOSCHED_UFQ\n");
		goto out;
	}

	err = bpf_map__update_elem(skel->maps.pfq_config_map,
				   &key, sizeof(key),
				   cfg, sizeof(*cfg), BPF_ANY);
	if (err) {
		fprintf(stderr, "linux-rg-ufq: failed to write config map: %s\n",
			strerror(-err));
		goto out;
	}

	for (i = 0; i < nr_rules; i++) {
		err = bpf_map__update_elem(skel->maps.pfq_cg_class_map,
					   &cgids[i], sizeof(cgids[i]),
					   &rules[i].cls, sizeof(rules[i].cls),
					   BPF_ANY);
		if (err) {
			fprintf(stderr, "linux-rg-ufq: failed to update cgroup map for %s: %s\n",
				rules[i].path, strerror(-err));
			goto out;
		}
	}

	link = bpf_map__attach_struct_ops(skel->maps.pfq_ops);
	if (!link) {
		err = -errno;
		fprintf(stderr, "linux-rg-ufq: failed to attach struct_ops pfq: %s\n",
			strerror(-err));
		goto out;
	}

	if (!wait_mode) {
		if (mkdir(pin_dir, 0755) == 0) {
			created_dir = true;
		} else if (errno != EEXIST) {
			err = -errno;
			fprintf(stderr, "linux-rg-ufq: mkdir %s: %s\n",
				pin_dir, strerror(-err));
			goto out;
		}

		err = bpf_link__pin(link, link_path);
		if (err) {
			fprintf(stderr, "linux-rg-ufq: pin link %s: %s\n",
				link_path, strerror(-err));
			goto out;
		}
		pinned_link = true;

		err = bpf_map__pin(skel->maps.pfq_config_map, cfg_path);
		if (err) {
			fprintf(stderr, "linux-rg-ufq: pin config %s: %s\n",
				cfg_path, strerror(-err));
			goto out;
		}
		pinned_cfg = true;

		err = bpf_map__pin(skel->maps.pfq_stats_map, stats_path);
		if (err) {
			fprintf(stderr, "linux-rg-ufq: pin stats %s: %s\n",
				stats_path, strerror(-err));
			goto out;
		}
		pinned_stats = true;

		err = bpf_map__pin(skel->maps.pfq_cg_class_map, cg_path);
		if (err) {
			fprintf(stderr, "linux-rg-ufq: pin cg_class %s: %s\n",
				cg_path, strerror(-err));
			goto out;
		}
		pinned_cg = true;

		printf("attached policy=pfq pin=%s\n", pin_dir);
		err = 0;
		goto out;
	}

	{
		struct sigaction sa;
		sigset_t block_mask, old_mask;

		memset(&sa, 0, sizeof(sa));
		sa.sa_handler = handle_stop_signal;
		sigemptyset(&sa.sa_mask);
		sigaction(SIGINT, &sa, NULL);
		sigaction(SIGTERM, &sa, NULL);

		sigemptyset(&block_mask);
		sigaddset(&block_mask, SIGINT);
		sigaddset(&block_mask, SIGTERM);
		sigprocmask(SIG_BLOCK, &block_mask, &old_mask);

		printf("attached policy=pfq mode=wait\n");
		fflush(stdout);
		while (!stop_waiting)
			sigsuspend(&old_mask);
		sigprocmask(SIG_SETMASK, &old_mask, NULL);
	}
	err = 0;

out:
	if (link) {
		if (wait_mode || err != 0)
			bpf_link__destroy(link);
		else
			bpf_link__disconnect(link);
	}
	if (err != 0 && !wait_mode) {
		if (pinned_cg)
			unlink(cg_path);
		if (pinned_stats)
			unlink(stats_path);
		if (pinned_cfg)
			unlink(cfg_path);
		if (pinned_link)
			unlink(link_path);
		if (created_dir)
			rmdir(pin_dir);
	}
	pfq_bpf__destroy(skel);
	return err == 0 ? 0 : 1;
}

static int cmd_detach(const char *pin_dir)
{
	int removed = unlink_pin_files(pin_dir);

	if (removed < 0)
		return 1;
	printf("detached pin=%s removed=%d\n", pin_dir, removed);
	return 0;
}

static int cmd_status(const char *pin_dir)
{
	static const char *const qnames[PFQ_NR_QUEUES] = {
		"seat", "read", "sync", "bg",
	};
	char path[PATH_MAX];
	struct pfq_config cfg;
	struct pfq_stats total;
	struct pfq_stats *percpu = NULL;
	int link_fd = -1, cfg_fd = -1, stats_fd = -1;
	int nr_cpus, cpu;
	uint32_t key = 0, q;

	if (make_pin_path(path, sizeof(path), pin_dir, "link") != 0)
		return 1;
	link_fd = bpf_obj_get(path);
	if (link_fd < 0) {
		printf("state=detached pin=%s\n", pin_dir);
		return 0;
	}
	close(link_fd);
	printf("state=attached policy=pfq pin=%s\n", pin_dir);

	if (make_pin_path(path, sizeof(path), pin_dir, "config") == 0) {
		cfg_fd = bpf_obj_get(path);
		if (cfg_fd >= 0) {
			if (bpf_map_lookup_elem(cfg_fd, &key, &cfg) == 0)
				print_config(&cfg);
			close(cfg_fd);
		}
	}

	if (make_pin_path(path, sizeof(path), pin_dir, "stats") != 0)
		return 0;
	stats_fd = bpf_obj_get(path);
	if (stats_fd < 0)
		return 0;

	nr_cpus = libbpf_num_possible_cpus();
	if (nr_cpus <= 0) {
		close(stats_fd);
		return 1;
	}
	percpu = calloc((size_t)nr_cpus, sizeof(*percpu));
	if (!percpu) {
		close(stats_fd);
		return 1;
	}
	memset(&total, 0, sizeof(total));
	if (bpf_map_lookup_elem(stats_fd, &key, percpu) == 0) {
		for (cpu = 0; cpu < nr_cpus; cpu++) {
			for (q = 0; q < PFQ_NR_QUEUES; q++) {
				total.inserted[q] += percpu[cpu].inserted[q];
				total.dispatched[q] += percpu[cpu].dispatched[q];
				total.finished[q] += percpu[cpu].finished[q];
				total.merged[q] += percpu[cpu].merged[q];
				total.total_lat_ns[q] += percpu[cpu].total_lat_ns[q];
			}
			total.bg_throttled += percpu[cpu].bg_throttled;
			total.bg_starve_boost += percpu[cpu].bg_starve_boost;
		}
		for (q = 0; q < PFQ_NR_QUEUES; q++) {
			uint64_t avg_us = total.finished[q]
				? (total.total_lat_ns[q] / total.finished[q]) / 1000ULL
				: 0;
			printf("queue=%s inserted=%" PRIu64 " dispatched=%" PRIu64
			       " finished=%" PRIu64 " merged=%" PRIu64
			       " avg_lat_us=%" PRIu64 "\n",
			       qnames[q], total.inserted[q], total.dispatched[q],
			       total.finished[q], total.merged[q], avg_us);
		}
		printf("bg_throttled=%" PRIu64 " bg_starve_boost=%" PRIu64 "\n",
		       total.bg_throttled, total.bg_starve_boost);
	}
	free(percpu);
	close(stats_fd);
	return 0;
}
#endif

int main(int argc, char **argv)
{
	static const struct option opts[] = {
		{ "pin", required_argument, NULL, 'p' },
		{ "seat-cgroup", required_argument, NULL, 's' },
		{ "agent-cgroup", required_argument, NULL, 'a' },
		{ "bg-depth", required_argument, NULL, 'd' },
		{ "bg-idle-depth", required_argument, NULL, 'i' },
		{ "fg-window-ms", required_argument, NULL, 'w' },
		{ "starve-ms", required_argument, NULL, 't' },
		{ "seat-read-max", required_argument, NULL, 'r' },
		{ "fg-burst", required_argument, NULL, 'b' },
		{ "wait", no_argument, NULL, 'W' },
		{ "help", no_argument, NULL, 'h' },
		{ NULL, 0, NULL, 0 },
	};
	struct pfq_config cfg;
	struct cgroup_rule rules[MAX_CGROUP_ARGS];
	size_t nr_rules = 0;
	const char *pin_dir = PFQ_PIN_DIR_DEFAULT;
	const char *cmd;
	bool wait_mode = false;
	int c;

	if (argc < 2 || strcmp(argv[1], "-h") == 0 ||
	    strcmp(argv[1], "--help") == 0) {
		usage(argc < 2 ? stderr : stdout);
		return argc < 2 ? 2 : 0;
	}

	cmd = argv[1];
	default_config(&cfg);
	optind = 2;

	while ((c = getopt_long(argc, argv, "p:s:a:d:i:w:t:r:b:Wh",
				opts, NULL)) != -1) {
		switch (c) {
		case 'p':
			pin_dir = optarg;
			break;
		case 's':
		case 'a':
			if (nr_rules >= MAX_CGROUP_ARGS) {
				fprintf(stderr, "linux-rg-ufq: too many cgroup arguments\n");
				return 2;
			}
			rules[nr_rules].path = optarg;
			rules[nr_rules].cls = (c == 's') ? PFQ_CLASS_SEAT
							 : PFQ_CLASS_AGENT;
			nr_rules++;
			break;
		case 'd':
			if (parse_u32(optarg, 1, 256, &cfg.bg_max_inflight_fg) != 0) {
				fprintf(stderr, "linux-rg-ufq: invalid --bg-depth: %s\n", optarg);
				return 2;
			}
			break;
		case 'i':
			if (parse_u32(optarg, 1, 256, &cfg.bg_max_inflight_idle) != 0) {
				fprintf(stderr, "linux-rg-ufq: invalid --bg-idle-depth: %s\n", optarg);
				return 2;
			}
			break;
		case 'w':
			if (parse_u32(optarg, 1, 60000, &cfg.fg_window_ms) != 0) {
				fprintf(stderr, "linux-rg-ufq: invalid --fg-window-ms: %s\n", optarg);
				return 2;
			}
			break;
		case 't':
			if (parse_u32(optarg, 1, 60000, &cfg.bg_starve_ms) != 0) {
				fprintf(stderr, "linux-rg-ufq: invalid --starve-ms: %s\n", optarg);
				return 2;
			}
			break;
		case 'r':
			if (parse_u32(optarg, 512, 1048576, &cfg.seat_read_max_bytes) != 0) {
				fprintf(stderr, "linux-rg-ufq: invalid --seat-read-max: %s\n", optarg);
				return 2;
			}
			break;
		case 'b':
			if (parse_u32(optarg, 1, 1024, &cfg.fg_read_burst) != 0) {
				fprintf(stderr, "linux-rg-ufq: invalid --fg-burst: %s\n", optarg);
				return 2;
			}
			break;
		case 'W':
			wait_mode = true;
			break;
		case 'h':
			usage(stdout);
			return 0;
		default:
			usage(stderr);
			return 2;
		}
	}

	if (optind < argc) {
		fprintf(stderr, "linux-rg-ufq: unexpected argument: %s\n", argv[optind]);
		return 2;
	}

	if (strcmp(cmd, "config") == 0) {
		size_t i;

		print_config(&cfg);
		for (i = 0; i < nr_rules; i++) {
			uint64_t cgid = 0;
			int err = resolve_cgroup_id(rules[i].path, &cgid);

			if (err != 0) {
				fprintf(stderr, "linux-rg-ufq: cgroup %s: %s\n",
					rules[i].path,
					err == -EINVAL ? "not a cgroup2 directory"
						       : strerror(-err));
				return 1;
			}
			printf("cgroup=%s class=%s id=%" PRIu64 "\n",
			       rules[i].path,
			       rules[i].cls == PFQ_CLASS_SEAT ? "seat" : "agent",
			       cgid);
		}
		return 0;
	}

#ifdef UFQ_CLI_ONLY
	(void)pin_dir;
	(void)wait_mode;
	(void)handle_stop_signal;
	fprintf(stderr, "linux-rg-ufq: built with UFQ_CLI_ONLY; %s requires libbpf\n", cmd);
	return 1;
#else
	if (strcmp(cmd, "attach") == 0)
		return cmd_attach(pin_dir, &cfg, rules, nr_rules, wait_mode);
	if (strcmp(cmd, "detach") == 0)
		return cmd_detach(pin_dir);
	if (strcmp(cmd, "status") == 0)
		return cmd_status(pin_dir);

	fprintf(stderr, "linux-rg-ufq: unknown command: %s\n", cmd);
	usage(stderr);
	return 2;
#endif
}
