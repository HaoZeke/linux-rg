// SPDX-License-Identifier: GPL-2.0-only
/*
 * Controller for net-fence/agent-taint.bpf.c.
 *
 * Attaches the non-sleepable BPF LSM anti-exfiltration taint tracker
 * (lsm_cgroup/file_{open,receive} and global lsm/socket_{connect,sendmsg}) to
 * a target cgroup v2 directory, populates sensitive file/directory inodes,
 * pins links and maps under /sys/fs/bpf/linux-rg-agent-taint/NAME/GENERATION/,
 * inspects taint status, streams ringbuf audit events, and detaches cleanly.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <linux/bpf.h>
#include <linux/magic.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/vfs.h>
#include <time.h>
#include <unistd.h>
#include "agent-taint.h"
#include "mountinfo.h"
#include "agent_taint.skel.h"

#define BPFFS "/sys/fs/bpf"
#define ROOT BPFFS "/linux-rg-agent-taint"
#define DEFAULT_NAME "default"

static const char *const ways[AGENT_TAINT_WAY_COUNT] = {
	[AGENT_TAINT_WAY_SECRET_OPEN] = "secret-open",
	[AGENT_TAINT_WAY_CONNECT_DENY] = "connect-deny",
	[AGENT_TAINT_WAY_SENDMSG_DENY] = "sendmsg-deny",
	[AGENT_TAINT_WAY_FD_RECV_DENY] = "fd-recv-deny",
};

static void __attribute__((format(printf, 1, 2), noreturn))
die(const char *format, ...)
{
	va_list args;

	fputs("linux-rg-agent-taint: ", stderr);
	va_start(args, format);
	vfprintf(stderr, format, args);
	va_end(args);
	fputc('\n', stderr);
	exit(1);
}

static void __attribute__((noreturn)) usage(int status)
{
	fputs("usage: linux-rg-agent-taint attach --cgroup DIR --sensitive PATH...\n"
	      "                                   [--name NAME] [--audit]\n"
	      "       linux-rg-agent-taint status [--name NAME] [--cgroup DIR]\n"
	      "       linux-rg-agent-taint watch [--name NAME] [--count N] [--timeout SEC]\n"
	      "       linux-rg-agent-taint detach [--name NAME | NAME]\n",
	      status ? stderr : stdout);
	exit(status);
}

static char *xasprintf(const char *format, ...)
{
	va_list args;
	char *out = NULL;

	va_start(args, format);
	if (vasprintf(&out, format, args) < 0 || !out)
		die("no memory");
	va_end(args);
	return out;
}

static unsigned long parse_ulong(const char *text, unsigned long max)
{
	char *end;
	unsigned long value;

	errno = 0;
	value = strtoul(text, &end, 10);
	if (*text < '0' || *text > '9' || *end || errno || value > max)
		die("%s is not a number up to %lu", text, max);
	return value;
}

static void need_bpf_lsm(void)
{
	char list[512] = "";
	char *name, *rest = list;
	int fd = open("/sys/kernel/security/lsm", O_RDONLY | O_CLOEXEC);

	if (fd < 0 || read(fd, list, sizeof(list) - 1) < 0)
		die("cannot read /sys/kernel/security/lsm: %s", strerror(errno));
	close(fd);
	while ((name = strsep(&rest, ",\n"))) {
		if (!strcmp(name, "bpf"))
			return;
	}
	die("the kernel runs without the BPF LSM, see lsm= and CONFIG_LSM");
}

static int open_root(int lock)
{
	struct statfs fs;
	int fd;

	if (statfs(BPFFS, &fs) || (unsigned long)fs.f_type != BPF_FS_MAGIC)
		die(BPFFS " is not a BPF file system");
	if (lock == LOCK_EX && mkdir(ROOT, 0700) && errno != EEXIST)
		die("cannot make " ROOT ": %s", strerror(errno));
	fd = open(ROOT, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0 && errno == ENOENT)
		die("no agent taint instance is loaded");
	if (fd < 0 || flock(fd, lock))
		die("cannot lock " ROOT ": %s", strerror(errno));
	return fd;
}

static void need_name(const char *name)
{
	const char *c;

	for (c = name; *c; c++) {
		if (!strchr("abcdefghijklmnopqrstuvwxyz0123456789-_", *c))
			break;
	}
	if (*c || !*name || strlen(name) > 64)
		die("a name has up to 64 of a-z, 0-9, - and _");
}

static int visible(const struct dirent *entry)
{
	return entry->d_name[0] != '.';
}

static __u32 program_of(const char *pin)
{
	struct bpf_link_info info = {};
	__u32 size = sizeof(info), id = 0;
	int fd = bpf_obj_get(pin);

	if (fd < 0)
		return 0;
	if (!bpf_link_get_info_by_fd(fd, &info, &size))
		id = info.prog_id;
	close(fd);
	return id;
}

static bool wait_gone(__u32 program)
{
	static int tries = 1000;
	int fd;

	for (;;) {
		fd = bpf_prog_get_fd_by_id(program);
		if (fd < 0 && errno == ENOENT)
			return true;
		if (fd < 0) {
			fprintf(stderr,
				"linux-rg-agent-taint: cannot check old program %u: %s\n",
				program, strerror(errno));
			return false;
		}
		close(fd);
		if (!tries--)
			break;
		usleep(10000);
	}
	tries = 0;
	fprintf(stderr, "linux-rg-agent-taint: old program %u still loaded\n",
		program);
	return false;
}

static bool drop_dir(const char *dir, bool wait)
{
	struct dirent **list;
	int n = scandir(dir, &list, visible, alphasort);
	int i, programs = 0;
	__u32 *program;
	bool gone = true;

	if (n < 0)
		die("cannot read %s: %s", dir, strerror(errno));
	program = calloc((size_t)n + 1, sizeof(*program));
	if (!program)
		die("no memory");
	for (i = 0; i < n; i++) {
		char *pin = xasprintf("%s/%s", dir, list[i]->d_name);

		if (wait && !strncmp(list[i]->d_name, "link_", 5)) {
			program[programs] = program_of(pin);
			if (program[programs]) {
				programs++;
			} else {
				fprintf(stderr,
					"linux-rg-agent-taint: cannot read %s\n",
					pin);
				gone = false;
			}
		}
		if (unlink(pin))
			die("cannot remove %s: %s", pin, strerror(errno));
		free(pin);
		free(list[i]);
	}
	free(list);
	if (rmdir(dir))
		die("cannot remove %s: %s", dir, strerror(errno));
	for (i = 0; i < programs; i++)
		gone &= wait_gone(program[i]);
	free(program);
	return gone;
}

static bool drop_generations(const char *name, const char *keep)
{
	char *dir = xasprintf(ROOT "/%s", name);
	struct dirent **list;
	int n = scandir(dir, &list, visible, alphasort);
	int i;
	bool gone = true;

	if (n < 0)
		die("there is no agent taint instance %s", name);
	for (i = 0; i < n; i++) {
		if (!keep || strcmp(list[i]->d_name, keep)) {
			char *gen = xasprintf("%s/%s", dir, list[i]->d_name);

			gone &= drop_dir(gen, true);
			free(gen);
		}
		free(list[i]);
	}
	free(list);
	if (!keep && rmdir(dir))
		die("cannot remove %s: %s", dir, strerror(errno));
	free(dir);
	return gone;
}

static char *new_generation(const char *name, char *number_out, size_t size)
{
	char *base = xasprintf(ROOT "/%s", name);
	unsigned int i;

	if (mkdir(base, 0700) && errno != EEXIST)
		die("cannot make %s: %s", base, strerror(errno));
	free(base);
	for (i = 1; i; i++) {
		char *dir = xasprintf(ROOT "/%s/%u", name, i);

		if (!mkdir(dir, 0700)) {
			snprintf(number_out, size, "%u", i);
			return dir;
		}
		if (errno != EEXIST)
			die("cannot make %s: %s", dir, strerror(errno));
		free(dir);
	}
	die("no generation number left for %s", name);
}

static void __attribute__((noreturn))
give_up(const char *name, const char *dir, const char *why)
{
	int error = errno;
	char *base = xasprintf(ROOT "/%s", name);

	drop_dir(dir, false);
	rmdir(base);
	free(base);
	die("%s: %s: %s", name, why, strerror(error));
}

/* Kernel statx layout including stx_mnt_id at offset 0x90. */
struct taint_statx {
	__u32 stx_mask;
	__u32 stx_blksize;
	__u64 stx_attributes;
	__u32 stx_nlink;
	__u32 stx_uid;
	__u32 stx_gid;
	__u16 stx_mode;
	__u16 spare0;
	__u64 stx_ino;
	__u64 stx_size;
	__u64 stx_blocks;
	__u64 stx_attributes_mask;
	struct {
		__s64 tv_sec;
		__u32 tv_nsec;
		__s32 reserved;
	} stx_atime, stx_btime, stx_ctime, stx_mtime;
	__u32 stx_rdev_major;
	__u32 stx_rdev_minor;
	__u32 stx_dev_major;
	__u32 stx_dev_minor;
	__u64 stx_mnt_id;
	__u64 spare[16];
};

