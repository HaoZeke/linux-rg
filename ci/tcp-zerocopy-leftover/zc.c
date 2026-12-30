/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Two TCP_ZEROCOPY_RECEIVE calls on one 8192-byte loopback skb.
 *
 * The sender transmits 4096 bytes of 0x11 and 4096 bytes of 0x22 with
 * MSG_ZEROCOPY. Loopback then copies those pinned pages into order-0
 * frags, so the receive skb can map a full page. The receiver maps
 * 4096 bytes into a socket VMA and supplies a 64-byte copy buffer.
 * zc.kernel=old is the series without 0143. zc.kernel=new is the series
 * with it.
 */
#define _GNU_SOURCE

#include <arpa/inet.h>
#include <errno.h>
#include <linux/tcp.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef SO_ZEROCOPY
#define SO_ZEROCOPY 60
#endif
#ifndef MSG_ZEROCOPY
#define MSG_ZEROCOPY 0x4000000
#endif

#define TOTAL 8192
#define HALF 4096
#define COPY_BYTES 64
#define PAGE_BYTES 4096

struct call {
	int rc;
	int err;
	unsigned int len;
	unsigned int hint;
	int copylen;
	unsigned int b0;
	int nmatch;
	unsigned int copy0;
};

static void fail(const char *what)
{
	printf("FAIL  %s errno=%d\n", what, errno);
	fflush(stdout);
}

static void on_sigbus(int sig)
{
	printf("FAIL  signal %d\n", sig);
	fflush(stdout);
	_exit(1);
}

static int kernel_kind(char *kind, size_t kind_len)
{
	FILE *file;
	char line[4096];
	char *at;
	size_t n;

	memset(line, 0, sizeof(line));
	file = fopen("/proc/cmdline", "r");
	if (!file)
		return -1;
	if (!fgets(line, sizeof(line), file)) {
		fclose(file);
		return -1;
	}
	fclose(file);
	at = strstr(line, "zc.kernel=");
	if (!at)
		return -1;
	at += strlen("zc.kernel=");
	n = 0;
	while (at[n] && at[n] != ' ' && at[n] != '\n' && n + 1 < kind_len) {
		kind[n] = at[n];
		n++;
	}
	kind[n] = '\0';
	if (strcmp(kind, "old") != 0 && strcmp(kind, "new") != 0)
		return -1;
	return 0;
}

static int count_byte(const unsigned char *p, unsigned int n, unsigned char v)
{
	unsigned int i;
	int c = 0;

	for (i = 0; i < n; i++) {
		if (p[i] == v)
			c++;
	}
	return c;
}

static int send_all(int fd, const unsigned char *buf, size_t len)
{
	size_t sent = 0;

	while (sent < len) {
		ssize_t n = send(fd, buf + sent, len - sent, MSG_ZEROCOPY);

		if (n <= 0)
			return -1;
		sent += (size_t)n;
	}
	return (int)sent;
}

static int wait_inq(int fd, int want)
{
	int inq = 0;
	int tries;

	for (tries = 0; tries < 200; tries++) {
		inq = 0;
		if (ioctl(fd, FIONREAD, &inq) < 0)
			return -1;
		if (inq >= want)
			return inq;
		usleep(10000);
	}
	return inq;
}

static int zc_call(int fd, unsigned char *addr, unsigned char *copybuf,
		   struct call *out)
{
	struct tcp_zerocopy_receive zc;
	socklen_t zlen = sizeof(zc);

	memset(&zc, 0, sizeof(zc));
	memset(copybuf, 0, COPY_BYTES);
	memset(out, 0, sizeof(*out));
	zc.address = (uintptr_t)addr;
	zc.length = HALF;
	zc.copybuf_address = (uintptr_t)copybuf;
	zc.copybuf_len = COPY_BYTES;
	out->rc = getsockopt(fd, IPPROTO_TCP, TCP_ZEROCOPY_RECEIVE, &zc, &zlen);
	out->err = errno;
	if (out->rc == 0)
		out->err = 0;
	out->len = zc.length;
	out->hint = zc.recv_skip_hint;
	out->copylen = zc.copybuf_len;
	out->copy0 = copybuf[0];
	/* The socket VMA has no pages until this call inserts them.
	 * Reading it otherwise is a SIGBUS and hides the result line.
	 */
	if (out->rc == 0 && out->len > 0)
		out->b0 = addr[0];
	return out->rc;
}

static int expect(const char *kind, const struct call *a, const struct call *b)
{
	if (strcmp(kind, "old") == 0) {
		if (a->rc == 0 && a->len == HALF && a->b0 == 0x11 &&
		    a->nmatch == HALF && a->copy0 == 0x22 &&
		    a->copylen == COPY_BYTES && b->rc == 0 && b->len == 0)
			return 0;
		return -1;
	}
	if (a->rc == 0 && a->len == HALF && a->b0 == 0x11 &&
	    a->nmatch == HALF && a->copy0 == 0 && a->copylen == 0 &&
	    b->rc == 0 && b->len == HALF && b->b0 == 0x22 &&
	    b->nmatch == HALF && b->copy0 == 0 && b->copylen == 0)
		return 0;
	return -1;
}

