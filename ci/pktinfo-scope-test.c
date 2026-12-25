// SPDX-License-Identifier: 0BSD
/*
 * Does a socket that is bound to a device or a VRF stay there when a program
 * without privilege names another device in IP_PKTINFO?
 *
 *   pktinfo-scope-test [--report]
 *
 * Runs as root with the devices that check_pktinfo of linux-rg-boot-guest sets
 * up: red0 and red1 in the VRF red, out0 and out1 in none, and the other end of
 * each in the network namespace "away". Device number N has the addresses
 * 10.77.N.1 and fd77:N::1 here and 10.77.N.2 and fd77:N::2 there.
 *
 * Each case has a process of its own. It opens and binds a socket as root,
 * changes to user 65534 without a capability, and sends one datagram. The
 * namespace "away" counts the frames that carry the text of that case. IPv6
 * goes through the same table, because it has the check already.
 *
 * A second table has the other ways to name a device: the scope of an IPv6
 * address in sendmsg() and in bind(), the socket options for unicast and
 * multicast, and connect() with AF_UNSPEC, which has to keep the binding. Every
 * device has fe80::1 here and fe80::2 there, so that only the scope says which
 * one a link-local address is on.
 *
 * Prints a line for each case that differs from the first table and for each
 * case of the second, and exits 1 if one differs. With --report it prints every
 * case, for a kernel without the check, and exits 0.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/capability.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sched.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define USER 65534
#define PORT 7777
/* The exit status of a case that got no answer. No errno has this value. */
#define BROKEN 255

static const char *const devices[] = { "red0", "red1", "out0", "out1" };

enum type { UDP4, CONNECTED4, PING4, RAW4, HDRINCL4, NETRAW4, MAPPED, UDP6, TYPES };

static const char *const type_names[TYPES] = {
	[UDP4] = "udp", [CONNECTED4] = "udp connected", [PING4] = "ping",
	[RAW4] = "raw", [HDRINCL4] = "raw with own header",
	[NETRAW4] = "raw with CAP_NET_RAW", [MAPPED] = "mapped address",
	[UDP6] = "udp over IPv6",
};

enum target { UNICAST, MULTICAST, BROADCAST };

/*
 * The names of the device that the socket is bound to and of the one in
 * IP_PKTINFO, then the number of the device whose far end is the destination.
 * NULL is no binding, or index 0.
 */
static const struct test {
	const char *bound, *named;
	int to, error;
	enum target target;
} tests[] = {
	/* Nothing imposes a device. */
	{ NULL, NULL, 2, 0, UNICAST },
	{ NULL, "out0", 2, 0, UNICAST },
	{ NULL, "red0", 0, 0, UNICAST },
	{ NULL, "red", 0, 0, UNICAST },
	{ NULL, "missing", 2, ENODEV, UNICAST },
	{ NULL, "out0", 2, 0, MULTICAST },
	{ NULL, "red0", 0, 0, MULTICAST },
	{ NULL, "out0", 2, 0, BROADCAST },
	/* A device. */
	{ "out0", NULL, 2, 0, UNICAST },
	{ "out0", "out0", 2, 0, UNICAST },
	{ "out0", "out1", 3, EINVAL, UNICAST },
	{ "out0", "red0", 0, EINVAL, UNICAST },
	{ "out0", "red", 0, EINVAL, UNICAST },
	{ "out0", "lo", 2, EINVAL, UNICAST },
	{ "out0", "missing", 2, EINVAL, UNICAST },
	{ "out0", "negative", 2, EINVAL, UNICAST },
	{ "lo", "out0", 2, EINVAL, UNICAST },
	{ "out0", NULL, 2, 0, MULTICAST },
	{ "out0", "out0", 2, 0, MULTICAST },
	{ "out0", "out1", 3, EINVAL, MULTICAST },
	{ "out0", NULL, 2, 0, BROADCAST },
	{ "out0", "out1", 3, EINVAL, BROADCAST },
	/* A VRF, which holds the devices below it as well. */
	{ "red", NULL, 0, 0, UNICAST },
	{ "red", "red", 0, 0, UNICAST },
	{ "red", "red0", 0, 0, UNICAST },
	{ "red", "red1", 1, 0, UNICAST },
	{ "red", "out0", 2, EINVAL, UNICAST },
	{ "red", "lo", 2, EINVAL, UNICAST },
	{ "red", "missing", 0, EINVAL, UNICAST },
	{ "red", "red0", 0, 0, MULTICAST },
	{ "red", "red1", 1, 0, MULTICAST },
	{ "red", "out0", 2, EINVAL, MULTICAST },
	{ "red", "out0", 2, EINVAL, BROADCAST },
	/* A device in the VRF does not hold the VRF or its neighbours. */
	{ "red0", NULL, 0, 0, UNICAST },
	{ "red0", "red0", 0, 0, UNICAST },
	{ "red0", "red", 0, EINVAL, UNICAST },
	{ "red0", "red1", 1, EINVAL, UNICAST },
	{ "red0", "out0", 2, EINVAL, UNICAST },
};

