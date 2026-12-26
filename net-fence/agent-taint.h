/* SPDX-License-Identifier: GPL-2.0-only */
/* Shared definitions for the in-kernel agent taint BPF LSM program and loader. */
#ifndef LINUX_RG_AGENT_TAINT_H
#define LINUX_RG_AGENT_TAINT_H

#define AGENT_TAINT_COMM 16
#define AGENT_TAINT_MAX_SENSITIVE 1024
#define AGENT_TAINT_MAX_DIR_DEPTH 8
#define AGENT_TAINT_MAX_CGRP_DEPTH 8
#define AGENT_TAINT_PATH_MAX 256

/* Per-cgroup taint bitmask flags (monotonic once latched). */
#define AGENT_TAINT_SECRET_READ (1U << 0)

/* Sensitive inode map entry flags. */
#define AGENT_SENSITIVE_FILE (1U << 0)
#define AGENT_SENSITIVE_DIR (1U << 1)

/* Key for sensitive_inodes hash map.
 * dev is new_encode_dev(inode->i_sb->s_dev). On Btrfs, stat.st_dev is an
 * anonymous device and does not match s_dev, so the loader reads MAJOR:MINOR
 * from /proc/self/mountinfo using statx.stx_mnt_id.
 */
struct agent_taint_inode_key {
	__u64 dev;
	__u64 ino;
};

/* Per-cgroup taint state stored in BPF_MAP_TYPE_CGRP_STORAGE. */
struct agent_taint_state {
	__u32 taint_flags;
	__u32 pad;
	__u64 first_taint_ns;
	__u64 taint_ino;
};

/* Per-hook counters in the hits array map. */
enum agent_taint_way {
	AGENT_TAINT_WAY_SECRET_OPEN,
	AGENT_TAINT_WAY_CONNECT_DENY,
	AGENT_TAINT_WAY_SENDMSG_DENY,
	AGENT_TAINT_WAY_FD_RECV_DENY,
	AGENT_TAINT_WAY_COUNT,
};

/* Audit events emitted to the BPF ringbuf map. */
enum agent_taint_event_type {
	AGENT_EVENT_TAINT = 1,
	AGENT_EVENT_DENY_CONNECT = 2,
	AGENT_EVENT_DENY_SENDMSG = 3,
	AGENT_EVENT_DENY_FD_RECV = 4,
};

struct agent_taint_event {
	__u64 timestamp_ns;
	__u64 cgroup_id;
	__u64 ino;
	__u32 event_type;
	__u32 pid;
	__u32 uid;
	__u16 family;
	__u16 port;
	__u8 addr[16];
	__u8 denied;
	__u8 pad[7];
	char comm[AGENT_TAINT_COMM];
};

#ifndef __always_inline
#define __always_inline inline __attribute__((__always_inline__))
#endif

/* new_encode_dev() from include/linux/kdev_t.h (12-bit major, 20-bit minor). */
static __always_inline __u32 agent_taint_encode_dev(__u32 dev)
{
	__u32 major = dev >> 20;
	__u32 minor = dev & 0xfffffU;

	return (minor & 0xffU) | (major << 8) | ((minor & ~0xffU) << 12);
}

#endif