int main(void)
{
	char kind[8];
	unsigned char *sendbuf;
	unsigned char *map;
	unsigned char copybuf[COPY_BYTES];
	struct sockaddr_in addr;
	struct tcp_info info;
	struct call first, second;
	socklen_t slen;
	socklen_t ilen;
	int lfd = -1;
	int cfd = -1;
	int sfd = -1;
	int one = 1;
	int sent = 0;
	int inq = 0;
	unsigned int mss = 0;
	long page;
	int bad = 0;

	setvbuf(stdout, NULL, _IOLBF, 0);
	signal(SIGBUS, on_sigbus);
	memset(kind, 0, sizeof(kind));
	memset(copybuf, 0, sizeof(copybuf));
	memset(&addr, 0, sizeof(addr));
	memset(&info, 0, sizeof(info));
	memset(&first, 0, sizeof(first));
	memset(&second, 0, sizeof(second));

	page = sysconf(_SC_PAGESIZE);
	if (page != PAGE_BYTES) {
		printf("FAIL  page size is %ld\n", page);
		return 1;
	}
	if (kernel_kind(kind, sizeof(kind)) != 0) {
		fail("zc.kernel is missing");
		return 1;
	}

	lfd = socket(AF_INET, SOCK_STREAM, 0);
	if (lfd < 0) {
		fail("listen socket");
		return 1;
	}
	if (setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) != 0) {
		fail("SO_REUSEADDR");
		return 1;
	}
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	addr.sin_port = 0;
	if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
		fail("bind");
		return 1;
	}
	slen = sizeof(addr);
	if (getsockname(lfd, (struct sockaddr *)&addr, &slen) != 0) {
		fail("getsockname");
		return 1;
	}
	if (listen(lfd, 1) != 0) {
		fail("listen");
		return 1;
	}

	cfd = socket(AF_INET, SOCK_STREAM, 0);
	if (cfd < 0) {
		fail("client socket");
		return 1;
	}
	if (setsockopt(cfd, SOL_SOCKET, SO_ZEROCOPY, &one, sizeof(one)) != 0) {
		fail("SO_ZEROCOPY");
		return 1;
	}
	if (setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) != 0) {
		fail("TCP_NODELAY");
		return 1;
	}
	if (connect(cfd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
		fail("connect");
		return 1;
	}
	sfd = accept(lfd, NULL, NULL);
	if (sfd < 0) {
		fail("accept");
		return 1;
	}
	close(lfd);
	lfd = -1;

	ilen = sizeof(info);
	if (getsockopt(cfd, IPPROTO_TCP, TCP_INFO, &info, &ilen) != 0) {
		fail("TCP_INFO");
		return 1;
	}
	mss = info.tcpi_snd_mss;

	sendbuf = mmap(NULL, TOTAL, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (sendbuf == MAP_FAILED) {
		fail("send mmap");
		return 1;
	}
	memset(sendbuf, 0x11, HALF);
	memset(sendbuf + HALF, 0x22, HALF);
	sent = send_all(cfd, sendbuf, TOTAL);
	if (sent != TOTAL) {
		fail("send");
		return 1;
	}
	inq = wait_inq(sfd, TOTAL);
	if (inq != TOTAL) {
		printf("FAIL  inq=%d want %d\n", inq, TOTAL);
		return 1;
	}

	map = mmap(NULL, TOTAL, PROT_READ, MAP_SHARED, sfd, 0);
	if (map == MAP_FAILED) {
		fail("socket mmap");
		return 1;
	}

	zc_call(sfd, map, copybuf, &first);
	first.nmatch = count_byte(map, first.len, 0x11);
	zc_call(sfd, map + HALF, copybuf, &second);
	second.nmatch = count_byte(map + HALF, second.len, 0x22);

	printf("tcp-zerocopy-leftover: result kernel=%s sent=%d inq=%d mss=%u rc1=%d len1=%u b1=%u n11=%d c1=%u clen1=%d h1=%u rc2=%d len2=%u b2=%u n22=%d c2=%u clen2=%d h2=%u\n",
	       kind, sent, inq, mss,
	       first.rc, first.len, first.b0, first.nmatch, first.copy0,
	       first.copylen, first.hint,
	       second.rc, second.len, second.b0, second.nmatch, second.copy0,
	       second.copylen, second.hint);

	if (mss < TOTAL) {
		printf("FAIL  mss %u is below %d\n", mss, TOTAL);
		bad = 1;
	}
	if (expect(kind, &first, &second) != 0) {
		printf("FAIL  zerocopy pattern for kernel=%s\n", kind);
		bad = 1;
	}
	return bad;
}
