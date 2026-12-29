/* SPDX-License-Identifier: GPL-2.0 */
/*
 * HTB leaf drops its last packet while a sibling is still queued.
 *
 * A user and network namespace holds a veth pair. v0 is HTB. Class 1:10
 * is netem with a 500 ms delay whose inner qdisc is blackhole, so the
 * one packet queued there is dropped from netem's dequeue and the class
 * is deactivated while htb_dequeue_tree() still has it as the scan start.
 * Class 1:20 is plug, so its packet stays queued until an explicit
 * release and that dequeue returns NULL. The sender then counts on
 * CPU 1. A helper, pinned to that same CPU, releases the plug after
 * the drop. The netem watchdog is pinned there too, so a dequeue that
 * never returns also never runs the release. The receiver, on CPU 0
 * and in the peer namespace, waits for that packet and for the count
 * to keep moving.
 *
 *   htb-spin
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum {
	DROP_MS = 500,
	RELEASE_MS = 1500,
	EARLY_MS = 100,
	TOTAL_MS = 6000,
	LATE_MS = 300,
	PORT = 9
};

static const char drop_payload[] = "HTB-DROP-0125";
static const char magic_payload[] = "HTB-MAGIC-0125";

struct share {
	volatile unsigned long n;
};

static struct share *share;
static int ready_r, ready_w, moved_r, moved_w, bound_r, bound_w, sent_r, sent_w;

static void fail(const char *msg)
{
	printf("FAIL %s\n", msg);
	fflush(stdout);
	exit(1);
}

static void fail_errno(const char *msg)
{
	printf("FAIL %s: %s\n", msg, strerror(errno));
	fflush(stdout);
	exit(1);
}

static void write_file(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY);
	ssize_t n;

	if (fd < 0)
		fail_errno(path);
	n = write(fd, text, strlen(text));
	if (n != (ssize_t)strlen(text))
		fail_errno(path);
	if (close(fd) != 0)
		fail_errno(path);
}

static void write_file_quiet(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY);
	ssize_t n;

	if (fd < 0)
		return;
	n = write(fd, text, strlen(text));
	(void)n;
	close(fd);
}

static void enter_userns(void)
{
	uid_t uid = geteuid();
	gid_t gid = getegid();
	char map[64];

	if (unshare(CLONE_NEWUSER | CLONE_NEWNET) != 0)
		fail_errno("unshare user and net");
	write_file("/proc/self/setgroups", "deny");
	snprintf(map, sizeof(map), "0 %u 1\n", (unsigned)uid);
	write_file("/proc/self/uid_map", map);
	snprintf(map, sizeof(map), "0 %u 1\n", (unsigned)gid);
	write_file("/proc/self/gid_map", map);
	if (setgid(0) != 0 || setuid(0) != 0)
		fail_errno("setuid");
}

static void pin(int cpu)
{
	cpu_set_t set;

	CPU_ZERO(&set);
	CPU_SET(cpu, &set);
	if (sched_setaffinity(0, sizeof(set), &set) != 0)
		fail_errno("sched_setaffinity");
}

static void xwrite(int fd)
{
	char b = '1';

	if (write(fd, &b, 1) != 1)
		fail_errno("pipe write");
}

static void xread(int fd)
{
	char b = 0;
	ssize_t n = read(fd, &b, 1);

	if (n != 1)
		fail("the other side closed its pipe");
}

static void make_pipe(int *rd, int *wr)
{
	int fd[2];

	if (pipe2(fd, O_CLOEXEC) != 0)
		fail_errno("pipe");
	*rd = fd[0];
	*wr = fd[1];
}

static long mono_ms(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		fail_errno("clock_gettime");
	return (long)ts.tv_sec * 1000L + (long)(ts.tv_nsec / 1000000L);
}

static void sleep_ms(long ms)
{
	struct timespec ts;
	int rc;

	ts.tv_sec = ms / 1000;
	ts.tv_nsec = (ms % 1000) * 1000000L;
	while ((rc = clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, &ts)) != 0) {
		if (rc != EINTR)
			fail("clock_nanosleep");
	}
}

static void run_cmd(char *const argv[])
{
	pid_t pid = fork();
	int st = 0;
	int i;

	if (pid < 0)
		fail_errno("fork");
	if (pid == 0) {
		execv(argv[0], argv);
		printf("FAIL exec %s: %s\n", argv[0], strerror(errno));
		fflush(stdout);
		_exit(127);
	}
	if (waitpid(pid, &st, 0) < 0)
		fail_errno("waitpid");
	if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
		printf("FAIL command");
		for (i = 0; argv[i]; i++)
			printf(" %s", argv[i]);
		printf(" status %d\n", WIFEXITED(st) ? WEXITSTATUS(st) : st);
		fflush(stdout);
		exit(1);
	}
}

static void wait_if(const char *name)
{
	int i;

	for (i = 0; i < 200; i++) {
		if (if_nametoindex(name) != 0)
			return;
		usleep(10000);
	}
	printf("FAIL %s did not appear\n", name);
	fflush(stdout);
	exit(1);
}

static void send_one(int fd, int mark, const char *payload)
{
	struct sockaddr_in dest;
	ssize_t n;

	memset(&dest, 0, sizeof(dest));
	dest.sin_family = AF_INET;
	dest.sin_port = htons(PORT);
	if (inet_pton(AF_INET, "10.0.0.2", &dest.sin_addr) != 1)
		fail("bad destination");
	if (setsockopt(fd, SOL_SOCKET, SO_MARK, &mark, sizeof(mark)) != 0)
		fail_errno("SO_MARK");
	n = sendto(fd, payload, strlen(payload), 0,
		   (struct sockaddr *)&dest, sizeof(dest));
	if (n != (ssize_t)strlen(payload))
		fail_errno("sendto");
}

static void sender_main(void)
{
	int fd;
	struct sockaddr_in local;

	pin(1);
	run_cmd((char *const[]){"/bin/ip", "link", "add", "name", "v0", "type",
				"veth", "peer", "name", "v1", NULL});
	xread(ready_r);
	{
		char pidbuf[32];

		snprintf(pidbuf, sizeof(pidbuf), "%d", (int)getppid());
		run_cmd((char *const[]){"/bin/ip", "link", "set", "v1", "netns",
					pidbuf, NULL});
	}
	run_cmd((char *const[]){"/bin/ip", "addr", "add", "10.0.0.1/24", "dev",
				"v0", NULL});
	run_cmd((char *const[]){"/bin/ip", "link", "set", "v0", "up", NULL});
	write_file_quiet("/proc/sys/net/ipv4/conf/all/rp_filter", "0\n");
	write_file_quiet("/proc/sys/net/ipv4/conf/v0/rp_filter", "0\n");
	run_cmd((char *const[]){"/bin/tc", "qdisc", "add", "dev", "v0", "root",
				"handle", "1:", "htb", "default", "0", NULL});
	run_cmd((char *const[]){"/bin/tc", "class", "add", "dev", "v0", "parent",
				"1:", "classid", "1:10", "htb", "rate", "100mbit",
				"ceil", "100mbit", "burst", "15k", "prio", "0",
				NULL});
	run_cmd((char *const[]){"/bin/tc", "class", "add", "dev", "v0", "parent",
				"1:", "classid", "1:20", "htb", "rate", "100mbit",
				"ceil", "100mbit", "burst", "15k", "prio", "0",
				NULL});
	run_cmd((char *const[]){"/bin/tc", "qdisc", "add", "dev", "v0", "parent",
				"1:10", "handle", "10:", "netem", "delay", "500ms",
				NULL});
	run_cmd((char *const[]){"/bin/tc", "qdisc", "add", "dev", "v0", "parent",
				"10:1", "handle", "11:", "blackhole", NULL});
	run_cmd((char *const[]){"/bin/tc", "qdisc", "add", "dev", "v0", "parent",
				"1:20", "handle", "20:", "plug", NULL});
	run_cmd((char *const[]){"/bin/tc", "filter", "add", "dev", "v0",
				"protocol", "ip", "parent", "1:", "prio", "1",
				"handle", "10", "fw", "classid", "1:10", NULL});
	run_cmd((char *const[]){"/bin/tc", "filter", "add", "dev", "v0",
				"protocol", "ip", "parent", "1:", "prio", "2",
				"handle", "20", "fw", "classid", "1:20", NULL});
	run_cmd((char *const[]){"/bin/tc", "qdisc", "show", "dev", "v0", NULL});
	run_cmd((char *const[]){"/bin/tc", "class", "show", "dev", "v0", NULL});
	run_cmd((char *const[]){"/bin/tc", "filter", "show", "dev", "v0", NULL});
	xwrite(moved_w);

	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0)
		fail_errno("sender socket");
	memset(&local, 0, sizeof(local));
	local.sin_family = AF_INET;
	if (inet_pton(AF_INET, "10.0.0.1", &local.sin_addr) != 1)
		fail("bad source");
	if (bind(fd, (struct sockaddr *)&local, sizeof(local)) != 0)
		fail_errno("bind source");
	xread(bound_r);
	/* Lower class id first, so the scan start is the class that drops. */
	send_one(fd, 10, drop_payload);
	send_one(fd, 20, magic_payload);
	printf("htb-dequeue-spin: sent drop=1 magic=1\n");
	fflush(stdout);
	xwrite(sent_w);
	{
		pid_t rel = fork();

		if (rel < 0)
			fail_errno("fork release");
		if (rel == 0) {
			/* Same CPU as the sender. The drop's watchdog is
			 * pinned here, and a spinning dequeue keeps this
			 * CPU in softirq, so the release never runs.
			 */
			pin(1);
			sleep_ms(RELEASE_MS);
			run_cmd((char *const[]){"/bin/tc", "qdisc", "change", "dev",
						"v0", "parent", "1:20", "handle", "20:",
						"plug", "release_indefinite", NULL});
			_exit(0);
		}
	}
	for (;;) {
		share->n++;
		if ((share->n & 0xffff) == 0)
			sched_yield();
	}
}

