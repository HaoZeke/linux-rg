/* SPDX-License-Identifier: GPL-2.0 */
/* Seat ping-pong against many agent uploads.
 *
 * veth does not push back on the sender, so the sender qdisc is the
 * 50 Mbit bottleneck. Stock fq is the child of an HTB class at 50 Mbit:
 * HTB lets that child hold the backlog. A netem rate limit does not.
 * rg_slice_fq is the root and shapes itself. Both modes share a 20 ms
 * netem delay on the return path.
 *
 * The seat task is in seat/app.scope and sets no socket mark, so only an
 * ancestor match classifies it as seat. The sink reads every upload at
 * once. A second run floods the qdisc with bulk UDP.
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

#define BULK_N 200
#define UDP_N 30
#define PING_SEC 4
#define WARM_MS 2000
#define SAMPLE_MAX 20000
#define ECHO_PORT 9000
#define SINK_PORT 9001
#define UDP_PORT 9002
#define SEAT_CG "/sys/fs/cgroup/seat/app.scope"
#define AGENT_CG "/sys/fs/cgroup/agent/upload.scope"
/* A locked-out seat was 1.0-1.9 s. TCG tails move, so the gate sits
 * under that regression and above one noisy sample.
 */
#define UDP_P99_MAX_US 500000ull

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

static void mkcg(const char *path)
{
	if (mkdir(path, 0755) < 0 && errno != EEXIST)
		die(path);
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
	if (listen(fd, 1024) < 0)
		die("listen");
	return fd;
}

static void sink_reader(int cfd)
{
	char buf[65536];

	while (read(cfd, buf, sizeof(buf)) > 0)
		;
	_exit(0);
}

static void server_proc(const char *netns, int port, int sink)
{
	int lfd, cfd;

	signal(SIGCHLD, SIG_IGN);
	enter_net(netns);
	lfd = listen_on(port);
	for (;;) {
		cfd = accept(lfd, NULL, NULL);
		if (cfd < 0)
			continue;
		if (sink) {
			pid_t pid = fork();

			if (pid < 0) {
				fprintf(stderr, "rg-bench: sink fork: %s\n", strerror(errno));
				_exit(1);
			}
			if (pid == 0) {
				close(lfd);
				sink_reader(cfd);
			}
			close(cfd);
			continue;
		}
		{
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

static int tcp_connect(unsigned short port)
{
	struct sockaddr_in addr;
	int fd, on = 1;

	fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0)
		die("socket");
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons(port);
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
	fd = tcp_connect(SINK_PORT);
	for (;;) {
		if (write(fd, buf, sizeof(buf)) < 0)
			_exit(0);
	}
}

static void udp_proc(const char *cg, const char *netns)
{
	char buf[1400];
	struct sockaddr_in addr;
	int fd;

	enter_cgroup(cg);
	enter_net(netns);
	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0)
		_exit(0);
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons(UDP_PORT);
	addr.sin_addr.s_addr = htonl(0x0a000002);
	memset(buf, 0x33, sizeof(buf));
	for (;;) {
		if (sendto(fd, buf, sizeof(buf), MSG_DONTWAIT,
			   (struct sockaddr *)&addr, sizeof(addr)) < 0 &&
		    errno != EAGAIN && errno != EWOULDBLOCK && errno != ENOBUFS &&
		    errno != EINTR && errno != ECONNREFUSED)
			_exit(0);
	}
}

static void ping_proc(const char *cg, const char *netns, const char *out, int sec)
{
	unsigned long long *s;
	unsigned long long start;
	int fd, n = 0;
	FILE *f;

	s = calloc((size_t)SAMPLE_MAX, sizeof(*s));
	if (!s)
		die("calloc");
	enter_cgroup(cg);
	enter_net(netns);
	fd = tcp_connect(ECHO_PORT);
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
	/* HTB is the rate limit. fq is its leaf, so fq holds the backlog. */
	run(IP " netns exec qa " TC " qdisc replace dev vethA root handle 1: htb default 10");
	run(IP " netns exec qa " TC " class replace dev vethA parent 1: classid 1:1 "
	    "htb rate 50mbit ceil 50mbit burst 64kb cburst 64kb");
	run(IP " netns exec qa " TC " class replace dev vethA parent 1:1 classid 1:10 "
	    "htb rate 50mbit ceil 50mbit burst 64kb cburst 64kb");
	run(IP " netns exec qa " TC " qdisc replace dev vethA parent 1:10 handle 10: fq");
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

static void stop_all(pid_t *pids, int n)
{
	int i;

	for (i = 0; i < n; i++)
		kill(pids[i], SIGTERM);
	for (i = 0; i < n; i++)
		waitpid(pids[i], NULL, 0);
}

static unsigned long long mbit_of(unsigned long long before, unsigned long long after,
				  unsigned long long elapsed_ns)
{
	unsigned long long elapsed_us;

	if (after < before || elapsed_ns == 0)
		return 0;
	elapsed_us = elapsed_ns / 1000ull;
	if (elapsed_us == 0)
		elapsed_us = 1;
	/* One megabit per second is one bit per microsecond. */
	return (after - before) * 8ull / elapsed_us;
}

static void one(const char *name, int slice, int nbulk,
		unsigned long long seat, unsigned long long agent,
		unsigned long long *p99_us, int *samples, unsigned long long *mbit)
{
	pid_t *bulk;
	pid_t ping;
	unsigned long long before, after, t0, elapsed, p50 = 0, p99 = 0;
	int i, status, n = 0;
	char out[] = "/tmp/seat-samples";

	bulk = calloc((size_t)nbulk, sizeof(*bulk));
	if (!bulk)
		die("calloc");
	if (slice)
		install_slice(seat, agent);
	else
		install_fq();
	for (i = 0; i < nbulk; i++) {
		bulk[i] = fork();
		if (bulk[i] < 0)
			die("fork bulk");
		if (bulk[i] == 0)
			bulk_proc(AGENT_CG, "/run/netns/qa");
	}
	usleep(WARM_MS * 1000);
	t0 = nsec_now();
	before = rx_bytes();
	ping = fork();
	if (ping < 0)
		die("fork ping");
	if (ping == 0)
		ping_proc(SEAT_CG, "/run/netns/qa", out, PING_SEC);
	if (waitpid(ping, &status, 0) < 0)
		die("wait ping");
	after = rx_bytes();
	elapsed = nsec_now() - t0;
	stop_all(bulk, nbulk);
	free(bulk);
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		fprintf(stderr, "rg-bench: ping exited %d\n", status);
		exit(1);
	}
	read_samples(out, &p50, &p99, &n);
	*samples = n;
	*p99_us = p99 / 1000ull;
	*mbit = mbit_of(before, after, elapsed);
	printf("qdisc: %s flows=%d samples=%d p50_us=%llu p99_us=%llu bulk_mbit=%llu\n",
	       name, nbulk, n, p50 / 1000ull, *p99_us, *mbit);
	clear_qdisc(slice);
	usleep(200000);
}

static void udp_flood(unsigned long long seat, unsigned long long agent,
		      unsigned long long *p99_us, int *samples, unsigned long long *mbit)
{
	pid_t pids[UDP_N];
	pid_t ping;
	unsigned long long before, after, t0, elapsed, p50 = 0, p99 = 0;
	int i, status, n = 0;
	char out[] = "/tmp/seat-udp-samples";

	install_slice(seat, agent);
	for (i = 0; i < UDP_N; i++) {
		pids[i] = fork();
		if (pids[i] < 0)
			die("fork udp");
		if (pids[i] == 0)
			udp_proc(AGENT_CG, "/run/netns/qa");
	}
	usleep(WARM_MS * 1000);
	t0 = nsec_now();
	before = rx_bytes();
	ping = fork();
	if (ping < 0)
		die("fork ping");
	if (ping == 0)
		ping_proc(SEAT_CG, "/run/netns/qa", out, PING_SEC);
	if (waitpid(ping, &status, 0) < 0)
		die("wait ping");
	after = rx_bytes();
	elapsed = nsec_now() - t0;
	stop_all(pids, UDP_N);
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		fprintf(stderr, "rg-bench: udp ping exited %d\n", status);
		exit(1);
	}
	read_samples(out, &p50, &p99, &n);
	*samples = n;
	*p99_us = p99 / 1000ull;
	*mbit = mbit_of(before, after, elapsed);
	printf("qdisc: udp_flood flows=%d samples=%d p50_us=%llu p99_us=%llu bulk_mbit=%llu\n",
	       UDP_N, n, p50 / 1000ull, *p99_us, *mbit);
	clear_qdisc(1);
}