_Static_assert(offsetof(struct taint_statx, stx_dev_major) == 0x88, "stx_dev_major");
_Static_assert(offsetof(struct taint_statx, stx_mnt_id) == 0x90, "stx_mnt_id");

static int mountinfo_super_dev(unsigned long long mnt_id, __u32 *dev)
{
	FILE *file;
	char *line = NULL;
	size_t cap = 0;
	int found = 0;

	file = fopen("/proc/self/mountinfo", "r");
	if (!file)
		return -1;
	while (getline(&line, &cap, file) != -1) {
		if (fence_mountinfo_line(line, mnt_id, dev)) {
			found = 1;
			break;
		}
	}
	free(line);
	fclose(file);
	return found ? 0 : -1;
}

static void add_sensitive_path(struct bpf_map *map, const char *target_path)
{
	struct taint_statx stx;
	struct agent_taint_inode_key key = {};
	__u32 flags = 0;
	__u32 dev = 0;
	long rc;

	memset(&stx, 0, sizeof(stx));
	rc = syscall(__NR_statx, AT_FDCWD, target_path, 0,
		     STATX_MNT_ID | STATX_INO | STATX_TYPE, &stx);
	if (rc < 0)
		die("cannot stat %s: %s", target_path, strerror(errno));
	if (!(stx.stx_mask & STATX_TYPE))
		die("%s has unknown file type", target_path);
	if (S_ISREG(stx.stx_mode))
		flags = AGENT_SENSITIVE_FILE;
	else if (S_ISDIR(stx.stx_mode))
		flags = AGENT_SENSITIVE_DIR;
	else
		die("%s is neither a regular file nor a directory", target_path);
	if (!(stx.stx_mask & STATX_INO) || !stx.stx_ino)
		die("%s has no inode number", target_path);

	if ((stx.stx_mask & STATX_MNT_ID) &&
	    mountinfo_super_dev(stx.stx_mnt_id, &dev) == 0) {
		key.dev = dev;
	} else {
		key.dev = (__u64)makedev(stx.stx_dev_major, stx.stx_dev_minor);
	}
	key.ino = stx.stx_ino;
	if (bpf_map__update_elem(map, &key, sizeof(key), &flags, sizeof(flags),
				 BPF_ANY))
		die("cannot mark %s as sensitive: %s", target_path,
		    strerror(errno));
	printf("sensitive %s %s dev %llu ino %llu\n",
	       (flags & AGENT_SENSITIVE_DIR) ? "dir" : "file", target_path,
	       (unsigned long long)key.dev, (unsigned long long)key.ino);
}

