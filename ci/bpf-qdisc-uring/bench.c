/* SPDX-License-Identifier: GPL-2.0 */
/* Seat ping-pong against eight agent uploads.
 * veth does not push back on the sender, so the sender qdisc is the
 * 50 Mbit bottleneck: netem rate in front of fq, and the token bucket
 * inside rg_slice_fq. Both modes share a 20 ms netem delay on the
 * return path. Seat p99 is the interactive sample.
 */
#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include "rank.h"

/* Absolute paths: BusyBox sh runs its own ip applet ahead of PATH. */
#define IP "/usr/bin/ip"
#define TC "/usr/bin/tc"

#define BULK_N 8
#define PING_SEC 4
#define WARM_MS 1000
#define SAMPLE_MAX 20000

static void die(const char *what)
{
	fprintf(stderr, "rg-bench: %s: %s\n", what, strerror(errno));
	exit(1);
}

static void run(const char *cmd)
{
	int rc = system(cmd);

	if (rc != 0) {
		fprintf(stderr, "rg-bench: command failed (%d): %s\n", rc, cmd);
		exit(1);
	}
}

static unsigned long long nsec_now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (unsigned long long)ts.tv_sec * 1000000000ull + (unsigned long long)ts.tv_nsec;
}

static void enter_net(const char *path)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);

	if (fd < 0)
		die(path);
	if (setns(fd, CLONE_NEWNET) < 0)
		die("setns");
	close(fd);
}

static void enter_cgroup(const char *dir)
{
	char path[256];
	FILE *f;
	int n;

	n = snprintf(path, sizeof(path), "%s/cgroup.procs", dir);
	if (n < 0 || (size_t)n >= sizeof(path))
		die("cgroup path");
	f = fopen(path, "we");
	if (!f)
		die(path);
	if (fprintf(f, "%d\n", (int)getpid()) < 0)
		die("cgroup write");
	if (fclose(f) != 0)
		die("cgroup close");
}

static int listen_on(int port)
{
	struct sockaddr_in addr;
	int fd, on = 1;

	fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		die("socket");
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons((unsigned short)port);
	addr.sin_addr.s_addr = htonl(0x0a000002);
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0)
		die("bind");
	if (listen(fd, 64) < 0)
		die("listen");
	return fd;
}

static void server_proc(const char *netns, int port, int sink)
{
	int lfd, cfd;

	enter_net(netns);
	lfd = listen_on(port);
	for (;;) {
		cfd = accept(lfd, NULL, NULL);
		if (cfd < 0)
			continue;
		if (sink) {
			char buf[65536];

			while (read(cfd, buf, sizeof(buf)) > 0)
				;
		} else {
			char buf[64];
			int on = 1;

			setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
			for (;;) {
				int got = 0, put = 0, n;

				while (got < 64) {
					n = (int)read(cfd, buf + got, (size_t)(64 - got));
					if (n <= 0)
						goto done;
					got += n;
				}
				while (put < 64) {
					n = (int)write(cfd, buf + put, (size_t)(64 - put));
					if (n <= 0)
						goto done;
					put += n;
				}
			}
		}
done:
		close(cfd);
	}
}

static int tcp_connect(unsigned mark)
{
	struct sockaddr_in addr;
	int fd, on = 1;

	fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0)
		die("socket");
	if (setsockopt(fd, SOL_SOCKET, SO_MARK, &mark, sizeof(mark)) < 0)
		die("SO_MARK");
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons(mark == 0x73656174u ? 9000 : 9001);
	addr.sin_addr.s_addr = htonl(0x0a000002);
	if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0)
		die("connect");
	return fd;
}

static void bulk_proc(const char *cg, const char *netns)
{
	char buf[65536];
	int fd;

	enter_cgroup(cg);
	enter_net(netns);
	memset(buf, 0x11, sizeof(buf));
	fd = tcp_connect(0x6167656eu);
	for (;;) {
		if (write(fd, buf, sizeof(buf)) < 0)
			_exit(0);
	}
}