int main(void)
{
	unsigned long long seat, agent, fq_p99 = 0, slice_p99 = 0, fq_m = 0, slice_m = 0;
	unsigned long long udp_p99 = 0, udp_m = 0;
	int fq_n = 0, slice_n = 0, udp_n = 0, rc = 0;
	pid_t echo, sink;

	mkcg("/sys/fs/cgroup/seat");
	mkcg(SEAT_CG);
	mkcg("/sys/fs/cgroup/agent");
	mkcg(AGENT_CG);
	seat = cgid("/sys/fs/cgroup/seat");
	agent = cgid("/sys/fs/cgroup/agent");
	printf("qdisc: cgroup seat_ino=%llu agent_ino=%llu scope=seat/app.scope marks=0 flows=%d\n",
	       seat, agent, BULK_N);
	setup_net();
	echo = spawn_server(ECHO_PORT, 0);
	sink = spawn_server(SINK_PORT, 1);
	usleep(100000);
	one("htb_fq", 0, BULK_N, seat, agent, &fq_p99, &fq_n, &fq_m);
	one("rg_slice_fq", 1, BULK_N, seat, agent, &slice_p99, &slice_n, &slice_m);
	udp_flood(seat, agent, &udp_p99, &udp_n, &udp_m);
	kill(echo, SIGTERM);
	kill(sink, SIGTERM);
	waitpid(echo, NULL, 0);
	waitpid(sink, NULL, 0);
	if (fq_n < 15 || slice_n < 15) {
		printf("qdisc: result too_few_samples\n");
		rc = 1;
	} else if (fq_m < 20 || slice_m < 20) {
		printf("qdisc: result link_not_busy\n");
		rc = 1;
	} else if (slice_p99 < fq_p99) {
		printf("qdisc: result seat_p99_lower\n");
	} else {
		printf("qdisc: result not_lower\n");
		rc = 1;
	}
	if (udp_n < 8 || udp_m < 20 || udp_p99 >= UDP_P99_MAX_US) {
		printf("qdisc: result udp_seat_slow\n");
		rc = 1;
	} else {
		printf("qdisc: result udp_seat_ok\n");
	}
	return rc;
}
