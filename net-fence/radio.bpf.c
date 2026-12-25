// SPDX-License-Identifier: GPL-2.0-only
/*
 * Keeps what the radios hear from programs without privilege: the access points
 * around the machine, the current link, and the Bluetooth devices nearby.
 *
 * The privileged are those with CAP_NET_ADMIN in the initial user namespace,
 * and those whose effective user is in exempt_uids. A user can have every
 * capability in a user namespace of its own, so those do not count.
 *
 * Fine timing is narrower than a scan. A privileged caller is still refused
 * NL80211_CMD_PEER_MEASUREMENT_START and NL80211_CMD_GET_FTM_RESPONDER_STATS
 * unless the executable inode was named when the fence was loaded. The
 * process name is not consulted: prctl and a symlink do not change the inode.
 * An exempt uid is not enough for those commands.
 *
 * The kernel answers these reads for everyone, by nl80211 and by the wireless
 * extensions. Both also send events, so a filter on requests is not enough.
 */
#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include <bpf/bpf_core_read.h>
#include "fence.h"
#include "record.bpf.h"

char LICENSE[] SEC("license") = "GPL";

#define NET_ADMIN (1ULL << 12) /* CAP_NET_ADMIN */
#define NET_RAW (1ULL << 13) /* CAP_NET_RAW */
#define AF_NETLINK 16
#define AF_PACKET 17
#define AF_BLUETOOTH 31
#define BTPROTO_HCI 1
#define NETLINK_ROUTE 0
#define NETLINK_GENERIC 16
#define RTM_NEWLINK 16
#define NLA_TYPE_MASK 0x3fff /* without NLA_F_NESTED and NLA_F_NET_BYTEORDER */
#define SIOCIWFIRST 0x8b00
#define SIOCIWLAST 0x8bff
#define S_IFMT 0170000
#define S_IFSOCK 0140000

const volatile __u32 exempt_uids[FENCE_EXEMPT];
const volatile __u32 exempt_count;

/*
 * The numbers that nl80211 has or had. The family gets a new number each time
 * cfg80211 loads. The loader adds the present one, on_register the later ones.
 */
struct {
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__uint(max_entries, FENCE_GENL_IDS);
	__type(key, __u32);
	__type(value, __u32);
} nl80211_ids SEC(".maps");

/* Inodes allowed to send a fine timing command. The loader fills this. */
struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, FENCE_FTM_BINS);
	__type(key, struct ftm_bin);
	__type(value, __u32);
} ftm_bins SEC(".maps");

/*
 * Whether the creator of a netlink socket was privileged. A message arrives in
 * the context of its sender, so this cannot be asked then.
 */
struct {
	__uint(type, BPF_MAP_TYPE_SK_STORAGE);
	__uint(map_flags, BPF_F_NO_PREALLOC);
	__type(key, int);
	__type(value, __u32);
} creator SEC(".maps");

static __always_inline bool privileged(const struct cred *cred, __u64 caps)
{
	__u32 uid = BPF_CORE_READ(cred, euid.val), i;

	if (!BPF_CORE_READ(cred, user_ns, level) &&
	    (BPF_CORE_READ(cred, cap_effective.val) & caps))
		return true;
	for (i = 0; i < FENCE_EXEMPT && i < exempt_count; i++)
		if (exempt_uids[i] == uid)
			return true;
	return false;
}

static __always_inline bool caller_privileged(__u64 caps)
{
	return privileged(BPF_CORE_READ(bpf_get_current_task_btf(), cred), caps);
}

static __always_inline __u32 caller(void)
{
	return bpf_get_current_uid_gid();
}

static __always_inline bool is_nl80211(__u32 type)
{
	__u32 *known = bpf_map_lookup_elem(&nl80211_ids, &type);

	return known && *known;
}

/* NL80211_CMD_PEER_MEASUREMENT_START and the responder-stats read.
 * Both are fine timing. An exempt uid is not a supplicant.
 */
static __always_inline bool peer_measurement(__u8 cmd)
{
	return cmd == FENCE_NL80211_PMSR_START ||
	       cmd == FENCE_NL80211_GET_FTM_RESPONDER_STATS;
}

