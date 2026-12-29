/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Passive MPTCP TCP Fast Open. The listener accepts one client that
 * puts 500 bytes in the SYN. ioctl(FIONREAD) runs before read.
 *
 * net.ipv4.tcp_fastopen stays 3. That value still asks for a cookie, and
 * this guest has none cached, so both sockets set TCP_FASTOPEN_NO_COOKIE.
 * The server then queues the SYN payload. TCPFastOpenPassive counts that
 * accept.
 */
#define _GNU_SOURCE

#include <arpa/inet.h>
#include <errno.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef IPPROTO_MPTCP
#define IPPROTO_MPTCP 262
#endif
#ifndef TCP_FASTOPEN_NO_COOKIE
#define TCP_FASTOPEN_NO_COOKIE 34
#endif
#ifndef TCP_IS_MPTCP
#define TCP_IS_MPTCP 43
#endif
#ifndef MSG_FASTOPEN
#define MSG_FASTOPEN 0x20000000
#endif
#ifndef SOL_MPTCP
#define SOL_MPTCP 284
#endif
#ifndef MPTCP_INFO
#define MPTCP_INFO 1
#endif

#define PAYLOAD 500
#define MPTCP_INFO_FLAG_FALLBACK 1u
#define MPTCP_INFO_FLAG_REMOTE_KEY_RECEIVED 2u

struct mptcp_info_v74 {
	uint8_t subflows;
	uint8_t add_addr_signal;
	uint8_t add_addr_accepted;
	uint8_t subflows_max;
	uint8_t add_addr_signal_max;
	uint8_t add_addr_accepted_max;
	uint16_t pad0;
	uint32_t flags;
	uint32_t token;
	uint64_t write_seq;
	uint64_t snd_una;
	uint64_t rcv_nxt;
	uint8_t local_addr_used;
	uint8_t local_addr_max;
	uint8_t csum_enabled;
	uint8_t pad1;
	uint32_t retransmits;
	uint64_t bytes_retrans;
	uint64_t bytes_sent;
	uint64_t bytes_received;
	uint64_t bytes_acked;
};

_Static_assert(offsetof(struct mptcp_info_v74, flags) == 8, "flags offset");
_Static_assert(offsetof(struct mptcp_info_v74, bytes_received) == 64,
	       "bytes_received offset");

struct client_report {
	int sent;
	int err;
};

static void fail(const char *what)
{
	printf("FAIL  %s: %s\n", what, strerror(errno));
	fflush(stdout);
}

static int set_int(int fd, int level, int opt, int val)
{
	return setsockopt(fd, level, opt, &val, sizeof(val));
}

static int read_int_file(const char *path, int *out)
{
	FILE *fp;
	int n;

	fp = fopen(path, "r");
	if (!fp)
		return -1;
	n = fscanf(fp, "%d", out);
	fclose(fp);
	return n == 1 ? 0 : -1;
}

static int kernel_kind(char *dst, size_t n)
{
	FILE *fp;
	char buf[4096];
	char *p;

	fp = fopen("/proc/cmdline", "r");
	if (!fp || !fgets(buf, sizeof(buf), fp)) {
		if (fp)
			fclose(fp);
		return -1;
	}
	fclose(fp);
	p = strstr(buf, "mptcp.kernel=");
	if (!p)
		return -1;
	p += strlen("mptcp.kernel=");
	if (strncmp(p, "old", 3) == 0) {
		snprintf(dst, n, "old");
		return 0;
	}
	if (strncmp(p, "new", 3) == 0) {
		snprintf(dst, n, "new");
		return 0;
	}
	return -1;
}

static int tcp_ext(const char *name, unsigned long *out)
{
	FILE *fp;
	char *line = NULL;
	char *vals = NULL;
	size_t cap = 0;
	size_t vcap = 0;
	int rc = -1;

	fp = fopen("/proc/net/netstat", "r");
	if (!fp)
		return -1;
	while (getline(&line, &cap, fp) != -1) {
		char *savek;
		char *savev;
		char *key;
		char *val;

		if (strncmp(line, "TcpExt:", 7) != 0)
			continue;
		if (getline(&vals, &vcap, fp) == -1)
			break;
		key = strtok_r(line, " \t\n", &savek);
		val = strtok_r(vals, " \t\n", &savev);
		while (key && val) {
			if (strcmp(key, name) == 0) {
				*out = strtoul(val, NULL, 10);
				rc = 0;
				goto out;
			}
			key = strtok_r(NULL, " \t\n", &savek);
			val = strtok_r(NULL, " \t\n", &savev);
		}
	}
out:
	free(line);
	free(vals);
	fclose(fp);
	return rc;
}

