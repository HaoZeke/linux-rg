/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Reconnect an IPv6 socket from ::ffff:127.0.0.1 through AF_UNSPEC to ::1,
 * then send one TCP segment that asks the receive path for a reset.
 *
 * The segment carries a 384-byte destination options header. Parsed, that
 * header leaves optlen and rr overlapping the IPv6 control block, and
 * __ip_options_echo copies 47 bytes into the 40-byte reply buffer. The
 * guest is x86_64. RECONNECT_LAYOUT=1 checks the packet and does not
 * open a socket.
 */
#define _GNU_SOURCE

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define IPV6_HDR 40
#define DST_OPTS 384
#define TCP_BYTES 22
#define PKT_LEN (IPV6_HDR + DST_OPTS + TCP_BYTES)
#define TCP_OFF (IPV6_HDR + DST_OPTS)
#define HDR_LEN_BYTE 47
#define TCP_ESTABLISHED 1
#define TCP_SYN_SENT 2
#define TCP_CLOSE_WAIT 8
#define OPT_TCP_INFO 11
#define OPT_TCP_REPAIR 19
#define OPT_TCP_REPAIR_QUEUE 20
#define OPT_TCP_QUEUE_SEQ 21
#define REPAIR_ON 1
#define REPAIR_OFF_NO_WP (-1)
#define REPAIR_RECV 1
#define REPAIR_SEND 2
#define IPV6_HDRINCL_OPT 36

static volatile int *phase;
static volatile int *stop_flag;

static void die(const char *what)
{
	printf("FAIL  %s: %s\n", what, strerror(errno));
	fflush(stdout);
}

static int write_sys(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY);
	ssize_t n;

	if (fd < 0)
		return -1;
	n = write(fd, text, strlen(text));
	close(fd);
	return n == (ssize_t)strlen(text) ? 0 : -1;
}

static int pin(int cpu)
{
	cpu_set_t set;

	CPU_ZERO(&set);
	CPU_SET(cpu, &set);
	return sched_setaffinity(0, sizeof(set), &set);
}

static uint32_t csum_add(uint32_t sum, const uint8_t *p, size_t len)
{
	while (len > 1) {
		sum += ((uint32_t)p[0] << 8) | p[1];
		p += 2;
		len -= 2;
	}
	if (len)
		sum += (uint32_t)p[0] << 8;
	return sum;
}

static uint16_t csum_fold(uint32_t sum)
{
	while (sum >> 16)
		sum = (sum & 0xffffu) + (sum >> 16);
	return (uint16_t)~sum;
}

/* sport and dport and seq and ack are host order. */
static void build_packet(uint8_t pkt[PKT_LEN], uint16_t sport, uint16_t dport,
			 uint32_t seq, uint32_t ack)
{
	struct tcphdr *th;
	uint8_t pseudo[40];
	uint32_t sum;
	uint16_t csum;
	int off;

	memset(pkt, 0, PKT_LEN);
	pkt[0] = 0x60;
	pkt[4] = (uint8_t)(((DST_OPTS + TCP_BYTES) >> 8) & 0xff);
	pkt[5] = (uint8_t)((DST_OPTS + TCP_BYTES) & 0xff);
	pkt[6] = 60;
	pkt[7] = 64;
	pkt[23] = 1;
	pkt[39] = 1;

	pkt[40] = IPPROTO_TCP;
	pkt[41] = HDR_LEN_BYTE;
	pkt[42] = 0x0e;
	pkt[43] = 255;
	off = 42 + 2 + 255;
	pkt[off] = 0x0e;
	pkt[off + 1] = 123;

	th = (struct tcphdr *)(pkt + TCP_OFF);
	th->source = htons(sport);
	th->dest = htons(dport);
	th->seq = htonl(seq);
	th->ack_seq = htonl(ack);
	th->doff = 5;
	th->ack = 1;
	th->psh = 1;
	th->window = htons(65535);
	pkt[TCP_OFF + 20] = 0x11;
	pkt[TCP_OFF + 21] = 0x22;

	memset(pseudo, 0, sizeof(pseudo));
	memcpy(pseudo, pkt + 8, 32);
	pseudo[32] = 0;
	pseudo[33] = 0;
	pseudo[34] = 0;
	pseudo[35] = TCP_BYTES;
	pseudo[39] = IPPROTO_TCP;
	sum = csum_add(0, pseudo, sizeof(pseudo));
	sum = csum_add(sum, pkt + TCP_OFF, TCP_BYTES);
	csum = csum_fold(sum);
	if (csum == 0)
		csum = 0xffff;
	th->check = htons(csum);
}

