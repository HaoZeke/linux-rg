// SPDX-License-Identifier: GPL-2.0-only
/*
 * Loads the sensor fence and enters the io_uring sandbox.
 *
 *   linux-rg-sandbox sensor [--audit] [--exempt-uid UID]...
 *   linux-rg-sandbox status
 *   linux-rg-sandbox unload
 *   linux-rg-sandbox enter [--allow-io-uring] [--allow-abstract-unix]
 *       [--allow-signal-escape] [--allow-userns] [--uid UID] [--] COMMAND...
 *   linux-rg-sandbox policy
 *   linux-rg-sandbox abi
 *   linux-rg-sandbox resident
 *
 * sensor pins a BPF LSM under /sys/fs/bpf/linux-rg-sandbox. It stays when
 * this process ends. enter closes every inherited descriptor from 3 up,
 * then execs COMMAND. io_uring_setup, io_uring_enter and io_uring_register
 * are refused, so MSG_RING and FUTEX_WAIT cannot cross a ring that was
 * created earlier or passed in later. --allow-io-uring registers an allow
 * list on this task instead, with IORING_REGISTER_RESTRICTIONS and a blind
 * file descriptor. Rings that COMMAND creates then inherit the list. READ
 * and WRITE stay allowed. MSG_RING, FUTEX_WAIT and FUTEX_WAITV do not.
 * Register opcodes other than buffers, files, provided-buffer rings, probe
 * and enable-rings do not either, so SEND_MSG_RING cannot stand in for
 * MSG_RING. read and write are not io_uring, and both paths leave them.
 *
 * When the running kernel's Landlock ABI is 6 or newer, enter also puts
 * the task in a Landlock domain that scopes abstract Unix sockets and
 * signals. connect to an abstract socket created outside that domain
 * returns EPERM, and so does a signal to a process outside it, including
 * kill(pid, 0). --allow-abstract-unix and --allow-signal-escape each leave
 * one of those open. The default is both scopes. On ABI 12 the same domain
 * handles LANDLOCK_PERMISSION_NAMESPACE_USE and adds no namespace rule, so
 * unshare(CLONE_NEWUSER) returns EPERM. --allow-userns adds a rule for
 * CLONE_NEWUSER only. A kernel whose ABI is older than 6, or whose
 * Landlock is disabled, prints a notice and still enters. ABI 6 through 11
 * still scope IPC and print a notice that user namespaces stay open.
 *
 * enter execs COMMAND, which replaces this address space, so sealing here
 * would not cover the command. resident seals the file-backed read-only
 * and executable mappings of this process and waits. sensor, status and
 * unload seal themselves for the time they hold the loader.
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
#include <linux/audit.h>
#include <linux/close_range.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "mseal.h"
#include "policy.h"
#include "ways.h"

#ifndef SYS_io_uring_setup
#define SYS_io_uring_setup 425
#endif
#ifndef SYS_io_uring_enter
#define SYS_io_uring_enter 426
#endif
#ifndef SYS_io_uring_register
#define SYS_io_uring_register 427
#endif
#ifndef SYS_close_range
#define SYS_close_range 436
#endif
#ifndef SYS_seccomp
#define SYS_seccomp 317
#endif
#ifndef SYS_getdents64
#define SYS_getdents64 217
#endif
#ifndef SYS_landlock_create_ruleset
#define SYS_landlock_create_ruleset 444
#endif
#ifndef SYS_landlock_add_rule
#define SYS_landlock_add_rule 445
#endif
#ifndef SYS_landlock_restrict_self
#define SYS_landlock_restrict_self 446
#endif
#ifndef LANDLOCK_CREATE_RULESET_VERSION
#define LANDLOCK_CREATE_RULESET_VERSION (1U << 0)
#endif

/*
 * Linux 7.4 include/uapi/linux/landlock.h. The ruleset is append-only and
 * 56 bytes (security/landlock/syscalls.c build_check_abi). A kernel that
 * understands a shorter prefix accepts this buffer when the unknown tail
 * is zero. Bits the running ABI does not know stay zero, or create_ruleset
 * returns EINVAL.
 *
 *   scoped                         ABI 6
 *   quiet_access_fs, quiet_access_net, quiet_scoped   ABI 10
 *   handled_permissions            ABI 12
 */
