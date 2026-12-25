// SPDX-License-Identifier: GPL-2.0-only
/*
 * Loads the sensor fence and enters the io_uring sandbox.
 *
 *   linux-rg-sandbox sensor [--audit] [--exempt-uid UID]...
 *   linux-rg-sandbox status
 *   linux-rg-sandbox unload
 *   linux-rg-sandbox enter [--uid UID] [--] COMMAND...
 *   linux-rg-sandbox policy
 *
 * sensor pins a BPF LSM under /sys/fs/bpf/linux-rg-sandbox. It stays when
 * this process ends. enter registers an io_uring allow list on this task,
 * with IORING_REGISTER_RESTRICTIONS and a blind file descriptor, then execs
 * COMMAND. Rings that COMMAND creates inherit the list. READ and WRITE stay
 * allowed. MSG_RING, FUTEX_WAIT and FUTEX_WAITV do not. Register opcodes
 * other than buffers, files, provided-buffer rings, probe and enable-rings
 * do not either, so SEND_MSG_RING cannot stand in for MSG_RING.
 *
 * SANDBOX_POLICY_ONLY builds the policy and enter commands without libbpf,
 * for the selftest on a machine that has no kernel tree.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <grp.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "policy.h"
#include "ways.h"

#ifndef SYS_io_uring_register
#define SYS_io_uring_register 427
#endif

struct sandbox_op {
	const char *name;
	unsigned char op;
};

/* What a sandboxed ring may submit. Anything else is refused with EACCES. */
static const struct sandbox_op sandbox_allow[] = {
	{ "IORING_OP_NOP", SANDBOX_OP_NOP },
	{ "IORING_OP_READV", SANDBOX_OP_READV },
	{ "IORING_OP_WRITEV", SANDBOX_OP_WRITEV },
	{ "IORING_OP_READ_FIXED", SANDBOX_OP_READ_FIXED },
	{ "IORING_OP_WRITE_FIXED", SANDBOX_OP_WRITE_FIXED },
	{ "IORING_OP_READ", SANDBOX_OP_READ },
	{ "IORING_OP_WRITE", SANDBOX_OP_WRITE },
};

/* Named so a test can see the refusal, not only the absence from the allow list. */
static const struct sandbox_op sandbox_deny[] = {
	{ "IORING_OP_MSG_RING", SANDBOX_OP_MSG_RING },
	{ "IORING_OP_FUTEX_WAIT", SANDBOX_OP_FUTEX_WAIT },
	{ "IORING_OP_FUTEX_WAITV", SANDBOX_OP_FUTEX_WAITV },
};

/* What io_uring_register may do on a ring of this task. */
static const struct sandbox_op sandbox_allow_reg[] = {
	{ "IORING_REGISTER_BUFFERS", SANDBOX_REG_BUFFERS },
	{ "IORING_UNREGISTER_BUFFERS", SANDBOX_REG_UNREG_BUFFERS },
	{ "IORING_REGISTER_FILES", SANDBOX_REG_FILES },
	{ "IORING_UNREGISTER_FILES", SANDBOX_REG_UNREG_FILES },
	{ "IORING_REGISTER_FILES_UPDATE", SANDBOX_REG_FILES_UPDATE },
	{ "IORING_REGISTER_PROBE", SANDBOX_REG_PROBE },
	{ "IORING_REGISTER_ENABLE_RINGS", SANDBOX_REG_ENABLE_RINGS },
	{ "IORING_REGISTER_FILES2", SANDBOX_REG_FILES2 },
	{ "IORING_REGISTER_FILES_UPDATE2", SANDBOX_REG_FILES_UPDATE2 },
	{ "IORING_REGISTER_BUFFERS2", SANDBOX_REG_BUFFERS2 },
	{ "IORING_REGISTER_BUFFERS_UPDATE", SANDBOX_REG_BUFFERS_UPDATE },
	{ "IORING_REGISTER_PBUF_RING", SANDBOX_REG_PBUF_RING },
	{ "IORING_UNREGISTER_PBUF_RING", SANDBOX_REG_UNREG_PBUF_RING },
	{ "IORING_REGISTER_FILE_ALLOC_RANGE", SANDBOX_REG_FILE_ALLOC_RANGE },
	{ "IORING_REGISTER_PBUF_STATUS", SANDBOX_REG_PBUF_STATUS },
};

