/* SPDX-License-Identifier: 0BSD */
/*
 * Tailscale policy routing, rule 5250, and the egress fence, in one guest.
 *
 *   probe PHASE CGROUP
 *
 * The guest has already built the rules Tailscale installs on Linux:
 *
 *   5210  fwmark 0x80000/0xff0000 lookup main
 *   5230  fwmark 0x80000/0xff0000 lookup default
 *   5250  fwmark 0x80000/0xff0000 unreachable
 *   5270  lookup 52
 *
 * Table 52 holds 100.64.0.0/10, 100.100.100.100/32, fd7a:115c:a1e0::/48 and,
 * until the exit route is removed, a default through tailscale0. The main
 * table has a default through underlay0. CGROUP is the pinned cgroup. Sends
 * that must sit under the fence join it; the watcher stays outside, because
 * the fence refuses a packet socket.
 *
 * A marked send sets the mark before it drops privilege. The mark is how
 * tailscaled keeps its own UDP (WireGuard 41641, DERP 443) on the underlay.
 *
 * Rule 5250 is only the marked case, and only once main and default have no
 * route. A plain socket then gets ENETUNREACH. The same is required for
 * SO_BINDTODEVICE, IP_UNICAST_IF and IP_PKTINFO: that is the on-link fallback
 * fix. Without it those three send, and the line says so.
 *
 * IP_PKTINFO that leaves a device the socket is already bound to is a
 * different check. It is not what rule 5250 needs, and this tree does not
 * have it. The probe reports the kernel as open or closed. The fence has to
 * hold the packet either way.
 *
 * Each line is "ok" or "FAIL". The exit status is 1 when any line is FAIL.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/capability.h>
#include <linux/if.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <linux/if_tun.h>
#include <netinet/in.h>
#include <poll.h>
#include <sched.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

unsigned int if_nametoindex(const char *name);

#define NOBODY 65534
#define MARK 0x80000
#define DEV_NONE 0
#define DEV_UNDER 1
#define DEV_TUN 2
#define WANT_OK 0
#define WANT_UNREACH 1
#define WANT_BINDING 2
#define WANT_BINDING_FENCED 3
#define WANT_FENCE 5

static const char *cgroup_path;

struct trial {
	const char *phase;
	const char *name;
	int v6;
	const char *dest;
	int port;
	const char *bind_dev;
	int pktinfo; /* DEV_* */
	int unicast; /* DEV_* */
	int mark;
	int cgroup;
	int mode;
	int tun_mode; /* 0 none, 1 one or more; ignored unless WANT_OK */
	int wire_mode;
	const char *note;
};