static int stack_has_htb(pid_t pid)
{
	char path[64];
	char buf[16384];
	ssize_t n;
	ssize_t off = 0;
	int fd;

	snprintf(path, sizeof(path), "/proc/%d/stack", (int)pid);
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return 0;
	while (off < (ssize_t)sizeof(buf) - 1) {
		n = read(fd, buf + off, sizeof(buf) - 1 - (size_t)off);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (n == 0)
			break;
		off += n;
	}
	close(fd);
	buf[off > 0 ? off : 0] = 0;
	return strstr(buf, "htb_dequeue") != NULL;
}

static void read_token(pid_t pid, const char *which, char *out, size_t outlen)
{
	char path[64];
	ssize_t n;
	int fd;
	size_t i;

	snprintf(path, sizeof(path), "/proc/%d/%s", (int)pid, which);
	fd = open(path, O_RDONLY);
	if (fd < 0) {
		snprintf(out, outlen, "none");
		return;
	}
	n = read(fd, out, outlen - 1);
	close(fd);
	if (n < 0)
		n = 0;
	out[n] = 0;
	for (i = 0; out[i]; i++) {
		if (out[i] == '\n' || out[i] == ' ') {
			out[i] = 0;
			break;
		}
	}
	if (out[0] == 0)
		snprintf(out, outlen, "none");
}

