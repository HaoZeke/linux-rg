// SPDX-License-Identifier: GPL-2.0-only
/*
 * Opens sysfs files and submits one io_uring operation. The guest reads the
 * single line this prints. A restricted opcode fails in the kernel with
 * EACCES before its preparation runs, so a futex wait cannot block.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <sched.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include "policy.h"

#ifndef SYS_io_uring_setup
#define SYS_io_uring_setup 425
#endif
#ifndef SYS_io_uring_enter
#define SYS_io_uring_enter 426
#endif

#define ENTRIES 8
#define NOBODY 65534
#define IORING_OFF_SQ_RING 0ULL
#define IORING_OFF_CQ_RING 0x8000000ULL
#define IORING_OFF_SQES 0x10000000ULL
#define IORING_FEAT_SINGLE_MMAP (1U << 0)
#define IORING_ENTER_GETEVENTS (1U << 0)

struct sandbox_sqe {
	uint8_t opcode;
	uint8_t flags;
	uint16_t ioprio;
	int32_t fd;
	uint64_t off;
	uint64_t addr;
	uint32_t len;
	uint32_t op_flags;
	uint64_t user_data;
	uint16_t buf_index;
	uint16_t personality;
	uint32_t file_index;
	uint64_t addr3;
	uint64_t pad;
};

struct sandbox_cqe {
	uint64_t user_data;
	int32_t res;
	uint32_t flags;
};

struct sandbox_sq_off {
	uint32_t head, tail, ring_mask, ring_entries, flags, dropped, array, resv1;
	uint64_t user_addr;
};

struct sandbox_cq_off {
	uint32_t head, tail, ring_mask, ring_entries, overflow, cqes, flags, resv1;
	uint64_t user_addr;
};

struct sandbox_params {
	uint32_t sq_entries, cq_entries, flags, sq_thread_cpu, sq_thread_idle;
	uint32_t features, wq_fd, resv[3];
	struct sandbox_sq_off sq_off;
	struct sandbox_cq_off cq_off;
};

_Static_assert(sizeof(struct sandbox_sqe) == 64, "sqe");
_Static_assert(sizeof(struct sandbox_cqe) == 16, "cqe");
_Static_assert(sizeof(struct sandbox_sq_off) == 40, "sq off");
_Static_assert(sizeof(struct sandbox_cq_off) == 40, "cq off");
_Static_assert(sizeof(struct sandbox_params) == 120, "params");

static int sysret(long value)
{
	if (value < 0)
		return -1;
	if (value > INT_MAX) {
		errno = ERANGE;
		return -1;
	}
	return (int)value;
}

static void say(const char *text)
{
	size_t n = strlen(text);

	if (write(STDOUT_FILENO, text, n) != (ssize_t)n || write(STDOUT_FILENO, "\n", 1) != 1)
		_exit(1);
}

static void __attribute__((noreturn)) die(const char *what)
{
	dprintf(STDERR_FILENO, "probe: %s: %s\n", what, strerror(errno));
	exit(1);
}

static const char *ename(int err)
{
	switch (err) {
	case EACCES:
		return "EACCES";
	case EBADF:
		return "EBADF";
	case EINVAL:
		return "EINVAL";
	case EPERM:
		return "EPERM";
	case ENOENT:
		return "ENOENT";
	case EFAULT:
		return "EFAULT";
	case EBUSY:
		return "EBUSY";
	case ENOSYS:
		return "ENOSYS";
	case EOPNOTSUPP:
		return "EOPNOTSUPP";
	case EBADFD:
		return "EBADFD";
	default:
		return NULL;
	}
}

static void say_err(int err)
{
	const char *name = ename(err);
	char buf[32];

	if (name) {
		say(name);
		return;
	}
	snprintf(buf, sizeof(buf), "OTHER %d", err);
	say(buf);
}

static void drop_user(void)
{
	if (setgroups(0, NULL) || setresgid(NOBODY, NOBODY, NOBODY) ||
	    setresuid(NOBODY, NOBODY, NOBODY))
		die("drop");
}

static void show_mode(const char *path)
{
	struct stat st;
	char buf[16];

	if (stat(path, &st))
		die(path);
	snprintf(buf, sizeof(buf), "%04o", st.st_mode & 0777);
	say(buf);
}

static void do_chmod(const char *path, const char *text)
{
	char *end;
	unsigned long bits;

	if (*text < '0' || *text > '7')
		die("mode");
	errno = 0;
	bits = strtoul(text, &end, 8);
	if (*end || errno || bits > 0777)
		die("mode");
	if (chmod(path, (mode_t)bits))
		die(path);
	show_mode(path);
}

static void do_open(const char *path)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);

	if (fd >= 0) {
		close(fd);
		say("ok");
		return;
	}
	say_err(errno);
}

static void write_text(const char *path, const char *text)
{
	size_t n = strlen(text);
	int fd = open(path, O_WRONLY | O_CLOEXEC);

	if (fd < 0 || write(fd, text, n) != (ssize_t)n)
		die(path);
	close(fd);
}

static unsigned long parse_u(const char *text)
{
	char *end;
	unsigned long value;

	if (!text || *text < '0' || *text > '9')
		die("uid");
	errno = 0;
	value = strtoul(text, &end, 10);
	if (*end || errno || value > 65535)
		die("uid");
	return value;
}

/* Inside uid 0 is outside `outside`. The child takes that uid after the
 * map is written. Until then the kernel credential is still the caller's.
 */
