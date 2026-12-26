// SPDX-License-Identifier: 0BSD
/*
 * Build a multi-thousand-flow backlog and measure one dequeue.
 *
 * A tun device with backpressure stops transmitting once its ring is full,
 * so the rest of the packets sit in the qdisc. Two packets per flow, the
 * second sent only after the ring has stopped, leave every flow with a
 * large negative deficit. The longest dequeue is the one that refills them.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/if_tun.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef IFF_BACKPRESSURE
#define IFF_BACKPRESSURE 0x0080
#endif

#define BURST_FLOWS 8192
#define BURST_PKTS 2
#define NORMAL_FLOWS 50
#define NORMAL_PKTS 20

static void die(const char *what);

static unsigned burst_flows(void)
{
	const char *env = getenv("FQ_BURST_FLOWS");
	unsigned long n = BURST_FLOWS;
	char *end;

	if (!env || !*env)
		return BURST_FLOWS;
	n = strtoul(env, &end, 10);
	if (*end || n < 2 || n > BURST_FLOWS)
		die("FQ_BURST_FLOWS");
	return (unsigned)n;
}

static int want(const char *name)
{
	const char *env = getenv("FQ_CASES");
	char buf[160];
	char *tok, *save;

	if (!env || !*env)
		return 1;
	snprintf(buf, sizeof buf, "%s", env);
	for (tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
		if (strcmp(tok, name) == 0)
			return 1;
	}
	return 0;
}
#define TRACE "/sys/kernel/tracing"

static int tun_fd = -1;

static void die(const char *what)
{
	fprintf(stderr, "FAIL %s\n", what);
	exit(1);
}

static int write_file(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY | O_TRUNC);
	ssize_t n;
	size_t len;

	if (fd < 0)
		return -1;
	len = strlen(text);
	n = write(fd, text, len);
	if (n < 0 || (size_t)n != len) {
		close(fd);
		return -1;
	}
	if (close(fd) != 0)
		return -1;
	return 0;
}

static int shell(const char *cmd)
{
	int rc = system(cmd);

	if (rc != 0) {
		fprintf(stderr, "FAIL command status %d: %s\n", rc, cmd);
		return -1;
	}
	return 0;
}

/* del of the root qdisc fails when the device still has the default one. */
static void shell_ignore(const char *cmd)
{
	int rc = system(cmd);

	(void)rc;
}

static char *slurp(const char *path)
{
	FILE *f = fopen(path, "r");
	char *buf;
	long n;

	if (!f)
		return NULL;
	if (fseek(f, 0, SEEK_END) != 0) {
		fclose(f);
		return NULL;
	}
	n = ftell(f);
	if (n < 0) {
		fclose(f);
		return NULL;
	}
	rewind(f);
	buf = malloc((size_t)n + 1);
	if (!buf) {
		fclose(f);
		return NULL;
	}
	if (fread(buf, 1, (size_t)n, f) != (size_t)n) {
		free(buf);
		fclose(f);
		return NULL;
	}
	buf[n] = 0;
	fclose(f);
	return buf;
}

static int capture(const char *cmd, const char *path)
{
	char line[1600];

	snprintf(line, sizeof line, "%s > %s", cmd, path);
	return shell(line);
}

/* First unsigned integer after KEY. */
static int field_u(const char *text, const char *key, unsigned *out)
{
	const char *p = strstr(text, key);

	if (!p)
		return -1;
	p += strlen(key);
	while (*p == ' ' || *p == '\t')
		p++;
	if (!isdigit((unsigned char)*p))
		return -1;
	*out = (unsigned)strtoul(p, NULL, 10);
	return 0;
}

/* "backlog 12b 34p" -> 34. */
static int backlog_packets(const char *text, unsigned *out)
{
	const char *p = strstr(text, "backlog ");
	const char *mark;

	if (!p)
		return -1;
	mark = strchr(p, 'p');
	if (!mark || mark == p)
		return -1;
	while (mark > p && isdigit((unsigned char)mark[-1]))
		mark--;
	if (!isdigit((unsigned char)*mark))
		return -1;
	*out = (unsigned)strtoul(mark, NULL, 10);
	return 0;
}

