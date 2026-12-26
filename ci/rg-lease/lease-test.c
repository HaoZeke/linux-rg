// SPDX-License-Identifier: GPL-2.0
/*
 * Mints leases through /dev/rg_lease and watches them end.
 *
 *   lease-test check CGROUP OTHER_CGROUP CHILD_CGROUP MAX_TTL_MS
 *   lease-test stress CGROUP
 *   lease-test hold CGROUP CAP_BIT TTL_MS
 *
 * A cgroup is a cgroup v2 directory, and CHILD_CGROUP is one below CGROUP.
 * MAX_TTL_MS is the limit that the kernel was booted with. "hold" mints one
 * lease and waits. For the others each line of output is ok or FAIL, and the
 * last one counts the failures.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/capability.h>
#include <linux/rg_lease.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DEVICE "/dev/rg_lease"
#define PROBE "/sys/module/lease_probe/parameters/query"
#define TABLE_SIZE 1024

static int failed;
static int watch; /* a file that mints nothing and only asks */

static void check(int good, const char *format, ...)
{
	va_list args;

	printf("%s", good ? "ok    " : "FAIL  ");
	va_start(args, format);
	vprintf(format, args);
	va_end(args);
	printf("\n");
	fflush(stdout);
	failed += !good;
}

/* The clock of the driver, in ms. */
static double now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_BOOTTIME, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static void sleep_ms(long ms)
{
	struct timespec t = { ms / 1000, ms % 1000 * 1000000 };

	while (nanosleep(&t, &t) && errno == EINTR)
		;
}

static int open_device(void)
{
	int fd = open(DEVICE, O_RDWR | O_CLOEXEC);

	if (fd < 0) {
		printf("FAIL  open %s: %s\n", DEVICE, strerror(errno));
		exit(1);
	}
	return fd;
}

/* Returns 0 or an errno. */
static int mint(int fd, unsigned long long cgroup, unsigned int bit,
		unsigned int ttl)
{
	struct rg_lease_mint arg = {
		.cgroup_id = cgroup, .cap_bit = bit, .ttl_ms = ttl,
	};

	return ioctl(fd, RG_LEASE_IOCTL_MINT, &arg) ? errno : 0;
}

/* Returns 1, 0, or a negative errno. */
static int query(unsigned long long cgroup, unsigned int bit,
		 unsigned int *remaining)
{
	struct rg_lease_query arg = {
		.cgroup_id = cgroup, .cap_bit = bit, .remaining_ms = ~0u,
	};
	int got = ioctl(watch, RG_LEASE_IOCTL_QUERY, &arg);

	if (got < 0)
		return -errno;
	if (remaining)
		*remaining = arg.remaining_ms;
	return got;
}

/* What rg_lease_active() says, first in process and then in irq context. */
static const char *probe(unsigned long long cgroup, unsigned int bit)
{
	static char answer[16];
	FILE *file = fopen(PROBE, "w");

	if (!file)
		return "no probe";
	fprintf(file, "%llu %u", cgroup, bit);
	fclose(file);
	file = fopen(PROBE, "r");
	if (!file || !fgets(answer, sizeof(answer), file))
		return "no answer";
	fclose(file);
	answer[strcspn(answer, "\n")] = 0;
	return answer;
}

static void check_answer(int want, unsigned long long cgroup, unsigned int bit,
			 const char *text)
{
	unsigned int left = 0;
	int got = query(cgroup, bit, &left);
	const char *in_kernel = probe(cgroup, bit);

	check(got == want && !strcmp(in_kernel, want ? "1 1" : "0 0") &&
	      !left == !want,
	      "query %d, remaining %u ms, rg_lease_active() %s: %s", got, left,
	      in_kernel, text);
}

/*
 * The two bounds need no allowance for a slow machine. A query that returns
 * before the earliest possible deadline has to find the lease, and one that
 * starts after the latest possible deadline must not.
 */
static void ttl_expiry(unsigned long long cgroup)
{
	const int ttl = 500;
	double before, after, start, end, last_live = 0;
	int fd = open_device(), got, early = 0, late = 0;
	long queries = 0;

	before = now_ms();
	got = mint(fd, cgroup, 1, ttl);
	after = now_ms();
	check(!got, "mint cap 1 for %d ms", ttl);
	check_answer(1, cgroup, 1, "right after the mint");
	do {
		start = now_ms();
		got = query(cgroup, 1, NULL);
		end = now_ms();
		queries++;
		if (got == 1)
			last_live = start;
		early += got != 1 && end < before + ttl;
		late += got == 1 && start > after + ttl;
	} while (end < before + ttl + 100);
	check(!early, "no query before %d ms finds the lease gone", ttl);
	check(!late && got == 0,
	      "no query after %d ms finds the lease (%ld queries, the last grant %.3f ms after the mint)",
	      ttl, queries, last_live - after);
	check_answer(0, cgroup, 1, "600 ms after the mint, its file still open");
	close(fd);
}