static bool pin_maps(struct bpf_object *object, const char *dir)
{
	struct bpf_map *map;

	bpf_object__for_each_map(map, object) {
		const char *name = bpf_map__name(map);
		char *pin;
		int err;

		if (strstr(name, ".rodata") && !strstr(name, ".rodata."))
			name = "config";
		else if (strcmp(name, "cgroup_taint") &&
			 strcmp(name, "sensitive_inodes") &&
			 strcmp(name, "hits") && strcmp(name, "events"))
			continue;
		pin = xasprintf("%s/%s", dir, name);
		err = bpf_map__pin(map, pin);
		free(pin);
		if (err)
			return false;
	}
	return true;
}

static bool attach_programs(struct bpf_object *object, const char *dir,
			    int cgroup_fd)
{
	struct bpf_program *program;

	bpf_object__for_each_program(program, object) {
		struct bpf_link *link;
		char *pin;
		int err;

		if (bpf_program__expected_attach_type(program) == BPF_LSM_CGROUP)
			link = bpf_program__attach_cgroup(program, cgroup_fd);
		else
			link = bpf_program__attach(program);
		if (!link)
			return false;
		pin = xasprintf("%s/link_%s", dir, bpf_program__name(program));
		err = bpf_link__pin(link, pin);
		free(pin);
		if (err)
			return false;
	}
	return true;
}