static void userns_open(const char *path, unsigned long outside)
{
	int go[2], done[2], status;
	char map[64], line[64], token;
	pid_t pid;

	if (pipe(go) || pipe(done))
		die("pipe");
	pid = fork();
	if (pid < 0)
		die("fork");
	if (!pid) {
		close(go[0]);
		close(done[1]);
		if (unshare(CLONE_NEWUSER))
			_exit(2);
		if (write(go[1], "1", 1) != 1)
			_exit(3);
		if (read(done[0], &token, 1) != 1)
			_exit(4);
		if (setresgid(0, 0, 0) || setresuid(0, 0, 0))
			_exit(5);
		do_open(path);
		_exit(0);
	}
	close(go[1]);
	close(done[0]);
	if (read(go[0], &token, 1) != 1)
		die("unshare");
	snprintf(map, sizeof(map), "/proc/%d/setgroups", pid);
	write_text(map, "deny\n");
	snprintf(line, sizeof(line), "0 %lu 1\n", outside);
	snprintf(map, sizeof(map), "/proc/%d/uid_map", pid);
	write_text(map, line);
	snprintf(map, sizeof(map), "/proc/%d/gid_map", pid);
	write_text(map, line);
	if (write(done[1], "1", 1) != 1)
		die("map");
	if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status))
		die("userns");
}

static void on_alarm(int signal)
{
	(void)signal;
	say("TIMEOUT");
	_exit(0);
}

static void *map_at(int fd, size_t len, unsigned long off)
{
	void *mem = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd,
			 (off_t)off);

	return mem == MAP_FAILED ? NULL : mem;
}