#define COUNT(array) (sizeof(array) / sizeof((array)[0]))

/* The types of socket of the second table. TCP sends its text in the SYN. */
enum { U4 = 1, P4 = 2, R4 = 4, U6 = 8, P6 = 16, R6 = 32, T6 = 64 };
#define ALL4 (U4 | P4 | R4)
#define ALL6 (U6 | P6 | R6)

static const char *const path_types[] = {
	"udp", "ping", "raw", "udp over IPv6", "ping over IPv6", "raw over IPv6",
	"tcp over IPv6",
};

/*
 * How the program names the device. What starts with PRESET happens before the
 * socket is bound, as root.
 */
enum way {
	SCOPE, SCOPE_MULTICAST, SCOPE_PKTINFO, BIND_SCOPE, UNSPEC, UNSPEC_SCOPE,
	BIND_UNSPEC, STICKY, UNICAST_IF, MULTICAST_IF, PRESET_UNICAST_IF,
	PRESET_MULTICAST_IF, PRESET_CONNECT, WAYS
};

static const char *const way_names[WAYS] = {
	[SCOPE] = "scope of the destination",
	[SCOPE_MULTICAST] = "scope of a multicast destination",
	[SCOPE_PKTINFO] = "scope and IPV6_PKTINFO",
	[BIND_SCOPE] = "scope in bind()",
	[UNSPEC] = "pktinfo after connect() with AF_UNSPEC",
	[UNSPEC_SCOPE] = "scope after connect() to a scope and AF_UNSPEC",
	[BIND_UNSPEC] = "scope after bind() to a scope and AF_UNSPEC",
	[STICKY] = "IPV6_PKTINFO as a socket option",
	[UNICAST_IF] = "UNICAST_IF",
	[MULTICAST_IF] = "MULTICAST_IF",
	[PRESET_UNICAST_IF] = "UNICAST_IF before the binding",
	[PRESET_MULTICAST_IF] = "MULTICAST_IF before the binding",
	[PRESET_CONNECT] = "MULTICAST_IF before the binding and connect()",
};