static int cgroup_v2_level(const char *resolved_path)
{
	char buf[PATH_MAX];
	char mount_root[PATH_MAX];
	struct stat st;
	int level = 0;

	if (strlen(resolved_path) >= sizeof(buf))
		return -1;
	strcpy(buf, resolved_path);
	strcpy(mount_root, resolved_path);
	for (;;) {
		struct statfs fs;
		char *slash;

		if (strcmp(buf, "/") == 0)
			break;
		slash = strrchr(buf, '/');
		if (!slash)
			break;
		if (slash == buf)
			buf[1] = '\0';
		else
			*slash = '\0';
		if (statfs(buf, &fs) ||
		    (unsigned long)fs.f_type != CGROUP2_SUPER_MAGIC)
			break;
		strcpy(mount_root, buf);
		level++;
	}
	/* Inside a non-root cgroup namespace, root ino != 1; use fallback walk. */
	if (stat(mount_root, &st) || st.st_ino != 1)
		return -1;
	return level;
}

static int open_cgroup_v2(const char *dir, __u64 *cgroup_id_out)
{
	struct statfs fs;
	struct stat st;
	int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);

	if (fd < 0 || fstatfs(fd, &fs) ||
	    (unsigned long)fs.f_type != CGROUP2_SUPER_MAGIC)
		die("%s is not a cgroup v2 directory", dir);
	if (cgroup_id_out) {
		if (fstat(fd, &st))
			die("cannot stat %s: %s", dir, strerror(errno));
		*cgroup_id_out = (__u64)st.st_ino;
	}
	return fd;
}

static int cmd_attach(int argc, char **argv)
{
	static const struct option options[] = {
		{ "name", required_argument, NULL, 'n' },
		{ "cgroup", required_argument, NULL, 'c' },
		{ "sensitive", required_argument, NULL, 's' },
		{ "audit", no_argument, NULL, 'a' },
		{},
	};
	const char *name = DEFAULT_NAME;
	const char *cgroup = NULL;
	const char *sensitive[AGENT_TAINT_MAX_SENSITIVE];
	int sensitive_count = 0;
	bool audit_mode = false;
	int option, cgroup_fd, root_fd, i;
	__u64 cgroup_id = 0;
	struct agent_taint_bpf *skel;
	struct agent_taint_state zero = {};
	char resolved[PATH_MAX];
	char generation[16], *dir;
	bool gone;

	while ((option = getopt_long(argc, argv, "", options, NULL)) != -1) {
		switch (option) {
		case 'n':
			name = optarg;
			break;
		case 'c':
			cgroup = optarg;
			break;
		case 's':
			if (sensitive_count == AGENT_TAINT_MAX_SENSITIVE)
				die("more than %d sensitive paths",
				    AGENT_TAINT_MAX_SENSITIVE);
			sensitive[sensitive_count++] = optarg;
			break;
		case 'a':
			audit_mode = true;
			break;
		default:
			usage(2);
		}
	}
	if (optind != argc || !cgroup || sensitive_count == 0)
		usage(2);

	need_name(name);
	cgroup_fd = open_cgroup_v2(cgroup, &cgroup_id);
	if (!realpath(cgroup, resolved))
		die("cannot resolve %s: %s", cgroup, strerror(errno));
	if (strlen(resolved) >= AGENT_TAINT_PATH_MAX)
		die("cgroup path exceeds %d bytes", AGENT_TAINT_PATH_MAX - 1);

	need_bpf_lsm();
	root_fd = open_root(LOCK_EX);

	skel = agent_taint_bpf__open();
	if (!skel)
		die("cannot open BPF skeleton: %s", strerror(errno));
	skel->rodata->audit = audit_mode;
	skel->rodata->target_cgroup_id = cgroup_id;
	skel->rodata->target_cgroup_level = cgroup_v2_level(resolved);
	memcpy((void *)skel->rodata->target_cgroup, resolved,
	       strlen(resolved) + 1);

	if (agent_taint_bpf__load(skel))
		die("the kernel refuses the programs: %s", strerror(errno));

	for (i = 0; i < sensitive_count; i++)
		add_sensitive_path(skel->maps.sensitive_inodes, sensitive[i]);

	/* Pre-seed cgroup storage on the target cgroup so sub-cgroups also resolve it. */
	if (bpf_map_update_elem(bpf_map__fd(skel->maps.cgroup_taint),
				&cgroup_fd, &zero, BPF_ANY))
		die("cannot initialize cgroup_taint storage: %s",
		    strerror(errno));

	{
		int frozen = bpf_map_freeze(bpf_map__fd(skel->maps.sensitive_inodes));

		if (frozen) {
			int err = errno ? errno : -frozen;

			if (err != ENOTSUP && err != EOPNOTSUPP && err != EINVAL)
				die("cannot freeze sensitive_inodes map: %s",
				    strerror(err));
		}
	}

	dir = new_generation(name, generation, sizeof(generation));
	if (!pin_maps(skel->obj, dir) || !attach_programs(skel->obj, dir, cgroup_fd))
		give_up(name, dir, "cannot attach");
	gone = drop_generations(name, generation);
	printf("%s: %s, cgroup %s (id %llu), %d sensitive path(s)\n",
	       name, audit_mode ? "audit" : "enforce", resolved,
	       (unsigned long long)cgroup_id, sensitive_count);

	free(dir);
	agent_taint_bpf__destroy(skel);
	close(cgroup_fd);
	close(root_fd);
	return !gone;
}