static int layout_ok(void)
{
	uint8_t pkt[PKT_LEN];
	uint8_t pseudo[40];
	uint32_t sum;
	int bad = 0;

	build_packet(pkt, 0x1234, 0x5678, 0x89abcdef, 0x10203040);
	if (PKT_LEN != 446)
		bad++;
	if (pkt[0] != 0x60 || pkt[6] != 60 || pkt[7] != 64)
		bad++;
	if (pkt[4] != 0x01 || pkt[5] != 0x96)
		bad++;
	if (pkt[23] != 1 || pkt[39] != 1)
		bad++;
	if (pkt[40] != IPPROTO_TCP || pkt[41] != HDR_LEN_BYTE)
		bad++;
	if ((HDR_LEN_BYTE + 1) << 3 != DST_OPTS)
		bad++;
	if (pkt[42] != 0x0e || pkt[43] != 255)
		bad++;
	if (pkt[299] != 0x0e || pkt[300] != 123)
		bad++;
	if (42 + 2 + 255 != 299 || 299 + 2 + 123 != 40 + DST_OPTS)
		bad++;
	if (pkt[TCP_OFF + 12] != 0x50 || pkt[TCP_OFF + 13] != 0x18)
		bad++;
	if (pkt[TCP_OFF + 20] != 0x11 || pkt[TCP_OFF + 21] != 0x22)
		bad++;
	if (ntohs(*(uint16_t *)(pkt + TCP_OFF)) != 0x1234)
		bad++;
	if (ntohl(*(uint32_t *)(pkt + TCP_OFF + 4)) != 0x89abcdef)
		bad++;
	if (ntohl(*(uint32_t *)(pkt + TCP_OFF + 8)) != 0x10203040)
		bad++;
	memset(pseudo, 0, sizeof(pseudo));
	memcpy(pseudo, pkt + 8, 32);
	pseudo[35] = TCP_BYTES;
	pseudo[39] = IPPROTO_TCP;
	sum = csum_add(0, pseudo, sizeof(pseudo));
	sum = csum_add(sum, pkt + TCP_OFF, TCP_BYTES);
	if (csum_fold(sum) != 0)
		bad++;
	if (bad) {
		printf("FAIL  packet layout, %d checks\n", bad);
		return 1;
	}
	printf("ok: packet layout, %d bytes, hdrlen %d\n", PKT_LEN, HDR_LEN_BYTE);
	return 0;
}

static int set_timeout(int fd)
{
	struct timeval tv = {.tv_sec = 3, .tv_usec = 0};

	if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0)
		return -1;
	if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) != 0)
		return -1;
	return 0;
}

static int listen_on(int family, const char *addr, int v6only, uint16_t *port)
{
	int fd, one = 1;
	struct sockaddr_storage ss;
	struct sockaddr_in *v4;
	struct sockaddr_in6 *v6;
	socklen_t len;

	fd = socket(family, SOCK_STREAM, 0);
	if (fd < 0)
		return -1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	if (set_timeout(fd) != 0) {
		close(fd);
		return -1;
	}
	memset(&ss, 0, sizeof(ss));
	if (family == AF_INET) {
		v4 = (struct sockaddr_in *)&ss;
		v4->sin_family = AF_INET;
		inet_pton(AF_INET, addr, &v4->sin_addr);
		len = sizeof(*v4);
	} else {
		v6 = (struct sockaddr_in6 *)&ss;
		v6->sin6_family = AF_INET6;
		inet_pton(AF_INET6, addr, &v6->sin6_addr);
		setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &v6only, sizeof(v6only));
		len = sizeof(*v6);
	}
	if (bind(fd, (struct sockaddr *)&ss, len) != 0 || listen(fd, 8) != 0) {
		close(fd);
		return -1;
	}
	len = sizeof(ss);
	if (getsockname(fd, (struct sockaddr *)&ss, &len) != 0) {
		close(fd);
		return -1;
	}
	if (family == AF_INET)
		*port = ntohs(((struct sockaddr_in *)&ss)->sin_port);
	else
		*port = ntohs(((struct sockaddr_in6 *)&ss)->sin6_port);
	return fd;
}

static int tcp_state(int fd)
{
	unsigned char info[256];
	socklen_t len = sizeof(info);

	memset(info, 0, sizeof(info));
	if (getsockopt(fd, IPPROTO_TCP, OPT_TCP_INFO, info, &len) != 0)
		return -1;
	return info[0];
}