static int wait_info(int fd, struct mptcp_info_v74 *info, int *saved_errno)
{
	struct timespec start;
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &start);
	for (;;) {
		socklen_t len = sizeof(*info);
		double waited;

		memset(info, 0, sizeof(*info));
		if (getsockopt(fd, SOL_MPTCP, MPTCP_INFO, info, &len) == 0) {
			*saved_errno = 0;
			if (info->flags & MPTCP_INFO_FLAG_REMOTE_KEY_RECEIVED)
				return 0;
		} else {
			*saved_errno = errno;
		}
		clock_gettime(CLOCK_MONOTONIC, &now);
		waited = (double)(now.tv_sec - start.tv_sec);
		waited += (double)(now.tv_nsec - start.tv_nsec) / 1000000000.0;
		if (waited >= 3.0)
			return -1;
		nanosleep(&(struct timespec){ .tv_nsec = 20000000L }, NULL);
	}
}

static int client_proc(int port, int report_wr, int done_rd)
{
	int fd;
	int one = 1;
	int n;
	struct sockaddr_in addr;
	struct client_report rep;
	unsigned char buf[PAYLOAD];
	unsigned char go;

	fd = socket(AF_INET, SOCK_STREAM, IPPROTO_MPTCP);
	if (fd < 0) {
		rep.sent = -1;
		rep.err = errno;
		if (write(report_wr, &rep, sizeof(rep)) < 0)
			return 1;
		if (read(done_rd, &go, 1) < 0)
			return 1;
		return 1;
	}
	if (set_int(fd, IPPROTO_TCP, TCP_FASTOPEN_NO_COOKIE, one) != 0) {
		rep.sent = -1;
		rep.err = errno;
		if (write(report_wr, &rep, sizeof(rep)) < 0)
			return 1;
		if (read(done_rd, &go, 1) < 0)
			return 1;
		return 1;
	}
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons((uint16_t)port);
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	memset(buf, 'M', sizeof(buf));
	n = (int)sendto(fd, buf, sizeof(buf), MSG_FASTOPEN,
			(struct sockaddr *)&addr, sizeof(addr));
	rep.sent = n;
	rep.err = n < 0 ? errno : 0;
	if (write(report_wr, &rep, sizeof(rep)) != (ssize_t)sizeof(rep))
		return 1;
	if (read(done_rd, &go, 1) < 0)
		return 1;
	return n == PAYLOAD ? 0 : 1;
}

