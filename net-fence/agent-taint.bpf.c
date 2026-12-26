// SPDX-License-Identifier: GPL-2.0-only
/*
 * In-kernel AI-agent "lethal trifecta" anti-exfiltration taint tracking.
 *
 * Hooks:
 *   - lsm_cgroup/file_open (non-sleepable, 1=allow / 0=deny):
 *       latches AGENT_TAINT_SECRET_READ on the target cgroup when any task in
 *       that cgroup (or any descendant) opens a sensitive file or a file under
 *       a marked sensitive directory.
 *   - lsm_cgroup/file_receive (non-sleepable, 1=allow / 0=deny):
 *       taints on receiving a sensitive file FD and denies receiving
 *       non-loopback AF_INET/AF_INET6 socket FDs via SCM_RIGHTS into a tainted
 *       cgroup.
 *   - lsm/socket_connect (non-sleepable global LSM, 0=allow / -EPERM=deny):
 *       checks the calling task's cgroup (and target ancestor), so any tainted
 *       task calling connect() on any socket FD (including inherited FDs
 *       created outside the cgroup) is restricted to AF_UNIX and loopback.
 *   - lsm/socket_sendmsg (non-sleepable global LSM, 0=allow / -EPERM=deny):
 *       checks the calling task's cgroup (and target ancestor), closing both
 *       the socket-cgroup vs task-cgroup bypass on inherited/SCM_RIGHTS FDs
 *       and the established-TCP msg_name spoof bypass: on SOCK_STREAM sockets,
 *       a spoofed loopback/AF_UNSPEC/AF_UNIX msg_name never overrides the
 *       connected peer check (skc_daddr / skc_v6_daddr).
 */
#include "vmlinux.h"
#include <bpf/bpf_core_read.h>
#include <bpf/bpf_endian.h>
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include "agent-taint.h"

char LICENSE[] SEC("license") = "GPL";

#define EPERM 1
#define AF_UNSPEC 0
#define AF_UNIX 1
#define AF_INET 2
#define AF_INET6 10
#define SOCK_STREAM_VAL 1
#define SOCK_DGRAM_VAL 2
#define TCP_CLOSE_VAL 7
#define S_IFMT 0170000
#define S_IFSOCK 0140000

extern struct cgroup *bpf_cgroup_ancestor(struct cgroup *cgrp, int level) __ksym;
extern void bpf_cgroup_release(struct cgroup *cgrp) __ksym;

/* Frozen before attach: changing mode or target requires a new load. */
const volatile bool audit;
const volatile __u64 target_cgroup_id;
const volatile __s32 target_cgroup_level = -1;
const volatile char target_cgroup[AGENT_TAINT_PATH_MAX];

/* Sensitive files and directories populated by userspace before attach. */
struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, AGENT_TAINT_MAX_SENSITIVE);
	__type(key, struct agent_taint_inode_key);
	__type(value, __u32);
} sensitive_inodes SEC(".maps");

/* Per-cgroup taint state, pre-seeded on the attached target cgroup. */
struct {
	__uint(type, BPF_MAP_TYPE_CGRP_STORAGE);
	__uint(map_flags, BPF_F_NO_PREALLOC);
	__type(key, int);
	__type(value, struct agent_taint_state);
} cgroup_taint SEC(".maps");

/* Per-hook event and denial counters. */
struct {
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__uint(max_entries, AGENT_TAINT_WAY_COUNT);
	__type(key, __u32);
	__type(value, __u64);
} hits SEC(".maps");

/* Audit event stream for taint transitions and egress denials. */
struct {
	__uint(type, BPF_MAP_TYPE_RINGBUF);
	__uint(max_entries, 256 * 1024);
} events SEC(".maps");

static __always_inline void count_hit(__u32 way)
{
	__u64 *count = bpf_map_lookup_elem(&hits, &way);

	if (count)
		__sync_fetch_and_add(count, 1);
}

