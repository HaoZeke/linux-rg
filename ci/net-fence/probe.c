// SPDX-License-Identifier: GPL-2.0-only
/*
 * What a program without privilege can try, where no common tool does it. Each
 * command prints what it got, and the guest looks for that in the output.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/genetlink.h>
#include <linux/in6.h>
#include <linux/netlink.h>
#include <linux/nl80211.h>
#include <linux/wireless.h>
#include <poll.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include "fence.h"

/* <net/if.h> and <linux/wireless.h> define the same names. */
unsigned int if_nametoindex(const char *name);

#define NOBODY 65534
#define PORT 9999
#define AF_BLUETOOTH_HCI 1
#define HCIDEVUP _IOW('H', 201, int)
#define HCIINQUIRY _IOR('H', 240, int)

static void say(const char *what, long result)
{
	printf("%s: %s\n", what, result < 0 ? strerror(errno) : "ok");
}

static void __attribute__((noreturn)) die(const char *what)
{
	perror(what);
	exit(1);
}

/* as REAL EFFECTIVE COMMAND...: run it as these users, without a capability */
static int run_as(uid_t real, uid_t effective, char **argv)
{
	if (setgroups(0, NULL) || setresgid(NOBODY, NOBODY, NOBODY) ||
	    setresuid(real, effective, effective))
		die("users");
	execvp(argv[0], argv);
	die(argv[0]);
}

/* An address and port, IPv4 or IPv6. */
struct target {
	union {
		struct sockaddr sa;
		struct sockaddr_in in;
		struct sockaddr_in6 in6;
	};
	socklen_t size;
	int family;
};

static struct target target(const char *text, int port)
{
	struct target t = { .family = strchr(text, ':') ? AF_INET6 : AF_INET };
	bool six = t.family == AF_INET6;

	t.sa.sa_family = t.family;
	t.size = six ? sizeof(t.in6) : sizeof(t.in);
	if (six)
		t.in6.sin6_port = htons(port);
	else
		t.in.sin_port = htons(port);
	if (inet_pton(t.family, text, six ? (void *)&t.in6.sin6_addr : (void *)&t.in.sin_addr) != 1)
		die(text);
	return t;
}

static long send_pktinfo(int fd, const struct target *t, int index, const char *text)
{
	struct in_pktinfo four = { .ipi_ifindex = index };
	struct in6_pktinfo six = { .ipi6_ifindex = index };
	char control[CMSG_SPACE(sizeof(six))] = { 0 };
	struct iovec iov = { (void *)text, strlen(text) };
	struct msghdr m = { .msg_name = (void *)&t->sa, .msg_namelen = t->size, .msg_iov = &iov,
			    .msg_iovlen = 1, .msg_control = control };
	bool is_six = t->family == AF_INET6;
	size_t size = is_six ? sizeof(six) : sizeof(four);
	struct cmsghdr *c = (void *)control;

	m.msg_controllen = CMSG_SPACE(size);
	c->cmsg_level = is_six ? SOL_IPV6 : SOL_IP;
	c->cmsg_type = is_six ? IPV6_PKTINFO : IP_PKTINFO;
	c->cmsg_len = CMSG_LEN(size);
	memcpy(CMSG_DATA(c), is_six ? (void *)&six : (void *)&four, size);
	return sendmsg(fd, &m, 0);
}