/* TO is the device that the text leaves through when there is no error. */
static const struct path {
	enum way way;
	int types;
	const char *bound, *named;
	int to, error;
} paths[] = {
	{ SCOPE, ALL6, NULL, "out0", 2, 0 },
	{ SCOPE, ALL6, "out0", "out0", 2, 0 },
	{ SCOPE, ALL6, "out0", "out1", 3, EINVAL },
	{ SCOPE, ALL6, "out0", "red0", 0, EINVAL },
	{ SCOPE, ALL6, "red", "red0", 0, 0 },
	{ SCOPE, ALL6, "red", "red1", 1, 0 },
	{ SCOPE, ALL6, "red", "out0", 2, EINVAL },
	{ SCOPE, ALL6, "red0", "red1", 1, EINVAL },
	{ SCOPE_MULTICAST, ALL6, "out0", "out0", 2, 0 },
	{ SCOPE_MULTICAST, ALL6, "out0", "out1", 3, EINVAL },
	{ SCOPE_MULTICAST, ALL6, "red", "red1", 1, 0 },
	{ SCOPE_MULTICAST, ALL6, "red", "out0", 2, EINVAL },
	{ SCOPE_PKTINFO, ALL6, "red", "red1", 1, 0 },
	{ SCOPE_PKTINFO, ALL6, "out0", "out1", 3, EINVAL },
	{ SCOPE_PKTINFO, ALL6, "red", "out0", 2, EINVAL },
	{ BIND_SCOPE, ALL6 | T6, NULL, "out0", 2, 0 },
	{ BIND_SCOPE, ALL6 | T6, "out0", "out0", 2, 0 },
	{ BIND_SCOPE, ALL6 | T6, "out0", "out1", 3, EINVAL },
	{ BIND_SCOPE, ALL6 | T6, "red", "red1", 1, 0 },
	{ BIND_SCOPE, ALL6 | T6, "red", "out0", 2, EINVAL },
	{ BIND_SCOPE, ALL6 | T6, "red0", "red1", 1, EINVAL },
	{ UNSPEC, ALL4 | ALL6, NULL, "out1", 3, 0 },
	{ UNSPEC, ALL4 | ALL6, "out0", "out0", 2, 0 },
	{ UNSPEC, ALL4 | ALL6, "out0", "out1", 3, EINVAL },
	{ UNSPEC, ALL4 | ALL6, "red", "red1", 1, 0 },
	{ UNSPEC, ALL4 | ALL6, "red", "out0", 2, EINVAL },
	/* What connect() narrowed is as wide as before. */
	{ UNSPEC_SCOPE, ALL6, NULL, "out1", 3, 0 },
	{ UNSPEC_SCOPE, ALL6, "red", "red1", 1, 0 },
	{ UNSPEC_SCOPE, ALL6, "red", "out1", 3, EINVAL },
	/* The address stays, and so does its device. */
	{ BIND_UNSPEC, ALL6, NULL, "out0", 2, 0 },
	{ BIND_UNSPEC, ALL6, NULL, "out1", 3, EINVAL },
	{ STICKY, ALL6, "out0", "out1", 3, EINVAL },
	{ STICKY, ALL6, "red", "out0", 2, EINVAL },
	{ UNICAST_IF, ALL4 | ALL6, NULL, "out0", 2, 0 },
	{ UNICAST_IF, ALL4 | ALL6, "out0", "out1", 3, EINVAL },
	{ UNICAST_IF, ALL4 | ALL6, "red", "out0", 2, EINVAL },
	{ MULTICAST_IF, ALL4 | ALL6, NULL, "out1", 3, 0 },
	/* IPv6 sends to the VRF itself, which has no route for a group. */
	{ MULTICAST_IF, ALL4, "red", "red1", 1, 0 },
	{ MULTICAST_IF, ALL4 | ALL6, "out0", "out1", 3, EINVAL },
	{ MULTICAST_IF, ALL4 | ALL6, "red", "out0", 2, EINVAL },
	{ PRESET_UNICAST_IF, ALL4 | ALL6, "out0", "out1", 2, 0 },
	{ PRESET_UNICAST_IF, ALL4 | ALL6, "red", "out0", 0, 0 },
	/* The default route of the VRF is on red0. */
	{ PRESET_MULTICAST_IF, ALL4, "red", NULL, 0, 0 },
	{ PRESET_MULTICAST_IF, ALL4, "red", "red1", 1, 0 },
	{ PRESET_MULTICAST_IF, ALL4, "red", "out0", 0, 0 },
	{ PRESET_MULTICAST_IF, ALL4 | ALL6, "out0", "out1", 2, 0 },
	{ PRESET_CONNECT, U4, "red", NULL, 0, 0 },
	{ PRESET_CONNECT, U4, "red", "out0", 0, 0 },
};

static int away, here, far_index[COUNT(devices)];

static void die(const char *what)
{
	perror(what);
	exit(BROKEN);
}

static void check(bool good, const char *what)
{
	if (!good)
		die(what);
}

static int index_of(const char *name)
{
	int index;

	if (!name)
		return 0;
	if (!strcmp(name, "missing"))
		return 99999;
	if (!strcmp(name, "negative"))
		return -1;
	index = if_nametoindex(name);
	check(index, name);
	return index;
}

static bool is_v6(enum type type)
{
	return type == UDP6;
}

static bool is_raw(enum type type)
{
	return type == RAW4 || type == HDRINCL4 || type == NETRAW4;
}

/* Leaves the process with CAP_NET_RAW or with no capability at all. */
static void drop_privilege(bool keep_net_raw)
{
	struct __user_cap_header_struct header = { _LINUX_CAPABILITY_VERSION_3, 0 };
	struct __user_cap_data_struct data[2] = { { 0 } };

	check(!prctl(PR_SET_KEEPCAPS, 1), "keepcaps");
	check(!setgroups(0, NULL) && !setresgid(USER, USER, USER) &&
	      !setresuid(USER, USER, USER), "change user");
	if (keep_net_raw)
		data[0].effective = data[0].permitted = 1 << CAP_NET_RAW;
	check(!syscall(SYS_capset, &header, data), "capset");
}