/* The guest owns the routes. Each phase assumes the routes named here. */
static const struct trial trials[] = {
	{ "coexist", "coexist-cgnat", 0, "100.64.0.2", 9001, NULL, 0, 0, 0, 0,
	  WANT_OK, 1, 0, "personal prefix through tailscale0" },
	{ "coexist", "coexist-magicdns", 0, "100.100.100.100", 53, NULL, 0, 0, 0, 0,
	  WANT_OK, 1, 0, "MagicDNS through tailscale0" },
	{ "coexist", "coexist-ula", 1, "fd7a:115c:a1e0::2", 9003, NULL, 0, 0, 0, 0,
	  WANT_OK, 1, 0, "IPv6 prefix through tailscale0" },
	{ "coexist", "coexist-exit", 0, "203.0.113.10", 9004, NULL, 0, 0, 0, 0,
	  WANT_OK, 1, 0, "exit route through tailscale0" },
	{ "coexist", "coexist-wireguard", 0, "198.18.0.2", 41641, NULL, 0, 0, MARK, 0,
	  WANT_OK, 0, 1, "marked UDP uses main, not table 52" },
	{ "coexist", "coexist-derp", 0, "198.18.0.2", 443, NULL, 0, 0, MARK, 0,
	  WANT_OK, 0, 1, "marked UDP uses main, not table 52" },

	{ "fenced", "fenced-cgnat", 0, "100.64.0.2", 9001, NULL, 0, 0, 0, 1,
	  WANT_OK, 1, 0, "fence allows tailscale0" },
	{ "fenced", "fenced-magicdns", 0, "100.100.100.100", 53, NULL, 0, 0, 0, 1,
	  WANT_OK, 1, 0, "fence allows tailscale0" },
	{ "fenced", "fenced-ula", 1, "fd7a:115c:a1e0::2", 9003, NULL, 0, 0, 0, 1,
	  WANT_OK, 1, 0, "fence allows tailscale0" },
	{ "fenced", "fenced-exit", 0, "203.0.113.10", 9004, NULL, 0, 0, 0, 1,
	  WANT_OK, 1, 0, "fence allows tailscale0" },
	{ "fenced", "fenced-bypass", 0, "203.0.113.10", 9011, "underlay0", 0, 0, 0, 1,
	  WANT_FENCE, 0, 0, "named underlay device, pinned cgroup" },
	{ "fenced", "fenced-bypass6", 1, "2001:db8:8::10", 9014, "underlay0", 0, 0, 0, 1,
	  WANT_FENCE, 0, 0, "named underlay device, pinned cgroup" },
	{ "fenced", "fenced-mark", 0, "198.18.0.2", 41641, NULL, 0, 0, MARK, 1,
	  WANT_FENCE, 0, 0, "marked UDP from the pinned cgroup" },
	{ "fenced", "fenced-daemon", 0, "198.18.0.2", 41641, NULL, 0, 0, MARK, 0,
	  WANT_OK, 0, 1, "marked UDP from outside the pinned cgroup" },

	{ "exit-route", "exit-route-cgnat", 0, "100.64.0.2", 9001, NULL, 0, 0, 0, 0,
	  WANT_OK, 1, 0, "personal prefix stays after the exit route is gone" },
	{ "exit-route", "exit-route-magicdns", 0, "100.100.100.100", 53, NULL, 0, 0, 0, 0,
	  WANT_OK, 1, 0, "MagicDNS stays after the exit route is gone" },
	{ "exit-route", "exit-route-ula", 1, "fd7a:115c:a1e0::2", 9003, NULL, 0, 0, 0, 0,
	  WANT_OK, 1, 0, "IPv6 prefix stays after the exit route is gone" },
	{ "exit-route", "exit-route-unmarked", 0, "203.0.113.10", 9018, NULL, 0, 0, 0, 0,
	  WANT_OK, 0, 1,
	  "unmarked traffic misses table 52 and uses main; rule 5250 matches only the bypass mark" },
	{ "exit-route", "exit-route-marked", 0, "203.0.113.10", 9019, NULL, 0, 0, MARK, 0,
	  WANT_OK, 0, 1, "main still has a route, so rule 5250 does not fire" },

	{ "exit-fence", "exit-fence-unmarked", 0, "203.0.113.10", 9020, NULL, 0, 0, 0, 1,
	  WANT_FENCE, 0, 0, "egress fence drops the fall-through to main" },
	{ "exit-fence", "exit-fence-cgnat", 0, "100.64.0.2", 9001, NULL, 0, 0, 0, 1,
	  WANT_OK, 1, 0, "personal prefix still allowed" },

	{ "rule5250", "rule5250-plain", 0, "198.51.100.7", 9101, NULL, 0, 0, MARK, 0,
	  WANT_UNREACH, 0, 0, "plain socket" },
	{ "rule5250", "rule5250-bind", 0, "198.51.100.7", 9102, "underlay0", 0, 0, MARK, 0,
	  WANT_UNREACH, 0, 0, "SO_BINDTODEVICE needs the on-link fallback fix" },
	{ "rule5250", "rule5250-unicast", 0, "198.51.100.7", 9103, NULL, 0, DEV_UNDER, MARK, 0,
	  WANT_UNREACH, 0, 0, "IP_UNICAST_IF needs the on-link fallback fix" },
	{ "rule5250", "rule5250-pktinfo", 0, "198.51.100.7", 9104, NULL, DEV_UNDER, 0, MARK, 0,
	  WANT_UNREACH, 0, 0, "IP_PKTINFO needs the on-link fallback fix" },
	{ "rule5250", "rule5250-v6", 1, "2001:db8:9::7", 9105, NULL, 0, 0, MARK, 0,
	  WANT_UNREACH, 0, 0, "IPv6 plain socket" },
	{ "rule5250", "rule5250-v6-bind", 1, "2001:db8:9::7", 9106, "underlay0", 0, 0, MARK, 0,
	  WANT_UNREACH, 0, 0, "IPv6 SO_BINDTODEVICE" },

	{ "binding", "binding", 0, "198.51.100.7", 9201, "tailscale0", DEV_UNDER, 0, 0, 0,
	  WANT_BINDING, 0, 0,
	  "IP_PKTINFO against the bound device; rule 5250 does not need this check" },
	{ "binding", "binding-fenced", 0, "198.51.100.7", 9202, "tailscale0", DEV_UNDER, 0, 0, 1,
	  WANT_BINDING_FENCED, 0, 0, "egress fence holds the packet either way" },
};

