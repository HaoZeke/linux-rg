/*
 * What the guest of ci/net-secret/run.sh sends and reads.
 *
 *   probe icmp ADDRESS TYPE      one request, and the reply within a second
 *   probe tcp NAME 4|6           the first segment of one fixed connection
 *   probe race ROUNDS THREADS    first users of the key of a new namespace
 *   probe drain                  wait until the console has sent everything
 *
 * Exit status: 0 for a result, 1 for no reply or a mismatch, 2 for an error.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <err.h>
#include <errno.h>
#include <linux/if_packet.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <netinet/ip.h>
#include <netinet/ip6.h>
#include <netinet/ip_icmp.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define CLIENT_PORT 40000
#define SERVER_PORT 5000
#define RACE_PORT 7000
/* Offsets of one key differ by the time between two reads of the clock. */
#define SAME_MS 50
#define MAX_THREADS 16
#define MAX_ROUNDS 1000

static uint64_t now_ns(clockid_t id)
{
	struct timespec ts;

	if (clock_gettime(id, &ts))
		err(2, "clock_gettime");
	return ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

static uint32_t now_ms(void)
{
	return now_ns(CLOCK_MONOTONIC) / 1000000;
}

static uint16_t checksum(const void *data, size_t len)
{
	const uint8_t *p = data;
	uint32_t sum = 0;

	for (size_t i = 0; i + 1 < len; i += 2)
		sum += p[i] << 8 | p[i + 1];
	while (sum >> 16)
		sum = (sum & 0xffff) + (sum >> 16);
	return htons(~sum);
}

static int icmp(const char *address, int type)
{
	int want = type == ICMP_TIMESTAMP ? ICMP_TIMESTAMPREPLY : ICMP_ECHOREPLY;
	struct sockaddr_in to = { .sin_family = AF_INET };
	uint64_t deadline = now_ns(CLOCK_MONOTONIC) + 1000000000ull;
	struct {
		struct icmphdr hdr;
		uint32_t times[3];
	} req = { .hdr.type = type, .hdr.un.echo.id = htons(getpid() & 0xffff) };
	int fd = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);

	if (fd < 0)
		err(2, "raw socket");
	if (inet_pton(AF_INET, address, &to.sin_addr) != 1)
		errx(2, "bad address %s", address);
	req.times[0] = htonl(now_ns(CLOCK_REALTIME) / 1000000 % 86400000);
	req.hdr.checksum = checksum(&req, sizeof(req));
	if (sendto(fd, &req, sizeof(req), 0, (void *)&to, sizeof(to)) != sizeof(req))
		err(2, "sendto");
	for (;;) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		uint64_t now = now_ns(CLOCK_MONOTONIC);
		uint8_t buf[256];
		struct icmphdr hdr;
		uint32_t times[3];
		ssize_t len;
		size_t skip;

		if (now >= deadline || poll(&pfd, 1, (deadline - now) / 1000000 + 1) == 0)
			break;
		len = recv(fd, buf, sizeof(buf), 0);
		skip = len > 0 ? (buf[0] & 15) * 4 : 0;
		if (len < (ssize_t)(skip + sizeof(hdr) + sizeof(times)))
			continue;
		memcpy(&hdr, buf + skip, sizeof(hdr));
		memcpy(times, buf + skip + sizeof(hdr), sizeof(times));
		if (hdr.type != want || hdr.un.echo.id != req.hdr.un.echo.id)
			continue;
		if (type == ICMP_TIMESTAMP)
			printf("icmp %s type %d: reply type %d, transmit %u ms UTC, clock here %u ms UTC\n",
			       address, type, hdr.type, ntohl(times[2]),
			       (unsigned int)(now_ns(CLOCK_REALTIME) / 1000000 % 86400000));
		else
			printf("icmp %s type %d: reply type %d\n", address, type, hdr.type);
		return 0;
	}
	printf("icmp %s type %d: no reply\n", address, type);
	return 1;
}

/* Every namespace has the same two addresses on its loopback device. */
static socklen_t fill(struct sockaddr_storage *ss, int family, bool server)
{
	const char *text4 = server ? "10.9.0.2" : "10.9.0.1";
	const char *text6 = server ? "fd00:9::2" : "fd00:9::1";
	uint16_t port = htons(server ? SERVER_PORT : CLIENT_PORT);

	memset(ss, 0, sizeof(*ss));
	ss->ss_family = family;
	if (family == AF_INET) {
		struct sockaddr_in *in = (void *)ss;

		in->sin_port = port;
		inet_pton(AF_INET, text4, &in->sin_addr);
		return sizeof(*in);
	}
	struct sockaddr_in6 *in6 = (void *)ss;

	in6->sin6_port = port;
	inet_pton(AF_INET6, text6, &in6->sin6_addr);
	return sizeof(*in6);
}