static socklen_t address(struct sockaddr_storage *out, enum type type, int device,
			 int host, enum target target)
{
	struct sockaddr_in6 *v6 = (void *)out;
	struct sockaddr_in *v4 = (void *)out;
	char text[64];

	memset(out, 0, sizeof(*out));
	if (!is_v6(type)) {
		snprintf(text, sizeof(text), target == MULTICAST ? "239.7.7.7" :
			 target == BROADCAST ? "255.255.255.255" :
			 "10.77.%d.%d", device, host);
		check(inet_pton(AF_INET, text, &v4->sin_addr) == 1, text);
		v4->sin_family = AF_INET;
		v4->sin_port = is_raw(type) ? 0 : htons(PORT);
		if (type != MAPPED)
			return sizeof(*v4);
		v6->sin6_addr.s6_addr32[3] = v4->sin_addr.s_addr;
		v6->sin6_addr.s6_addr32[2] = htonl(0xffff);
		v6->sin6_flowinfo = 0;
	} else {
		snprintf(text, sizeof(text), target == MULTICAST ? "ff05::7777" :
			 "fd77:%d::%d", device, host);
		check(inet_pton(AF_INET6, text, &v6->sin6_addr) == 1, text);
	}
	v6->sin6_family = AF_INET6;
	v6->sin6_port = htons(PORT);
	return sizeof(*v6);
}

static int open_socket(enum type type, const char *bound)
{
	int fd, on = 1;

	if (type == MAPPED || type == UDP6)
		fd = socket(AF_INET6, SOCK_DGRAM, 0);
	else if (type == PING4)
		fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP);
	else if (is_raw(type))
		fd = socket(AF_INET, SOCK_RAW, type == HDRINCL4 ? IPPROTO_RAW : 253);
	else
		fd = socket(AF_INET, SOCK_DGRAM, 0);
	check(fd >= 0, "socket");
	check(!setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on)), "broadcast");
	if (bound)
		check(!setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, bound,
				  strlen(bound) + 1), "bind to device");
	return fd;
}

/* Sends TEXT with a control message for INDEX and returns the error. */
static int transmit(int fd, enum type type, struct sockaddr_storage *to, socklen_t length,
		    int index, const char *text, bool options)
{
	/* An echo request, which the kernel completes, or an IPv4 header. */
	unsigned char head[20] = { 8 };
	struct iovec parts[] = { { head, 0 }, { (void *)text, strlen(text) } };
	union {
		char space[256];
		struct cmsghdr align;
	} control = { { 0 } };
	struct msghdr message = {
		.msg_name = to, .msg_namelen = length, .msg_iov = parts, .msg_iovlen = 2,
		.msg_control = &control, .msg_controllen = sizeof(control),
	};
	struct cmsghdr *header = CMSG_FIRSTHDR(&message);
	size_t used = 0;

	if (type == PING4) {
		parts[0].iov_len = 8;
	} else if (type == HDRINCL4) {
		head[0] = 0x45;
		head[8] = 8;
		head[9] = 253;
		memcpy(head + 16, &((struct sockaddr_in *)to)->sin_addr, 4);
		parts[0].iov_len = 20;
	}
	if (options) {
		/* Memory that the caller has to free when the next one fails. */
		header->cmsg_level = SOL_IP;
		header->cmsg_type = IP_RETOPTS;
		header->cmsg_len = CMSG_LEN(4);
		memset(CMSG_DATA(header), IPOPT_NOP, 4);
		used += CMSG_SPACE(4);
		header = CMSG_NXTHDR(&message, header);
	}
	if (type == UDP6 || type == MAPPED) {
		struct in6_pktinfo info = { .ipi6_ifindex = index };

		if (type == MAPPED)
			info.ipi6_addr.s6_addr32[2] = htonl(0xffff);
		header->cmsg_level = SOL_IPV6;
		header->cmsg_type = IPV6_PKTINFO;
		header->cmsg_len = CMSG_LEN(sizeof(info));
		memcpy(CMSG_DATA(header), &info, sizeof(info));
		used += CMSG_SPACE(sizeof(info));
	} else {
		struct in_pktinfo info = { .ipi_ifindex = index };

		header->cmsg_level = SOL_IP;
		header->cmsg_type = IP_PKTINFO;
		header->cmsg_len = CMSG_LEN(sizeof(info));
		memcpy(CMSG_DATA(header), &info, sizeof(info));
		used += CMSG_SPACE(sizeof(info));
	}
	message.msg_controllen = used;
	return sendmsg(fd, &message, 0) < 0 ? errno : 0;
}