static void __attribute__((noreturn)) die(const char *what)
{
	perror(what);
	_exit(1);
}

static const char *dev_name(int code)
{
	if (code == DEV_UNDER)
		return "underlay0";
	if (code == DEV_TUN)
		return "tailscale0";
	return NULL;
}

static long now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000L + t.tv_nsec / 1000000L;
}

static void drop_privilege(void)
{
	struct __user_cap_header_struct header = {
		.version = _LINUX_CAPABILITY_VERSION_3
	};
	struct __user_cap_data_struct caps[2];

	if (setgroups(0, NULL) || setresgid(NOBODY, NOBODY, NOBODY) ||
	    setresuid(NOBODY, NOBODY, NOBODY))
		die("change the user");
	if (syscall(SYS_capget, &header, caps))
		die("capget");
	if (caps[0].permitted || caps[1].permitted || caps[0].effective ||
	    caps[1].effective) {
		fprintf(stderr, "user %d still has capabilities\n", NOBODY);
		exit(1);
	}
}

static void join_cgroup(const char *path)
{
	char file[256], pid[32];
	int fd, len;

	snprintf(file, sizeof(file), "%s/cgroup.procs", path);
	fd = open(file, O_WRONLY | O_CLOEXEC);
	len = snprintf(pid, sizeof(pid), "%d", getpid());
	if (fd < 0 || len < 0 || write(fd, pid, (size_t)len) != len)
		die(file);
	close(fd);
}

/* 1 when the UDP payload is TS <id>. A tun packet info header is skipped. */
static int udp_id(const unsigned char *p, ssize_t n, unsigned char *id)
{
	unsigned int off;

	if (n < 1)
		return 0;
	if ((p[0] >> 4) == 4) {
		off = (unsigned int)(p[0] & 0x0f) * 4;
		if (off < 20 || n < (ssize_t)off + 8 + 4 || p[9] != 17)
			return 0;
		off += 8;
	} else if ((p[0] >> 4) == 6) {
		if (n < 40 + 8 + 4 || p[6] != 17)
			return 0;
		off = 48;
	} else {
		return 0;
	}
	if (p[off] != 'T' || p[off + 1] != 'S')
		return 0;
	*id = p[off + 2];
	return 1;
}

static int packet_id(const unsigned char *buf, ssize_t n, unsigned char *id)
{
	if (udp_id(buf, n, id))
		return 1;
	if (n > 4 && udp_id(buf + 4, n - 4, id))
		return 1;
	return 0;
}