/* Where a walk through a buffer of netlink messages stands. */
struct walk {
	const unsigned char *data;
	__u32 len;
	__u32 message; /* the next message */
	__u32 attr, attr_end; /* the next attribute of a link message */
	bool route;
	bool full; /* do not stop at the first nl80211 message */
	bool cmds; /* read the generic netlink command */
	bool ended;
	bool found;
	bool ftm;
};

/*
 * One step reads one message header or one attribute. The bounds are those of
 * netlink_rcv_skb(): what the kernel does not read ends the walk as well.
 */
static long walk_step(__u64 i, struct walk *w)
{
	struct nlmsghdr h;
	struct nlattr a;

	if (w->attr + sizeof(a) <= w->attr_end) {
		if (bpf_probe_read_kernel(&a, sizeof(a), w->data + w->attr))
			return 1;
		if (a.nla_len < sizeof(a) || a.nla_len > w->attr_end - w->attr) {
			w->attr_end = 0;
			return 0;
		}
		if ((a.nla_type & NLA_TYPE_MASK) == IFLA_WIRELESS) {
			w->found = true;
			return 1;
		}
		w->attr += (a.nla_len + 3) & ~3u;
		return 0;
	}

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
	if (!w->route && is_nl80211(h.nlmsg_type)) {
		w->found = true;
		if (w->cmds) {
			__u8 cmd = 0;

			/* The generic netlink command is the first byte after nlmsghdr. */
			if (h.nlmsg_len < sizeof(h) + 1)
				return 1;
			if (bpf_probe_read_kernel(&cmd, sizeof(cmd),
						  w->data + w->message + sizeof(h)))
				return 1;
			/* NL80211_CMD_PEER_MEASUREMENT_START carries 802.11az
			 * ranging, and the answer can include an LCI civic
			 * location. A scan privilege does not allow it.
			 */
			if (peer_measurement(cmd)) {
				w->ftm = true;
				return 1;
			}
		}
		if (!w->full)
			return 1;
	}
	if (w->route && h.nlmsg_type == RTM_NEWLINK) {
		w->attr = w->message + sizeof(h) + sizeof(struct ifinfomsg);
		w->attr_end = w->message + h.nlmsg_len;
	}
	w->message += (h.nlmsg_len + 3) & ~3u;
	return 0;
}

/*
 * Whether a buffer holds an nl80211 message or, for rtnetlink, an event of the
 * wireless extensions. A buffer that cannot be read to its end counts as one.
 */
static __always_inline bool tells_radio(struct sk_buff *skb, bool route)
{
	struct walk w = { .data = skb->data, .len = skb->len, .route = route };

	if (skb->data_len || w.len > 1 << 24)
		return true;
	/* An attribute has at least 4 bytes, and one more step sees the end. */
	bpf_loop(w.len / 4 + 2, walk_step, &w, 0);
	return w.found || !w.ended;
}

/* One pass over a generic netlink buffer. Sets found and ftm.
 * A buffer that cannot be read to its end counts as fine timing.
 */
static __always_inline bool classify(struct sk_buff *skb, struct walk *w)
{
	*w = (struct walk){
		.data = skb->data,
		.len = skb->len,
		.full = true,
		.cmds = true,
	};
	if (skb->data_len || w->len > 1 << 24)
		return true;
	bpf_loop(w->len / 4 + 2, walk_step, w, 0);
	return w->ftm || !w->ended;
}

/* CAP_NET_ADMIN in the initial user namespace, and an allowed executable.
 * The inode is exe_file's, so the process name cannot stand in for it.
 * An exempt uid can still scan. It cannot start a measurement.
 */
static __always_inline bool ftm_allowed(void)
{
	struct task_struct *task = bpf_get_current_task_btf();
	const struct cred *cred = BPF_CORE_READ(task, cred);
	struct mm_struct *mm;
	struct file *exe;
	struct inode *inode;
	struct super_block *sb;
	struct ftm_bin key = {};

	if (!cred || BPF_CORE_READ(cred, user_ns, level))
		return false;
	if (!(BPF_CORE_READ(cred, cap_effective.val) & NET_ADMIN))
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
	return bpf_map_lookup_elem(&ftm_bins, &key);
}