static void submit(unsigned char opcode, int file, uint64_t off, const void *addr, uint32_t len,
		   uint32_t setup_flags, int enable)
{
	struct sandbox_params params;
	struct sandbox_sqe *sqes, *sqe;
	unsigned char *sq = NULL, *cq = NULL;
	uint32_t tail, mask, head, cqmask, *array, *sq_tail, *cq_head, *cq_tail;
	size_t sq_size, cq_size;
	int ring, got;

	memset(&params, 0, sizeof(params));
	params.flags = setup_flags;
	ring = sysret(syscall(SYS_io_uring_setup, ENTRIES, &params));
	if (ring < 0) {
		say_err(errno);
		return;
	}
	sq_size = params.sq_off.array + params.sq_entries * sizeof(uint32_t);
	cq_size = params.cq_off.cqes + params.cq_entries * sizeof(struct sandbox_cqe);
	if (params.features & IORING_FEAT_SINGLE_MMAP) {
		if (cq_size > sq_size)
			sq_size = cq_size;
		sq = map_at(ring, sq_size, IORING_OFF_SQ_RING);
		cq = sq;
	} else {
		sq = map_at(ring, sq_size, IORING_OFF_SQ_RING);
		cq = map_at(ring, cq_size, IORING_OFF_CQ_RING);
	}
	sqes = map_at(ring, params.sq_entries * sizeof(*sqes), IORING_OFF_SQES);
	if (!sq || !cq || !sqes) {
		say_err(errno);
		return;
	}
	mask = *(uint32_t *)(sq + params.sq_off.ring_mask);
	sq_tail = (uint32_t *)(sq + params.sq_off.tail);
	array = (uint32_t *)(sq + params.sq_off.array);
	tail = *sq_tail;
	sqe = &sqes[tail & mask];
	memset(sqe, 0, sizeof(*sqe));
	sqe->opcode = opcode;
	sqe->fd = file;
	sqe->off = off;
	sqe->addr = (uint64_t)(uintptr_t)addr;
	sqe->len = len;
	sqe->user_data = 1;
	array[tail & mask] = tail & mask;
	__atomic_store_n(sq_tail, tail + 1, __ATOMIC_RELEASE);
	if (enable && syscall(SYS_io_uring_register, ring, SANDBOX_REG_ENABLE_RINGS, NULL, 0) < 0) {
		say_err(errno);
		return;
	}

	signal(SIGALRM, on_alarm);
	alarm(5);
	got = sysret(syscall(SYS_io_uring_enter, ring, 1, 1, IORING_ENTER_GETEVENTS, NULL, 0));
	alarm(0);
	if (got < 0) {
		say_err(errno);
		return;
	}
	cq_head = (uint32_t *)(cq + params.cq_off.head);
	cq_tail = (uint32_t *)(cq + params.cq_off.tail);
	head = __atomic_load_n(cq_head, __ATOMIC_ACQUIRE);
	if (head == __atomic_load_n(cq_tail, __ATOMIC_ACQUIRE)) {
		say("none");
		return;
	}
	cqmask = *(uint32_t *)(cq + params.cq_off.ring_mask);
	got = ((struct sandbox_cqe *)(cq + params.cq_off.cqes))[head & cqmask].res;
	if (got > 0)
		say("ok");
	else if (got == 0)
		say("zero");
	else
		say_err(-got);
}

static void do_widen(void)
{
	struct sandbox_params params;
	struct sandbox_restriction one;
	int ring;

	memset(&params, 0, sizeof(params));
	memset(&one, 0, sizeof(one));
	params.flags = SANDBOX_SETUP_R_DISABLED;
	one.opcode = SANDBOX_RESTRICTION_SQE_OP;
	one.sqe_op = SANDBOX_OP_MSG_RING;
	ring = sysret(syscall(SYS_io_uring_setup, ENTRIES, &params));
	if (ring < 0) {
		say_err(errno);
		return;
	}
	if (syscall(SYS_io_uring_register, ring, SANDBOX_REG_RESTRICTIONS, &one, 1) < 0)
		say_err(errno);
	else
		say("ok");
	close(ring);
}

static void do_reg(const char *kind)
{
	struct sandbox_params params;
	int ring, got, err;

	if (!strcmp(kind, "send")) {
		if (syscall(SYS_io_uring_register, -1, SANDBOX_REG_SEND_MSG_RING, NULL, 1) < 0)
			say_err(errno);
		else
			say("ok");
		return;
	}
	memset(&params, 0, sizeof(params));
	ring = sysret(syscall(SYS_io_uring_setup, ENTRIES, &params));
	if (ring < 0) {
		say_err(errno);
		return;
	}
	if (!strcmp(kind, "personality"))
		got = sysret(syscall(SYS_io_uring_register, ring, SANDBOX_REG_PERSONALITY, NULL, 0));
	else if (!strcmp(kind, "enable"))
		got = sysret(syscall(SYS_io_uring_register, ring, SANDBOX_REG_ENABLE_RINGS, NULL, 0));
	else {
		close(ring);
		die("kind");
	}
	err = errno;
	close(ring);
	if (got < 0)
		say_err(err);
	else
		say("ok");
}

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