static void receiver_main(pid_t sender)
{
	int fd;
	struct sockaddr_in local;
	long t0;
	int magic = 0;
	int drop_seen = 0;
	int other = 0;
	int peer = 0;
	long magic_ms = -1;
	int early_done = 0;
	unsigned long early = 0;
	unsigned long late_a;
	unsigned long late;
	int stack;
	char wchan[64];
	char magic_buf[32];

	pin(0);
	if (unshare(CLONE_NEWNET) != 0)
		fail_errno("unshare receiver net");
	xwrite(ready_w);
	xread(moved_r);
	wait_if("v1");
	run_cmd((char *const[]){"/bin/ip", "addr", "add", "10.0.0.2/24", "dev",
				"v1", NULL});
	run_cmd((char *const[]){"/bin/ip", "link", "set", "v1", "up", NULL});
	write_file_quiet("/proc/sys/net/ipv4/conf/all/rp_filter", "0\n");
	write_file_quiet("/proc/sys/net/ipv4/conf/v1/rp_filter", "0\n");
	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0)
		fail_errno("receiver socket");
	memset(&local, 0, sizeof(local));
	local.sin_family = AF_INET;
	local.sin_port = htons(PORT);
	if (inet_pton(AF_INET, "10.0.0.2", &local.sin_addr) != 1)
		fail("bad receiver address");
	if (bind(fd, (struct sockaddr *)&local, sizeof(local)) != 0)
		fail_errno("bind receiver");
	if (fcntl(fd, F_SETFL, O_NONBLOCK) != 0)
		fail_errno("O_NONBLOCK");
	xwrite(bound_w);
	xread(sent_r);

	t0 = mono_ms();
	while (mono_ms() - t0 < TOTAL_MS) {
		long elapsed = mono_ms() - t0;
		long remain = TOTAL_MS - elapsed;
		int slice;
		struct pollfd pfd;
		char buf[512];
		ssize_t n;

		if (!early_done && elapsed >= EARLY_MS) {
			early = share->n;
			early_done = 1;
		}
		if (!early_done && remain > EARLY_MS - elapsed)
			remain = EARLY_MS - elapsed;
		slice = remain > 50 ? 50 : (int)remain;
		if (slice < 1)
			slice = 1;
		pfd.fd = fd;
		pfd.events = POLLIN;
		if (poll(&pfd, 1, slice) < 0) {
			if (errno == EINTR)
				continue;
			fail_errno("poll");
		}
		for (;;) {
			n = recv(fd, buf, sizeof(buf), 0);
			if (n < 0) {
				if (errno == EINTR)
					continue;
				if (errno == EAGAIN || errno == EWOULDBLOCK)
					break;
				fail_errno("recv");
			}
			peer++;
			if ((size_t)n >= strlen(drop_payload) &&
			    memcmp(buf, drop_payload, strlen(drop_payload)) == 0)
				drop_seen = 1;
			else if ((size_t)n >= strlen(magic_payload) &&
				 memcmp(buf, magic_payload, strlen(magic_payload)) == 0) {
				if (!magic)
					magic_ms = mono_ms() - t0;
				magic = 1;
			} else
				other = 1;
		}
	}
	if (!early_done)
		early = share->n;
	late_a = share->n;
	sleep_ms(LATE_MS);
	late = share->n - late_a;
	stack = stack_has_htb(sender);
	read_token(sender, "wchan", wchan, sizeof(wchan));
	if (magic_ms < 0)
		snprintf(magic_buf, sizeof(magic_buf), "none");
	else
		snprintf(magic_buf, sizeof(magic_buf), "%ld", magic_ms);
	printf("htb-dequeue-spin: wchan %s\n", wchan);
	printf("htb-dequeue-spin: result magic=%d peer=%d drop_seen=%d other=%d early=%lu late=%lu magic_ms=%s stack=%d\n",
	       magic, peer, drop_seen, other, early, late, magic_buf, stack);
	fflush(stdout);
}

int main(void)
{
	pid_t sender;
	long cpus = sysconf(_SC_NPROCESSORS_ONLN);

	setvbuf(stdout, NULL, _IOLBF, 0);
	printf("htb-dequeue-spin: config drop_ms=%d release_ms=%d cpus=%ld\n",
	       DROP_MS, RELEASE_MS, cpus);
	fflush(stdout);
	if (cpus < 2)
		fail("need two cpus");
	enter_userns();
	share = mmap(NULL, sizeof(*share), PROT_READ | PROT_WRITE,
		     MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (share == MAP_FAILED)
		fail_errno("mmap");
	share->n = 0;
	make_pipe(&ready_r, &ready_w);
	make_pipe(&moved_r, &moved_w);
	make_pipe(&bound_r, &bound_w);
	make_pipe(&sent_r, &sent_w);
	sender = fork();
	if (sender < 0)
		fail_errno("fork sender");
	if (sender == 0)
		sender_main();
	receiver_main(sender);
	return 0;
}