int main(void)
{
	int lst = -1;
	int acc = -1;
	int one = 1;
	int qlen = 16;
	int port;
	int fastopen = -1;
	int mptcp = 0;
	int proto = 0;
	int inq = -1;
	int got = -1;
	int info_errno = 0;
	int status = 0;
	int report_pipe[2] = { -1, -1 };
	int done_pipe[2] = { -1, -1 };
	pid_t child;
	pid_t waited;
	unsigned long passive_before = 0;
	unsigned long passive_after = 0;
	unsigned long passive = 0;
	socklen_t slen;
	struct sockaddr_in addr;
	struct mptcp_info_v74 info;
	struct client_report rep;
	struct pollfd pfd;
	char kind[8];
	unsigned char rbuf[PAYLOAD];
	unsigned char go = 1;
	int expect;
	int bad = 0;

	setvbuf(stdout, NULL, _IOLBF, 0);
	memset(&rep, 0, sizeof(rep));
	rep.sent = -1;
	rep.err = -1;
	memset(&info, 0, sizeof(info));

	if (kernel_kind(kind, sizeof(kind)) != 0) {
		printf("FAIL  mptcp.kernel is missing from the command line\n");
		return 1;
	}
	if (read_int_file("/proc/sys/net/ipv4/tcp_fastopen", &fastopen) != 0) {
		fail("read tcp_fastopen");
		return 1;
	}
	if (tcp_ext("TCPFastOpenPassive", &passive_before) != 0)
		passive_before = 0;

	lst = socket(AF_INET, SOCK_STREAM, IPPROTO_MPTCP);
	if (lst < 0) {
		fail("server socket");
		return 1;
	}
	if (set_int(lst, SOL_SOCKET, SO_REUSEADDR, one) != 0 ||
	    set_int(lst, IPPROTO_TCP, TCP_FASTOPEN, qlen) != 0 ||
	    set_int(lst, IPPROTO_TCP, TCP_FASTOPEN_NO_COOKIE, one) != 0) {
		fail("server setsockopt");
		return 1;
	}
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	addr.sin_port = 0;
	if (bind(lst, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
		fail("bind");
		return 1;
	}
	slen = sizeof(addr);
	if (getsockname(lst, (struct sockaddr *)&addr, &slen) != 0) {
		fail("getsockname");
		return 1;
	}
	port = ntohs(addr.sin_port);
	if (listen(lst, 16) != 0) {
		fail("listen");
		return 1;
	}
	if (pipe(report_pipe) != 0 || pipe(done_pipe) != 0) {
		fail("pipe");
		return 1;
	}

	child = fork();
	if (child < 0) {
		fail("fork");
		return 1;
	}
	if (child == 0) {
		close(lst);
		close(report_pipe[0]);
		close(done_pipe[1]);
		status = client_proc(port, report_pipe[1], done_pipe[0]);
		_exit(status);
	}
	close(report_pipe[1]);
	close(done_pipe[0]);

	pfd.fd = lst;
	pfd.events = POLLIN;
	if (poll(&pfd, 1, 10000) <= 0) {
		fail("accept timed out");
		if (write(done_pipe[1], &go, 1) != 1)
			fail("wake client");
		waitpid(child, NULL, 0);
		return 1;
	}
	acc = accept(lst, NULL, NULL);
	if (acc < 0) {
		fail("accept");
		if (write(done_pipe[1], &go, 1) != 1)
			fail("wake client");
		waitpid(child, NULL, 0);
		return 1;
	}
	if (tcp_ext("TCPFastOpenPassive", &passive_after) == 0 &&
	    passive_after >= passive_before)
		passive = passive_after - passive_before;

	wait_info(acc, &info, &info_errno);

	if (ioctl(acc, FIONREAD, &inq) != 0) {
		info_errno = info_errno ? info_errno : errno;
		inq = -1;
	}
	got = (int)read(acc, rbuf, sizeof(rbuf));
	if (got < 0)
		got = -errno;

	slen = sizeof(mptcp);
	if (getsockopt(acc, IPPROTO_TCP, TCP_IS_MPTCP, &mptcp, &slen) != 0)
		mptcp = -1;
	slen = sizeof(proto);
	if (getsockopt(acc, SOL_SOCKET, SO_PROTOCOL, &proto, &slen) != 0)
		proto = -1;

	if (write(done_pipe[1], &go, 1) != 1)
		rep.err = errno;
	if (read(report_pipe[0], &rep, sizeof(rep)) != (ssize_t)sizeof(rep)) {
		rep.sent = -1;
		rep.err = errno;
	}
	waited = waitpid(child, &status, 0);

	printf("mptcp-tfo-siocinq: result kernel=%s fionread=%d read=%d sent=%d mptcp=%d proto=%d passive=%lu flags=%" PRIu32 " fastopen=%d bytes=%" PRIu64 " info_errno=%d token=%" PRIu32 "\n",
	       kind, inq, got, rep.sent, mptcp, proto, passive, info.flags,
	       fastopen, info.bytes_received, info_errno, info.token);
	fflush(stdout);

	expect = strcmp(kind, "old") == 0 ? 2147483647 : 500;
	if (inq != expect) {
		printf("FAIL  fionread %d, want %d\n", inq, expect);
		bad = 1;
	}
	if (got != PAYLOAD || rep.sent != PAYLOAD) {
		printf("FAIL  payload read=%d sent=%d\n", got, rep.sent);
		bad = 1;
	}
	if (mptcp != 1 || proto != IPPROTO_MPTCP) {
		printf("FAIL  not an MPTCP socket mptcp=%d proto=%d\n", mptcp,
		       proto);
		bad = 1;
	}
	if (passive < 1) {
		printf("FAIL  TCPFastOpenPassive did not rise\n");
		bad = 1;
	}
	if (fastopen != 3) {
		printf("FAIL  tcp_fastopen is %d\n", fastopen);
		bad = 1;
	}
	if (info_errno != 0 ||
	    (info.flags & MPTCP_INFO_FLAG_FALLBACK) ||
	    !(info.flags & MPTCP_INFO_FLAG_REMOTE_KEY_RECEIVED) ||
	    info.bytes_received != PAYLOAD) {
		printf("FAIL  mptcp info flags=%" PRIu32 " bytes=%" PRIu64 " errno=%d\n",
		       info.flags, info.bytes_received, info_errno);
		bad = 1;
	}
	if (waited != child || !WIFEXITED(status)) {
		printf("FAIL  client did not exit\n");
		bad = 1;
	}
	return bad ? 1 : 0;
}