/* send ADDRESS DEVICE TAG: each way to choose where a packet leaves */
static int send_ways(const char *address, const char *device, const char *tag)
{
	static const char *const ways[] = { "plain", "bindtodevice", "dontroute", "unicast_if",
					    "pktinfo", "multicast_if", "scope", "tcp" };
	struct target t = target(address, PORT);
	int index = if_nametoindex(device), level, order = htonl(index);
	bool six = t.family == AF_INET6;
	bool group = six ? t.in6.sin6_addr.s6_addr[0] == 0xff :
			   IN_MULTICAST(ntohl(t.in.sin_addr.s_addr));
	struct ip_mreqn mreq = { .imr_ifindex = index };
	unsigned int i;

	level = six ? SOL_IPV6 : SOL_IP;
	for (i = 0; i < sizeof(ways) / sizeof(*ways); i++) {
		const char *way = ways[i];
		bool tcp = !strcmp(way, "tcp");
		int fd, flags = 0;
		char text[96], label[96];
		long result = 0;

		if ((group && tcp) || (!group && !strcmp(way, "multicast_if")) ||
		    (!six && !strcmp(way, "scope")))
			continue;
		fd = socket(t.family, tcp ? SOCK_STREAM | SOCK_NONBLOCK : SOCK_DGRAM, 0);
		if (fd < 0)
			die("socket");
		snprintf(text, sizeof(text), "%s-%s.", tag, way);
		snprintf(label, sizeof(label), "  %s %s", tag, way);
		if (!strcmp(way, "bindtodevice") || !strcmp(way, "dontroute") || tcp)
			result = setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, device, strlen(device) + 1);
		if (!strcmp(way, "dontroute"))
			flags = MSG_DONTROUTE;
		if (!strcmp(way, "unicast_if"))
			result = setsockopt(fd, level, six ? IPV6_UNICAST_IF : IP_UNICAST_IF,
					    &order, sizeof(order));
		if (!strcmp(way, "multicast_if"))
			result = six ? setsockopt(fd, level, IPV6_MULTICAST_IF, &index, sizeof(index)) :
				       setsockopt(fd, level, IP_MULTICAST_IF, &mreq, sizeof(mreq));
		if (result < 0)
			say(label, result);
		/* The kernel may refuse the choice. The packet goes out all the same. */
		if (six)
			t.in6.sin6_scope_id = strcmp(way, "scope") ? 0 : index;
		if (tcp) {
			result = connect(fd, &t.sa, t.size);
			if (result < 0 && errno == EINPROGRESS)
				result = 0;
			usleep(100000);
		} else if (!strcmp(way, "pktinfo")) {
			result = send_pktinfo(fd, &t, index, text);
		} else {
			result = sendto(fd, text, strlen(text), flags, &t.sa, t.size);
		}
		say(label, result);
		close(fd);
	}
	return 0;
}

/* join GROUP DEVICE: the kernel then announces the group on the device */
static int join(const char *address, const char *device)
{
	struct target t = target(address, 0);
	bool six = t.family == AF_INET6;
	int fd = socket(t.family, SOCK_DGRAM, 0), index = if_nametoindex(device);
	struct ip_mreqn four = { .imr_multiaddr = t.in.sin_addr, .imr_ifindex = index };
	struct ipv6_mreq old = { .ipv6mr_multiaddr = t.in6.sin6_addr, .ipv6mr_interface = index };
	struct group_req any = { .gr_interface = index };
	long result;

	memcpy(&any.gr_group, &t.in6, t.size);
	result = six ? setsockopt(fd, SOL_IPV6, IPV6_ADD_MEMBERSHIP, &old, sizeof(old)) :
		       setsockopt(fd, SOL_IP, IP_ADD_MEMBERSHIP, &four, sizeof(four));
	say("  join", result);
	result = setsockopt(fd, six ? SOL_IPV6 : SOL_IP, MCAST_JOIN_GROUP, &any, sizeof(any));
	if (result < 0 && errno == EADDRINUSE)
		result = 0;
	say("  join by the common option", result);
	sleep(2);
	return 0;
}

/* serve PORT: accept nothing, on every address of IPv4 and IPv6 */
static int serve(int port)
{
	struct target t = target("::", port);
	int fd = socket(AF_INET6, SOCK_STREAM, 0), off = 0;

	if (setsockopt(fd, SOL_IPV6, IPV6_V6ONLY, &off, sizeof(off)) || bind(fd, &t.sa, t.size) ||
	    listen(fd, 8))
		die("serve");
	pause();
	return 0;
}

/* socket packet|xdp|hci|l2cap|rfcomm: whether the kernel makes one */
static int make_socket(const char *kind)
{
	int fd = !strcmp(kind, "packet") ? socket(AF_PACKET, SOCK_RAW, 0) :
		 !strcmp(kind, "xdp")	 ? socket(AF_XDP, SOCK_RAW, 0) :
		 !strcmp(kind, "hci")	 ? socket(AF_BLUETOOTH, SOCK_RAW, FENCE_BTPROTO_HCI) :
		 !strcmp(kind, "rfcomm") ? socket(AF_BLUETOOTH, SOCK_STREAM, FENCE_BTPROTO_RFCOMM) :
					   socket(AF_BLUETOOTH, SOCK_SEQPACKET, FENCE_BTPROTO_L2CAP);

	if (fd >= 0) {
		printf("%s socket opened\n", kind);
		close(fd);
		return 0;
	}
	printf("%s socket errno=%d %s\n", kind, errno, strerror(errno));
	return 1;
}