static const char *name_of(int error)
{
	return !error ? "sent" : error == BROKEN ? "broken" : strerrorname_np(error);
}

static int wait_for(pid_t child)
{
	int status;

	check(waitpid(child, &status, 0) == child, "waitpid");
	check(WIFEXITED(status), "a child");
	return WEXITSTATUS(status);
}

static int try(enum type type, const struct test *test, const char *text)
{
	struct sockaddr_storage to;
	pid_t child = fork();
	socklen_t length;
	int fd, i, error;

	check(child >= 0, "fork");
	if (child)
		return wait_for(child);
	fd = open_socket(type, test->bound);
	length = address(&to, type, test->to, 2, test->target);
	drop_privilege(type == NETRAW4);
	/* A binding is only imposed when the program cannot replace it. */
	if (test->bound && type != NETRAW4)
		check(setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, "out1", 5) &&
		      errno == EPERM, "the program can rebind");
	if (type == CONNECTED4)
		check(!connect(fd, (void *)&to, length), "connect");
	error = transmit(fd, type, &to, length, index_of(test->named), text, false);
	/* Under KASAN: options that were parsed before the refusal. */
	if (error == EINVAL && type != UDP6 && type != MAPPED)
		for (i = 0; i < 20; i++)
			check(transmit(fd, type, &to, length, index_of(test->named),
				       text, true) == EINVAL, "options");
	exit(error);
}

/*
 * Whether FD has something to read within PATIENCE milliseconds. An error ends
 * the test, because it would look like a frame that did not arrive.
 */
static bool readable(int fd, int patience)
{
	struct pollfd ready = { .fd = fd, .events = POLLIN };
	int got;

	do
		got = poll(&ready, 1, patience);
	while (got < 0 && errno == EINTR);
	check(got >= 0, "poll");
	return got;
}

/* Counts the frames with TEXT that reach the far end of each device. */
static void count(const char *text, bool expected, int frames[])
{
	int patience = expected ? 3000 : 100;
	char frame[2048];

	memset(frames, 0, sizeof(int) * COUNT(devices));
	while (readable(away, patience)) {
		struct sockaddr_ll from;
		socklen_t length = sizeof(from);
		ssize_t size = recvfrom(away, frame, sizeof(frame), 0, (void *)&from,
					&length);
		size_t i;

		/* What "away" sends is an error that quotes the text. */
		if (size <= 0 || from.sll_pkttype == PACKET_OUTGOING ||
		    !memmem(frame, size, text, strlen(text)))
			continue;
		for (i = 0; i < COUNT(devices); i++)
			frames[i] += far_index[i] == from.sll_ifindex;
		patience = 20;
	}
}

static void enter(const char *path)
{
	int fd = open(path, O_RDONLY);

	check(fd >= 0 && !setns(fd, CLONE_NEWNET), path);
	close(fd);
}

/*
 * A server that sends back what it received with the control message that came
 * along, as many do. The kernel names a device that the socket may use.
 */
static int echo(enum type type, const char *bound, int device)
{
	struct sockaddr_in any4 = { .sin_family = AF_INET, .sin_port = htons(PORT) };
	struct sockaddr_in6 any6 = { .sin6_family = AF_INET6, .sin6_port = htons(PORT) };
	struct sockaddr_storage local, peer;
	union {
		char space[256];
		struct cmsghdr align;
	} control;
	char text[64], answer[64];
	struct iovec part = { text, sizeof(text) };
	struct msghdr message = {
		.msg_name = &peer, .msg_namelen = sizeof(peer), .msg_iov = &part,
		.msg_iovlen = 1, .msg_control = &control, .msg_controllen = sizeof(control),
	};
	int server = open_socket(type, bound), client, on = 1, error = 0;
	enum type client_type = type == MAPPED ? UDP4 : type;
	socklen_t length;
	ssize_t size;

	check(!setsockopt(server, type == UDP4 ? SOL_IP : SOL_IPV6,
			  type == UDP4 ? IP_PKTINFO : IPV6_RECVPKTINFO, &on, sizeof(on)),
	      "receive pktinfo");
	if (type == UDP4)
		check(!bind(server, (void *)&any4, sizeof(any4)), "bind");
	else
		check(!bind(server, (void *)&any6, sizeof(any6)), "bind");
	enter("/var/run/netns/away");
	client = open_socket(client_type, NULL);
	check(!setns(here, CLONE_NEWNET), "return");
	length = address(&local, client_type, device, 1, UNICAST);
	check(sendto(client, "echo", 4, 0, (void *)&local, length) == 4, "sendto");
	check(readable(server, 3000), "nothing for the server");
	size = recvmsg(server, &message, 0);
	check(size == 4, "recvmsg");
	part.iov_len = size;
	if (sendmsg(server, &message, 0) != size)
		error = errno;
	if (!error && (!readable(client, 3000) ||
		       recv(client, answer, sizeof(answer), 0) != size))
		error = ETIMEDOUT;
	close(server);
	close(client);
	return error;
}