static const struct sandbox_op sandbox_deny_reg[] = {
	{ "IORING_REGISTER_SEND_MSG_RING", SANDBOX_REG_SEND_MSG_RING },
	{ "IORING_REGISTER_RESTRICTIONS", SANDBOX_REG_RESTRICTIONS },
};

static void __attribute__((format(printf, 1, 2), noreturn)) die(const char *format, ...)
{
	va_list args;

	fputs("linux-rg-sandbox: ", stderr);
	va_start(args, format);
	vfprintf(stderr, format, args);
	va_end(args);
	fputc('\n', stderr);
	exit(1);
}

static void __attribute__((noreturn)) usage(int status)
{
	fputs("usage: linux-rg-sandbox sensor [--audit] [--exempt-uid UID]...\n"
	      "       linux-rg-sandbox status\n"
	      "       linux-rg-sandbox unload\n"
	      "       linux-rg-sandbox enter [--uid UID] [--] COMMAND...\n"
	      "       linux-rg-sandbox policy\n",
	      status ? stderr : stdout);
	exit(status);
}

static unsigned long number(const char *text, unsigned long max)
{
	char *end;
	unsigned long value;

	errno = 0;
	value = strtoul(text, &end, 10);
	if (*text < '0' || *text > '9' || *end || errno || value > max)
		die("%s is not a number up to %lu", text, max);
	return value;
}

/* (uid_t)-1 makes setresuid return 0 and leave the process as root. */
static uid_t uid_arg(const char *text)
{
	return (uid_t)number(text, (unsigned long)UINT_MAX - 1);
}

static void disjoint(const struct sandbox_op *deny, size_t ndeny,
		     const struct sandbox_op *allow, size_t nallow)
{
	size_t i, j;

	for (i = 0; i < ndeny; i++)
		for (j = 0; j < nallow; j++)
			if (deny[i].op == allow[j].op)
				die("%s is both allowed and denied", deny[i].name);
}

static void policy_sane(void)
{
	disjoint(sandbox_deny, sizeof(sandbox_deny) / sizeof(sandbox_deny[0]),
		 sandbox_allow, sizeof(sandbox_allow) / sizeof(sandbox_allow[0]));
	disjoint(sandbox_deny_reg, sizeof(sandbox_deny_reg) / sizeof(sandbox_deny_reg[0]),
		 sandbox_allow_reg, sizeof(sandbox_allow_reg) / sizeof(sandbox_allow_reg[0]));
}

static void print_ops(const char *kind, const struct sandbox_op *ops, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++)
		printf("%s %s %u\n", kind, ops[i].name, (unsigned)ops[i].op);
}

static int policy_main(void)
{
	policy_sane();
	print_ops("allowed", sandbox_allow, sizeof(sandbox_allow) / sizeof(sandbox_allow[0]));
	print_ops("denied", sandbox_deny, sizeof(sandbox_deny) / sizeof(sandbox_deny[0]));
	print_ops("allowed", sandbox_allow_reg,
		  sizeof(sandbox_allow_reg) / sizeof(sandbox_allow_reg[0]));
	print_ops("denied", sandbox_deny_reg,
		  sizeof(sandbox_deny_reg) / sizeof(sandbox_deny_reg[0]));
	return 0;
}

/* Registers the allow list on this task. Later rings, and a child, inherit it. */
static void register_restrictions(void)
{
#define N_SQE (sizeof(sandbox_allow) / sizeof(sandbox_allow[0]))
#define N_REG (sizeof(sandbox_allow_reg) / sizeof(sandbox_allow_reg[0]))
	struct sandbox_restriction item[N_SQE + N_REG + 1];
	size_t n = 0, i, bytes;
	struct sandbox_task_restriction *task;

	policy_sane();
	memset(item, 0, sizeof(item));
	for (i = 0; i < N_SQE; i++, n++) {
		item[n].opcode = SANDBOX_RESTRICTION_SQE_OP;
		item[n].sqe_op = sandbox_allow[i].op;
	}
	for (i = 0; i < N_REG; i++, n++) {
		item[n].opcode = SANDBOX_RESTRICTION_REGISTER_OP;
		item[n].register_op = sandbox_allow_reg[i].op;
	}
	item[n].opcode = SANDBOX_RESTRICTION_SQE_FLAGS_ALLOWED;
	item[n].sqe_flags = SANDBOX_SQE_FLAGS;
	n++;
	if (n > UINT16_MAX)
		die("too many restrictions");
	bytes = sizeof(*task) + n * sizeof(item[0]);
	task = calloc(1, bytes);
	if (!task)
		die("no memory");
	task->nr_res = (uint16_t)n;
	memcpy(task->restrictions, item, n * sizeof(item[0]));
	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0))
		die("cannot set no_new_privs: %s", strerror(errno));
	if (syscall(SYS_io_uring_register, -1, SANDBOX_REG_RESTRICTIONS, task, 1))
		die("cannot register restrictions: %s", strerror(errno));
	free(task);