/* A child mints a lease of a minute and says so. Returns its pid. */
static pid_t start_broker(unsigned long long cgroup, unsigned int bit,
			  unsigned int ttl)
{
	int pipefd[2];
	pid_t pid;
	char byte;

	if (pipe(pipefd))
		exit(1);
	fflush(stdout);
	pid = fork();
	if (!pid) {
		if (mint(open_device(), cgroup, bit, ttl))
			_exit(1);
		if (write(pipefd[1], "", 1) != 1)
			_exit(1);
		for (;;)
			pause();
	}
	close(pipefd[1]);
	check(read(pipefd[0], &byte, 1) == 1,
	      "broker process mints cap %u for %u ms", bit, ttl);
	close(pipefd[0]);
	return pid;
}

static void deadman(unsigned long long cgroup)
{
	int fd, copy;
	double start, end;
	int got;
	pid_t pid;

	fd = open_device();
	check(!mint(fd, cgroup, 2, 60000), "mint cap 2 for 60000 ms");
	check_answer(1, cgroup, 2, "while its file is open");
	start = now_ms();
	close(fd);
	got = query(cgroup, 2, NULL);
	end = now_ms();
	check(got == 0, "close, then query %d after %.3f ms", got, end - start);
	check_answer(0, cgroup, 2, "after the close");

	pid = start_broker(cgroup, 3, 60000);
	check_answer(1, cgroup, 3, "while the broker runs");
	start = now_ms();
	kill(pid, SIGKILL);
	do {
		got = query(cgroup, 3, NULL);
		end = now_ms();
	} while (got == 1 && end < start + 10000);
	check(got == 0, "SIGKILL to the broker, query %d after %.3f ms", got,
	      end - start);
	waitpid(pid, NULL, 0);
	check_answer(0, cgroup, 3, "after the broker is gone");

	pid = start_broker(cgroup, 4, 300);
	kill(pid, SIGSTOP);
	check_answer(1, cgroup, 4, "the broker is stopped");
	sleep_ms(300);
	check_answer(0, cgroup, 4, "the broker is still stopped, 300 ms later");
	kill(pid, SIGKILL);
	waitpid(pid, NULL, 0);

	fd = open_device();
	copy = dup(fd);
	mint(fd, cgroup, 5, 60000);
	close(fd);
	check_answer(1, cgroup, 5, "a duplicate of the descriptor is open");
	close(copy);
	check_answer(0, cgroup, 5, "the duplicate is closed too");
}

static void scope(unsigned long long cgroup, unsigned long long other,
		  unsigned long long child)
{
	int one = open_device(), two = open_device();
	unsigned int left = 0;

	mint(one, cgroup, 6, 60000);
	check_answer(0, cgroup, 7, "another capability");
	check_answer(0, other, 6, "another cgroup");
	check_answer(0, child, 6, "a cgroup below");
	mint(two, cgroup, 6, 60000);
	close(one);
	check_answer(1, cgroup, 6, "one of two holders has closed");
	mint(two, cgroup, 6, 5000);
	query(cgroup, 6, &left);
	check(left && left <= 5000,
	      "a second mint replaces the deadline, %u ms left", left);
	close(two);
	check_answer(0, cgroup, 6, "both holders have closed");
}