static void ping_proc(const char *cg, const char *netns, const char *out, int sec)
{
	unsigned long long *s;
	unsigned long long t0, start;
	int fd, n = 0;
	FILE *f;

	s = calloc((size_t)SAMPLE_MAX, sizeof(*s));
	if (!s)
		die("calloc");
	enter_cgroup(cg);
	enter_net(netns);
	fd = tcp_connect(0x73656174u);
	start = nsec_now();
	while (nsec_now() - start < (unsigned long long)sec * 1000000000ull && n < SAMPLE_MAX) {
		char buf[64];
		int got = 0, put = 0, w;
		unsigned long long a, b;

		memset(buf, 0x22, sizeof(buf));
		a = nsec_now();
		while (put < 64) {
			w = (int)write(fd, buf + put, (size_t)(64 - put));
			if (w <= 0)
				_exit(2);
			put += w;
		}
		while (got < 64) {
			w = (int)read(fd, buf + got, (size_t)(64 - got));
			if (w <= 0)
				_exit(2);
			got += w;
		}
		b = nsec_now();
		s[n++] = b - a;
	}
	t0 = nsec_now();
	(void)t0;
	f = fopen(out, "we");
	if (!f)
		die(out);
	if (fwrite(&n, sizeof(n), 1, f) != 1)
		die("write count");
	if (n && fwrite(s, sizeof(*s), (size_t)n, f) != (size_t)n)
		die("write samples");
	if (fclose(f) != 0)
		die("close samples");
	_exit(0);
}

static unsigned long long rx_bytes(void)
{
	int ns, saved;
	FILE *f;
	char line[256];
	unsigned long long v = 0;
	int found = 0;

	/* /sys/class/net follows the netns that mounted sysfs. /proc/net/dev
	 * follows the calling task, so the byte count is read after setns.
	 */
	saved = open("/proc/self/ns/net", O_RDONLY | O_CLOEXEC);
	ns = open("/run/netns/qb", O_RDONLY | O_CLOEXEC);
	if (saved < 0 || ns < 0)
		die("netns fd");
	if (setns(ns, CLONE_NEWNET) < 0)
		die("setns qb");
	f = fopen("/proc/net/dev", "re");
	if (!f)
		die("proc net dev");
	while (fgets(line, sizeof(line), f)) {
		char *p = line;

		while (*p == ' ' || *p == '\t')
			p++;
		if (strncmp(p, "vethB:", 6) != 0)
			continue;
		if (sscanf(p + 6, "%llu", &v) != 1)
			v = 0;
		found = 1;
		break;
	}
	fclose(f);
	if (setns(saved, CLONE_NEWNET) < 0)
		die("restore netns");
	close(ns);
	close(saved);
	if (!found)
		die("vethB rx");
	return v;
}

static unsigned long long cgid(const char *path)
{
	struct stat st;

	if (stat(path, &st) < 0)
		die(path);
	return (unsigned long long)st.st_ino;
}

static void setup_net(void)
{
	run(IP " netns add qa");
	run(IP " netns add qb");
	run(IP " link add vethA type veth peer name vethB");
	run(IP " link set vethA netns qa");
	run(IP " link set vethB netns qb");
	run(IP " netns exec qa " IP " link set lo up");
	run(IP " netns exec qa " IP " addr add 10.0.0.1/24 dev vethA");
	run(IP " netns exec qa " IP " link set vethA up");
	run(IP " netns exec qb " IP " link set lo up");
	run(IP " netns exec qb " IP " addr add 10.0.0.2/24 dev vethB");
	run(IP " netns exec qb " IP " link set vethB up");
	run(IP " netns exec qb " TC " qdisc replace dev vethB root netem delay 20ms");
}

static void install_fq(void)
{
	run(IP " netns exec qa " TC " qdisc replace dev vethA root handle 1: netem rate 50mbit limit 10000");
	run(IP " netns exec qa " TC " qdisc replace dev vethA parent 1:1 handle 10: fq");
}

static void install_slice(unsigned long long seat, unsigned long long agent)
{
	char cmd[512];
	int n;

	n = snprintf(cmd, sizeof(cmd),
		     "/usr/bin/linux-rg-slice-fq add vethA --netns /run/netns/qa "
		     "--seat-cgid %llu --agent-cgid %llu --rate-bps 50000000 --burst 65536",
		     seat, agent);
	if (n < 0 || (size_t)n >= sizeof(cmd))
		die("slice command");
	run(cmd);
}

static void clear_qdisc(int slice)
{
	if (slice)
		run("/usr/bin/linux-rg-slice-fq del vethA --netns /run/netns/qa");
	else
		run(IP " netns exec qa " TC " qdisc del dev vethA root");
}

static pid_t spawn_server(int port, int sink)
{
	pid_t pid = fork();

	if (pid < 0)
		die("fork");
	if (pid == 0)
		server_proc("/run/netns/qb", port, sink);
	return pid;
}

