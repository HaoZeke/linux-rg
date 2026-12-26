// SPDX-License-Identifier: GPL-2.0-only
/*
 * Loads the OOM policy for whole cgroups.
 *
 *   linux-rg-oomd load [--cgroup DIRECTORY] [--psi PERCENT]
 *       [--psi-min-priority N] [--psi-cooldown SECONDS]
 *   linux-rg-oomd status
 *   linux-rg-oomd unload
 *
 * load attaches oomd_reactive to a cgroup, the root by default, and pins the
 * link under /sys/fs/bpf/linux-rg-oomd. It stays when this process ends, and
 * a second load replaces it. --psi also attaches oomd_psi, for the same cgroup
 * and those below it. unload removes both, and the kernel selects a task again.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <unistd.h>
#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include "oomd.h"
#include "oomd_psi.skel.h"
#include "oomd_reactive.skel.h"

#define BPFFS "/sys/fs/bpf"
#define ROOT BPFFS "/linux-rg-oomd"
#define BPF_FS_MAGIC 0xcafe4a11
/* The root of the cgroup hierarchy has this inode number in every kernel. */
#define ROOT_CGROUP_ID 1

static const char policy_pin[] = ROOT "/policy";
static const char psi_pin[] = ROOT "/psi";
static const char stats_pin[] = ROOT "/stats";
/* bpf_wq_init() fails when user space holds no reference to its map. */
static const char works_pin[] = ROOT "/works";
static const char gate_pin[] = ROOT "/gate";

/* While a load is under way, die() takes back the directory that it made. */
static bool loading;

static void __attribute__((noreturn, format(printf, 1, 2))) die(const char *format, ...)
{
	va_list args;

	fprintf(stderr, "linux-rg-oomd: ");
	va_start(args, format);
	vfprintf(stderr, format, args);
	va_end(args);
	fputc('\n', stderr);
	/* This fails, as it should, while an earlier policy has its pins there. */
	if (loading)
		rmdir(ROOT);
	exit(1);
}

static void __attribute__((noreturn)) usage(int status)
{
	fprintf(status ? stderr : stdout,
		"usage: linux-rg-oomd load [--cgroup DIRECTORY] [--psi PERCENT]\n"
		"                          [--psi-min-priority N] [--psi-cooldown SECONDS]\n"
		"       linux-rg-oomd status\n"
		"       linux-rg-oomd unload\n");
	exit(status);
}

static long number(const char *text, long low, long high, const char *what)
{
	char *end;
	long out;

	errno = 0;
	out = strtol(text, &end, 10);
	if (errno || end == text || *end || out < low || out > high)
		die("%s is a number from %ld to %ld, not %s", what, low, high, text);
	return out;
}

/*
 * Two loaders at once would mix up their pins. unload removes the directory
 * while it has the lock, so who waited for the lock can hold that of a
 * directory that is gone, and has to start again.
 */