SEC("fexit/genl_register_family")
int BPF_PROG(on_register, struct genl_family *family, int ret)
{
	static const char name[] = "nl80211";
	char have[sizeof(name)] = {};
	__u32 id, one = 1;

	if (ret)
		return 0;
	bpf_probe_read_kernel(have, sizeof(have), family->name);
	if (bpf_strncmp(have, sizeof(have), name))
		return 0;
	id = family->id;
	bpf_map_update_elem(&nl80211_ids, &id, &one, BPF_ANY);
	return 0;
}

SEC("lsm/socket_post_create")
int BPF_PROG(on_socket, struct socket *sock, int family, int type, int protocol, int kern)
{
	struct sock *sk = sock->sk;
	__u32 value;

	if (kern || family != AF_NETLINK || !sk)
		return 0;
	value = caller_privileged(NET_ADMIN);
	bpf_sk_storage_get(&creator, sk, &value, BPF_SK_STORAGE_GET_F_CREATE);
	return 0;
}

SEC("lsm/netlink_send")
int BPF_PROG(on_send, struct sock *sk, struct sk_buff *skb)
{
	struct walk w = {};

	if (sk->sk_protocol != NETLINK_GENERIC)
		return 0;
	/* The supplicant is not walked. Everyone else is walked once. */
	if (ftm_allowed())
		return 0;
	if (classify(skb, &w))
		return refuse(WAY_FTM_START, caller(), true) ? -EPERM : 0;
	if (caller_privileged(NET_ADMIN) || !w.found)
		return 0;
	return refuse(WAY_NL80211_SEND, caller(), true) ? -EPERM : 0;
}

SEC("lsm/socket_sock_rcv_skb")
int BPF_PROG(on_receive, struct sock *sk, struct sk_buff *skb)
{
	const struct cred *cred;
	__u32 *known;
	bool route, trusted;

	if (sk->__sk_common.skc_family != AF_NETLINK)
		return 0;
	route = sk->sk_protocol == NETLINK_ROUTE;
	if (!route && sk->sk_protocol != NETLINK_GENERIC)
		return 0;
	known = bpf_sk_storage_get(&creator, sk, NULL, 0);
	if (known) {
		trusted = *known;
	} else {
		/* A socket from before the fence is judged by who opened it. */
		cred = BPF_CORE_READ(sk, sk_socket, file, f_cred);
		trusted = cred && privileged(cred, NET_ADMIN);
	}
	if (trusted || !tells_radio(skb, route))
		return 0;
	return refuse(route ? WAY_WEXT_EVENT : WAY_NL80211_RECEIVE,
		      sk->sk_uid.val, false) ? -EPERM : 0;
}

/* The numbers mean something else to a file that is no socket. */
static __always_inline int wireless_ioctl(struct file *file, unsigned int cmd)
{
	if (cmd < SIOCIWFIRST || cmd > SIOCIWLAST ||
	    (file->f_inode->i_mode & S_IFMT) != S_IFSOCK ||
	    caller_privileged(NET_ADMIN))
		return 0;
	return refuse(WAY_WEXT_IOCTL, caller(), true) ? -EPERM : 0;
}

SEC("lsm/file_ioctl")
int BPF_PROG(on_ioctl, struct file *file, unsigned int cmd, unsigned long arg)
{
	return wireless_ioctl(file, cmd);
}

SEC("lsm/file_ioctl_compat")
int BPF_PROG(on_ioctl_compat, struct file *file, unsigned int cmd, unsigned long arg)
{
	return wireless_ioctl(file, cmd);
}

/*
 * A raw HCI socket starts a Bluetooth inquiry for everyone. A packet socket
 * needs CAP_NET_RAW, which a user has in a namespace of its own.
 */
SEC("lsm/socket_create")
int BPF_PROG(on_create, int family, int type, int protocol, int kern)
{
	bool hci = family == AF_BLUETOOTH && protocol == BTPROTO_HCI;

	if (kern || (!hci && family != AF_PACKET) ||
	    caller_privileged(NET_ADMIN | NET_RAW))
		return 0;
	return refuse(hci ? WAY_HCI_SOCKET : WAY_PACKET_SOCKET, caller(), true) ? -EPERM : 0;
}