#define SANDBOX_SCOPE_ABSTRACT_UNIX_SOCKET (1ULL << 0)
#define SANDBOX_SCOPE_SIGNAL (1ULL << 1)
#define SANDBOX_PERM_NAMESPACE_USE (1ULL << 0)
/* enum landlock_rule_type: PATH_BENEATH = 1, NET_PORT = 2, NAMESPACE = 3. */
#define SANDBOX_RULE_NAMESPACE 3U
/* include/uapi/linux/sched.h */
#define SANDBOX_CLONE_NEWUSER 0x10000000ULL

struct sandbox_landlock_attr {
	unsigned long long handled_access_fs;
	unsigned long long handled_access_net;
	unsigned long long scoped;
	unsigned long long quiet_access_fs;
	unsigned long long quiet_access_net;
	unsigned long long quiet_scoped;
	unsigned long long handled_permissions;
};

struct sandbox_namespace_attr {
	unsigned long long permissions;
	unsigned long long allowed_namespace_types;
	unsigned long long quiet_namespace_types;
};

_Static_assert(sizeof(struct sandbox_landlock_attr) == 56, "landlock attr");
_Static_assert(offsetof(struct sandbox_landlock_attr, scoped) == 16, "scoped");
_Static_assert(offsetof(struct sandbox_landlock_attr, quiet_access_fs) == 24, "quiet");
_Static_assert(offsetof(struct sandbox_landlock_attr, handled_permissions) == 48,
	       "permissions");
_Static_assert(sizeof(struct sandbox_namespace_attr) == 24, "namespace attr");

/* Linux 7.4. A 7.3 header defines the older close_range flags only. */
#ifndef CLOSE_RANGE_EXCEPT
#define CLOSE_RANGE_EXCEPT (1U << 3)
#endif
#ifndef CLOSE_RANGE_CLOEXEC_ONLY
#define CLOSE_RANGE_CLOEXEC_ONLY (1U << 4)
#endif
/* x32 sets this bit in the syscall number. The base numbers match. */
#define SANDBOX_X32_BIT 0x40000000U

/* The i386 numbers of these three calls are the same as the x86_64 numbers. */
_Static_assert(SYS_io_uring_setup == 425, "io_uring_setup");
_Static_assert(SYS_io_uring_enter == 426, "io_uring_enter");
_Static_assert(SYS_io_uring_register == 427, "io_uring_register");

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
	      "       linux-rg-sandbox enter [--allow-io-uring] [--allow-abstract-unix]\n"
	      "           [--allow-signal-escape] [--allow-userns] [--uid UID] [--] COMMAND...\n"
	      "       linux-rg-sandbox policy\n"
	      "       linux-rg-sandbox abi\n"
	      "       linux-rg-sandbox resident\n",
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

/* One getdents64 record. The name starts immediately after d_type. */
struct sandbox_dirent {
	unsigned long long d_ino;
	long long d_off;
	unsigned short d_reclen;
	unsigned char d_type;
	char d_name[];
};

static int fd_of(const char *text)
{
	char *end;
	unsigned long value;

	if (*text < '0' || *text > '9')
		return -1;
	errno = 0;
	value = strtoul(text, &end, 10);
	if (*end || errno || value > (unsigned long)INT_MAX)
		return -1;
	return (int)value;
}