static bool link_acts(const char *pin)
{
	struct bpf_link_info info = {};
	__u32 size = sizeof(info);
	int fd = bpf_obj_get(pin);
	bool acts;

	if (fd < 0)
		return false;
	acts = !bpf_link_get_info_by_fd(fd, &info, &size);
	close(fd);
	if (!acts)
		return false;
	if (info.type == BPF_LINK_TYPE_CGROUP)
		return info.cgroup.cgroup_id != 0;
	return info.type == BPF_LINK_TYPE_TRACING;
}

static bool read_config(const char *dir, const struct bpf_map *map, void *config)
{
	struct bpf_map_info info = {};
	__u32 size = sizeof(info), zero = 0;
	char *pin = xasprintf("%s/config", dir);
	int fd = bpf_obj_get(pin);
	bool good;

	free(pin);
	good = fd >= 0 && !bpf_map_get_info_by_fd(fd, &info, &size) &&
	       info.value_size == bpf_map__value_size(map) &&
	       !bpf_map_lookup_elem(fd, &zero, config);
	if (fd >= 0)
		close(fd);
	return good;
}

static char *latest_generation_dir(const char *name)
{
	char *base = xasprintf(ROOT "/%s", name);
	struct dirent **list;
	int n = scandir(base, &list, visible, alphasort);
	char *dir = NULL;
	int i;

	if (n <= 0) {
		free(base);
		die("there is no agent taint instance %s", name);
	}
	dir = xasprintf("%s/%s", base, list[n - 1]->d_name);
	for (i = 0; i < n; i++)
		free(list[i]);
	free(list);
	free(base);
	return dir;
}