static int open_tun(void)
{
	struct ifreq ifr;

	tun_fd = open("/dev/net/tun", O_RDWR);
	if (tun_fd < 0)
		die("open /dev/net/tun");
	memset(&ifr, 0, sizeof ifr);
	ifr.ifr_flags = IFF_TUN | IFF_NO_PI | IFF_BACKPRESSURE;
	strncpy(ifr.ifr_name, "tun0", IFNAMSIZ - 1);
	if (ioctl(tun_fd, TUNSETIFF, &ifr) < 0)
		die("TUNSETIFF");
	memset(&ifr, 0, sizeof ifr);
	strncpy(ifr.ifr_name, "tun0", IFNAMSIZ - 1);
	if (ioctl(tun_fd, TUNGETIFF, &ifr) < 0)
		die("TUNGETIFF");
	if (!(ifr.ifr_flags & IFF_BACKPRESSURE))
		die("tun has no backpressure");
	/* Router solicitations arrive on the same ring as the test packets. */
	write_file("/proc/sys/net/ipv6/conf/all/disable_ipv6", "1\n");
	write_file("/proc/sys/net/ipv6/conf/default/disable_ipv6", "1\n");
	write_file("/proc/sys/net/ipv6/conf/tun0/disable_ipv6", "1\n");
	if (shell("/bin/ip link set tun0 up") ||
	    shell("/bin/ip addr replace 10.1.0.1/24 dev tun0"))
		die("address tun0");
	return 0;
}

static void drain_ready(void)
{
	char buf[2048];
	int flags = fcntl(tun_fd, F_GETFL, 0);

	if (flags < 0)
		die("fcntl get");
	if (fcntl(tun_fd, F_SETFL, flags | O_NONBLOCK) < 0)
		die("fcntl nonblock");
	for (;;) {
		ssize_t n = read(tun_fd, buf, sizeof buf);

		if (n < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				break;
			if (errno == EINTR)
				continue;
			die("drain tun");
		}
		if (n == 0)
			break;
	}
	if (fcntl(tun_fd, F_SETFL, flags & ~O_NONBLOCK) < 0)
		die("fcntl block");
}

struct sample {
	uint16_t flow;
	uint16_t seq;
};

static int parse_sample(const unsigned char *buf, ssize_t n, struct sample *s)
{
	unsigned ihl;
	unsigned off;

	if (n < 20 || (buf[0] >> 4) != 4)
		return -1;
	ihl = (buf[0] & 0x0f) * 4;
	off = ihl + 8;
	if ((ssize_t)(off + 4) > n)
		return -1;
	s->flow = ((uint16_t)buf[off] << 8) | buf[off + 1];
	s->seq = ((uint16_t)buf[off + 2] << 8) | buf[off + 3];
	return 0;
}

static unsigned read_packets(unsigned expect, struct sample *got, unsigned cap)
{
	unsigned char buf[2048];
	unsigned i;

	alarm(600);
	for (i = 0; i < expect; i++) {
		ssize_t n;
		struct pollfd pfd;
		unsigned int b;
		unsigned int skipped = 0;

		pfd.fd = tun_fd;
		pfd.events = POLLIN;
		for (;;) {
			int pr = poll(&pfd, 1, 180000);

			if (pr < 0) {
				if (errno == EINTR)
					continue;
				die("poll tun");
			}
			if (pr == 0)
				die("timed out waiting for a packet");
			n = read(tun_fd, buf, sizeof buf);
			if (n < 0) {
				if (errno == EINTR)
					continue;
				die("read tun");
			}
			/* A non-IPv4 packet is not one of ours. Skip it. */
			if (n < 1 || (buf[0] >> 4) != 4) {
				if (++skipped > 64)
					die("too many packets that are not ours");
				continue;
			}
			break;
		}
		if (got && i < cap && parse_sample(buf, n, &got[i]) != 0) {
			fprintf(stderr, "FAIL packet %u len %zd", i, n);
			for (b = 0; b < 48 && (ssize_t)b < n; b++)
				fprintf(stderr, " %02x", buf[b]);
			fprintf(stderr, "\n");
			exit(1);
		}
	}
	alarm(0);
	return i;
}

static int send_one(int fd, unsigned flow, unsigned seq, unsigned handle)
{
	unsigned char payload[16];
	struct sockaddr_in to;
	int prio;

	payload[0] = (flow >> 8) & 0xff;
	payload[1] = flow & 0xff;
	payload[2] = (seq >> 8) & 0xff;
	payload[3] = seq & 0xff;
	memset(payload + 4, 0x5a, sizeof payload - 4);
	if (handle) {
		prio = (int)(handle | (flow + 1));
		if (setsockopt(fd, SOL_SOCKET, SO_PRIORITY, &prio, sizeof prio) < 0)
			die("SO_PRIORITY");
	}
	memset(&to, 0, sizeof to);
	to.sin_family = AF_INET;
	to.sin_port = htons(20000 + flow);
	to.sin_addr.s_addr = inet_addr("10.1.0.2");
	if (sendto(fd, payload, sizeof payload, 0,
		   (struct sockaddr *)&to, sizeof to) != (ssize_t)sizeof payload)
		die("sendto");
	return 0;
}

