// SPDX-License-Identifier: 0BSD
/*
 * Whether a program without privilege sends past an IPv4 routing rule by
 * naming the output device.
 *
 *   unreachable-rule-test RULE DEVICE ADDRESS NEAR NETNS PEER
 *
 * Runs as root in a network namespace where DEVICE is one end of a veth pair.
 * The other end is PEER in the namespace NETNS of "ip netns". ADDRESS is what
 * RULE is about, and NEAR is an address of PEER that no rule forbids:
 *
 *   none         no rule, and a route to ADDRESS
 *   miss         no rule, and no route to ADDRESS
 *   unreachable  a rule with that action, and so on
 *   prohibit
 *   blackhole
 *
 * A packet socket on PEER counts what arrives. The program then changes to
 * user 65534 without any capability and sends one datagram to ADDRESS in each
 * way. With "none" and "miss" the datagrams have to arrive, which shows that
 * the socket sees each way. With a rule every send has to fail with the error
 * of the rule, and neither a datagram nor an ARP request may arrive. The last
 * datagram goes to NEAR. If it does not arrive, nothing was watched and the
 * test fails.
 *
 * It prints a line for each way and exits 1 when one of them was wrong.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/capability.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <netinet/if_ether.h>
#include <netinet/ip.h>
#include <netinet/udp.h>
#include <netpacket/packet.h>
#include <poll.h>
#include <sched.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define NOBODY 65534
/* The datagram of way i goes to port PORT + i, the last one to PORT + WAYS. */
#define PORT 9000

/* The error for a send without a device and for one with it. 0 arrives. */
static const struct rule {
	const char *name;
	int plain, device;
} rules[] = {
	{ "none", 0, 0 },
	{ "miss", ENETUNREACH, 0 },
	{ "unreachable", ENETUNREACH, ENETUNREACH },
	{ "prohibit", EACCES, EACCES },
	{ "blackhole", EINVAL, EINVAL },
};

enum { PLAIN, BIND, BIND_DONTROUTE, UNICAST_IF, PKTINFO, WAYS };

static const char *const ways[WAYS] = {
	"no device", "SO_BINDTODEVICE", "SO_BINDTODEVICE with MSG_DONTROUTE",
	"IP_UNICAST_IF", "IP_PKTINFO",
};

static struct in_addr address, near;
static int frames[WAYS + 1], arps;

static void die(const char *what)
{
	perror(what);
	exit(1);
}

static int watch(const char *netns, const char *peer)
{
	struct sockaddr_ll a = { .sll_family = AF_PACKET,
				 .sll_protocol = htons(ETH_P_ALL) };
	int own = open("/proc/self/ns/net", O_RDONLY | O_CLOEXEC), other, s;
	char path[256];

	snprintf(path, sizeof(path), "/var/run/netns/%s", netns);
	other = open(path, O_RDONLY | O_CLOEXEC);
	if (own < 0 || other < 0 || setns(other, CLONE_NEWNET))
		die(path);
	a.sll_ifindex = if_nametoindex(peer);
	if (!a.sll_ifindex)
		die(peer);
	s = socket(AF_PACKET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof(a)))
		die("packet socket");
	if (setns(own, CLONE_NEWNET))
		die("setns");
	close(own);
	close(other);
	return s;
}

static void drop_privilege(void)
{
	struct __user_cap_header_struct header = {
		.version = _LINUX_CAPABILITY_VERSION_3 };
	struct __user_cap_data_struct caps[2];

	if (setgroups(0, NULL) || setresgid(NOBODY, NOBODY, NOBODY) ||
	    setresuid(NOBODY, NOBODY, NOBODY))
		die("change the user");
	if (syscall(SYS_capget, &header, caps))
		die("capget");
	if (caps[0].permitted || caps[1].permitted ||
	    caps[0].effective || caps[1].effective) {
		fprintf(stderr, "user %d still has capabilities\n", NOBODY);
		exit(1);
	}
}