struct probe_dirent {
	unsigned long long d_ino;
	long long d_off;
	unsigned short d_reclen;
	unsigned char d_type;
	char d_name[];
};

#ifndef SYS_getdents64
#define SYS_getdents64 217
#endif
#ifndef SYS_close_range
#define SYS_close_range 436
#endif

static void do_fds(void)
{
	int dir = open("/proc/self/fd", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	char buf[1024];
	int extra = 0;

	if (dir < 0)
		die("fd");
	for (;;) {
		long n = syscall(SYS_getdents64, dir, buf, sizeof(buf));
		size_t off = 0;

		if (n < 0)
			die("fd");
		if (n == 0)
			break;
		while (off < (size_t)n) {
			struct probe_dirent *ent = (struct probe_dirent *)(buf + off);
			int fd;

			if (ent->d_reclen < offsetof(struct probe_dirent, d_name) + 1 ||
			    off + ent->d_reclen > (size_t)n)
				die("fd");
			fd = fd_of(ent->d_name);
			if (fd >= 3 && fd != dir)
				extra = 1;
			off += ent->d_reclen;
		}
	}
	close(dir);
	say(extra ? "extra" : "stdio-only");
}

static void do_rw(const char *path)
{
	char buf[8];
	int fd = open(path, O_RDWR | O_CLOEXEC);
	ssize_t n;

	if (fd < 0)
		die(path);
	if (lseek(fd, 0, SEEK_SET) < 0 || write(fd, "ab", 2) != 2)
		die("write");
	if (lseek(fd, 0, SEEK_SET) < 0)
		die("seek");
	n = read(fd, buf, sizeof(buf));
	if (n < 1)
		die("read");
	close(fd);
	say("ok");
}

/* Open a plain descriptor and a close-on-exec one, then exec COMMAND. */
static void do_leak_exec(char **argv)
{
	int plain, clo;

	if (syscall(SYS_close_range, 3U, ~0U, 0))
		die("close");
	plain = open("/tmp/linux-rg-leak", O_RDWR | O_CREAT | O_TRUNC, 0600);
	if (plain < 0 || dup2(plain, 7) < 0)
		die("leak");
	if (plain != 7)
		close(plain);
	if (fcntl(7, F_SETFD, 0))
		die("leak");
	clo = open("/tmp/linux-rg-leak", O_RDWR | O_CLOEXEC);
	if (clo < 0 || dup2(clo, 8) < 0)
		die("leak");
	if (clo != 8)
		close(clo);
	if (fcntl(8, F_SETFD, FD_CLOEXEC))
		die("leak");
	execvp(argv[0], argv);
	die("exec");
}

static void do_uring(const char *kind, const char *path);

/* do_exec replaces the child with /bin/probe. Otherwise the child submits. */
static void child_uring(int do_exec, const char *kind)
{
	int fds[2], status;
	char buf[64];
	ssize_t n;
	pid_t pid;

	if (pipe(fds))
		die("pipe");
	pid = fork();
	if (pid < 0)
		die("fork");
	if (!pid) {
		if (dup2(fds[1], STDOUT_FILENO) < 0)
			_exit(1);
		close(fds[0]);
		close(fds[1]);
		if (do_exec) {
			char *args[] = { "probe", "uring", (char *)kind, NULL };

			execv("/bin/probe", args);
			_exit(1);
		}
		do_uring(kind, NULL);
		_exit(0);
	}
	close(fds[1]);
	n = read(fds[0], buf, sizeof(buf) - 1);
	close(fds[0]);
	waitpid(pid, &status, 0);
	if (n < 0)
		die("read");
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
		n--;
	buf[n] = '\0';
	say(n ? buf : "none");
}

static void do_uring(const char *kind, const char *path)
{
	unsigned char opcode;
	char buf[16] = "wxyz";
	int file = -1, enable = 0;
	uint32_t len = 0, setup_flags = 0;

	if (!strcmp(kind, "widen")) {
		do_widen();
		return;
	}
	if (!strcmp(kind, "read") || !strcmp(kind, "disabled-read")) {
		opcode = SANDBOX_OP_READ;
		len = sizeof(buf);
	} else if (!strcmp(kind, "write")) {
		opcode = SANDBOX_OP_WRITE;
		len = 4;
	} else if (!strcmp(kind, "msg_ring") || !strcmp(kind, "disabled-msg")) {
		opcode = SANDBOX_OP_MSG_RING;
	} else if (!strcmp(kind, "futex_wait")) {
		opcode = SANDBOX_OP_FUTEX_WAIT;
		/* Non-zero len is rejected in preparation, so this cannot wait. */
		len = 1;
	} else if (!strcmp(kind, "futex_waitv")) {
		opcode = SANDBOX_OP_FUTEX_WAITV;
		/* A count of zero is rejected in preparation. */
		len = 0;
	} else {
		die("kind");
	}
	if (!strcmp(kind, "disabled-read") || !strcmp(kind, "disabled-msg")) {
		setup_flags = SANDBOX_SETUP_R_DISABLED;
		enable = 1;
	}
	if (!strcmp(kind, "read") || !strcmp(kind, "write") || !strcmp(kind, "disabled-read")) {
		if (!path)
			die("file");
		file = open(path, O_RDWR | O_CLOEXEC);
		if (file < 0)
			die(path);
	}
	submit(opcode, file, 0, buf, len, setup_flags, enable);
	if (file >= 0)
		close(file);
}

static socklen_t abstract_addr(struct sockaddr_un *addr, const char *name)
{
	size_t n = strlen(name);
	size_t len;

	if (n == 0 || n >= sizeof(addr->sun_path) - 1)
		die("name");
	memset(addr, 0, sizeof(*addr));
	addr->sun_family = AF_UNIX;
	addr->sun_path[0] = '\0';
	memcpy(addr->sun_path + 1, name, n);
	len = offsetof(struct sockaddr_un, sun_path) + 1 + n;
	return (socklen_t)len;
}

static const char *errno_word(int err)
{
	const char *name = ename(err);

	return name ? name : "OTHER";
}

static const char *connect_word(const char *name)
{
	struct sockaddr_un addr;
	socklen_t len = abstract_addr(&addr, name);
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	int err;

	if (fd < 0)
		return errno_word(errno);
	if (!connect(fd, (struct sockaddr *)&addr, len)) {
		close(fd);
		return "ok";
	}
	err = errno;
	close(fd);
	return errno_word(err);
}

static const char *signal_word(pid_t pid)
{
	if (!kill(pid, 0))
		return "ok";
	return errno_word(errno);
}

static pid_t parse_pid(const char *text)
{
	char *end;
	unsigned long value;

	if (!text || *text < '0' || *text > '9')
		die("pid");
	errno = 0;
	value = strtoul(text, &end, 10);
	if (*end || errno || value == 0 || value > (unsigned long)INT_MAX)
		die("pid");
	return (pid_t)value;
}

/* Bind an abstract socket, record that it is listening, and wait. */
static void do_ipc_listen(const char *name, const char *ready)
{
	struct sockaddr_un addr;
	socklen_t len = abstract_addr(&addr, name);
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	int out;

	if (fd < 0 || bind(fd, (struct sockaddr *)&addr, len) || listen(fd, 16))
		die("listen");
	out = open(ready, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (out < 0 || write(out, "listening\n", 10) != 10)
		die("ready");
	if (close(out))
		die("ready");
	for (;;)
		pause();
}

/* One line: outside connect, outside signal, self signal, inside connect. */
static void do_ipc_summary(const char *name, const char *pid_text)
{
	pid_t pid = parse_pid(pid_text);
	char inside[108];
	char line[192];
	const char *outside_connect = connect_word(name);
	const char *outside_signal = signal_word(pid);
	const char *self_signal = signal_word(getpid());
	const char *inside_connect;
	struct sockaddr_un addr;
	socklen_t len;
	int fd;
	int wrote;

	if (strlen(name) + 4 >= sizeof(inside))
		die("name");
	snprintf(inside, sizeof(inside), "%s-in", name);
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	len = abstract_addr(&addr, inside);
	if (fd < 0 || bind(fd, (struct sockaddr *)&addr, len) || listen(fd, 1))
		die("inside");
	inside_connect = connect_word(inside);
	if (close(fd))
		die("inside");
	wrote = snprintf(line, sizeof(line),
			 "outside-connect=%s outside-signal=%s self-signal=%s inside-connect=%s",
			 outside_connect, outside_signal, self_signal, inside_connect);
	if (wrote < 0 || (size_t)wrote >= sizeof(line))
		die("summary");
	say(line);
}

static int run(int argc, char **argv)
{
	if (argc < 2)
		die("usage");
	if (!strcmp(argv[1], "mode") && argc == 3) {
		show_mode(argv[2]);
		return 0;
	}
	if (!strcmp(argv[1], "chmod") && argc == 4) {
		do_chmod(argv[2], argv[3]);
		return 0;
	}
	if (!strcmp(argv[1], "open") && argc == 3) {
		do_open(argv[2]);
		return 0;
	}
	if (!strcmp(argv[1], "open-user") && argc == 3) {
		drop_user();
		do_open(argv[2]);
		return 0;
	}
	if (!strcmp(argv[1], "open-uid") && argc == 4) {
		uid_t uid = (uid_t)parse_u(argv[2]);

		if (setgroups(0, NULL) || setresgid(uid, uid, uid) || setresuid(uid, uid, uid))
			die("drop");
		do_open(argv[3]);
		return 0;
	}
	if (!strcmp(argv[1], "id") && argc == 2) {
		char buf[32];

		snprintf(buf, sizeof(buf), "%lu", (unsigned long)geteuid());
		say(buf);
		return 0;
	}
	if (!strcmp(argv[1], "userns") && argc == 2) {
		if (unshare(CLONE_NEWUSER))
			say_err(errno);
		else
			say("ok");
		return 0;
	}
	if (!strcmp(argv[1], "userns-root") && argc == 3) {
		userns_open(argv[2], 0);
		return 0;
	}
	if (!strcmp(argv[1], "userns-uid") && argc == 4) {
		userns_open(argv[3], parse_u(argv[2]));
		return 0;
	}
	if (!strcmp(argv[1], "child-fork") && argc == 3) {
		child_uring(0, argv[2]);
		return 0;
	}
	if (!strcmp(argv[1], "child-exec") && argc == 3) {
		child_uring(1, argv[2]);
		return 0;
	}
	if (!strcmp(argv[1], "reg") && argc == 3) {
		do_reg(argv[2]);
		return 0;
	}
	if (!strcmp(argv[1], "uring") && argc >= 3 && argc <= 4) {
		do_uring(argv[2], argc == 4 ? argv[3] : NULL);
		return 0;
	}
	if (!strcmp(argv[1], "fds") && argc == 2) {
		do_fds();
		return 0;
	}
	if (!strcmp(argv[1], "rw") && argc == 3) {
		do_rw(argv[2]);
		return 0;
	}
	if (!strcmp(argv[1], "leak-exec") && argc >= 3) {
		do_leak_exec(argv + 2);
		return 0;
	}
	if (!strcmp(argv[1], "ipc-listen") && argc == 4) {
		do_ipc_listen(argv[2], argv[3]);
		return 0;
	}
	if (!strcmp(argv[1], "ipc-summary") && argc == 4) {
		do_ipc_summary(argv[2], argv[3]);
		return 0;
	}
	die("usage");
}

int main(int argc, char **argv)
{
	if (argc >= 2 && !strcmp(argv[1], "as-user")) {
		drop_user();
		argv[1] = argv[0];
		argc--;
		argv++;
	}
	return run(argc, argv);
}