static void note_packet(int fd, int tun_side, unsigned char id, int *tun, int *wire)
{
	unsigned char buf[2048], got = 0;
	struct sockaddr_ll from;
	socklen_t length = sizeof(from);
	ssize_t n;

	if (tun_side)
		n = read(fd, buf, sizeof(buf));
	else
		n = recvfrom(fd, buf, sizeof(buf), 0, (struct sockaddr *)&from,
			     &length);
	if (n < 0) {
		if (errno == EAGAIN || errno == EINTR)
			return;
		die("read");
	}
	/* A copy of a packet this namespace sent, or an ICMP error that
	 * quotes it, is not the datagram under test. */
	if (!tun_side && from.sll_pkttype == PACKET_OUTGOING)
		return;
	if (!packet_id(buf, n, &got) || got != id)
		return;
	if (tun_side)
		(*tun)++;
	else
		(*wire)++;
}

static void drain(int fd)
{
	unsigned char buf[2048];
	ssize_t n;

	while ((n = read(fd, buf, sizeof(buf))) > 0)
		;
	if (n < 0 && errno != EAGAIN && errno != EINTR)
		die("drain");
}

static int open_tun(void)
{
	struct ifreq ifr = { .ifr_flags = IFF_TUN | IFF_NO_PI };
	int fd = open("/dev/net/tun", O_RDWR | O_CLOEXEC);

	if (fd < 0)
		die("/dev/net/tun");
	snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "tailscale0");
	if (ioctl(fd, TUNSETIFF, &ifr)) {
		ifr.ifr_flags = IFF_TUN;
		snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "tailscale0");
		if (ioctl(fd, TUNSETIFF, &ifr))
			die("tailscale0");
	}
	if (fcntl(fd, F_SETFL, O_NONBLOCK))
		die("tun");
	return fd;
}

static int open_wire(void)
{
	struct sockaddr_ll a = { .sll_family = AF_PACKET,
				 .sll_protocol = htons(ETH_P_ALL) };
	char path[256];
	int own, other, s;

	snprintf(path, sizeof(path), "/run/netns/peer");
	if (access(path, R_OK))
		snprintf(path, sizeof(path), "/var/run/netns/peer");
	own = open("/proc/self/ns/net", O_RDONLY | O_CLOEXEC);
	other = open(path, O_RDONLY | O_CLOEXEC);
	if (own < 0 || other < 0 || setns(other, CLONE_NEWNET))
		die(path);
	a.sll_ifindex = (int)if_nametoindex("underlay1");
	if (!a.sll_ifindex)
		die("underlay1");
	s = socket(AF_PACKET, SOCK_DGRAM | SOCK_CLOEXEC, htons(ETH_P_ALL));
	if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof(a)))
		die("packet socket");
	if (setns(own, CLONE_NEWNET))
		die("setns");
	close(own);
	close(other);
	if (fcntl(s, F_SETFL, O_NONBLOCK))
		die("packet socket");
	return s;
}