static void open_root(int lock)
{
	struct stat held, there;
	struct statfs fs;
	int fd;

	if (statfs(BPFFS, &fs) || (unsigned long)fs.f_type != BPF_FS_MAGIC)
		die(BPFFS " is not a BPF file system");
	for (;; close(fd)) {
		if (lock == LOCK_EX && mkdir(ROOT, 0700) && errno != EEXIST)
			die("cannot make " ROOT ": %s", strerror(errno));
		fd = open(ROOT, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		if (fd < 0 && errno == ENOENT) {
			if (lock == LOCK_EX)
				continue;
			die("no policy is loaded");
		}
		if (fd < 0 || flock(fd, lock) || fstat(fd, &held))
			die("cannot lock " ROOT ": %s", strerror(errno));
		if (!stat(ROOT, &there) && there.st_dev == held.st_dev &&
		    there.st_ino == held.st_ino)
			return;
	}
}

static void drop(const char *pin)
{
	if (unlink(pin) && errno != ENOENT)
		die("cannot remove %s: %s", pin, strerror(errno));
}

static void drop_all(void)
{
	drop(psi_pin);
	drop(policy_pin);
	drop(stats_pin);
	drop(works_pin);
	drop(gate_pin);
}

static struct oomd_gate *map_gate(int map)
{
	void *gate = mmap(NULL, (size_t)sysconf(_SC_PAGESIZE), PROT_READ | PROT_WRITE,
			  MAP_SHARED, map, 0);

	if (gate == MAP_FAILED)
		die("cannot map the state of the PSI trigger: %s", strerror(errno));
	return gate;
}

/* When this returns, the trigger that is pinned declares nothing any more. */
static void stop_trigger(void)
{
	int map = bpf_obj_get(gate_pin), waited;
	struct oomd_gate *gate;
	__u32 armed;

	if (map < 0 && errno == ENOENT)
		return;
	if (map < 0)
		die("cannot open %s: %s", gate_pin, strerror(errno));
	gate = map_gate(map);
	armed = __atomic_exchange_n(&gate->armed, 0, __ATOMIC_SEQ_CST);
	for (waited = 0; __atomic_load_n(&gate->pending, __ATOMIC_SEQ_CST); waited++) {
		if (waited == 10000) {
			__atomic_store_n(&gate->armed, armed, __ATOMIC_SEQ_CST);
			die("the PSI trigger did not stop, and nothing was changed");
		}
		usleep(1000);
	}
	close(map);
}

static bool pinned(const char *pin)
{
	int fd = bpf_obj_get(pin);

	if (fd >= 0)
		close(fd);
	return fd >= 0;
}

static int load_main(int argc, char **argv)
{
	static const struct option options[] = {
		{ "cgroup", required_argument, NULL, 'c' },
		{ "psi", required_argument, NULL, 'p' },
		{ "psi-min-priority", required_argument, NULL, 'm' },
		{ "psi-cooldown", required_argument, NULL, 's' },
		{},
	};
	struct oomd_reactive_bpf *policy = oomd_reactive_bpf__open();
	struct oomd_psi_bpf *psi = oomd_psi_bpf__open();
	struct bpf_link *policy_link, *psi_link = NULL;
	const char *directory = "/sys/fs/cgroup";
	bool with_psi = false, tuned = false;
	int option, cgroup;
	struct stat st;

	if (!policy || !psi)
		die("cannot read the programs: %s", strerror(errno));
	while ((option = getopt_long(argc, argv, "", options, NULL)) != -1) {
		switch (option) {
		case 'c':
			directory = optarg;
			break;
		case 'p':
			psi->rodata->threshold_percent = (__u32)number(optarg, 1, 100, "--psi");
			with_psi = true;
			break;
		case 'm':
			policy->rodata->declared_min_priority =
				(__s32)number(optarg, OOMD_PRIORITY_OMIT + 1, OOMD_PRIORITY_MAX,
					      "--psi-min-priority");
			tuned = true;
			break;
		case 's':
			psi->rodata->cooldown_ms =
				(__u32)number(optarg, 0, 3600, "--psi-cooldown") * 1000;
			tuned = true;
			break;
		default:
			usage(2);
		}
	}
	if (optind != argc)
		usage(2);
	if (tuned && !with_psi)
		die("--psi-min-priority and --psi-cooldown need --psi");

	cgroup = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (cgroup < 0 || fstat(cgroup, &st))
		die("cannot open %s: %s", directory, strerror(errno));
	psi->rodata->scope = st.st_ino == ROOT_CGROUP_ID ? 0 : st.st_ino;
	open_root(LOCK_EX);
	loading = true;
	if (oomd_reactive_bpf__load(policy))
		die("the kernel refuses the policy: %s", strerror(errno));
	if (with_psi &&
	    (bpf_map__reuse_fd(psi->maps.stats, bpf_map__fd(policy->maps.stats)) ||
	     oomd_psi_bpf__load(psi)))
		die("the kernel refuses the PSI trigger: %s", strerror(errno));

	/* The old policy acts until the new one is attached. */
	policy_link = bpf_map__attach_cgroup_opts(policy->maps.linux_rg_oomd, cgroup, NULL);
	if (!policy_link)
		die("cannot attach the policy to %s: %s", directory, strerror(errno));
	if (with_psi) {
		psi_link = bpf_program__attach(psi->progs.on_averages);
		if (!psi_link)
			die("cannot attach the PSI trigger: %s", strerror(errno));
	}
	stop_trigger();
	drop_all();
	if (bpf_map__pin(policy->maps.stats, stats_pin) ||
	    bpf_link__pin(policy_link, policy_pin) ||
	    (with_psi && (bpf_map__pin(psi->maps.works, works_pin) ||
			  bpf_map__pin(psi->maps.gate, gate_pin) ||
			  bpf_link__pin(psi_link, psi_pin)))) {
		int error = errno;

		drop_all();
		die("cannot pin below " ROOT ": %s", strerror(error));
	}
	if (with_psi)
		__atomic_store_n(&map_gate(bpf_map__fd(psi->maps.gate))->armed, 1,
				 __ATOMIC_SEQ_CST);

	printf("policy: attached to %s\n", directory);
	if (with_psi)
		printf("psi: full avg10 from %u%%, priority from %d, %u s between two kills\n",
		       psi->rodata->threshold_percent, policy->rodata->declared_min_priority,
		       psi->rodata->cooldown_ms / 1000);
	return 0;
}

static int status_main(void)
{
	struct oomd_stats st = {};
	__u32 zero = 0;
	int map;

	open_root(LOCK_SH);
	if (!pinned(policy_pin))
		die("no policy is loaded");
	map = bpf_obj_get(stats_pin);
	if (map < 0 || bpf_map_lookup_elem(map, &zero, &st))
		die("cannot read the counters: %s", strerror(errno));
	printf("psi %s\n", pinned(psi_pin) ? "on" : "off");
	printf("events %llu\ndeclared %llu\nhandled %llu\nwaited %llu\nfallback %llu\ntasks %llu\n",
	       (unsigned long long)st.events, (unsigned long long)st.declared,
	       (unsigned long long)st.handled, (unsigned long long)st.waited,
	       (unsigned long long)st.fallback, (unsigned long long)st.tasks);
	if (st.last_kill_ns)
		printf("last cgroup=%llu priority=%lld\n",
		       (unsigned long long)st.last_cgroup, (long long)st.last_priority);
	return 0;
}

static int unload_main(void)
{
	open_root(LOCK_EX);
	stop_trigger();
	drop_all();
	if (rmdir(ROOT))
		die("cannot remove " ROOT ": %s", strerror(errno));
	return 0;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	umask(077);
	if (argc < 2)
		usage(2);
	if (!strcmp(argv[1], "--help"))
		usage(0);
	if (!strcmp(argv[1], "load"))
		return load_main(argc - 1, argv + 1);
	if (!strcmp(argv[1], "status") && argc == 2)
		return status_main();
	if (!strcmp(argv[1], "unload") && argc == 2)
		return unload_main();
	usage(2);
}