#undef N_SQE
#undef N_REG
}

static void drop_uid(uid_t uid)
{
	if (setgroups(0, NULL) || setresgid(uid, uid, uid) || setresuid(uid, uid, uid))
		die("cannot drop privileges: %s", strerror(errno));
}

static int enter_main(int argc, char **argv)
{
	bool have_uid = false;
	uid_t uid = 0;
	int i = 1;

	while (i < argc && argv[i][0] == '-') {
		if (!strcmp(argv[i], "--")) {
			i++;
			break;
		}
		if (!strcmp(argv[i], "--uid") && i + 1 < argc) {
			uid = uid_arg(argv[++i]);
			have_uid = true;
			i++;
			continue;
		}
		usage(2);
	}
	if (i >= argc)
		usage(2);
#ifdef SANDBOX_ENTER_DRYRUN
	if (have_uid)
		printf("uid %lu\n", (unsigned long)uid);
	else
		printf("uid keep\n");
	printf("cmd");
	for (; i < argc; i++)
		printf(" %s", argv[i]);
	printf("\n");
	return 0;
#endif
	register_restrictions();
	if (have_uid)
		drop_uid(uid);
	execvp(argv[i], argv + i);
	die("cannot run %s: %s", argv[i], strerror(errno));
}

#ifndef SANDBOX_POLICY_ONLY
#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include <dirent.h>
#include <limits.h>
#include <sys/file.h>
#include <sys/vfs.h>
#include "sensor.skel.h"

#define BPFFS "/sys/fs/bpf"
#define ROOT BPFFS "/linux-rg-sandbox"
#define SENSOR "sensor"
#define BPF_FS_MAGIC 0xcafe4a11

static const char *const way_name[SANDBOX_WAY_COUNT] = {
	[SANDBOX_WAY_IIO] = "iio",
	[SANDBOX_WAY_THERMAL] = "thermal",
	[SANDBOX_WAY_FREQ] = "freq",
};

static char *path(const char *format, ...)
{
	va_list args;
	char *out;

	va_start(args, format);
	if (vasprintf(&out, format, args) < 0)
		die("no memory");
	va_end(args);
	return out;
}

static void need_bpf_lsm(void)
{
	char list[512] = "", *name, *rest = list;
	int fd = open("/sys/kernel/security/lsm", O_RDONLY | O_CLOEXEC);

	if (fd < 0 || read(fd, list, sizeof(list) - 1) < 0)
		die("cannot read /sys/kernel/security/lsm: %s", strerror(errno));
	close(fd);
	while ((name = strsep(&rest, ",\n")))
		if (!strcmp(name, "bpf"))
			return;
	die("the kernel runs without the BPF LSM, see lsm= and CONFIG_LSM");
}

static void open_root(int lock)
{
	struct statfs fs;
	int fd;

	if (statfs(BPFFS, &fs) || (unsigned long)fs.f_type != BPF_FS_MAGIC)
		die(BPFFS " is not a BPF file system");
	if (lock == LOCK_EX && mkdir(ROOT, 0700) && errno != EEXIST)
		die("cannot make " ROOT ": %s", strerror(errno));
	fd = open(ROOT, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0 && errno == ENOENT)
		die("no sandbox is loaded");
	if (fd < 0 || flock(fd, lock))
		die("cannot lock " ROOT ": %s", strerror(errno));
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
	int tries = 1000, fd;

	for (;;) {
		fd = bpf_prog_get_fd_by_id(program);
		if (fd < 0 && errno == ENOENT)
			return true;
		if (fd < 0) {
			fprintf(stderr, "linux-rg-sandbox: cannot look for program %u: %s\n",
				program, strerror(errno));
			return false;
		}
		close(fd);
		if (!tries--)
			break;
		usleep(10000);
	}
	fprintf(stderr, "linux-rg-sandbox: program %u is still there\n", program);
	return false;
}

