// SPDX-License-Identifier: GPL-2.0-only
/*
 * Opt-in netlink privacy for one cgroup and the cgroups below it.
 *
 * An unprivileged process cannot open NETLINK_KOBJECT_UEVENT, so it
 * cannot watch hardware hotplug. It cannot send RTM_GETNEIGH, so it
 * cannot read the ARP and NDP neighbor table. Root and the executables
 * named when the gate was loaded still can. Other netlink traffic is
 * left alone.
 *
 * The socket is fenced in the cgroup it was created in. Load this with
 * linux-rg-fence netlink. The radio unit does not attach it.
 */
#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include <bpf/bpf_core_read.h>
#include "fence.h"
#include "record.bpf.h"
#include "netlink_gate.h"

char LICENSE[] SEC("license") = "GPL";

#define AF_NETLINK 16

struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, FENCE_NETLINK_BINS);
	__type(key, struct ftm_bin);
	__type(value, __u32);
} netlink_bins SEC(".maps");

static __always_inline bool exe_allowed(void)
{
	struct task_struct *task = bpf_get_current_task_btf();
	const struct cred *cred = BPF_CORE_READ(task, cred);
	struct mm_struct *mm;
	struct file *exe;
	struct inode *inode;
	struct super_block *sb;
	struct ftm_bin key = {};

	/* level is 0 only in the initial user namespace. A nested
	 * namespace cannot pass by naming an allowlisted binary.
	 */
	if (!cred || BPF_CORE_READ(cred, user_ns, level))
		return false;
	mm = BPF_CORE_READ(task, mm);
	if (!mm)
		return false;
	exe = BPF_CORE_READ(mm, exe_file);
	if (!exe)
		return false;
	inode = BPF_CORE_READ(exe, f_inode);
	if (!inode)
		return false;
	sb = BPF_CORE_READ(inode, i_sb);
	if (!sb)
		return false;
	key.dev = fence_encode_dev((__u32)BPF_CORE_READ(sb, s_dev));
	key.ino = BPF_CORE_READ(inode, i_ino);
	if (!key.ino)
		return false;
	return bpf_map_lookup_elem(&netlink_bins, &key);
}

static __always_inline bool caller_cleared(void)
{
	struct nl_gate_query q = {};

	q.uid = bpf_get_current_uid_gid();
	q.allow_bin = exe_allowed() ? 1u : 0u;
	q.enabled = 1;
	return nl_gate_privileged(&q);
}

/* Where a walk through route netlink messages stands. */
struct nl_walk {
	const unsigned char *data;
	__u32 len;
	__u32 message;
	bool ended;
	bool neigh;
};

/* One step reads one message header. A buffer that cannot be read to
 * its end is treated as a neighbor dump: the type may sit unread.
 */
static long nl_step(__u64 i, struct nl_walk *w)
{
	struct nlmsghdr h;

	if (w->message + sizeof(h) > w->len) {
		w->ended = true;
		return 1;
	}
	if (bpf_probe_read_kernel(&h, sizeof(h), w->data + w->message))
		return 1;
	if (h.nlmsg_len < sizeof(h) || h.nlmsg_len > w->len - w->message) {
		w->ended = true;
		return 1;
	}
	if (h.nlmsg_type == NL_GATE_GETNEIGH) {
		w->neigh = true;
		return 1;
	}
	w->message += (h.nlmsg_len + 3) & ~3u;
	return 0;
}

static __always_inline bool neighbor_dump(struct sk_buff *skb)
{
	struct nl_walk w = { .data = skb->data, .len = skb->len };

	if (skb->data_len || w.len > 1 << 24)
		return true;
	bpf_loop(w.len / 4 + 2, nl_step, &w, 0);
	return w.neigh || !w.ended;
}

/* A cgroup program allows with 1. Zero becomes EPERM. */
static __always_inline int deny(__u32 way)
{
	return !refuse(way, bpf_get_current_uid_gid(), true);
}

SEC("lsm_cgroup/socket_create")
int BPF_PROG(on_netlink_create, int family, int type, int protocol, int kern)
{
	struct nl_gate_query q = {};

	if (kern || family != AF_NETLINK)
		return 1;
	q.uid = bpf_get_current_uid_gid();
	q.protocol = (__u32)protocol;
	q.kern = 0;
	q.is_send = 0;
	q.allow_bin = exe_allowed() ? 1u : 0u;
	q.enabled = 1;
	if (nl_gate_decide(&q) != NL_GATE_DENY_UEVENT)
		return 1;
	return deny(WAY_NETLINK_UEVENT);
}

SEC("lsm_cgroup/netlink_send")
int BPF_PROG(on_netlink_send, struct sock *sk, struct sk_buff *skb)
{
	if (!sk || sk->sk_protocol != NL_GATE_ROUTE || !skb)
		return 1;
	if (caller_cleared())
		return 1;
	if (!neighbor_dump(skb))
		return 1;
	return deny(WAY_NETLINK_NEIGH);
}