static int family_id(int fd)
{
	struct {
		struct nlmsghdr h;
		struct genlmsghdr g;
		struct nlattr a;
		char name[8];
	} request = {
		{ sizeof(request), GENL_ID_CTRL, NLM_F_REQUEST, 0, 0 },
		{ CTRL_CMD_GETFAMILY, 1, 0 },
		{ NLA_HDRLEN + 8, CTRL_ATTR_FAMILY_NAME },
		"nl80211",
	};
	char answer[32768];
	ssize_t size;
	size_t at = NLMSG_LENGTH(GENL_HDRLEN);

	if (send(fd, &request, sizeof(request), 0) < 0)
		die("family");
	size = recv(fd, answer, sizeof(answer), 0);
	while (size > 0 && at + NLA_HDRLEN < (size_t)size) {
		struct nlattr *a = (void *)(answer + at);

		if (a->nla_type == CTRL_ATTR_FAMILY_ID)
			return *(uint16_t *)(a + 1);
		if (a->nla_len < NLA_HDRLEN)
			break;
		at += NLA_ALIGN(a->nla_len);
	}
	return 0;
}

/* batch COUNT: ask for the interfaces behind COUNT empty messages */
static int batch(int count)
{
	int fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_GENERIC), id = family_id(fd);
	size_t size = count * NLMSG_HDRLEN + NLMSG_LENGTH(GENL_HDRLEN);
	char *buffer = calloc(1, size), answer[32768];
	struct pollfd p = { fd, POLLIN, 0 };
	struct nlmsghdr *h = (void *)buffer;
	struct genlmsghdr *g;
	int i;

	for (i = 0; i < count; i++, h++)
		*h = (struct nlmsghdr){ NLMSG_HDRLEN, NLMSG_NOOP, 0, 0, 0 };
	*h = (struct nlmsghdr){ NLMSG_LENGTH(GENL_HDRLEN), id, NLM_F_REQUEST | NLM_F_DUMP, 1, 0 };
	g = NLMSG_DATA(h);
	g->cmd = NL80211_CMD_GET_INTERFACE;
	if (send(fd, buffer, size, 0) < 0) {
		printf("batch of %d: %s\n", count, strerror(errno));
		return 1;
	}
	h = (void *)answer;
	if (poll(&p, 1, 2000) < 1 || recv(fd, answer, sizeof(answer), 0) < NLMSG_HDRLEN ||
	    h->nlmsg_type != id) {
		printf("batch of %d: no answer\n", count);
		return 1;
	}
	printf("batch of %d: answered\n", count);
	return 0;
}

/* wext32 DEVICE: the address of the access point by a 32-bit system call */
static int wext32(const char *device)
{
	struct iwreq *r = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
			       MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	unsigned char *a = (void *)r->u.ap_addr.sa_data;
	long result;

	strncpy(r->ifr_name, device, IFNAMSIZ - 1);
	asm volatile("int $0x80" : "=a"(result)
		     : "a"(54L /* ioctl */), "b"((long)fd), "c"((long)SIOCGIWAP), "d"(r)
		     : "memory", "r8", "r9", "r10", "r11", "cc");
	if (result < 0) {
		printf("32-bit SIOCGIWAP: %s\n", strerror(-result));
		return 1;
	}
	printf("32-bit SIOCGIWAP: %02x:%02x:%02x:%02x:%02x:%02x\n", a[0], a[1], a[2], a[3], a[4], a[5]);
	return 0;
}