static __always_inline void emit_event(__u32 type, __u64 ino, __u16 family,
				       __u16 port, const void *addr,
				       __u32 addr_len, bool denied)
{
	struct agent_taint_event *ev;

	ev = bpf_ringbuf_reserve(&events, sizeof(*ev), 0);
	if (!ev)
		return;
	ev->timestamp_ns = bpf_ktime_get_boot_ns();
	ev->cgroup_id = bpf_get_current_cgroup_id();
	ev->ino = ino;
	ev->event_type = type;
	ev->pid = (__u32)(bpf_get_current_pid_tgid() >> 32);
	ev->uid = (__u32)bpf_get_current_uid_gid();
	ev->family = family;
	ev->port = port;
	__builtin_memset(ev->addr, 0, sizeof(ev->addr));
	if (addr && addr_len == 4)
		__builtin_memcpy(ev->addr, addr, 4);
	else if (addr && addr_len == 16)
		__builtin_memcpy(ev->addr, addr, 16);
	ev->denied = denied ? 1 : 0;
	__builtin_memset(ev->pad, 0, sizeof(ev->pad));
	bpf_get_current_comm(ev->comm, sizeof(ev->comm));
	bpf_ringbuf_submit(ev, 0);
}

static __always_inline __u64 cgroup_id_of(struct cgroup *cgrp)
{
	return BPF_CORE_READ(cgrp, kn, id);
}

static __always_inline bool set_taint_state(struct agent_taint_state *state,
					    __u64 ino)
{
	__u32 prev = __sync_fetch_and_or(&state->taint_flags,
					 AGENT_TAINT_SECRET_READ);

	if (!(prev & AGENT_TAINT_SECRET_READ)) {
		state->first_taint_ns = bpf_ktime_get_boot_ns();
		state->taint_ino = ino;
		return true;
	}
	return false;
}

static __always_inline bool mark_tainted(__u64 ino)
{
	struct task_struct *task = bpf_get_current_task_btf();
	struct css_set *cgroups;
	struct cgroup *cgrp;
	struct agent_taint_state *state;
	int level, step;

	if (!task)
		return false;
	cgroups = task->cgroups;
	if (!cgroups)
		return false;
	cgrp = cgroups->dfl_cgrp;
	if (!cgrp)
		return false;

	if (cgroup_id_of(cgrp) == target_cgroup_id) {
		state = bpf_cgrp_storage_get(&cgroup_taint, cgrp, NULL,
					     BPF_LOCAL_STORAGE_GET_F_CREATE);
		if (!state)
			return false;
		return set_taint_state(state, ino);
	}

	level = BPF_CORE_READ(cgrp, level);
	if (target_cgroup_level >= 0 && level > target_cgroup_level) {
		struct cgroup *anc = bpf_cgroup_ancestor(cgrp, target_cgroup_level);

		if (anc) {
			bool matched = cgroup_id_of(anc) == target_cgroup_id;
			bool newly = false;

			if (matched) {
				state = bpf_cgrp_storage_get(&cgroup_taint, anc,
							     NULL,
							     BPF_LOCAL_STORAGE_GET_F_CREATE);
				if (state)
					newly = set_taint_state(state, ino);
			}
			bpf_cgroup_release(anc);
			if (matched)
				return newly;
		}
	}

	/* Fallback when level metadata is unavailable (e.g. nested cgroupns). */
	for (step = 1; step <= AGENT_TAINT_MAX_CGRP_DEPTH; step++) {
		struct cgroup *anc;
		int target = level - step;

		if (target < 0)
			break;
		anc = bpf_cgroup_ancestor(cgrp, target);
		if (!anc)
			continue;
		if (cgroup_id_of(anc) == target_cgroup_id) {
			bool newly = false;

			state = bpf_cgrp_storage_get(&cgroup_taint, anc, NULL,
						     BPF_LOCAL_STORAGE_GET_F_CREATE);
			if (state)
				newly = set_taint_state(state, ino);
			bpf_cgroup_release(anc);
			return newly;
		}
		bpf_cgroup_release(anc);
	}

	return false;
}