static bool drop_dir(const char *dir, bool wait)
{
	struct dirent **list = NULL;
	int n = scandir(dir, &list, visible, alphasort), i, programs = 0;
	__u32 program[64];
	bool gone = true;

	if (n < 0)
		die("cannot read %s: %s", dir, strerror(errno));
	if (n > (int)(sizeof(program) / sizeof(program[0])))
		die("%s has too many pins", dir);
	for (i = 0; i < n; i++) {
		char *pin = path("%s/%s", dir, list[i]->d_name);

		if (wait && !strncmp(list[i]->d_name, "link_", 5)) {
			program[programs] = program_of(pin);
			if (program[programs])
				programs++;
			else
				gone = false;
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
	return gone;
}

static bool drop_generations(const char *keep)
{
	char *dir = path(ROOT "/%s", SENSOR);
	struct dirent **list = NULL;
	int n = scandir(dir, &list, visible, alphasort), i;
	bool gone = true;

	if (n < 0)
		die("there is no sandbox %s", SENSOR);
	for (i = 0; i < n; i++) {
		if (!keep || strcmp(list[i]->d_name, keep)) {
			char *one = path("%s/%s", dir, list[i]->d_name);

			gone &= drop_dir(one, true);
			free(one);
		}
		free(list[i]);
	}
	free(list);
	if (!keep && rmdir(dir))
		die("cannot remove %s: %s", dir, strerror(errno));
	free(dir);
	return gone;
}

static char *new_generation(char *number_out, size_t size)
{
	unsigned int i;

	if (mkdir(path(ROOT "/%s", SENSOR), 0700) && errno != EEXIST)
		die("cannot make the directory of %s: %s", SENSOR, strerror(errno));
	for (i = 1; i; i++) {
		char *dir = path(ROOT "/%s/%u", SENSOR, i);

		if (!mkdir(dir, 0700)) {
			snprintf(number_out, size, "%u", i);
			return dir;
		}
		if (errno != EEXIST)
			die("cannot make %s: %s", dir, strerror(errno));
		free(dir);
	}
	die("no number is left for %s", SENSOR);
}

static void __attribute__((noreturn)) give_up(const char *dir, const char *why)
{
	int error = errno;

	drop_dir(dir, false);
	rmdir(path(ROOT "/%s", SENSOR));
	die("%s: %s: %s", SENSOR, why, strerror(error));
}

static bool pin_maps(struct bpf_object *object, const char *dir)
{
	struct bpf_map *map;

	bpf_object__for_each_map(map, object) {
		const char *name = bpf_map__name(map);
		char *pin;

		if (strstr(name, ".rodata") && !strstr(name, ".rodata."))
			name = "config";
		else if (strcmp(name, "hits"))
			continue;
		pin = path("%s/%s", dir, name);
		if (bpf_map__pin(map, pin)) {
			free(pin);
			return false;
		}
		free(pin);
	}
	return true;
}

static bool attach(struct bpf_object *object, const char *dir)
{
	struct bpf_program *program;

	bpf_object__for_each_program(program, object) {
		struct bpf_link *link = bpf_program__attach(program);
		char *pin = path("%s/link_%s", dir, bpf_program__name(program));

		if (!link || bpf_link__pin(link, pin)) {
			free(pin);
			return false;
		}
		free(pin);
	}
	return true;
}

static int load_sensor(int argc, char **argv)
{
	static const struct option options[] = {
		{ "audit", no_argument, NULL, 'a' },
		{ "exempt-uid", required_argument, NULL, 'e' },
		{},
	};
	struct sensor_bpf *skel = sensor_bpf__open();
	char generation[16], *dir;
	int option;
	bool gone;

	if (!skel)
		die("cannot read the program: %s", strerror(errno));
	while ((option = getopt_long(argc, argv, "", options, NULL)) != -1) {
		if (option == 'a') {
			skel->rodata->audit = true;
		} else if (option == 'e') {
			__u32 uid = (__u32)uid_arg(optarg);

			if (!uid)
				die("root is exempt as root, not by its number");
			if (skel->rodata->exempt_count == SANDBOX_EXEMPT)
				die("more than %d exempt users", SANDBOX_EXEMPT);
			skel->rodata->exempt_uids[skel->rodata->exempt_count++] = uid;
		} else {
			usage(2);
		}
	}
	if (optind != argc)
		usage(2);
	need_bpf_lsm();
	open_root(LOCK_EX);
	if (sensor_bpf__load(skel))
		die("the kernel refuses the program: %s", strerror(errno));
	dir = new_generation(generation, sizeof(generation));
	if (!pin_maps(skel->obj, dir) || !attach(skel->obj, dir))
		give_up(dir, "cannot attach");
	gone = drop_generations(generation);
	printf("sensor: %s\n", skel->rodata->audit ? "audit" : "enforce");
	return !gone;
}

static bool read_config(const char *dir, const struct bpf_map *map, void *config)
{
	struct bpf_map_info info = {};
	__u32 size = sizeof(info), zero = 0;
	char *pin = path("%s/config", dir);
	int fd = bpf_obj_get(pin);
	bool good = fd >= 0 && !bpf_map_get_info_by_fd(fd, &info, &size) &&
		    info.value_size == bpf_map__value_size(map) &&
		    !bpf_map_lookup_elem(fd, &zero, config);

	if (fd >= 0)
		close(fd);
	free(pin);
	return good;
}

static bool link_acts(const char *dir, const struct bpf_object *object)
{
	struct bpf_program *program;
	bool all = true;

	bpf_object__for_each_program(program, object) {
		char *pin = path("%s/link_%s", dir, bpf_program__name(program));
		__u32 id = program_of(pin);

		if (!id) {
			printf("  %s does not act\n", bpf_program__name(program));
			all = false;
		}
		free(pin);
	}
	return all;
}

static void print_hits(const char *dir)
{
	char *pin = path("%s/hits", dir);
	int map = bpf_obj_get(pin);
	__u32 way;

	free(pin);
	for (way = 0; way < SANDBOX_WAY_COUNT; way++) {
		__u64 count = 0;

		if (map >= 0)
			bpf_map_lookup_elem(map, &way, &count);
		printf("%s %llu\n", way_name[way], (unsigned long long)count);
	}
	if (map >= 0)
		close(map);
}

static int status_main(void)
{
	struct sensor_bpf *skel = sensor_bpf__open();
	struct dirent **list = NULL;
	char *dir = path(ROOT "/%s", SENSOR);
	int n, i;
	bool good = false;

	if (!skel)
		die("cannot read the program: %s", strerror(errno));
	need_bpf_lsm();
	open_root(LOCK_SH);
	n = scandir(dir, &list, visible, alphasort);
	if (n < 0)
		die("no sandbox is loaded");
	for (i = 0; i < n; i++) {
		char *one = path("%s/%s", dir, list[i]->d_name);
		bool known = read_config(one, skel->maps.rodata, skel->rodata);

		printf("sensor: %s\n", !known ? "unknown" : skel->rodata->audit ? "audit" : "enforce");
		good |= known && link_acts(one, skel->obj);
		print_hits(one);
		free(one);
		free(list[i]);
	}
	free(list);
	free(dir);
	if (!good)
		printf("sensor: NOT FENCED\n");
	return !good;
}

static int unload_main(void)
{
	open_root(LOCK_EX);
	return !drop_generations(NULL);
}
#endif

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	umask(077);
	if (argc < 2)
		usage(2);
	if (!strcmp(argv[1], "--help"))
		usage(0);
	if (!strcmp(argv[1], "policy") && argc == 2)
		return policy_main();
	if (!strcmp(argv[1], "enter"))
		return enter_main(argc - 1, argv + 1);
#ifndef SANDBOX_POLICY_ONLY
	if (!strcmp(argv[1], "sensor"))
		return load_sensor(argc - 1, argv + 1);
	if (!strcmp(argv[1], "status") && argc == 2)
		return status_main();
	if (!strcmp(argv[1], "unload") &&
	    (argc == 2 || (argc == 3 && !strcmp(argv[2], "sensor"))))
		return unload_main();
#else
	if (!strcmp(argv[1], "sensor") || !strcmp(argv[1], "status") ||
	    !strcmp(argv[1], "unload"))
		die("this build has no BPF loader");
#endif
	usage(2);
}