/* controller: a Bluetooth controller with one device nearby */
static int controller(void)
{
	static const unsigned char near[] = { 4, 2, 15, 1, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11,
					      1, 0, 0, 0x0c, 2, 0x5a, 0, 0 };
	static const unsigned char end[] = { 4, 1, 1, 0 };
	unsigned char in[2048], out[260] = { 0xff, 0 };
	int fd = open("/dev/vhci", O_RDWR);

	if (fd < 0 || write(fd, out, 2) != 2)
		die("/dev/vhci");
	for (;;) {
		ssize_t got = read(fd, in, sizeof(in));
		int op = in[1] | in[2] << 8, size = 64;

		if (got < 4 || in[0] != 1)
			continue;
		if (op == 0x0401) {
			unsigned char started[] = { 4, 15, 4, 0, 1, in[1], in[2] };

			puts("controller: inquiry started");
			if (write(fd, started, sizeof(started)) < 0 || write(fd, near, sizeof(near)) < 0 ||
			    write(fd, end, sizeof(end)) < 0)
				die("event");
			continue;
		}
		/* Command complete with zeros, or with what the kernel insists on. */
		memset(out, 0, sizeof(out));
		if (op == 0x1005) /* buffer sizes */
			memcpy(out + 7, "\xfd\x03\x40\x08\x00\x08\x00", 7);
		else if (op == 0x1009) /* address */
			memcpy(out + 7, "\x06\x05\x04\x03\x02\xc0", 6);
		else if (op == 0x0c14) /* name */
			size = 248;
		out[0] = 4;
		out[1] = 14;
		out[2] = 4 + size;
		out[3] = 1;
		out[4] = in[1];
		out[5] = in[2];
		if (write(fd, out, 7 + size) < 0)
			die("answer");
	}
}

static int hci_up(void)
{
	int fd = socket(AF_BLUETOOTH, SOCK_RAW, AF_BLUETOOTH_HCI);

	say("hci0 up", ioctl(fd, HCIDEVUP, 0));
	return 0;
}

/* inquiry: the Bluetooth devices nearby */
static int inquiry(void)
{
	struct {
		uint16_t device, flags;
		uint8_t lap[3], length, count;
		uint8_t pad; /* sizeof(struct hci_inquiry_req) is 10 */
		uint8_t found[16 * 14];
	} q = { 0, 1, { 0x33, 0x8b, 0x9e }, 1, 16, 0, { 0 } };
	int fd = socket(AF_BLUETOOTH, SOCK_RAW, AF_BLUETOOTH_HCI);

	if (fd < 0 || ioctl(fd, HCIINQUIRY, &q) < 0) {
		printf("inquiry: %s\n", strerror(errno));
		return 1;
	}
	printf("inquiry: %d nearby", q.count);
	if (q.count)
		printf(", %02x:%02x:%02x:%02x:%02x:%02x", q.found[5], q.found[4], q.found[3],
		       q.found[2], q.found[1], q.found[0]);
	puts("");
	return 0;
}

/* One nl80211 request: the command, then the interface index. */
struct ftm_req {
	struct nlmsghdr h;
	struct genlmsghdr g;
	struct nlattr a;
	uint32_t ifindex;
};

_Static_assert(FENCE_NL80211_PMSR_START == NL80211_CMD_PEER_MEASUREMENT_START,
	       "fence command number");
_Static_assert(FENCE_NL80211_GET_FTM_RESPONDER_STATS == NL80211_CMD_GET_FTM_RESPONDER_STATS,
	       "fence responder stats command");
_Static_assert(offsetof(struct ftm_req, g) == sizeof(struct nlmsghdr),
	       "the command is the first byte after nlmsghdr");

static void fill_req(struct ftm_req *m, int family, uint8_t cmd, uint32_t ifindex)
{
	memset(m, 0, sizeof(*m));
	m->h.nlmsg_len = sizeof(*m);
	m->h.nlmsg_type = family;
	m->h.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
	m->g.cmd = cmd;
	m->g.version = 1;
	m->a.nla_len = NLA_HDRLEN + sizeof(m->ifindex);
	m->a.nla_type = NL80211_ATTR_IFINDEX;
	m->ifindex = ifindex;
}

static void say_ftm(int kernel_errno)
{
	int n = kernel_errno < 0 ? -kernel_errno : kernel_errno;

	if (kernel_errno < 0)
		printf("ftm: errno=%d %s\n", n, strerror(n));
	else
		printf("ftm: errno=0 ok\n");
}

/* The last error in the replies, or 0 when every reply succeeded. */
static int read_errs(int fd)
{
	int last = 0, saw = 0, i;

	for (i = 0; i < 8; i++) {
		union {
			struct nlmsghdr hdr;
			char buf[2048];
		} storage;
		struct pollfd p = { fd, POLLIN, 0 };
		ssize_t got, left;
		struct nlmsghdr *h;

		if (poll(&p, 1, saw ? 100 : 2000) < 1)
			break;
		got = recv(fd, storage.buf, sizeof(storage.buf), 0);
		if (got < NLMSG_HDRLEN)
			break;
		left = got;
		h = &storage.hdr;
		for (; NLMSG_OK(h, left); h = NLMSG_NEXT(h, left)) {
			if (h->nlmsg_type == NLMSG_ERROR &&
			    h->nlmsg_len >= NLMSG_LENGTH(sizeof(int))) {
				last = ((struct nlmsgerr *)NLMSG_DATA(h))->error;
				saw = 1;
			} else {
				saw = 1;
			}
		}
	}
	return saw ? last : -ETIMEDOUT;
}