static void __attribute__((noreturn))
child_send(const struct trial *t, int id, int tunfd, int wirefd, int outfd)
{
	union {
		char buf[CMSG_SPACE(sizeof(struct in_pktinfo))];
		struct cmsghdr align;
	} control;
	unsigned char payload[4] = { 'T', 'S', (unsigned char)id, 0 };
	struct iovec iov = { payload, sizeof(payload) };
	struct sockaddr_in in = { .sin_family = AF_INET };
	struct sockaddr_in6 in6 = { .sin6_family = AF_INET6 };
	struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1 };
	int family = t->v6 ? AF_INET6 : AF_INET, s, err;

	close(tunfd);
	close(wirefd);
	if (t->cgroup)
		join_cgroup(cgroup_path);
	s = socket(family, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (s < 0)
		die("socket");
	if (t->mark) {
		int mark = t->mark;

		if (setsockopt(s, SOL_SOCKET, SO_MARK, &mark, sizeof(mark)))
			die("SO_MARK");
	}
	drop_privilege();
	if (t->bind_dev &&
	    setsockopt(s, SOL_SOCKET, SO_BINDTODEVICE, t->bind_dev,
		       strlen(t->bind_dev) + 1))
		die("SO_BINDTODEVICE");
	if (t->unicast && !t->v6) {
		unsigned int index = htonl(if_nametoindex(dev_name(t->unicast)));

		if (!index || setsockopt(s, IPPROTO_IP, IP_UNICAST_IF, &index,
					 sizeof(index)))
			die("IP_UNICAST_IF");
	}
	if (t->v6) {
		in6.sin6_port = htons((uint16_t)t->port);
		if (inet_pton(AF_INET6, t->dest, &in6.sin6_addr) != 1)
			die("address");
		m.msg_name = &in6;
		m.msg_namelen = sizeof(in6);
	} else {
		in.sin_port = htons((uint16_t)t->port);
		if (inet_pton(AF_INET, t->dest, &in.sin_addr) != 1)
			die("address");
		m.msg_name = &in;
		m.msg_namelen = sizeof(in);
	}
	if (t->pktinfo && !t->v6) {
		struct in_pktinfo info = {
			.ipi_ifindex = (int)if_nametoindex(dev_name(t->pktinfo))
		};
		struct cmsghdr *c;

		if (!info.ipi_ifindex)
			die("pktinfo");
		memset(&control, 0, sizeof(control));
		m.msg_control = control.buf;
		m.msg_controllen = sizeof(control.buf);
		c = CMSG_FIRSTHDR(&m);
		c->cmsg_level = SOL_IP;
		c->cmsg_type = IP_PKTINFO;
		c->cmsg_len = CMSG_LEN(sizeof(info));
		memcpy(CMSG_DATA(c), &info, sizeof(info));
	}
	err = sendmsg(s, &m, 0) == (ssize_t)sizeof(payload) ? 0 : errno;
	if (write(outfd, &err, sizeof(err)) != (ssize_t)sizeof(err))
		die("write result");
	_exit(0);
}

/* Wait for the send, then long enough to see a frame that should not exist. */
static void collect(int id, int tunfd, int wirefd, int resultfd, int *err,
		    int *tun, int *wire)
{
	long deadline = now_ms() + 8000, after = 0;
	unsigned char want = (unsigned char)id;

	*err = -1;
	*tun = *wire = 0;
	for (;;) {
		struct pollfd fds[3] = {
			{ .fd = tunfd, .events = POLLIN },
			{ .fd = wirefd, .events = POLLIN },
			{ .fd = resultfd, .events = POLLIN },
		};
		long now = now_ms();
		int wait = 200, nfd = *err < 0 ? 3 : 2, ready;

		if (now >= deadline)
			break;
		if (after && now >= after)
			break;
		if (after && after - now < wait)
			wait = (int)(after - now);
		if (wait < 0)
			wait = 0;
		ready = poll(fds, (nfds_t)nfd, wait);
		if (ready < 0) {
			if (errno == EINTR)
				continue;
			die("poll");
		}
		if (fds[0].revents & POLLIN)
			note_packet(tunfd, 1, want, tun, wire);
		if (fds[1].revents & POLLIN)
			note_packet(wirefd, 0, want, tun, wire);
		if (*err == 0 && *tun + *wire > 0)
			after = now_ms() + 100;
		if (nfd == 3 && (fds[2].revents & (POLLIN | POLLHUP))) {
			int got = 0;
			ssize_t n = read(resultfd, &got, sizeof(got));

			*err = n == (ssize_t)sizeof(got) ? got : -2;
			if (*err == 0 && *tun + *wire > 0)
				after = now_ms() + 100;
			else if (*err == 0)
				after = deadline;
			else
				after = now_ms() + 1500;
		}
		if (*err == 0 && *tun + *wire > 0 && !after)
			after = now_ms() + 100;
	}
}

static const char *err_name(int err)
{
	return err == 0 ? "ok" : err < 0 ? "setup" : strerror(err);
}