static int open_udp(void)
{
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	int snd = 64 * 1024 * 1024;
	int got = 0;
	socklen_t glen = sizeof got;

	if (fd < 0)
		die("socket");
	/* Packets waiting in the qdisc stay charged to this socket.
	 * The default ceiling is a few hundred kilobytes, and sendto
	 * then blocks until something reads the device. */
	if (write_file("/proc/sys/net/core/wmem_max", "134217728\n"))
		die("wmem_max");
	if (setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &snd, sizeof snd) < 0)
		die("SO_SNDBUF");
	if (getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &got, &glen) < 0)
		die("getsockopt SO_SNDBUF");
	if (got < 32 * 1024 * 1024)
		die("socket send buffer stayed too small");
	return fd;
}

/* Copy the ftrace name of FN. A static function can be fq_dequeue.isra.0. */
static int trace_lookup(const char *fn, char *out, size_t outlen)
{
	FILE *f = fopen(TRACE "/available_filter_functions", "r");
	char line[256];
	size_t n = strlen(fn);

	if (!f)
		return -1;
	while (fgets(line, sizeof line, f)) {
		char *end;

		if (strncmp(line, fn, n) != 0)
			continue;
		if (line[n] != '\n' && line[n] != ' ' && line[n] != '\0' &&
		    line[n] != '.')
			continue;
		end = strpbrk(line, " \t\n");
		if (end)
			*end = 0;
		snprintf(out, outlen, "%s", line);
		fclose(f);
		return 0;
	}
	fclose(f);
	return -1;
}

static int trace_arm(const char *fn)
{
	char symbol[256];
	char line[288];

	if (trace_lookup(fn, symbol, sizeof symbol) != 0) {
		fprintf(stderr, "FAIL no trace point %s\n", fn);
		return -1;
	}
	snprintf(line, sizeof line, "%s\n", symbol);
	/* O_TRUNC replaces the graph filter. Depth 1 records the function
	 * itself and not the calls it makes, so one long dequeue is one
	 * pair of trace events. */
	if (write_file(TRACE "/tracing_on", "0\n") ||
	    write_file(TRACE "/current_tracer", "nop\n") ||
	    write_file(TRACE "/buffer_size_kb", "16384\n") ||
	    write_file(TRACE "/max_graph_depth", "1\n") ||
	    write_file(TRACE "/set_graph_function", line) ||
	    write_file(TRACE "/options/funcgraph-tail", "1\n") ||
	    write_file(TRACE "/trace", "\n") ||
	    write_file(TRACE "/current_tracer", "function_graph\n") ||
	    write_file(TRACE "/tracing_on", "1\n"))
		die("arm ftrace");
	return 0;
}

static void trace_off(void)
{
	write_file(TRACE "/tracing_on", "0\n");
}

static unsigned trace_overrun(void)
{
	unsigned total = 0;
	int cpu;

	for (cpu = 0; cpu < 8; cpu++) {
		char path[160];
		FILE *f;
		char line[128];

		snprintf(path, sizeof path, TRACE "/per_cpu/cpu%d/stats", cpu);
		f = fopen(path, "r");
		if (!f)
			continue;
		while (fgets(line, sizeof line, f)) {
			unsigned v;

			if (sscanf(line, "overrun: %u", &v) == 1)
				total += v;
		}
		fclose(f);
	}
	return total;
}

static void trace_account(const char *fn, unsigned long long *max_us,
			  unsigned long long *sum_us, unsigned *count)
{
	FILE *f = fopen(TRACE "/trace", "r");
	char line[512];

	*max_us = 0;
	*sum_us = 0;
	*count = 0;
	if (!f)
		die("open trace");
	while (fgets(line, sizeof line, f)) {
		char *unit;
		char *num;
		double v;
		int ms;
		unsigned long long us;

		if (!strstr(line, fn))
			continue;
		unit = strstr(line, " us");
		ms = 0;
		if (!unit) {
			unit = strstr(line, " ms");
			ms = 1;
		}
		if (!unit)
			continue;
		num = unit;
		while (num > line &&
		       (isdigit((unsigned char)num[-1]) || num[-1] == '.'))
			num--;
		v = strtod(num, NULL);
		if (ms)
			v *= 1000.0;
		if (v <= 0)
			continue;
		us = (unsigned long long)(v + 0.5);
		if (us == 0)
			us = 1;
		(*count)++;
		*sum_us += us;
		if (us > *max_us)
			*max_us = us;
	}
	fclose(f);
}