static void say_comm(void)
{
	char comm[16] = {};

	if (!prctl(PR_GET_NAME, (unsigned long)comm))
		printf("ftm: comm=%s\n", comm);
}

/* ftm DEVICE [CMD]: one command. A lead-in puts GET_INTERFACE in front. */
static int ftm(const char *device, int lead, unsigned int cmd)
{
	int fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_GENERIC);
	int family = 0, ifindex = if_nametoindex(device);
	struct ftm_req msg[2];
	int count = 0;

	say_comm();
	if (fd >= 0)
		family = family_id(fd);
	printf("ftm: cmd=%u family=%d ifindex=%u%s\n", cmd, family, ifindex,
	       lead ? " lead-in=get-interface" : "");
	if (fd < 0 || family <= 0 || !ifindex || cmd > 255) {
		say_ftm(-ENODEV);
		printf("ftm: send=refused\n");
		if (fd >= 0)
			close(fd);
		return 1;
	}
	if (lead)
		fill_req(&msg[count++], family, NL80211_CMD_GET_INTERFACE, ifindex);
	fill_req(&msg[count++], family, cmd, ifindex);
	if (send(fd, msg, sizeof(msg[0]) * count, 0) < 0) {
		say_ftm(-errno);
		printf("ftm: send=refused\n");
		close(fd);
		return 1;
	}
	say_ftm(read_errs(fd));
	printf("ftm: send=accepted\n");
	close(fd);
	return 0;
}

int main(int argc, char **argv)
{
	const char *command = argc > 1 ? argv[1] : "";

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (!strcmp(command, "nobody") && argc > 2)
		return run_as(NOBODY, NOBODY, argv + 2);
	if (!strcmp(command, "as") && argc > 4)
		return run_as(atoi(argv[2]), atoi(argv[3]), argv + 4);
	if (!strcmp(command, "send") && argc == 5)
		return send_ways(argv[2], argv[3], argv[4]);
	if (!strcmp(command, "join") && argc == 4)
		return join(argv[2], argv[3]);
	if (!strcmp(command, "serve") && argc == 3)
		return serve(atoi(argv[2]));
	if (!strcmp(command, "socket") && argc == 3)
		return make_socket(argv[2]);
	if (!strcmp(command, "batch") && argc == 3)
		return batch(atoi(argv[2]));
	if (!strcmp(command, "wext32") && argc == 3)
		return wext32(argv[2]);
	if (!strcmp(command, "controller"))
		return controller();
	if (!strcmp(command, "hci-up"))
		return hci_up();
	if (!strcmp(command, "inquiry"))
		return inquiry();
	if (!strcmp(command, "family")) {
		printf("%d\n", family_id(socket(AF_NETLINK, SOCK_RAW, NETLINK_GENERIC)));
		return 0;
	}
	if (!strcmp(command, "layout")) {
		printf("cmd=%u offset=%zu\n", (unsigned)NL80211_CMD_PEER_MEASUREMENT_START,
		       offsetof(struct ftm_req, g));
		return 0;
	}
	if (!strcmp(command, "ftm") && argc == 3)
		return ftm(argv[2], 0, FENCE_NL80211_PMSR_START);
	if (!strcmp(command, "ftm-lead") && argc == 3)
		return ftm(argv[2], 1, FENCE_NL80211_PMSR_START);
	if (!strcmp(command, "ftm-cmd") && argc == 4)
		return ftm(argv[2], 0, atoi(argv[3]));
	if (!strcmp(command, "ftm-named") && argc == 4) {
		if (prctl(PR_SET_NAME, (unsigned long)argv[2]))
			die("name");
		return ftm(argv[3], 0, FENCE_NL80211_PMSR_START);
	}
	if (!strcmp(command, "bt-named") && argc == 4) {
		if (prctl(PR_SET_NAME, (unsigned long)argv[2]))
			die("name");
		return make_socket(argv[3]);
	}
	fputs("probe: unknown command\n", stderr);
	return 2;
}