static void refusals(unsigned long long cgroup, unsigned int max_ttl)
{
	int fd = open_device(), i, full = 0;

	check(mint(fd, cgroup, 0, max_ttl + 1) == EINVAL,
	      "%u ms is over the limit: EINVAL", max_ttl + 1);
	check(!mint(fd, cgroup, 0, max_ttl), "%u ms is the limit: minted",
	      max_ttl);
	check(mint(fd, cgroup, 0, 0) == EINVAL, "0 ms: EINVAL");
	check(mint(fd, 0, 0, 1000) == EINVAL, "cgroup 0: EINVAL");
	check(!mint(fd, cgroup, 63, 1000), "cap 63: minted");
	check(mint(fd, cgroup, 64, 1000) == EINVAL, "cap 64: EINVAL");
	check(query(cgroup, 64, NULL) == -EINVAL, "query of cap 64: EINVAL");
	check(!strcmp(probe(cgroup, 64), "0 0"),
	      "rg_lease_active() of cap 64: false");
	check(ioctl(fd, _IO(RG_LEASE_IOC_MAGIC, 0x0f)) && errno == ENOTTY,
	      "unknown ioctl: ENOTTY");
	check(ioctl(fd, RG_LEASE_IOCTL_MINT, 8) && errno == EFAULT,
	      "bad pointer: EFAULT");
	close(fd);

	fd = open_device();
	for (i = 0; i < TABLE_SIZE; i++)
		full += !mint(fd, 1ull << 40 | i, 0, 60000);
	check(full == TABLE_SIZE && mint(fd, cgroup, 0, 1000) == ENOSPC,
	      "%d leases are held, one more: ENOSPC", full);
	check(!mint(fd, 1ull << 40, 0, 60000), "a held lease can be renewed");
	close(fd);
	check(query(1ull << 40, 0, NULL) == 0 &&
	      query(1ull << 40 | (TABLE_SIZE - 1), 0, NULL) == 0,
	      "one close ends all of them");
}

/*
 * Whether this process has CAP_SYS_ADMIN in its own user namespace. With DROP
 * it gives the capability up first.
 */
static int has_admin(int drop)
{
	struct __user_cap_header_struct head = {
		.version = _LINUX_CAPABILITY_VERSION_3,
	};
	struct __user_cap_data_struct caps[2];
	const int i = CAP_TO_INDEX(CAP_SYS_ADMIN);
	const unsigned int bit = CAP_TO_MASK(CAP_SYS_ADMIN);

	if (syscall(SYS_capget, &head, caps))
		exit(1);
	if (drop) {
		caps[i].effective &= ~bit;
		caps[i].permitted &= ~bit;
		caps[i].inheritable &= ~bit;
		if (syscall(SYS_capset, &head, caps) ||
		    syscall(SYS_capget, &head, caps))
			exit(1);
	}
	return !!(caps[i].effective & bit);
}

/* FD is a file of the device that a process with the capability opened. */
static void check_refused(const char *what, int fd, unsigned long long cgroup)
{
	int error, got;

	error = mint(fd, cgroup, 10, 60000);
	check(error == EPERM, "%s, mint: %s", what, strerrorname_np(error));
	watch = fd;
	got = query(cgroup, 8, NULL);
	check(got == -EPERM, "%s, query: %s", what,
	      got < 0 ? strerrorname_np(-got) : "answered");
}

/* The file mode lets uid 0 in, so only the capability can refuse it. */
static void check_open_refused(void)
{
	int fd = open(DEVICE, O_RDWR | O_CLOEXEC), error = fd < 0 ? errno : 0;

	check(error == EPERM, "open: %s", strerrorname_np(error));
	if (fd >= 0)
		close(fd);
}

/* A socket message with one descriptor. Returns it on the receiving side. */
static int pass(int socket, int fd)
{
	union {
		char space[CMSG_SPACE(sizeof(int))];
		struct cmsghdr align;
	} control = { 0 };
	char byte = 0;
	struct iovec data = { &byte, 1 };
	struct msghdr message = {
		.msg_iov = &data, .msg_iovlen = 1,
		.msg_control = &control, .msg_controllen = sizeof(control),
	};
	struct cmsghdr *head = CMSG_FIRSTHDR(&message);

	if (fd < 0) {
		if (recvmsg(socket, &message, 0) != 1)
			exit(1);
		head = CMSG_FIRSTHDR(&message);
		if (!head || head->cmsg_type != SCM_RIGHTS)
			exit(1);
		memcpy(&fd, CMSG_DATA(head), sizeof(fd));
		return fd;
	}
	head->cmsg_level = SOL_SOCKET;
	head->cmsg_type = SCM_RIGHTS;
	head->cmsg_len = CMSG_LEN(sizeof(fd));
	memcpy(CMSG_DATA(head), &fd, sizeof(fd));
	if (sendmsg(socket, &message, 0) != 1)
		exit(1);
	return fd;
}

static void drop_capability(int inherited, unsigned long long cgroup)
{
	int own = open_device();

	check(has_admin(0) && !mint(own, cgroup, 7, 60000),
	      "uid %d with CAP_SYS_ADMIN mints cap 7", geteuid());
	check(!has_admin(1) && !geteuid(), "uid %d drops CAP_SYS_ADMIN",
	      geteuid());
	check_open_refused();
	check_refused("inherited file", inherited, cgroup);
	check_refused("own file from before the drop", own, cgroup);
	check(!strcmp(probe(cgroup, 7), "1 1"),
	      "rg_lease_active() %s: its lease goes on", probe(cgroup, 7));
}