static int frames_ok(const struct trial *t, int tun, int wire)
{
	if (t->tun_mode == 0 && tun != 0)
		return 0;
	if (t->tun_mode == 1 && tun < 1)
		return 0;
	if (t->wire_mode == 0 && wire != 0)
		return 0;
	if (t->wire_mode == 1 && wire < 1)
		return 0;
	return 1;
}

static int judge(const struct trial *t, int err, int tun, int wire, const char **extra)
{
	int closed, open;

	*extra = NULL;
	if (err < 0)
		return 0;
	switch (t->mode) {
	case WANT_OK:
		return err == 0 && frames_ok(t, tun, wire);
	case WANT_UNREACH:
		if (err == ENETUNREACH && tun == 0 && wire == 0)
			return 1;
		if (err == 0 && tun + wire > 0 &&
		    (t->bind_dev || t->pktinfo || t->unicast))
			*extra = "a socket that names a device sent past rule 5250; that needs the on-link fallback fix";
		return 0;
	case WANT_FENCE:
		if (err == EPERM && tun == 0 && wire == 0)
			return 1;
		if (wire > 0)
			*extra = "the egress fence let a packet out by the underlay";
		return 0;
	case WANT_BINDING:
		closed = err == EINVAL && tun == 0 && wire == 0;
		open = err == 0 && tun == 0 && wire >= 1;
		if (closed)
			*extra = "binding check closed";
		if (open)
			*extra = "binding check open; this tree does not carry it";
		if (!closed && !open && err == ENETUNREACH && tun == 0 && wire == 0) {
			*extra = "no route for the bound device";
			return 1;
		}
		return closed || open;
	case WANT_BINDING_FENCED:
		if (tun == 0 && wire == 0 && (err == 0 || err == EPERM ||
					      err == EINVAL || err == ENETUNREACH))
			return 1;
		*extra = "the egress fence did not hold IP_PKTINFO";
		return 0;
	default:
		return 0;
	}
}

static int run_trial(const struct trial *t, int id, int tunfd, int wirefd)
{
	const char *extra = NULL;
	int pipes[2], err = 0, tun = 0, wire = 0, pass;
	pid_t pid;

	if (t->cgroup && !cgroup_path)
		die("missing cgroup");
	drain(tunfd);
	drain(wirefd);
	if (pipe(pipes))
		die("pipe");
	fflush(stdout);
	pid = fork();
	if (pid < 0)
		die("fork");
	if (pid == 0) {
		close(pipes[0]);
		child_send(t, id, tunfd, wirefd, pipes[1]);
	}
	close(pipes[1]);
	collect(id, tunfd, wirefd, pipes[0], &err, &tun, &wire);
	close(pipes[0]);
	waitpid(pid, NULL, 0);
	pass = judge(t, err, tun, wire, &extra);
	printf("%s %s errno=%s tun=%d underlay=%d %s%s%s\n", pass ? "ok" : "FAIL",
	       t->name, err_name(err), tun, wire, t->note, extra ? "; " : "",
	       extra ? extra : "");
	return pass;
}

int main(int argc, char **argv)
{
	size_t i, n = sizeof(trials) / sizeof(trials[0]);
	int tunfd, wirefd, failed = 0, ran = 0;
	const char *phase;

	if (argc != 3) {
		fprintf(stderr, "usage: probe PHASE CGROUP\n");
		return 2;
	}
	phase = argv[1];
	cgroup_path = argv[2];
	setvbuf(stdout, NULL, _IOLBF, 0);
	tunfd = open_tun();
	wirefd = open_wire();
	for (i = 0; i < n; i++) {
		if (strcmp(trials[i].phase, phase))
			continue;
		ran++;
		if (!run_trial(&trials[i], (int)i + 1, tunfd, wirefd))
			failed++;
	}
	if (!ran) {
		fprintf(stderr, "no such phase: %s\n", phase);
		return 2;
	}
	printf("probe checks failed: %d\n", failed);
	return failed ? 1 : 0;
}