static __always_inline bool is_tainted(void)
{
	struct task_struct *task = bpf_get_current_task_btf();
	struct css_set *cgroups;
	struct cgroup *cgrp;
	struct agent_taint_state *state;
	int level, step;

	if (!task)
		return false;
	cgroups = task->cgroups;
	if (!cgroups)
		return false;
	cgrp = cgroups->dfl_cgrp;
	if (!cgrp)
		return false;

	if (cgroup_id_of(cgrp) == target_cgroup_id) {
		state = bpf_cgrp_storage_get(&cgroup_taint, cgrp, NULL, 0);
		return state && (state->taint_flags & AGENT_TAINT_SECRET_READ) != 0;
	}

	level = BPF_CORE_READ(cgrp, level);
	if (target_cgroup_level >= 0) {
		struct cgroup *anc;

		if (level <= target_cgroup_level)
			return false;
		anc = bpf_cgroup_ancestor(cgrp, target_cgroup_level);
		if (!anc)
			return false;
		if (cgroup_id_of(anc) == target_cgroup_id) {
			bool tainted = false;

			state = bpf_cgrp_storage_get(&cgroup_taint, anc, NULL, 0);
			if (state)
				tainted = (state->taint_flags &
					   AGENT_TAINT_SECRET_READ) != 0;
			bpf_cgroup_release(anc);
			return tainted;
		}
		bpf_cgroup_release(anc);
		return false;
	}

	for (step = 1; step <= AGENT_TAINT_MAX_CGRP_DEPTH; step++) {
		struct cgroup *anc;
		int target = level - step;

		if (target < 0)
			break;
		anc = bpf_cgroup_ancestor(cgrp, target);
		if (!anc)
			continue;
		if (cgroup_id_of(anc) == target_cgroup_id) {
			bool tainted = false;

			state = bpf_cgrp_storage_get(&cgroup_taint, anc, NULL, 0);
			if (state)
				tainted = (state->taint_flags &
					   AGENT_TAINT_SECRET_READ) != 0;
			bpf_cgroup_release(anc);
			return tainted;
		}
		bpf_cgroup_release(anc);
	}
	return false;
}

static __always_inline bool inode_is_sensitive(struct inode *inode,
					       bool dir_only,
					       __u64 *matched_ino)
{
	struct super_block *sb;
	struct agent_taint_inode_key key = {};
	__u32 *flags;

	if (!inode)
		return false;
	sb = BPF_CORE_READ(inode, i_sb);
	if (!sb)
		return false;
	key.dev = agent_taint_encode_dev((__u32)BPF_CORE_READ(sb, s_dev));
	key.ino = BPF_CORE_READ(inode, i_ino);
	if (!key.ino)
		return false;
	flags = bpf_map_lookup_elem(&sensitive_inodes, &key);
	if (!flags)
		return false;
	if (dir_only && !(*flags & AGENT_SENSITIVE_DIR))
		return false;
	*matched_ino = key.ino;
	return true;
}

static __always_inline bool file_is_sensitive(struct file *file,
					      __u64 *matched_ino)
{
	struct inode *inode;
	struct dentry *dentry;
	int depth;

	if (!file)
		return false;
	inode = BPF_CORE_READ(file, f_inode);
	if (inode_is_sensitive(inode, false, matched_ino))
		return true;

	dentry = BPF_CORE_READ(file, f_path.dentry);
	for (depth = 0; depth < AGENT_TAINT_MAX_DIR_DEPTH && dentry; depth++) {
		struct dentry *parent = BPF_CORE_READ(dentry, d_parent);
		struct inode *dir_inode;

		if (!parent || parent == dentry)
			break;
		dir_inode = BPF_CORE_READ(parent, d_inode);
		if (inode_is_sensitive(dir_inode, true, matched_ino))
			return true;
		dentry = parent;
	}
	return false;
}

static __always_inline bool ipv4_is_loopback(__be32 addr)
{
	return (bpf_ntohl(addr) & 0xff000000U) == 0x7f000000U;
}

static __always_inline bool ipv6_is_loopback(const __u32 addr[4])
{
	/* ::1 */
	if (addr[0] == 0 && addr[1] == 0 && addr[2] == 0 &&
	    addr[3] == bpf_htonl(1U))
		return true;
	/* ::ffff:127.0.0.0/104 */
	if (addr[0] == 0 && addr[1] == 0 &&
	    addr[2] == bpf_htonl(0x0000ffffU) &&
	    (bpf_ntohl(addr[3]) & 0xff000000U) == 0x7f000000U)
		return true;
	return false;
}

/*
 * Check a destination sockaddr for socket_connect (strict_ip=false: allows
 * AF_UNIX and AF_UNSPEC disconnect) or socket_sendmsg on AF_INET/AF_INET6
 * (strict_ip=true: requires explicit AF_INET/AF_INET6 loopback address;
 * rejects AF_UNSPEC, AF_UNIX, and truncated/unreadable addresses).
 * Returns true to allow, false to deny.
 */
