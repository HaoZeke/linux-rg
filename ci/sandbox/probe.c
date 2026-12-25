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
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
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
	if (chmod(path, bits))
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

/* Root in a new user namespace, mapped to root outside it. */
static void userns_root(const char *path)
{
	int go[2], done[2], status;
	char map[64], token;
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
		do_open(path);
		_exit(0);
	}
	close(go[1]);
	close(done[0]);
	if (read(go[0], &token, 1) != 1)
		die("unshare");
	snprintf(map, sizeof(map), "/proc/%d/setgroups", pid);
	write_text(map, "deny\n");
	snprintf(map, sizeof(map), "/proc/%d/uid_map", pid);
	write_text(map, "0 0 1\n");
	snprintf(map, sizeof(map), "/proc/%d/gid_map", pid);
	write_text(map, "0 0 1\n");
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
	void *mem = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, off);

	return mem == MAP_FAILED ? NULL : mem;
}

static void submit(unsigned char opcode, int file, uint64_t off, const void *addr, uint32_t len)
{
	struct sandbox_params params;
	struct sandbox_sqe *sqes, *sqe;
	unsigned char *sq = NULL, *cq = NULL;
	uint32_t tail, mask, head, cqmask, *array, *sq_tail, *cq_head, *cq_tail;
	size_t sq_size, cq_size;
	int ring, got;

	memset(&params, 0, sizeof(params));
	ring = syscall(SYS_io_uring_setup, ENTRIES, &params);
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

	signal(SIGALRM, on_alarm);
	alarm(5);
	got = syscall(SYS_io_uring_enter, ring, 1, 1, IORING_ENTER_GETEVENTS, NULL, 0);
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

static void do_uring(const char *kind, const char *path)
{
	unsigned char opcode;
	char buf[16] = "wxyz";
	int file = -1;
	uint32_t len = 0;

	if (!strcmp(kind, "read")) {
		opcode = SANDBOX_OP_READ;
		len = sizeof(buf);
	} else if (!strcmp(kind, "write")) {
		opcode = SANDBOX_OP_WRITE;
		len = 4;
	} else if (!strcmp(kind, "msg_ring")) {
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
	if (!strcmp(kind, "read") || !strcmp(kind, "write")) {
		if (!path)
			die("file");
		file = open(path, O_RDWR | O_CLOEXEC);
		if (file < 0)
			die(path);
	}
	submit(opcode, file, 0, buf, len);
	if (file >= 0)
		close(file);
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
	if (!strcmp(argv[1], "userns-root") && argc == 3) {
		userns_root(argv[2]);
		return 0;
	}
	if (!strcmp(argv[1], "uring") && argc >= 3 && argc <= 4) {
		do_uring(argv[2], argc == 4 ? argv[3] : NULL);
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