static int stream(int family)
{
	struct linger reset = { .l_onoff = 1 };
	int one = 1, fd = socket(family, SOCK_STREAM, 0);

	if (fd < 0)
		err(2, "socket");
	if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) ||
	    setsockopt(fd, SOL_SOCKET, SO_LINGER, &reset, sizeof(reset)))
		err(2, "setsockopt");
	return fd;
}

/* Reads the sequence number and the timestamp of a SYN to SERVER_PORT. */
static bool parse_syn(const uint8_t *p, size_t len, uint32_t *seq, uint32_t *tsval)
{
	size_t skip = p[0] >> 4 == 4 ? (p[0] & 15) * 4 : sizeof(struct ip6_hdr);
	struct tcphdr th;

	if (len < skip + sizeof(th))
		return false;
	memcpy(&th, p + skip, sizeof(th));
	if (!th.syn || th.ack || th.dest != htons(SERVER_PORT) || len < skip + th.doff * 4)
		return false;
	*seq = ntohl(th.seq);
	for (size_t i = skip + sizeof(th); i < skip + th.doff * 4;) {
		if (p[i] == TCPOPT_EOL)
			break;
		if (p[i] == TCPOPT_NOP) {
			i++;
			continue;
		}
		if (p[i] == TCPOPT_TIMESTAMP) {
			memcpy(tsval, p + i + 2, sizeof(*tsval));
			*tsval = ntohl(*tsval);
			return true;
		}
		if (p[i + 1] < 2)
			break;
		i += p[i + 1];
	}
	return false;
}

static int tcp(const char *name, int family)
{
	struct sockaddr_ll ll = {
		.sll_family = AF_PACKET,
		.sll_protocol = htons(ETH_P_ALL),
		.sll_ifindex = if_nametoindex("lo"),
	};
	struct sockaddr_storage client, server;
	socklen_t len = fill(&client, family, false);
	int tap = socket(AF_PACKET, SOCK_DGRAM, htons(ETH_P_ALL));
	int on = 1, listener = stream(family), fd = stream(family);
	uint32_t seq, tsval, ms;

	fill(&server, family, true);
	if (tap < 0 || bind(tap, (void *)&ll, sizeof(ll)) ||
	    setsockopt(tap, SOL_SOCKET, SO_TIMESTAMPNS, &on, sizeof(on)))
		err(2, "packet socket");
	if (bind(listener, (void *)&server, len) || listen(listener, 1))
		err(2, "listen");
	if (bind(fd, (void *)&client, len))
		err(2, "bind");
	ms = now_ms();
	if (connect(fd, (void *)&server, len))
		err(2, "connect");
	for (;;) {
		struct pollfd pfd = { .fd = tap, .events = POLLIN };
		uint8_t buf[256], control[128];
		struct iovec iov = { buf, sizeof(buf) };
		struct msghdr msg = {
			.msg_iov = &iov, .msg_iovlen = 1,
			.msg_control = control, .msg_controllen = sizeof(control),
		};
		struct timespec ts = { 0 };
		uint64_t ns;
		ssize_t got;

		if (poll(&pfd, 1, 1000) != 1)
			errx(2, "no SYN on lo");
		got = recvmsg(tap, &msg, 0);
		if (got <= 0 || !parse_syn(buf, got, &seq, &tsval))
			continue;
		for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c))
			if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SO_TIMESTAMPNS)
				memcpy(&ts, CMSG_DATA(c), sizeof(ts));
		if (!ts.tv_sec)
			errx(2, "the SYN has no time");
		ns = ts.tv_sec * 1000000000ull + ts.tv_nsec;
		/* The kernel adds the time in units of 64 ns to the hash. */
		printf("tcp%d netns %s port %d to %d: SYN seq %u tsval %u, less the clocks: isn_hash %u ts_off %u\n",
		       family == AF_INET ? 4 : 6, name, CLIENT_PORT, SERVER_PORT,
		       seq, tsval, seq - (uint32_t)(ns >> 6), tsval - ms);
		return 0;
	}
}

static bool same(uint32_t a, uint32_t b)
{
	int32_t delta = a - b;

	return delta >= -SAME_MS && delta <= SAME_MS;
}

/* What the kernel adds to its clock for this socket. */
static uint32_t offset_of(int fd)
{
	uint32_t value;
	socklen_t len = sizeof(value);

	if (getsockopt(fd, IPPROTO_TCP, TCP_TIMESTAMP, &value, &len))
		err(2, "TCP_TIMESTAMP");
	return value - now_ms();
}

static void race_connect(int fd)
{
	struct sockaddr_in to = {
		.sin_family = AF_INET,
		.sin_port = htons(RACE_PORT),
		.sin_addr.s_addr = htonl(INADDR_LOOPBACK),
	};

	if (connect(fd, (void *)&to, sizeof(to)))
		err(2, "connect");
}