static void qdisc_stats(unsigned *backlog, unsigned *drops, unsigned *flows,
			int *have_flows)
{
	char *text;

	if (capture("/bin/tc -s qdisc show dev tun0", "/tmp/qdisc.txt"))
		die("tc qdisc show");
	text = slurp("/tmp/qdisc.txt");
	if (!text)
		die("read qdisc stats");
	printf("STATS %s", text);
	if (backlog_packets(text, backlog) != 0)
		die("no backlog in qdisc stats");
	if (field_u(text, "dropped ", drops) != 0)
		*drops = 0;
	/* fq_codel prints "flows N" as its configured table size. The number
	 * of flows that actually hold a packet is new_flow_count. */
	if (field_u(text, "new_flow_count ", flows) == 0)
		*have_flows = 1;
	else
		*have_flows = field_u(text, "flows ", flows) == 0;
	free(text);
}

static void run_qdisc_body(const char *name, const char *fn, unsigned flows,
			   unsigned pkts, unsigned handle, int order_check,
			   unsigned min_backlog, unsigned min_flows,
			   const char *mode)
{
	int udp;
	unsigned flow, seq;
	unsigned backlog = 0, drops = 0, nflows = 0;
	int have_flows = 0;
	unsigned long long max_us = 0, sum_us = 0;
	unsigned deq = 0, overrun;
	unsigned sent = flows * pkts;
	struct sample *got = NULL;

	/* The long refill can run on the first dequeue, while the burst is
	 * still being sent, or later while the device ring is drained.
	 * Trace both, or a run misses the stall and records only the cheap
	 * dequeues that follow it. */
	if (!order_check && trace_arm(fn))
		exit(1);
	udp = open_udp();
	fprintf(stderr, "enqueue %s flows=%u packets=%u\n", name, flows, pkts);
	for (seq = 0; seq < pkts; seq++) {
		for (flow = 0; flow < flows; flow++)
			send_one(udp, flow, seq, handle);
	}
	close(udp);
	fprintf(stderr, "enqueued %s\n", name);
	qdisc_stats(&backlog, &drops, &nflows, &have_flows);
	if (drops != 0) {
		fprintf(stderr, "FAIL %s dropped %u while enqueueing\n", name, drops);
		exit(1);
	}
	if (backlog < min_backlog) {
		fprintf(stderr, "FAIL %s backlog %u packets, wanted %u\n",
			name, backlog, min_backlog);
		exit(1);
	}
	if (min_flows && have_flows && nflows < min_flows) {
		fprintf(stderr, "FAIL %s has %u flows, wanted %u\n",
			name, nflows, min_flows);
		exit(1);
	}
	if (order_check && trace_arm(fn))
		exit(1);
	if (order_check) {
		got = calloc(sent, sizeof *got);
		if (!got)
			die("calloc");
	}
	read_packets(sent, got, sent);
	trace_off();
	overrun = trace_overrun();
	trace_account(fn, &max_us, &sum_us, &deq);
	if (overrun) {
		fprintf(stderr, "FAIL trace buffer overrun %u\n", overrun);
		exit(1);
	}
	if (order_check) {
		unsigned *next = calloc(flows, sizeof *next);
		unsigned i, run = 1, longest = 1, reorder = 0;
		uint16_t prev = got[0].flow;

		if (!next)
			die("calloc");
		for (i = 0; i < sent; i++) {
			if (got[i].flow >= flows)
				die("flow id out of range");
			if (got[i].seq != next[got[i].flow])
				reorder++;
			next[got[i].flow] = got[i].seq + 1;
			if (i > 0 && got[i].flow == prev) {
				run++;
				if (run > longest)
					longest = run;
			} else {
				run = 1;
				prev = got[i].flow;
			}
		}
		for (i = 0; i < flows; i++) {
			if (next[i] != pkts)
				die("a flow did not receive every packet");
		}
		printf("RESULT qdisc=%s mode=%s sent=%u recv=%u drops=0 reorder=%u run=%u\n",
		       name, mode, sent, sent, reorder, longest);
		free(next);
		free(got);
		if (reorder)
			die("packets of one flow were reordered");
		if (longest > 8)
			die("one flow kept the queue for too long");
		return;
	}
	printf("RESULT qdisc=%s mode=%s sent=%u recv=%u drops=%u flows=%u backlog=%u max_us=%llu sum_us=%llu dequeues=%u\n",
	       name, mode, sent, sent, drops, have_flows ? nflows : 0, backlog,
	       max_us, sum_us, deq);
	if (deq == 0)
		die("ftrace recorded no dequeue");
}