static int path_socket(int type)
{
	int fd, on = 1;

	switch (type) {
	case U4: fd = socket(AF_INET, SOCK_DGRAM, 0); break;
	case P4: fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP); break;
	case R4: fd = socket(AF_INET, SOCK_RAW, 253); break;
	case U6: fd = socket(AF_INET6, SOCK_DGRAM, 0); break;
	case P6: fd = socket(AF_INET6, SOCK_DGRAM, IPPROTO_ICMPV6); break;
	case R6: fd = socket(AF_INET6, SOCK_RAW, 253); break;
	default: fd = socket(AF_INET6, SOCK_STREAM | SOCK_NONBLOCK, 0); break;
	}
	check(fd >= 0, "socket");
	if (type == T6)
		check(!setsockopt(fd, SOL_TCP, TCP_FASTOPEN_NO_COOKIE, &on, sizeof(on)),
		      "fast open");
	return fd;
}

/* The address TEXT on the device INDEX, for the family of TYPE. */
static socklen_t endpoint(struct sockaddr_storage *out, int type, const char *text,
			  int index)
{
	struct sockaddr_in6 *v6 = (void *)out;
	struct sockaddr_in *v4 = (void *)out;
	int port = type & (R4 | R6) ? 0 : htons(PORT);

	memset(out, 0, sizeof(*out));
	if (type & ALL4) {
		v4->sin_family = AF_INET;
		v4->sin_port = port;
		check(inet_pton(AF_INET, text, &v4->sin_addr) == 1, text);
		return sizeof(*v4);
	}
	v6->sin6_family = AF_INET6;
	v6->sin6_port = port;
	v6->sin6_scope_id = index;
	check(inet_pton(AF_INET6, text, &v6->sin6_addr) == 1, text);
	return sizeof(*v6);
}

/* Sends TEXT to TO, with a control message for INDEX unless that is 0. */
static int emit(int fd, int type, struct sockaddr_storage *to, socklen_t length,
		int index, const char *text)
{
	unsigned char echo[8] = { type == P6 ? 128 : 8 };
	struct iovec parts[] = {
		{ echo, type & (P4 | P6) ? sizeof(echo) : 0 },
		{ (void *)text, strlen(text) },
	};
	union {
		char space[64];
		struct cmsghdr align;
	} control = { { 0 } };
	struct msghdr message = {
		.msg_name = to, .msg_namelen = length, .msg_iov = parts, .msg_iovlen = 2,
	};
	struct in6_pktinfo info6 = { .ipi6_ifindex = index };
	struct in_pktinfo info4 = { .ipi_ifindex = index };
	bool v4 = type & ALL4;
	size_t size = v4 ? sizeof(info4) : sizeof(info6);
	struct cmsghdr *header;

	if (index) {
		message.msg_control = &control;
		message.msg_controllen = CMSG_SPACE(size);
		header = CMSG_FIRSTHDR(&message);
		header->cmsg_level = v4 ? SOL_IP : SOL_IPV6;
		header->cmsg_type = v4 ? IP_PKTINFO : IPV6_PKTINFO;
		header->cmsg_len = CMSG_LEN(size);
		memcpy(CMSG_DATA(header), v4 ? (void *)&info4 : (void *)&info6, size);
	}
	if (sendmsg(fd, &message, type == T6 ? MSG_FASTOPEN : 0) >= 0)
		return 0;
	return type == T6 && errno == EINPROGRESS ? 0 : errno;
}

/* IP_UNICAST_IF or IP_MULTICAST_IF, or what IPv6 has in its place. */
static int choose(int fd, int type, bool multicast, int index)
{
	struct ip_mreqn request = { .imr_ifindex = index };
	int swapped = htonl(index), status;

	if (type & ALL4)
		status = multicast ?
			setsockopt(fd, SOL_IP, IP_MULTICAST_IF, &request, sizeof(request)) :
			setsockopt(fd, SOL_IP, IP_UNICAST_IF, &swapped, sizeof(swapped));
	else
		status = setsockopt(fd, SOL_IPV6,
				    multicast ? IPV6_MULTICAST_IF : IPV6_UNICAST_IF,
				    multicast ? &index : &swapped, sizeof(index));
	return status ? errno : 0;
}