/* Close one pass of /proc/self/fd. Returns 1 if a descriptor closed. */
static int close_proc_pass(int dir)
{
	char buf[1024];
	int closed = 0;

	for (;;) {
		long n = syscall(SYS_getdents64, dir, buf, sizeof(buf));
		size_t off = 0;

		if (n < 0)
			return -1;
		if (n == 0)
			return closed;
		while (off < (size_t)n) {
			struct sandbox_dirent *ent = (struct sandbox_dirent *)(buf + off);
			int fd;

			if (ent->d_reclen < offsetof(struct sandbox_dirent, d_name) + 1 ||
			    off + ent->d_reclen > (size_t)n)
				return -1;
			fd = fd_of(ent->d_name);
			if (fd >= 3 && fd != dir) {
				if (close(fd)) {
					if (errno != EBADF)
						return -1;
				} else {
					closed = 1;
				}
			}
			off += ent->d_reclen;
		}
	}
}

/* Kernels without close_range. The directory descriptor is closed last. */
static int close_from_proc(void)
{
	int dir = open("/proc/self/fd", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	int passes;

	if (dir < 0)
		return -1;
	for (passes = 0; passes < 8; passes++) {
		int closed = close_proc_pass(dir);

		if (closed < 0) {
			close(dir);
			return -1;
		}
		if (!closed)
			break;
		if (lseek(dir, 0, SEEK_SET) < 0) {
			close(dir);
			return -1;
		}
	}
	if (close(dir))
		return -1;
	return passes == 8 ? -1 : 0;
}

/* 1 when the kernel accepted the flags. 0 when it does not know them. */
static int close_range_try(unsigned int first, unsigned int last, unsigned int flags)
{
	if (!syscall(SYS_close_range, first, last, flags))
		return 1;
	if (errno == EINVAL || errno == ENOSYS)
		return 0;
	die("cannot close inherited descriptors: %s", strerror(errno));
}

/*
 * Drop every descriptor above stdio before exec. Linux 7.4 can drop the
 * close-on-exec ones with CLOSE_RANGE_CLOEXEC_ONLY, and everything outside
 * 0, 1 and 2 with CLOSE_RANGE_EXCEPT. A kernel that does not know a flag
 * returns EINVAL. close_range(3, ~0U, 0) then drops the rest, including a
 * descriptor that has no FD_CLOEXEC bit. Without close_range at all, walk
 * /proc/self/fd.
 */
static void close_inherited(void)
{
	int modern = 0;

	if (close_range_try(3U, ~0U, CLOSE_RANGE_CLOEXEC_ONLY))
		modern = 1;
	if (close_range_try(0U, 2U, CLOSE_RANGE_EXCEPT))
		return;
	if (close_range_try(3U, ~0U, 0))
		return;
	if (modern)
		die("cannot close inherited descriptors: %s", strerror(errno));
	if (close_from_proc())
		die("cannot close inherited descriptors: %s", strerror(errno));
}

/* Refuse the three io_uring calls. read and write are not among them.
 * An architecture this filter does not know is killed: allowing it would
 * skip the denials. */
static void deny_io_uring(void)
{
	struct sock_filter filter[] = {
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch)),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_X86_64, 2, 0),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_I386, 1, 0),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_io_uring_setup, 5, 0),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_io_uring_enter, 4, 0),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_io_uring_register, 3, 0),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_io_uring_setup | SANDBOX_X32_BIT, 2, 0),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_io_uring_enter | SANDBOX_X32_BIT, 1, 0),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_io_uring_register | SANDBOX_X32_BIT, 0, 1),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | (EPERM & SECCOMP_RET_DATA)),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
	};
	struct sock_fprog prog = {
		.len = (unsigned short)(sizeof(filter) / sizeof(filter[0])),
		.filter = filter,
	};

	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0))
		die("cannot set no_new_privs: %s", strerror(errno));
	if (syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, 0, &prog))
		die("cannot install the io_uring filter: %s", strerror(errno));
}