static int print_instance_status(struct agent_taint_bpf *skel, const char *name,
				 const char *dir, const char *override_cgroup)
{
	struct bpf_program *program;
	bool known, links_ok = true;
	const char *cg_path = override_cgroup;
	char *pin;
	int map_fd;
	__u32 way;

	known = read_config(dir, skel->maps.rodata, skel->rodata);
	printf("%s: %s\n", name,
	       !known ? "unknown" : skel->rodata->audit ? "audit" : "enforce");

	if (!cg_path && known && skel->rodata->target_cgroup[0])
		cg_path = (const char *)skel->rodata->target_cgroup;

	bpf_object__for_each_program(program, skel->obj) {
		const char *pname = bpf_program__name(program);

		pin = xasprintf("%s/link_%s", dir, pname);
		if (!link_acts(pin)) {
			printf("  link %s: inactive\n", pname);
			links_ok = false;
		}
		free(pin);
	}

	if (cg_path) {
		struct agent_taint_state state = {};
		int cg_fd = open(cg_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);

		if (cg_fd >= 0) {
			pin = xasprintf("%s/cgroup_taint", dir);
			map_fd = bpf_obj_get(pin);
			free(pin);
			if (map_fd >= 0) {
				if (bpf_map_lookup_elem(map_fd, &cg_fd, &state) == 0) {
					bool tainted = (state.taint_flags &
							AGENT_TAINT_SECRET_READ) != 0;

					printf("  cgroup: %s\n", cg_path);
					printf("  tainted=%s taint_flags=0x%x first_taint_ns=%llu taint_ino=%llu\n",
					       tainted ? "yes" : "no",
					       state.taint_flags,
					       (unsigned long long)state.first_taint_ns,
					       (unsigned long long)state.taint_ino);
				} else {
					printf("  cgroup: %s\n", cg_path);
					printf("  tainted=no taint_flags=0x0 first_taint_ns=0 taint_ino=0\n");
				}
				close(map_fd);
			}
			close(cg_fd);
		} else {
			printf("  cgroup: %s (gone)\n", cg_path);
			links_ok = false;
		}
	}

	pin = xasprintf("%s/hits", dir);
	map_fd = bpf_obj_get(pin);
	free(pin);
	if (map_fd >= 0) {
		for (way = 0; way < AGENT_TAINT_WAY_COUNT; way++) {
			__u64 count = 0;

			if (!bpf_map_lookup_elem(map_fd, &way, &count))
				printf("  %s %llu\n", ways[way],
				       (unsigned long long)count);
		}
		close(map_fd);
	}

	if (!links_ok)
		printf("%s: NOT FENCED\n", name);
	return (known && links_ok) ? 0 : 1;
}

static int cmd_status(int argc, char **argv)
{
	static const struct option options[] = {
		{ "name", required_argument, NULL, 'n' },
		{ "cgroup", required_argument, NULL, 'c' },
		{},
	};
	const char *name = NULL;
	const char *cgroup = NULL;
	struct agent_taint_bpf *skel;
	int option, root_fd, rc = 0;

	while ((option = getopt_long(argc, argv, "", options, NULL)) != -1) {
		switch (option) {
		case 'n':
			name = optarg;
			break;
		case 'c':
			cgroup = optarg;
			break;
		default:
			usage(2);
		}
	}
	if (optind != argc)
		usage(2);

	need_bpf_lsm();
	root_fd = open_root(LOCK_SH);
	skel = agent_taint_bpf__open();
	if (!skel)
		die("cannot open BPF skeleton: %s", strerror(errno));

	if (name) {
		char *dir;

		need_name(name);
		dir = latest_generation_dir(name);
		rc = print_instance_status(skel, name, dir, cgroup);
		free(dir);
	} else {
		struct dirent **names;
		int n = scandir(ROOT, &names, visible, alphasort);
		int i;

		if (n < 0)
			die("cannot read " ROOT ": %s", strerror(errno));
		if (!n)
			die("no agent taint instance is loaded");
		for (i = 0; i < n; i++) {
			char *dir = latest_generation_dir(names[i]->d_name);

			rc |= print_instance_status(skel, names[i]->d_name, dir,
						    cgroup);
			free(dir);
			free(names[i]);
		}
		free(names);
	}

	agent_taint_bpf__destroy(skel);
	close(root_fd);
	return rc;
}

struct watch_ctx {
	unsigned long seen;
	unsigned long limit;
};

static const char *event_name(__u32 type)
{
	switch (type) {
	case AGENT_EVENT_TAINT:
		return "taint";
	case AGENT_EVENT_DENY_CONNECT:
		return "deny-connect";
	case AGENT_EVENT_DENY_SENDMSG:
		return "deny-sendmsg";
	case AGENT_EVENT_DENY_FD_RECV:
		return "deny-fd-recv";
	default:
		return "unknown";
	}
}

static void make_printable(char *comm)
{
	int i;

	for (i = 0; i < AGENT_TAINT_COMM && comm[i]; i++) {
		if (comm[i] < ' ' || comm[i] > '~')
			comm[i] = '?';
	}
}