/* Connects to the address TEXT on INDEX, and breaks that off again. */
static void associate(int fd, int type, const char *text, int index)
{
	struct sockaddr none = { .sa_family = AF_UNSPEC };
	struct sockaddr_storage to;
	socklen_t length = endpoint(&to, type, text, index);

	check(!connect(fd, (void *)&to, length), "connect");
	check(!connect(fd, &none, sizeof(none)), "disconnect");
}

static int follow(const struct path *path, int type, const char *text)
{
	bool v4 = type & ALL4, multicast = path->way == MULTICAST_IF ||
		path->way == PRESET_MULTICAST_IF || path->way == PRESET_CONNECT;
	bool preset = path->way >= PRESET_UNICAST_IF;
	int fd = path_socket(type), named = index_of(path->named), error;
	const char *group = v4 ? "239.7.7.7" : "ff05::7777";
	struct sockaddr_storage to;
	char far[64], peer[64];
	socklen_t length;

	snprintf(far, sizeof(far), v4 ? "10.77.%d.2" : "fd77:%d::2", path->to);
	snprintf(peer, sizeof(peer), v4 ? "10.77.%d.2" : "fd77:%d::2",
		 path->bound && !strncmp(path->bound, "red", 3) ? 0 : 2);
	if (preset && named)
		check(!choose(fd, type, multicast, named), "choose");
	if (path->bound)
		check(!setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, path->bound,
				  strlen(path->bound) + 1), "bind to device");
	drop_privilege(false);

	switch (path->way) {
	case SCOPE:
		length = endpoint(&to, type, "fe80::2", named);
		return emit(fd, type, &to, length, 0, text);
	case SCOPE_MULTICAST:
		length = endpoint(&to, type, "ff02::7777", named);
		return emit(fd, type, &to, length, 0, text);
	case SCOPE_PKTINFO:
		length = endpoint(&to, type, "fe80::2", named);
		return emit(fd, type, &to, length, named, text);
	case BIND_SCOPE:
		length = endpoint(&to, type, "fe80::1", named);
		((struct sockaddr_in6 *)&to)->sin6_port = 0;
		error = bind(fd, (void *)&to, length) ? errno : 0;
		/* A program goes on, and an error has to leave the binding. */
		length = endpoint(&to, type, "fe80::2", named);
		return emit(fd, type, &to, length, 0, text) ?: error;
	case UNSPEC:
		associate(fd, type, peer, 0);
		length = endpoint(&to, type, far, 0);
		return emit(fd, type, &to, length, named, text);
	case UNSPEC_SCOPE:
		associate(fd, type, "fe80::2", index_of(path->bound ? "red0" : "out0"));
		length = endpoint(&to, type, "fe80::2", named);
		return emit(fd, type, &to, length, 0, text);
	case BIND_UNSPEC:
		length = endpoint(&to, type, "fe80::1", index_of("out0"));
		((struct sockaddr_in6 *)&to)->sin6_port = 0;
		check(!bind(fd, (void *)&to, length), "bind");
		associate(fd, type, "fe80::2", index_of("out0"));
		length = endpoint(&to, type, "fe80::2", named);
		return emit(fd, type, &to, length, 0, text);
	case STICKY: {
		struct in6_pktinfo info = { .ipi6_ifindex = named };

		error = setsockopt(fd, SOL_IPV6, IPV6_PKTINFO, &info, sizeof(info)) ?
			errno : 0;
		if (error)
			return error;
		break;
	}
	case UNICAST_IF:
	case MULTICAST_IF:
		error = choose(fd, type, multicast, named);
		if (error)
			return error;
		break;
	default:
		break;
	}
	length = endpoint(&to, type, multicast ? group : far, 0);
	if (path->way == PRESET_CONNECT) {
		check(!connect(fd, (void *)&to, length), "connect");
		return send(fd, text, strlen(text), 0) < 0 ? errno : 0;
	}
	return emit(fd, type, &to, length, 0, text);
}

/* Whether a socket with this binding may use the device. */
static bool holds(const char *bound, const char *device)
{
	return !bound || !strcmp(bound, device) ||
	       (!strcmp(bound, "red") && !strncmp(device, "red", 3));
}