static void drop_uid(uid_t uid)
{
	if (setgroups(0, NULL) || setresgid(uid, uid, uid) || setresuid(uid, uid, uid))
		die("cannot drop privileges: %s", strerror(errno));
}

static void landlock_notice(const char *text)
{
	fprintf(stderr, "linux-rg-sandbox: %s\n", text);
}

/*
 * Device ioctl, UDP ports and pathname Unix sockets are not handled.
 * LANDLOCK_ACCESS_FS_IOCTL_DEV would refuse ioctl on a character device
 * opened after enter, including a terminal the command opens again.
 * Handling either UDP right with no port rule refuses DNS and every other
 * datagram; this program has no network allow list. Handling
 * LANDLOCK_ACCESS_FS_RESOLVE_UNIX counts as a filesystem right, and any
 * filesystem right denies LANDLOCK_ACCESS_FS_REFER unless a path rule
 * grants it, which breaks a rename or link across directories.
 */
static void apply_landlock(bool allow_abstract, bool allow_signal, bool allow_userns)
{
	unsigned long long scoped = 0, permissions = 0;
	struct sandbox_landlock_attr attr;
	long raw;
	int abi, fd;
	char notice[160];

	raw = syscall(SYS_landlock_create_ruleset, NULL, 0, LANDLOCK_CREATE_RULESET_VERSION);
	if (raw < 0) {
		if (errno == ENOSYS || errno == EOPNOTSUPP) {
			landlock_notice("Landlock is disabled, so abstract sockets, signals and user namespaces stay open");
			return;
		}
		die("cannot read the Landlock ABI: %s", strerror(errno));
	}
	if (raw > INT_MAX)
		die("cannot read the Landlock ABI");
	abi = (int)raw;
	if (abi < 6) {
		snprintf(notice, sizeof(notice),
			 "Landlock ABI %d has no IPC scope, so abstract sockets, signals and user namespaces stay open",
			 abi);
		landlock_notice(notice);
		return;
	}
	if (!allow_abstract)
		scoped |= SANDBOX_SCOPE_ABSTRACT_UNIX_SOCKET;
	if (!allow_signal)
		scoped |= SANDBOX_SCOPE_SIGNAL;
	/* ABI 12: deny every namespace type unless --allow-userns names one. */
	if (abi >= 12)
		permissions = SANDBOX_PERM_NAMESPACE_USE;
	if (!scoped && !permissions) {
		if (!allow_userns) {
			snprintf(notice, sizeof(notice),
				 "Landlock ABI %d has no namespace permission, so user namespaces stay open",
				 abi);
			landlock_notice(notice);
		}
		return;
	}
	memset(&attr, 0, sizeof(attr));
	attr.scoped = scoped;
	attr.handled_permissions = permissions;
	raw = syscall(SYS_landlock_create_ruleset, &attr, sizeof(attr), 0);
	if (raw < 0) {
		if (errno == ENOSYS || errno == EOPNOTSUPP) {
			landlock_notice("Landlock is disabled, so abstract sockets, signals and user namespaces stay open");
			return;
		}
		die("cannot create the Landlock ruleset: %s", strerror(errno));
	}
	if (raw > INT_MAX)
		die("cannot create the Landlock ruleset");
	fd = (int)raw;
	if (allow_userns && permissions) {
		struct sandbox_namespace_attr ns = {
			.permissions = SANDBOX_PERM_NAMESPACE_USE,
			.allowed_namespace_types = SANDBOX_CLONE_NEWUSER,
			.quiet_namespace_types = 0,
		};

		if (syscall(SYS_landlock_add_rule, fd, SANDBOX_RULE_NAMESPACE, &ns, 0U))
			die("cannot allow a user namespace: %s", strerror(errno));
	}
	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0))
		die("cannot set no_new_privs: %s", strerror(errno));
	if (syscall(SYS_landlock_restrict_self, fd, 0))
		die("cannot restrict with Landlock: %s", strerror(errno));
	if (close(fd))
		die("cannot close the Landlock ruleset: %s", strerror(errno));
	if (!allow_userns && abi < 12) {
		snprintf(notice, sizeof(notice),
			 "Landlock ABI %d has no namespace permission, so user namespaces stay open",
			 abi);
		landlock_notice(notice);
	}
}