static int race_socket(int i)
{
	struct sockaddr_in from = {
		.sin_family = AF_INET,
		.sin_port = htons(20000 + i),
		.sin_addr.s_addr = htonl(INADDR_LOOPBACK),
	};
	int fd = stream(AF_INET);

	if (bind(fd, (void *)&from, sizeof(from)))
		err(2, "bind");
	return fd;
}

struct racer {
	pthread_t thread;
	int id;
	uint32_t offset;
};

static int race_ready, race_go;

static void *racer(void *arg)
{
	struct racer *r = arg;
	cpu_set_t cpus;
	int fd = race_socket(r->id);

	CPU_ZERO(&cpus);
	CPU_SET(r->id % sysconf(_SC_NPROCESSORS_ONLN), &cpus);
	if (sched_setaffinity(0, sizeof(cpus), &cpus))
		err(2, "sched_setaffinity");
	__atomic_fetch_add(&race_ready, 1, __ATOMIC_SEQ_CST);
	while (!__atomic_load_n(&race_go, __ATOMIC_ACQUIRE))
		;
	race_connect(fd);
	r->offset = offset_of(fd);
	close(fd);
	return NULL;
}

/* One new namespace. Returns the number of threads whose first connection had
 * another offset than a later one with the same ports.
 */
static uint32_t race_round(int threads, uint32_t *first)
{
	struct sockaddr_in any = { .sin_family = AF_INET, .sin_port = htons(RACE_PORT) };
	struct ifreq lo = { .ifr_name = "lo", .ifr_flags = IFF_UP };
	struct racer racers[MAX_THREADS] = { 0 };
	uint32_t wrong = 0;
	int listener;

	if (unshare(CLONE_NEWNET))
		err(2, "unshare");
	listener = stream(AF_INET);
	if (ioctl(listener, SIOCSIFFLAGS, &lo))
		err(2, "lo");
	if (bind(listener, (void *)&any, sizeof(any)) || listen(listener, 64))
		err(2, "listen");
	for (int i = 0; i < threads; i++) {
		racers[i].id = i;
		if (pthread_create(&racers[i].thread, NULL, racer, &racers[i]))
			errx(2, "pthread_create");
	}
	while (__atomic_load_n(&race_ready, __ATOMIC_SEQ_CST) != threads)
		usleep(100);
	__atomic_store_n(&race_go, 1, __ATOMIC_RELEASE);
	for (int i = 0; i < threads; i++)
		pthread_join(racers[i].thread, NULL);
	for (int i = 0; i < threads; i++) {
		int fd = race_socket(i);

		race_connect(fd);
		if (!same(offset_of(fd), racers[i].offset))
			wrong++;
		close(fd);
	}
	*first = racers[0].offset;
	return wrong;
}

static int race(int rounds, int threads)
{
	/* One more slot, in which the rounds count what went wrong. */
	uint32_t *first = mmap(NULL, (MAX_ROUNDS + 1) * sizeof(*first), PROT_READ | PROT_WRITE,
			       MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	uint32_t *wrong = first + MAX_ROUNDS;
	int distinct = 0;

	if (first == MAP_FAILED)
		err(2, "mmap");
	if (rounds < 1 || rounds > MAX_ROUNDS || threads < 1 || threads > MAX_THREADS)
		errx(2, "at most %d rounds and %d threads", MAX_ROUNDS, MAX_THREADS);
	for (int i = 0; i < rounds; i++) {
		int status;
		pid_t pid = fork();

		if (pid < 0)
			err(2, "fork");
		if (!pid) {
			*wrong += race_round(threads, &first[i]);
			_exit(0);
		}
		if (waitpid(pid, &status, 0) != pid || status)
			errx(2, "round %d failed", i);
	}
	for (int i = 0; i < rounds; i++) {
		int j = 0;

		while (j < i && !same(first[i], first[j]))
			j++;
		distinct += j == i;
	}
	printf("race: %d new namespaces, %d threads at once in each: %d distinct offsets, %u connections with another key\n",
	       rounds, threads, distinct, *wrong);
	return *wrong ? 1 : 0;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc == 4 && !strcmp(argv[1], "icmp"))
		return icmp(argv[2], atoi(argv[3]));
	if (argc == 4 && !strcmp(argv[1], "tcp"))
		return tcp(argv[2], atoi(argv[3]) == 6 ? AF_INET6 : AF_INET);
	if (argc == 4 && !strcmp(argv[1], "race"))
		return race(atoi(argv[2]), atoi(argv[3]));
	if (argc == 2 && !strcmp(argv[1], "drain")) {
		if (tcdrain(STDOUT_FILENO))
			err(2, "tcdrain");
		return 0;
	}
	errx(2, "usage: probe icmp ADDRESS TYPE | tcp NAME 4|6 | race ROUNDS THREADS | drain");
}