static int repair_seq(int fd, int queue, uint32_t *out)
{
	int value = queue;
	socklen_t len = sizeof(*out);

	if (setsockopt(fd, IPPROTO_TCP, OPT_TCP_REPAIR_QUEUE, &value,
		       sizeof(value)) != 0)
		return -1;
	if (getsockopt(fd, IPPROTO_TCP, OPT_TCP_QUEUE_SEQ, out, &len) != 0)
		return -1;
	return 0;
}

static void child_spin(int fd)
{
	int on = 1;

	pin(1);
	while (!*stop_flag) {
		setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
		*phase = 1;
	}
	_exit(0);
}

/* The parent watches the state. This task only blocks in connect(). */
static void child_connect(int fd, uint16_t port)
{
	struct sockaddr_in6 dst;
	struct timeval tv = {.tv_sec = 2, .tv_usec = 0};

	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	memset(&dst, 0, sizeof(dst));
	dst.sin6_family = AF_INET6;
	dst.sin6_port = htons(port);
	inet_pton(AF_INET6, "::1", &dst.sin6_addr);
	if (connect(fd, (struct sockaddr *)&dst, sizeof(dst)) != 0)
		_exit(1);
	_exit(0);
}

struct counts {
	int v4rst;
	int v4do;
	int v6do;
	int v6rst;
	int ipe;
	int kasan;
	int sent;
	int native;
	int state;
};

static int kmsg_fd = -1;

static void kmsg_drain(void)
{
	char buf[8192];

	if (kmsg_fd < 0)
		return;
	for (;;) {
		ssize_t n = read(kmsg_fd, buf, sizeof(buf));

		if (n < 0) {
			if (errno == EPIPE)
				continue;
			break;
		}
	}
}

static int kmsg_seen(const char *needle)
{
	char buf[8192];
	int found = 0;

	if (kmsg_fd < 0)
		return 0;
	for (;;) {
		ssize_t n = read(kmsg_fd, buf, sizeof(buf) - 1);

		if (n < 0) {
			if (errno == EPIPE)
				continue;
			break;
		}
		buf[n] = 0;
		if (strstr(buf, needle))
			found = 1;
	}
	return found;
}

static char *read_trace(void)
{
	int fd = open("/sys/kernel/tracing/trace", O_RDONLY);
	size_t cap = 1024 * 1024;
	char *buf = malloc(cap);
	size_t n = 0;

	if (fd < 0 || !buf) {
		free(buf);
		if (fd >= 0)
			close(fd);
		return NULL;
	}
	while (n + 1 < cap) {
		ssize_t got = read(fd, buf + n, cap - 1 - n);

		if (got < 0) {
			free(buf);
			close(fd);
			return NULL;
		}
		if (got == 0)
			break;
		n += (size_t)got;
	}
	buf[n] = 0;
	close(fd);
	return buf;
}

static int count_tag(const char *buf, const char *tag)
{
	int n = 0;
	const char *p = buf;

	if (!buf)
		return 0;
	while ((p = strstr(p, tag)) != NULL) {
		n++;
		p += strlen(tag);
	}
	return n;
}

static void print_trace_line(const char *buf, const char *tag)
{
	const char *p, *end;
	char line[180];
	size_t len;

	if (!buf)
		return;
	p = strstr(buf, tag);
	if (!p)
		return;
	while (p > buf && p[-1] != '\n')
		p--;
	end = strchr(p, '\n');
	len = end ? (size_t)(end - p) : strlen(p);
	if (len > sizeof(line) - 1)
		len = sizeof(line) - 1;
	memcpy(line, p, len);
	line[len] = 0;
	printf("tcp-v6-reconnect: trace %s\n", line);
}