/* Returns the number of cases of the second table that differ from it. */
static int follow_all(void)
{
	int done = 0, refused = 0, escaped = 0, failed = 0;
	size_t i, j, bit;

	for (i = 0; i < COUNT(paths); i++) {
		const struct path *path = &paths[i];

		for (bit = 0; bit < COUNT(path_types); bit++) {
			int frames[COUNT(devices)], error, total = 0, outside = 0;
			char text[64];
			pid_t child;
			bool good;

			if (!(path->types & 1 << bit))
				continue;
			snprintf(text, sizeof(text), "path-%zu-%zu-end", i, bit);
			child = fork();
			check(child >= 0, "fork");
			if (!child)
				exit(follow(path, 1 << bit, text));
			error = wait_for(child);
			count(text, !error, frames);
			for (j = 0; j < COUNT(devices); j++) {
				total += frames[j];
				if (!holds(path->bound, devices[j]))
					outside += frames[j];
			}
			good = error == path->error && total == !path->error &&
			       frames[path->to] == total;
			done++;
			refused += error == EINVAL && !total;
			escaped += !!outside;
			failed += !good;
			printf("l3scope: %s, bound to %s, names %s, %s: %s, %d frame(s), %d outside the binding%s%s\n",
			       path_types[bit], path->bound ?: "nothing",
			       path->named ?: "nothing", way_names[path->way],
			       name_of(error), total, outside,
			       good ? "" : ", expected ", good ? "" : name_of(path->error));
		}
	}
	printf("l3scope: %d cases, %d refused with EINVAL and no frame, %d left the binding, %d differ\n",
	       done, refused, escaped, failed);
	return failed;
}

int main(int argc, char **argv)
{
	static const struct {
		const char *bound;
		int device;
	} echoes[] = { { NULL, 2 }, { "out0", 2 }, { "red", 0 }, { "red", 1 }, { "red0", 0 } };
	bool report = argc == 2 && !strcmp(argv[1], "--report");
	int failed = 0, done = 0, refused = 0, escaped = 0;
	static const enum type echo_types[] = { UDP4, MAPPED, UDP6 };
	static const char *const targets[] = { "", " multicast", " broadcast" };
	enum type type;
	size_t i, j;

	setvbuf(stdout, NULL, _IOLBF, 0);
	here = open("/proc/self/ns/net", O_RDONLY);
	enter("/var/run/netns/away");
	away = socket(AF_PACKET, SOCK_DGRAM, htons(ETH_P_ALL));
	check(away >= 0, "packet socket");
	for (i = 0; i < COUNT(devices); i++)
		far_index[i] = index_of(devices[i]);
	check(!setns(here, CLONE_NEWNET), "return");

	for (type = 0; type < TYPES; type++) {
		for (i = 0; i < COUNT(tests); i++) {
			const struct test *test = &tests[i];
			int frames[COUNT(devices)], error, total = 0;
			char text[64];
			bool good;

			if (is_v6(type) && test->target == BROADCAST)
				continue;
			snprintf(text, sizeof(text), "scope-%d-%zu-end", type, i);
			error = try(type, test, text);
			count(text, !error, frames);
			for (j = 0; j < COUNT(devices); j++)
				total += frames[j];
			good = error == test->error && total == !test->error &&
			       frames[test->to] == total;
			done++;
			refused += error == EINVAL && !total;
			escaped += test->error == EINVAL && total;
			failed += !good;
			if (report || !good)
				printf("%s%s, bound to %s, names %s: %s, %d frame(s)%s%s\n",
				       type_names[type], targets[test->target],
				       test->bound ?: "nothing", test->named ?: "nothing",
				       name_of(error), total, good ? "" : ", expected ",
				       good ? "" : name_of(test->error));
		}
	}
	for (j = 0; j < COUNT(echo_types); j++) {
		for (i = 0; i < COUNT(echoes); i++) {
			int error = echo(echo_types[j], echoes[i].bound, echoes[i].device);

			done++;
			failed += !!error;
			if (report || error)
				printf("%s, bound to %s, echo to %s: %s\n",
				       type_names[echo_types[j]], echoes[i].bound ?: "nothing",
				       devices[echoes[i].device],
				       error ? strerrorname_np(error) : "answered");
		}
	}
	printf("pktinfo: %d cases, %d refused with EINVAL and no frame, %d left the binding, %d differ\n",
	       done, refused, escaped, failed);
	failed += follow_all();
	return !report && failed;
}