static int on_ring_event(void *ctx_ptr, void *data, size_t size)
{
	struct watch_ctx *ctx = ctx_ptr;
	struct agent_taint_event ev;
	char ip[INET6_ADDRSTRLEN] = "-";

	if (size < sizeof(ev))
		return 0;
	memcpy(&ev, data, sizeof(ev));
	make_printable(ev.comm);
	if (ev.family == AF_INET)
		inet_ntop(AF_INET, ev.addr, ip, sizeof(ip));
	else if (ev.family == AF_INET6)
		inet_ntop(AF_INET6, ev.addr, ip, sizeof(ip));

	printf("event=%s pid=%u uid=%u comm=%.*s cgroup_id=%llu ino=%llu dst=%s port=%u denied=%u ts=%llu\n",
	       event_name(ev.event_type), ev.pid, ev.uid, AGENT_TAINT_COMM,
	       ev.comm[0] ? ev.comm : "-",
	       (unsigned long long)ev.cgroup_id,
	       (unsigned long long)ev.ino, ip, ev.port, ev.denied,
	       (unsigned long long)ev.timestamp_ns);
	ctx->seen++;
	return (ctx->limit && ctx->seen >= ctx->limit) ? 1 : 0;
}

static int cmd_watch(int argc, char **argv)
{
	static const struct option options[] = {
		{ "name", required_argument, NULL, 'n' },
		{ "count", required_argument, NULL, 'c' },
		{ "timeout", required_argument, NULL, 't' },
		{},
	};
	const char *name = DEFAULT_NAME;
	unsigned long limit = 0;
	unsigned long timeout_sec = 5;
	int option, root_fd, map_fd;
	char *dir, *pin;
	struct ring_buffer *rb;
	struct watch_ctx ctx = {};
	struct timespec start, now;

	while ((option = getopt_long(argc, argv, "", options, NULL)) != -1) {
		switch (option) {
		case 'n':
			name = optarg;
			break;
		case 'c':
			limit = parse_ulong(optarg, ULONG_MAX);
			break;
		case 't':
			timeout_sec = parse_ulong(optarg, 3600);
			break;
		default:
			usage(2);
		}
	}
	if (optind != argc)
		usage(2);

	need_name(name);
	need_bpf_lsm();
	root_fd = open_root(LOCK_SH);
	dir = latest_generation_dir(name);
	pin = xasprintf("%s/events", dir);
	map_fd = bpf_obj_get(pin);
	free(pin);
	free(dir);
	if (map_fd < 0)
		die("cannot open events ringbuf for %s: %s", name,
		    strerror(errno));

	ctx.limit = limit;
	rb = ring_buffer__new(map_fd, on_ring_event, &ctx, NULL);
	if (!rb)
		die("cannot attach ring buffer: %s", strerror(errno));

	clock_gettime(CLOCK_MONOTONIC, &start);
	for (;;) {
		int rc;
		long elapsed_ms, remain_ms;

		clock_gettime(CLOCK_MONOTONIC, &now);
		elapsed_ms = (now.tv_sec - start.tv_sec) * 1000L +
			     (now.tv_nsec - start.tv_nsec) / 1000000L;
		remain_ms = (long)timeout_sec * 1000L - elapsed_ms;
		if (remain_ms <= 0)
			break;
		rc = ring_buffer__poll(rb, remain_ms > 200 ? 200 : (int)remain_ms);
		if (rc < 0 && rc != -EINTR)
			break;
		if (limit && ctx.seen >= limit)
			break;
	}

	ring_buffer__free(rb);
	close(map_fd);
	close(root_fd);
	return 0;
}

static int cmd_detach(int argc, char **argv)
{
	static const struct option options[] = {
		{ "name", required_argument, NULL, 'n' },
		{},
	};
	const char *name = DEFAULT_NAME;
	int option, root_fd;
	bool gone;

	while ((option = getopt_long(argc, argv, "", options, NULL)) != -1) {
		switch (option) {
		case 'n':
			name = optarg;
			break;
		default:
			usage(2);
		}
	}
	if (optind == argc - 1)
		name = argv[optind];
	else if (optind != argc)
		usage(2);

	need_name(name);
	root_fd = open_root(LOCK_EX);
	gone = drop_generations(name, NULL);
	close(root_fd);
	printf("%s: detached\n", name);
	return !gone;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	umask(077);
	if (argc < 2)
		usage(2);
	if (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))
		usage(0);
	if (!strcmp(argv[1], "attach"))
		return cmd_attach(argc - 1, argv + 1);
	if (!strcmp(argv[1], "status"))
		return cmd_status(argc - 1, argv + 1);
	if (!strcmp(argv[1], "watch"))
		return cmd_watch(argc - 1, argv + 1);
	if (!strcmp(argv[1], "detach"))
		return cmd_detach(argc - 1, argv + 1);
	usage(2);
}