static int one_attempt(int v4, uint16_t port4, int v6, uint16_t port6,
		       int raw, struct counts *c)
{
	int cfd = -1, a4 = -1, a6 = -1, repair = REPAIR_ON;
	int off = REPAIR_OFF_NO_WP, sent = 0, i, child = 0, connector = 0;
	int local_port = 0, saw_syn = 0, have_pkt = 0;
	uint16_t sport = 0, dport = 0;
	struct sockaddr_in6 dst, local, peer;
	struct sockaddr_in unspec;
	socklen_t len;
	uint8_t pkt[PKT_LEN];
	uint32_t write_seq = 0, rcv_nxt = 0;
	char junk[64];
	char *trace;

	memset(c, 0, sizeof(*c));
	cfd = socket(AF_INET6, SOCK_STREAM, 0);
	if (cfd < 0) {
		printf("tcp-v6-reconnect: socket: %s\n", strerror(errno));
		return -1;
	}
	if (set_timeout(cfd) != 0) {
		printf("tcp-v6-reconnect: timeout: %s\n", strerror(errno));
		goto fail;
	}

	memset(&dst, 0, sizeof(dst));
	dst.sin6_family = AF_INET6;
	dst.sin6_port = htons(port4);
	if (inet_pton(AF_INET6, "::ffff:127.0.0.1", &dst.sin6_addr) != 1) {
		printf("tcp-v6-reconnect: mapped address\n");
		goto fail;
	}
	if (connect(cfd, (struct sockaddr *)&dst, sizeof(dst)) != 0) {
		printf("tcp-v6-reconnect: connect mapped: %s\n", strerror(errno));
		goto fail;
	}
	a4 = accept(v4, NULL, NULL);
	if (a4 < 0) {
		printf("tcp-v6-reconnect: accept v4: %s\n", strerror(errno));
		goto fail;
	}

	memset(&unspec, 0, sizeof(unspec));
	unspec.sin_family = AF_UNSPEC;
	if (connect(cfd, (struct sockaddr *)&unspec, sizeof(unspec)) != 0) {
		printf("tcp-v6-reconnect: disconnect: %s\n", strerror(errno));
		goto fail;
	}
	close(a4);
	a4 = -1;

	*phase = 0;
	*stop_flag = 0;
	kmsg_drain();
	{
		int tfd = open("/sys/kernel/tracing/trace", O_WRONLY | O_TRUNC);

		if (tfd < 0)
			goto fail;
		if (write(tfd, "\n", 1) < 0) {
			close(tfd);
			goto fail;
		}
		close(tfd);
	}
	if (write_sys("/sys/kernel/tracing/tracing_on", "1\n") != 0)
		goto fail;

	/*
	 * The native connect runs in another task. On the patched kernel it
	 * reaches ESTABLISHED and the FIN below makes CLOSE_WAIT. On the base
	 * kernel the mapped operations are still installed, so the SYN is not
	 * a native IPv6 segment and the handshake stays in SYN_SENT. A segment
	 * with an unacceptable ACK is what makes that state send a reset.
	 */
	connector = fork();
	if (connector < 0)
		goto fail;
	if (connector == 0)
		child_connect(cfd, port6);

	for (i = 0; i < 500; i++) {
		c->state = tcp_state(cfd);
		len = sizeof(local);
		if (getsockname(cfd, (struct sockaddr *)&local, &len) == 0)
			local_port = ntohs(local.sin6_port);
		if (c->state == TCP_ESTABLISHED)
			break;
		if (c->state == TCP_SYN_SENT && local_port != 0 &&
		    ++saw_syn > 100)
			break;
		usleep(5000);
	}
	c->native = c->state;
	printf("tcp-v6-reconnect: native state %d port %d\n", c->native,
	       local_port);

	if (c->state == TCP_ESTABLISHED) {
		waitpid(connector, NULL, 0);
		connector = 0;
		a6 = accept(v6, NULL, NULL);
		if (a6 < 0) {
			printf("tcp-v6-reconnect: accept v6: %s\n",
			       strerror(errno));
		} else if (shutdown(a6, SHUT_WR) != 0) {
			printf("tcp-v6-reconnect: shutdown: %s\n",
			       strerror(errno));
		} else {
			for (;;) {
				ssize_t n = recv(cfd, junk, sizeof(junk), 0);

				if (n == 0)
					break;
				if (n < 0) {
					printf("tcp-v6-reconnect: recv: %s\n",
					       strerror(errno));
					break;
				}
			}
			c->state = tcp_state(cfd);
			if (c->state == TCP_CLOSE_WAIT &&
			    setsockopt(a6, IPPROTO_TCP, OPT_TCP_REPAIR, &repair,
				       sizeof(repair)) == 0 &&
			    repair_seq(a6, REPAIR_SEND, &write_seq) == 0 &&
			    repair_seq(a6, REPAIR_RECV, &rcv_nxt) == 0) {
				setsockopt(a6, IPPROTO_TCP, OPT_TCP_REPAIR, &off,
					   sizeof(off));
				len = sizeof(peer);
				if (getpeername(cfd, (struct sockaddr *)&peer,
						&len) == 0) {
					sport = ntohs(peer.sin6_port);
					dport = local_port;
					have_pkt = 1;
				}
			}
		}
	}
	if (!have_pkt) {
		if (local_port == 0)
			goto fail;
		sport = port6;
		dport = (uint16_t)local_port;
		write_seq = 1;
		rcv_nxt = 0;
		have_pkt = 1;
	}
	build_packet(pkt, sport, dport, write_seq - 1, rcv_nxt);
	printf("tcp-v6-reconnect: segment sport=%u dport=%u seq=%u ack=%u\n",
	       sport, dport, write_seq - 1, rcv_nxt);

	child = fork();
	if (child < 0)
		goto fail;
	if (child == 0)
		child_spin(cfd);
	pin(0);
	for (i = 0; i < 200 && !*phase; i++)
		usleep(5000);
	memset(&dst, 0, sizeof(dst));
	dst.sin6_family = AF_INET6;
	inet_pton(AF_INET6, "::1", &dst.sin6_addr);
	for (i = 0; i < 24; i++) {
		ssize_t n = sendto(raw, pkt, PKT_LEN, 0,
				   (struct sockaddr *)&dst, sizeof(dst));

		if (n == PKT_LEN)
			sent++;
		else if (sent == 0 && i == 0)
			printf("tcp-v6-reconnect: sendto %zd: %s\n", n, strerror(errno));
	}
	c->sent = sent;
	*stop_flag = 1;
	waitpid(child, NULL, 0);
	child = 0;
	write_sys("/sys/kernel/tracing/tracing_on", "0\n");

	trace = read_trace();
	c->v4rst = count_tag(trace, " v4rst:");
	c->v4do = count_tag(trace, " v4do:");
	c->v6do = count_tag(trace, " v6do:");
	c->v6rst = count_tag(trace, " v6rst:");
	c->ipe = count_tag(trace, " ipe:");
	if (c->v4rst)
		print_trace_line(trace, " v4rst:");
	if (c->v4do)
		print_trace_line(trace, " v4do:");
	if (c->v6do)
		print_trace_line(trace, " v6do:");
	if (c->v6rst)
		print_trace_line(trace, " v6rst:");
	free(trace);
	c->kasan = 0;
	for (i = 0; i < 30; i++) {
		c->kasan = kmsg_seen(
			"KASAN: stack-out-of-bounds in __ip_options_echo");
		if (c->kasan)
			break;
		usleep(10000);
	}
	if (connector > 0) {
		kill(connector, SIGKILL);
		waitpid(connector, NULL, 0);
		connector = 0;
	}
	if (cfd >= 0)
		close(cfd);
	if (a6 >= 0)
		close(a6);
	return 0;

fail:
	*stop_flag = 1;
	write_sys("/sys/kernel/tracing/tracing_on", "0\n");
	if (child > 0)
		waitpid(child, NULL, 0);
	if (connector > 0) {
		kill(connector, SIGKILL);
		waitpid(connector, NULL, 0);
	}
	if (cfd >= 0)
		close(cfd);
	if (a4 >= 0)
		close(a4);
	if (a6 >= 0)
		close(a6);
	return -1;
}