static __always_inline bool allow_sockaddr(const void *addr, int addrlen,
					   bool strict_ip, __u32 way,
					   __u32 event_type)
{
	__u16 family = 0;

	if (!addr || addrlen < (int)sizeof(family)) {
		if (!strict_ip)
			return true;
		count_hit(way);
		emit_event(event_type, 0, 0, 0, NULL, 0, !audit);
		return audit;
	}
	if (bpf_probe_read_kernel(&family, sizeof(family), addr)) {
		count_hit(way);
		emit_event(event_type, 0, 0, 0, NULL, 0, !audit);
		return audit;
	}
	if (!strict_ip && (family == AF_UNIX || family == AF_UNSPEC))
		return true;
	if (family == AF_INET) {
		struct sockaddr_in sin = {};

		if (addrlen < (int)sizeof(sin) ||
		    bpf_probe_read_kernel(&sin, sizeof(sin), addr)) {
			count_hit(way);
			emit_event(event_type, 0, AF_INET, 0, NULL, 0, !audit);
			return audit;
		}
		if (ipv4_is_loopback(sin.sin_addr.s_addr))
			return true;
		count_hit(way);
		emit_event(event_type, 0, AF_INET, bpf_ntohs(sin.sin_port),
			   &sin.sin_addr.s_addr, 4, !audit);
		return audit;
	}
	if (family == AF_INET6) {
		struct sockaddr_in6 sin6 = {};

		if (addrlen < (int)sizeof(sin6) ||
		    bpf_probe_read_kernel(&sin6, sizeof(sin6), addr)) {
			count_hit(way);
			emit_event(event_type, 0, AF_INET6, 0, NULL, 0, !audit);
			return audit;
		}
		if (ipv6_is_loopback(sin6.sin6_addr.in6_u.u6_addr32))
			return true;
		count_hit(way);
		emit_event(event_type, 0, AF_INET6, bpf_ntohs(sin6.sin6_port),
			   &sin6.sin6_addr.in6_u.u6_addr32, 16, !audit);
		return audit;
	}
	if (strict_ip) {
		/* Reject AF_UNSPEC / AF_UNIX / unknown families on IP sendmsg. */
		count_hit(way);
		emit_event(event_type, 0, family, 0, NULL, 0, !audit);
		return audit;
	}
	return true;
}

/* Check peer address on an AF_INET/AF_INET6 sock. Returns true to allow. */
static __always_inline bool allow_sock_peer(struct sock *sk, __u32 way,
					    __u32 event_type)
{
	__u16 family;

	if (!sk)
		return true;
	family = BPF_CORE_READ(sk, __sk_common.skc_family);
	if (family == AF_UNIX)
		return true;
	if (family == AF_INET) {
		__be32 daddr = BPF_CORE_READ(sk, __sk_common.skc_daddr);
		__be16 dport = BPF_CORE_READ(sk, __sk_common.skc_dport);

		if (ipv4_is_loopback(daddr))
			return true;
		count_hit(way);
		emit_event(event_type, 0, AF_INET, bpf_ntohs(dport),
			   &daddr, 4, !audit);
		return audit;
	}
	if (family == AF_INET6) {
		struct in6_addr daddr6 = {};
		__be16 dport = BPF_CORE_READ(sk, __sk_common.skc_dport);

		BPF_CORE_READ_INTO(&daddr6, sk, __sk_common.skc_v6_daddr);
		if (ipv6_is_loopback(daddr6.in6_u.u6_addr32))
			return true;
		count_hit(way);
		emit_event(event_type, 0, AF_INET6, bpf_ntohs(dport),
			   &daddr6.in6_u.u6_addr32, 16, !audit);
		return audit;
	}
	return true;
}

/* lsm_cgroup hooks: return 1 = allow, 0 = deny (-EPERM). */
SEC("lsm_cgroup/file_open")
int BPF_PROG(on_file_open, struct file *file)
{
	__u64 matched_ino = 0;

	if (file_is_sensitive(file, &matched_ino)) {
		count_hit(AGENT_TAINT_WAY_SECRET_OPEN);
		mark_tainted(matched_ino);
		emit_event(AGENT_EVENT_TAINT, matched_ino, 0, 0, NULL, 0, false);
	}
	return 1;
}