static int abi_main(void)
{
	long raw = syscall(SYS_landlock_create_ruleset, NULL, 0, LANDLOCK_CREATE_RULESET_VERSION);

	if (raw < 0) {
		if (errno == ENOSYS || errno == EOPNOTSUPP) {
			puts("absent");
			return 0;
		}
		die("cannot read the Landlock ABI: %s", strerror(errno));
	}
	printf("%ld\n", raw);
	return 0;
}

static const char *seal_errno(int err)
{
	switch (err) {
	case 0:
		return "ok";
	case EPERM:
		return "EPERM";
	case EACCES:
		return "EACCES";
	case ENOSYS:
		return "ENOSYS";
	default:
		return "OTHER";
	}
}

/* Stays after sealing. enter cannot: exec replaces the address space. */
static void __attribute__((noreturn)) resident_main(void)
{
	unsigned long start = 0;
	size_t len = 0;
	int rc, err = 0;

	rc = linux_rg_seal_resident();
	if (rc == -ENOSYS) {
		printf("mprotect=ENOSYS\n");
		printf("smaps=open\n");
	} else if (rc) {
		die("cannot seal mappings: %s", strerror(-rc));
	} else if (!linux_rg_text_span(&start, &len)) {
		die("cannot find an executable mapping");
	} else {
		if (mprotect((void *)start, len, PROT_READ | PROT_EXEC))
			err = errno;
		printf("mprotect=%s\n", seal_errno(err));
		printf("smaps=%s\n", linux_rg_smaps_sealed() ? "sl" : "open");
	}
	fflush(stdout);
	for (;;)
		pause();
}

static int enter_main(int argc, char **argv)
{
	bool have_uid = false, allow_uring = false;
	bool allow_abstract = false, allow_signal = false, allow_userns = false;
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
		if (!strcmp(argv[i], "--allow-io-uring")) {
			allow_uring = true;
			i++;
			continue;
		}
		if (!strcmp(argv[i], "--allow-abstract-unix")) {
			allow_abstract = true;
			i++;
			continue;
		}
		if (!strcmp(argv[i], "--allow-signal-escape")) {
			allow_signal = true;
			i++;
			continue;
		}
		if (!strcmp(argv[i], "--allow-userns")) {
			allow_userns = true;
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
	printf("io-uring %s\n", allow_uring ? "allow" : "deny");
	printf("ipc abstract-unix %s\n", allow_abstract ? "allow" : "deny");
	printf("ipc signal %s\n", allow_signal ? "allow" : "deny");
	printf("userns %s\n", allow_userns ? "allow" : "deny");
	printf("cmd");
	for (; i < argc; i++)
		printf(" %s", argv[i]);
	printf("\n");
	return 0;
#endif
	close_inherited();
	apply_landlock(allow_abstract, allow_signal, allow_userns);
	if (allow_uring)
		register_restrictions();
	else
		deny_io_uring();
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
	if (!strcmp(argv[1], "abi") && argc == 2)
		return abi_main();
	if (!strcmp(argv[1], "resident") && argc == 2)
		resident_main();
	if (!strcmp(argv[1], "enter"))
		return enter_main(argc - 1, argv + 1);
#ifndef SANDBOX_POLICY_ONLY
	if (!strcmp(argv[1], "sensor") ||
	    (!strcmp(argv[1], "status") && argc == 2) ||
	    (!strcmp(argv[1], "unload") &&
	     (argc == 2 || (argc == 3 && !strcmp(argv[2], "sensor")))))
		linux_rg_seal_warn("linux-rg-sandbox");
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