static int setup_probes(void)
{
	static const char *events[] = {
		"p:v4rst tcp_v4_send_reset\n",
		"p:v4do tcp_v4_do_rcv\n",
		"p:v6do tcp_v6_do_rcv\n",
		"p:v6rst tcp_v6_send_reset\n",
		"p:ipe __ip_options_echo\n",
	};
	static const char *enable[] = {
		"/sys/kernel/tracing/events/kprobes/v4rst/enable",
		"/sys/kernel/tracing/events/kprobes/v4do/enable",
		"/sys/kernel/tracing/events/kprobes/v6do/enable",
		"/sys/kernel/tracing/events/kprobes/v6rst/enable",
		"/sys/kernel/tracing/events/kprobes/ipe/enable",
	};
	int i, fd, n = (int)(sizeof(events) / sizeof(events[0]));

	if ((int)(sizeof(enable) / sizeof(enable[0])) != n)
		return -1;
	write_sys("/proc/sys/debug/kprobes-optimization", "0\n");
	write_sys("/sys/kernel/tracing/tracing_on", "0\n");
	fd = open("/sys/kernel/tracing/kprobe_events", O_WRONLY | O_TRUNC);
	if (fd < 0) {
		die("kprobe_events");
		return -1;
	}
	close(fd);
	for (i = 0; i < n; i++) {
		if (write_sys("/sys/kernel/tracing/kprobe_events", events[i]) != 0) {
			printf("FAIL  could not arm %s\n", events[i]);
			return -1;
		}
	}
	for (i = 0; i < n; i++) {
		if (write_sys(enable[i], "1\n") != 0) {
			printf("FAIL  could not enable %s\n", enable[i]);
			return -1;
		}
	}
	return 0;
}