static void enter_namespace(int socket, unsigned long long cgroup)
{
	int map, mapped, uid;

	if (unshare(CLONE_NEWUSER)) {
		check(0, "unshare(CLONE_NEWUSER): %s", strerrorname_np(errno));
		return;
	}
	map = open("/proc/self/uid_map", O_WRONLY);
	mapped = write(map, "0 0 1", 5) == 5;
	uid = geteuid();
	check(mapped && !uid && has_admin(0),
	      "uid %d has CAP_SYS_ADMIN in a new user namespace", uid);
	check_open_refused();
	check_refused("file passed over a socket", pass(socket, -1), cgroup);
}

static void privilege(unsigned long long cgroup)
{
	int fd = open_device(), sockets[2], status, i;

	check(!mint(fd, cgroup, 8, 60000), "mint cap 8 for 60000 ms");
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sockets))
		exit(1);
	pass(sockets[0], fd);
	for (i = 0; i < 2; i++) {
		fflush(stdout);
		if (!fork()) {
			failed = 0;
			if (i)
				enter_namespace(sockets[1], cgroup);
			else
				drop_capability(fd, cgroup);
			_exit(failed);
		}
		if (wait(&status) < 0 || !WIFEXITED(status))
			failed++;
		else
			failed += WEXITSTATUS(status);
	}
	close(sockets[0]);
	close(sockets[1]);
	check_answer(0, cgroup, 7, "the process without the capability is gone");
	check_answer(0, cgroup, 10, "no refused mint left a lease");
	check_answer(1, cgroup, 8, "the holder with the capability keeps its own");
	close(fd);
	check_answer(0, cgroup, 8, "and has closed");
}

/* Opens, mints, asks and closes from several processes at once. */
static void stress(unsigned long long cgroup)
{
	int i, status, bad = 0;

	for (i = 0; i < 4; i++) {
		if (fork())
			continue;
		srand(i);
		for (double end = now_ms() + 3000; now_ms() < end;) {
			int fd = open_device();

			for (int j = rand() % 8; j >= 0; j--) {
				if (mint(fd, cgroup, rand() % 4,
					 1 + rand() % 5))
					_exit(1);
				if (query(cgroup, rand() % 4, NULL) < 0)
					_exit(1);
				probe(cgroup, rand() % 4);
			}
			if (rand() % 2)
				sleep_ms(rand() % 5);
			close(fd);
		}
		_exit(0);
	}
	while (wait(&status) > 0)
		bad += status != 0;
	check(!bad, "4 processes mint, ask and close for 3 s");
	for (i = 0; i < 4; i++)
		check(query(cgroup, i, NULL) == 0, "cap %d is free after that", i);
}

static unsigned long long cgroup_of(const char *path)
{
	struct stat st;

	if (stat(path, &st)) {
		perror(path);
		exit(1);
	}
	return st.st_ino;
}

int main(int argc, char **argv)
{
	const char *mode = argc > 1 ? argv[1] : "";
	unsigned long long cgroup;

	if (!(argc == 6 && !strcmp(mode, "check")) &&
	    !(argc == 3 && !strcmp(mode, "stress")) &&
	    !(argc == 5 && !strcmp(mode, "hold"))) {
		fprintf(stderr, "usage: see the head of lease-test.c\n");
		return 2;
	}
	cgroup = cgroup_of(argv[2]);
	watch = open_device();

	if (!strcmp(mode, "hold")) {
		if (mint(watch, cgroup, atoi(argv[3]), atoi(argv[4])))
			return 1;
		for (;;)
			pause();
	}
	if (!strcmp(mode, "check")) {
		printf("cgroup %s has id %llu\n", argv[2], cgroup);
		printf("\n--- the deadline ends a lease\n");
		ttl_expiry(cgroup);
		printf("\n--- the end of the open file ends a lease\n");
		deadman(cgroup);
		printf("\n--- a lease covers one bit of one cgroup\n");
		scope(cgroup, cgroup_of(argv[3]), cgroup_of(argv[4]));
		printf("\n--- what the broker refuses\n");
		refusals(cgroup, strtoul(argv[5], NULL, 10));
		printf("\n--- the device needs CAP_SYS_ADMIN in the initial user namespace\n");
		privilege(cgroup);
		printf("\n");
	} else {
		stress(cgroup);
	}

	printf("lease-test %s: %d checks failed\n", mode, failed);
	return failed != 0;
}