static void run_qdisc(const char *name, const char *fn, const char *tc_args,
		      int stab, unsigned flows, unsigned pkts, unsigned handle,
		      int order_check, unsigned min_backlog, unsigned min_flows)
{
	char cmd[512];

	drain_ready();
	/* replace refuses a different kind once a root qdisc is installed. */
	shell_ignore("/bin/tc qdisc del dev tun0 root >/tmp/tc-del.txt 2>&1");
	snprintf(cmd, sizeof cmd,
		 "/bin/tc qdisc add dev tun0 root handle 1: %s%s",
		 stab ? "stab mtu 2048 tsize 0 overhead 1048576 " : "",
		 tc_args);
	if (shell(cmd))
		die("install qdisc");
	run_qdisc_body(name, fn, flows, pkts, handle, order_check, min_backlog,
		       min_flows, order_check ? "normal" : "burst");
}

/* DRR reports a class deficit only while that class still holds a packet,
 * and a child that refuses to peek is reported as non-work-conserving.
 * Classify with SO_PRIORITY instead, and check that every packet arrives.
 * The inflated case also records dequeue time: one packet per class fits
 * in the device ring, so the later packets are the ones still queued when
 * tracing starts. */
static void run_drr(int stab, unsigned classes, unsigned pkts, int order_check,
		    unsigned min_backlog)
{
	unsigned i;
	char cmd[512];

	drain_ready();
	shell_ignore("/bin/tc qdisc del dev tun0 root >/tmp/tc-del.txt 2>&1");
	snprintf(cmd, sizeof cmd,
		 "/bin/tc qdisc add dev tun0 root handle 1: %sdrr",
		 stab ? "stab mtu 2048 tsize 0 overhead 1048576 " : "");
	if (shell(cmd))
		die("install drr");
	for (i = 1; i <= classes; i++) {
		/* classid minors are hexadecimal. */
		snprintf(cmd, sizeof cmd,
			 "/bin/tc class add dev tun0 parent 1: classid 1:%x drr quantum 256",
			 i);
		if (shell(cmd))
			die("add drr class");
	}
	run_qdisc_body("drr", "drr_dequeue", classes, pkts, 0x10000, order_check,
		       min_backlog, 0, stab ? "drr" : "normal");
}

int main(void)
{
	unsigned flows = burst_flows();
	unsigned sent = flows * BURST_PKTS;
	unsigned min_backlog = sent > 1500 ? sent - 1500 : sent / 2;
	unsigned min_flows = flows >= 8192 ? 6000 : flows * 3 / 4;

	shell("/bin/tc -V");
	shell("/bin/ip -V");
	open_tun();

	if (want("fq-burst"))
		run_qdisc("fq", "fq_dequeue",
			  "fq limit 20000 flow_limit 100 quantum 256 initial_quantum 256 refill_delay 100s orphan_mask 65535 maxrate 1gbit nopacing",
			  1, flows, BURST_PKTS, 0, 0, min_backlog, min_flows);
	if (want("fq_codel-burst"))
		run_qdisc("fq_codel", "fq_codel_dequeue",
			  "fq_codel limit 20000 flows 8192 quantum 256 target 100s interval 100s memory_limit 256mb",
			  1, flows, BURST_PKTS, 0x10000, 0, min_backlog, min_flows);
	if (want("fq-normal"))
		run_qdisc("fq", "fq_dequeue",
			  "fq limit 20000 flow_limit 100 quantum 256 initial_quantum 256 refill_delay 100s orphan_mask 65535 maxrate 1gbit nopacing",
			  0, NORMAL_FLOWS, NORMAL_PKTS, 0, 1, 0, 0);
	if (want("fq_codel-normal"))
		run_qdisc("fq_codel", "fq_codel_dequeue",
			  "fq_codel limit 20000 flows 1024 quantum 256 target 100s interval 100s memory_limit 32mb",
			  0, NORMAL_FLOWS, NORMAL_PKTS, 0x10000, 1, 0, 0);

	/* Plain DRR keeps per-flow order. The inflated case queues more
	 * packets than the device ring so the deficit refill is traced. */
	if (want("drr")) {
		run_drr(0, 8, 4, 1, 0);
		run_drr(1, 64, 12, 0, 80);
	}

	printf("ok fq-burst\n");
	return 0;
}