static void read_samples(const char *path, unsigned long long *p50, unsigned long long *p99, int *n)
{
	FILE *f = fopen(path, "re");
	unsigned long long *s;
	int count;

	if (!f)
		die(path);
	if (fread(&count, sizeof(count), 1, f) != 1)
		die("sample count");
	if (count < 0 || count > SAMPLE_MAX)
		die("sample count range");
	s = calloc((size_t)(count ? count : 1), sizeof(*s));
	if (!s)
		die("calloc");
	if (count && fread(s, sizeof(*s), (size_t)count, f) != (size_t)count)
		die("sample body");
	fclose(f);
	*n = count;
	*p50 = rg_percentile(s, count, 50);
	*p99 = rg_percentile(s, count, 99);
	free(s);
}

static void one(const char *name, int slice, unsigned long long seat, unsigned long long agent,
		unsigned long long *p99_us, int *samples, unsigned long long *mbit)
{
	pid_t bulk[BULK_N];
	pid_t ping;
	unsigned long long before, after, p50 = 0, p99 = 0;
	int i, status, n = 0;
	char out[] = "/tmp/seat-samples";

	if (slice)
		install_slice(seat, agent);
	else
		install_fq();
	for (i = 0; i < BULK_N; i++) {
		bulk[i] = fork();
		if (bulk[i] < 0)
			die("fork bulk");
		if (bulk[i] == 0)
			bulk_proc("/sys/fs/cgroup/agent", "/run/netns/qa");
	}
	usleep(WARM_MS * 1000);
	before = rx_bytes();
	ping = fork();
	if (ping < 0)
		die("fork ping");
	if (ping == 0)
		ping_proc("/sys/fs/cgroup/seat", "/run/netns/qa", out, PING_SEC);
	if (waitpid(ping, &status, 0) < 0)
		die("wait ping");
	after = rx_bytes();
	for (i = 0; i < BULK_N; i++)
		kill(bulk[i], SIGTERM);
	for (i = 0; i < BULK_N; i++)
		waitpid(bulk[i], NULL, 0);
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		fprintf(stderr, "rg-bench: ping exited %d\n", status);
		exit(1);
	}
	read_samples(out, &p50, &p99, &n);
	*samples = n;
	*p99_us = p99 / 1000ull;
	if (after >= before && PING_SEC > 0)
		*mbit = (after - before) * 8ull / (unsigned long long)PING_SEC / 1000000ull;
	else
		*mbit = 0;
	printf("qdisc: %s samples=%d p50_us=%llu p99_us=%llu bulk_mbit=%llu\n", name, n,
	       p50 / 1000ull, *p99_us, *mbit);
	clear_qdisc(slice);
	usleep(200000);
}

int main(void)
{
	unsigned long long seat, agent, fq_p99 = 0, slice_p99 = 0, fq_m = 0, slice_m = 0;
	int fq_n = 0, slice_n = 0;
	pid_t echo, sink;

	if (mkdir("/sys/fs/cgroup/seat", 0755) < 0 && errno != EEXIST)
		die("mkdir seat");
	if (mkdir("/sys/fs/cgroup/agent", 0755) < 0 && errno != EEXIST)
		die("mkdir agent");
	seat = cgid("/sys/fs/cgroup/seat");
	agent = cgid("/sys/fs/cgroup/agent");
	printf("qdisc: cgroup seat_ino=%llu agent_ino=%llu\n", seat, agent);
	setup_net();
	echo = spawn_server(9000, 0);
	sink = spawn_server(9001, 1);
	usleep(100000);
	one("fq", 0, seat, agent, &fq_p99, &fq_n, &fq_m);
	one("rg_slice_fq", 1, seat, agent, &slice_p99, &slice_n, &slice_m);
	kill(echo, SIGTERM);
	kill(sink, SIGTERM);
	waitpid(echo, NULL, 0);
	waitpid(sink, NULL, 0);
	if (fq_n < 20 || slice_n < 20) {
		printf("qdisc: result too_few_samples\n");
		return 1;
	}
	if (fq_m < 20 || slice_m < 20) {
		printf("qdisc: result link_not_busy\n");
		return 1;
	}
	if (slice_p99 < fq_p99) {
		printf("qdisc: result seat_p99_lower\n");
		return 0;
	}
	printf("qdisc: result not_lower\n");
	return 1;
}