static int kernel_kind(void)
{
	char buf[4096];
	int fd, n;

	fd = open("/proc/cmdline", O_RDONLY);
	if (fd < 0)
		return -1;
	n = (int)read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n < 0)
		return -1;
	buf[n] = 0;
	if (strstr(buf, "reconnect.kernel=old"))
		return 1;
	if (strstr(buf, "reconnect.kernel=new"))
		return 0;
	return -1;
}

int main(int argc, char **argv)
{
	int old, v4, v6, raw, one = 1, attempt, max_attempts, rc;
	uint16_t port4 = 0, port6 = 0;
	struct counts c, last;

	(void)argc;
	(void)argv;
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (getenv("RECONNECT_LAYOUT"))
		return layout_ok();

	old = kernel_kind();
	if (old < 0) {
		printf("FAIL  reconnect.kernel is not old or new\n");
		return 1;
	}
	if (write_sys("/proc/sys/net/ipv4/tcp_timestamps", "0\n") != 0) {
		die("tcp_timestamps");
		return 1;
	}
	phase = mmap(NULL, sizeof(int), PROT_READ | PROT_WRITE,
		     MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	stop_flag = mmap(NULL, sizeof(int), PROT_READ | PROT_WRITE,
			 MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (phase == MAP_FAILED || stop_flag == MAP_FAILED) {
		die("mmap");
		return 1;
	}
	*phase = 0;
	*stop_flag = 0;
	kmsg_fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK);
	if (kmsg_fd < 0) {
		die("kmsg");
		return 1;
	}
	kmsg_drain();
	if (setup_probes() != 0)
		return 1;

	v4 = listen_on(AF_INET, "127.0.0.1", 0, &port4);
	v6 = listen_on(AF_INET6, "::1", 1, &port6);
	if (v4 < 0 || v6 < 0) {
		die(v4 < 0 ? "listen 127.0.0.1" : "listen ::1");
		return 1;
	}
	printf("tcp-v6-reconnect: listeners v4 %u v6 %u\n", port4, port6);
	raw = socket(AF_INET6, SOCK_RAW, IPPROTO_RAW);
	if (raw < 0) {
		die("raw socket");
		return 1;
	}
	setsockopt(raw, IPPROTO_IPV6, IPV6_HDRINCL_OPT, &one, sizeof(one));

	memset(&last, 0, sizeof(last));
	/* The base kernel stops at the first overflow. The patched kernel
	 * runs every attempt: one clean pass is not enough.
	 */
	max_attempts = old ? 40 : 4;
	rc = old ? 1 : 0;
	for (attempt = 1; attempt <= max_attempts; attempt++) {
		if (one_attempt(v4, port4, v6, port6, raw, &c) != 0) {
			printf("tcp-v6-reconnect: attempt %d setup failed, state %d\n",
			       attempt, c.state);
			last = c;
			rc = 1;
			continue;
		}
		last = c;
		printf("tcp-v6-reconnect: attempt %d kasan=%d v4_reset=%d v4_do_rcv=%d v6_do_rcv=%d v6_send_reset=%d ipe=%d sent=%d native=%d state=%d\n",
		       attempt, c.kasan, c.v4rst, c.v4do, c.v6do, c.v6rst,
		       c.ipe, c.sent, c.native, c.state);
		if (old) {
			if (c.kasan) {
				rc = 0;
				break;
			}
		} else if (c.kasan || c.v4do != 0 || c.v6rst < 1 || c.sent != 24 ||
			   c.native != TCP_ESTABLISHED ||
			   c.state != TCP_CLOSE_WAIT) {
			rc = 1;
		}
	}
	printf("tcp-v6-reconnect: result kasan=%d v4_reset=%d v4_do_rcv=%d v6_do_rcv=%d v6_send_reset=%d ipe=%d sent=%d native=%d state=%d attempts=%d\n",
	       last.kasan, last.v4rst, last.v4do, last.v6do, last.v6rst, last.ipe,
	       last.sent, last.native, last.state,
	       attempt > max_attempts ? max_attempts : attempt);
	return rc;
}
