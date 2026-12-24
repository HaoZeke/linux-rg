// SPDX-License-Identifier: GPL-2.0-only
/*
 * Pins the traffic of a cgroup to named interfaces. A packet that is about to
 * leave by any other one is dropped, whatever chose it: a route, a socket
 * option, or the message itself. An interface that is gone matches nothing, so
 * without its tunnel the cgroup sends nothing.
 *
 * on_egress sees the packets of IP sockets. The programs on socket_create and
 * socket_setsockopt refuse what sends past it. They bind root as well.
 */
#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include "fence.h"
#include "record.bpf.h"

char LICENSE[] SEC("license") = "GPL";

#define AF_UNIX 1
#define AF_INET 2
#define AF_INET6 10
#define AF_NETLINK 16
#define SOL_IP 0
#define SOL_IPV6 41
#define IP_ADD_MEMBERSHIP 35
#define IP_ADD_SOURCE_MEMBERSHIP 39
#define MCAST_JOIN_GROUP 42
#define MCAST_JOIN_SOURCE_GROUP 46
#define IPV6_ADD_MEMBERSHIP 20
#define IPV6_JOIN_ANYCAST 27

/* An index names an interface only together with its network namespace. */
const volatile __u64 netns;
const volatile __u32 allow[FENCE_ALLOW];
const volatile __u32 allow_count;
/* The interface that sockets are bound to when they are made, or 0. */
const volatile __u32 bind_to;

SEC("cgroup_skb/egress")
int on_egress(struct __sk_buff *skb)
{
	__u32 i;

	if (bpf_get_netns_cookie(skb) == netns)
		for (i = 0; i < FENCE_ALLOW && i < allow_count; i++)
			if (allow[i] == skb->ifindex)
				return 1;
	return !refuse(WAY_EGRESS, bpf_get_socket_uid(skb), false);
}

/*
 * Without a route to the tunnel, a bound socket gets an error instead of a
 * packet that on_egress drops. A program without CAP_NET_RAW cannot undo it.
 */
SEC("cgroup/sock_create")
int on_sock(struct bpf_sock *sk)
{
	if (bind_to && !audit && bpf_get_netns_cookie(sk) == netns)
		sk->bound_dev_if = bind_to;
	return 1;
}

/*
 * No other family passes on_egress: packet and XDP sockets write to a device,
 * and Bluetooth, vsock or CAN sockets have a way out of their own.
 */
SEC("lsm_cgroup/socket_create")
int BPF_PROG(on_family, int family, int type, int protocol, int kern)
{
	if (kern || family == AF_UNIX || family == AF_INET || family == AF_INET6 ||
	    family == AF_NETLINK)
		return 1;
	return !refuse(WAY_SOCKET_FAMILY, bpf_get_current_uid_gid(), true);
}

/*
 * Who joins a multicast group makes the kernel announce it on an interface of
 * the caller's choice. That report belongs to no socket of this cgroup.
 */
SEC("lsm_cgroup/socket_setsockopt")
int BPF_PROG(on_join, struct socket *sock, int level, int optname)
{
	bool join;

	switch (optname) {
	case MCAST_JOIN_GROUP:
	case MCAST_JOIN_SOURCE_GROUP:
		join = level == SOL_IP || level == SOL_IPV6;
		break;
	case IP_ADD_MEMBERSHIP:
	case IP_ADD_SOURCE_MEMBERSHIP:
		join = level == SOL_IP;
		break;
	case IPV6_ADD_MEMBERSHIP:
	case IPV6_JOIN_ANYCAST:
		join = level == SOL_IPV6;
		break;
	default:
		join = false;
	}
	if (!join)
		return 1;
	return !refuse(WAY_GROUP_JOIN, bpf_get_current_uid_gid(), true);
}