/* Returns the error of the send, or 0. */
static int send_one(int way, const char *device, struct in_addr to)
{
	struct sockaddr_in d = { .sin_family = AF_INET, .sin_addr = to,
				 .sin_port = htons(PORT + way) };
	union {
		char buf[CMSG_SPACE(sizeof(struct in_pktinfo))];
		struct cmsghdr align;
	} control = { 0 };
	struct iovec iov = { "x", 1 };
	struct msghdr m = { .msg_name = &d, .msg_namelen = sizeof(d),
			    .msg_iov = &iov, .msg_iovlen = 1 };
	int index = if_nametoindex(device), flags = 0, error, s;
	struct in_pktinfo info = { .ipi_ifindex = index };
	unsigned int unicast_if = htonl(index);
	struct cmsghdr *c;

	s = socket(AF_INET, SOCK_DGRAM, 0);
	if (s < 0 || !index)
		die("socket");
	switch (way) {
	case BIND_DONTROUTE:
		flags = MSG_DONTROUTE;
		/* fall through */
	case BIND:
		if (setsockopt(s, SOL_SOCKET, SO_BINDTODEVICE, device,
			       strlen(device) + 1))
			die("SO_BINDTODEVICE");
		break;
	case UNICAST_IF:
		if (setsockopt(s, SOL_IP, IP_UNICAST_IF, &unicast_if,
			       sizeof(unicast_if)))
			die("IP_UNICAST_IF");
		break;
	case PKTINFO:
		m.msg_control = control.buf;
		m.msg_controllen = sizeof(control.buf);
		c = CMSG_FIRSTHDR(&m);
		c->cmsg_level = SOL_IP;
		c->cmsg_type = IP_PKTINFO;
		c->cmsg_len = CMSG_LEN(sizeof(info));
		memcpy(CMSG_DATA(c), &info, sizeof(info));
		break;
	}
	error = sendmsg(s, &m, flags) == 1 ? 0 : errno;
	close(s);
	return error;
}

static void count(int s)
{
	struct sockaddr_ll from;
	socklen_t length = sizeof(from);
	union {
		char buf[2048];
		struct iphdr ip;
		struct ether_arp arp;
	} f;
	ssize_t n = recvfrom(s, &f, sizeof(f), 0, (struct sockaddr *)&from, &length);
	struct udphdr *udp;
	int way;

	if (n < 0)
		die("read the packet socket");
	if (from.sll_pkttype == PACKET_OUTGOING)
		return;
	if (from.sll_protocol == htons(ETH_P_ARP) && n >= (ssize_t)sizeof(f.arp)) {
		arps += f.arp.ea_hdr.ar_op == htons(ARPOP_REQUEST) &&
			!memcmp(f.arp.arp_tpa, &address, sizeof(address));
		return;
	}
	if (from.sll_protocol != htons(ETH_P_IP) || n < (ssize_t)sizeof(f.ip) ||
	    f.ip.protocol != IPPROTO_UDP || f.ip.ihl < 5 ||
	    n < f.ip.ihl * 4 + (ssize_t)sizeof(*udp))
		return;
	udp = (struct udphdr *)(f.buf + f.ip.ihl * 4);
	way = ntohs(udp->dest) - PORT;
	if (way == WAYS && f.ip.daddr == near.s_addr)
		frames[WAYS]++;
	else if (way >= 0 && way < WAYS && f.ip.daddr == address.s_addr)
		frames[way]++;
}

static long now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* Up to 20 s for the last datagram, and one more second for late ones. */
static void collect(int s)
{
	struct pollfd p = { .fd = s, .events = POLLIN };
	long now, end = now_ms() + 20000;
	bool last = false;
	int ready;

	while ((now = now_ms()) < end) {
		ready = poll(&p, 1, end - now);
		if (ready < 0 && errno != EINTR)
			die("poll");
		if (ready > 0)
			count(s);
		if (!last && frames[WAYS]) {
			last = true;
			end = now_ms() + 1000;
		}
	}
}

int main(int argc, char **argv)
{
	int s, way, want, error[WAYS], last, failed = 0;
	const struct rule *rule = NULL;
	size_t i;

	for (i = 0; argc == 7 && i < sizeof(rules) / sizeof(rules[0]); i++)
		if (!strcmp(argv[1], rules[i].name))
			rule = &rules[i];
	if (!rule || inet_pton(AF_INET, argv[3], &address) != 1 ||
	    inet_pton(AF_INET, argv[4], &near) != 1) {
		fprintf(stderr, "usage: unreachable-rule-test RULE DEVICE ADDRESS NEAR NETNS PEER\n");
		return 2;
	}
	s = watch(argv[5], argv[6]);
	drop_privilege();
	for (way = 0; way < WAYS; way++)
		error[way] = send_one(way, argv[2], address);
	last = send_one(WAYS, argv[2], near);
	collect(s);

	for (way = 0; way < WAYS; way++) {
		want = way == PLAIN ? rule->plain : rule->device;
		if (error[way] != want || frames[way] != !want) {
			failed++;
			printf("reason: ");
		}
		printf("rule %s, %s: %s, frames on the wire: %d\n", rule->name,
		       ways[way], error[way] ? strerror(error[way]) : "sent",
		       frames[way]);
	}
	if (rule->device) {
		printf("%srule %s, ARP requests for the address: %d\n",
		       arps ? "reason: " : "", rule->name, arps);
		failed += arps != 0;
	}
	if (last || !frames[WAYS]) {
		printf("reason: the packet socket did not see the last datagram: %s\n",
		       last ? strerror(last) : "sent");
		failed++;
	}
	return failed != 0;
}