SEC("lsm_cgroup/file_receive")
int BPF_PROG(on_file_receive, struct file *file)
{
	struct inode *inode;
	__u16 mode;
	__u64 matched_ino = 0;

	if (!file)
		return 1;
	if (file_is_sensitive(file, &matched_ino)) {
		count_hit(AGENT_TAINT_WAY_SECRET_OPEN);
		mark_tainted(matched_ino);
		emit_event(AGENT_EVENT_TAINT, matched_ino, 0, 0, NULL, 0, false);
	}
	if (!is_tainted())
		return 1;

	inode = BPF_CORE_READ(file, f_inode);
	if (!inode)
		return 1;
	mode = BPF_CORE_READ(inode, i_mode);
	if ((mode & S_IFMT) != S_IFSOCK)
		return 1;

	{
		struct socket *sock = (struct socket *)BPF_CORE_READ(file, private_data);
		struct sock *sk;

		if (!sock)
			return 1;
		sk = BPF_CORE_READ(sock, sk);
		return allow_sock_peer(sk, AGENT_TAINT_WAY_FD_RECV_DENY,
				       AGENT_EVENT_DENY_FD_RECV) ? 1 : 0;
	}
}

/* Global lsm hooks: return 0 = allow, -EPERM = deny.
 * Keyed on the calling task's cgroup (including descendants), so inherited and
 * pre-taint SCM_RIGHTS socket FDs created outside the cgroup cannot bypass.
 */
SEC("lsm/socket_connect")
int BPF_PROG(on_socket_connect, struct socket *sock, struct sockaddr *address,
	     int addrlen)
{
	if (!is_tainted())
		return 0;
	return allow_sockaddr(address, addrlen, false,
			      AGENT_TAINT_WAY_CONNECT_DENY,
			      AGENT_EVENT_DENY_CONNECT) ? 0 : -EPERM;
}

SEC("lsm/socket_sendmsg")
int BPF_PROG(on_socket_sendmsg, struct socket *sock, struct msghdr *msg,
	     int size)
{
	struct sock *sk;
	__u16 family;
	short sock_type;
	void *msg_name;
	int msg_namelen;

	if (!is_tainted())
		return 0;
	sk = BPF_CORE_READ(sock, sk);
	if (!sk)
		return 0;
	family = BPF_CORE_READ(sk, __sk_common.skc_family);
	if (family == AF_UNIX)
		return 0;
	if (family != AF_INET && family != AF_INET6)
		return 0;

	sock_type = BPF_CORE_READ(sock, type);
	msg_name = BPF_CORE_READ(msg, msg_name);
	msg_namelen = BPF_CORE_READ(msg, msg_namelen);

	/*
	 * On datagram sockets, msg_name overrides the destination when set
	 * (and AF_UNSPEC is rejected by strict_ip=true so udp_sendmsg cannot
	 * send using a spoofed AF_UNSPEC header).
	 */
	if (sock_type == SOCK_DGRAM_VAL) {
		if (msg_name && msg_namelen > 0)
			return allow_sockaddr(msg_name, msg_namelen, true,
					      AGENT_TAINT_WAY_SENDMSG_DENY,
					      AGENT_EVENT_DENY_SENDMSG) ? 0 : -EPERM;
		return allow_sock_peer(sk, AGENT_TAINT_WAY_SENDMSG_DENY,
				       AGENT_EVENT_DENY_SENDMSG) ? 0 : -EPERM;
	}

	/*
	 * On SOCK_STREAM (TCP) and other connection-oriented sockets, the
	 * established send path ignores msg_name and transmits to skc_daddr /
	 * skc_v6_daddr. Never let a loopback, AF_UNSPEC, or AF_UNIX msg_name
	 * bypass the connected peer check. Only an unconnected (TCP_CLOSE)
	 * MSG_FASTOPEN send uses msg_name as its destination.
	 */
	{
		unsigned char sk_state = BPF_CORE_READ(sk, __sk_common.skc_state);

		if (sk_state == TCP_CLOSE_VAL && msg_name && msg_namelen > 0)
			return allow_sockaddr(msg_name, msg_namelen, true,
					      AGENT_TAINT_WAY_SENDMSG_DENY,
					      AGENT_EVENT_DENY_SENDMSG) ? 0 : -EPERM;
		if (!allow_sock_peer(sk, AGENT_TAINT_WAY_SENDMSG_DENY,
				     AGENT_EVENT_DENY_SENDMSG))
			return -EPERM;
		if (msg_name && msg_namelen > 0 &&
		    !allow_sockaddr(msg_name, msg_namelen, true,
				    AGENT_TAINT_WAY_SENDMSG_DENY,
				    AGENT_EVENT_DENY_SENDMSG))
			return -EPERM;
		return 0;
	}
}
