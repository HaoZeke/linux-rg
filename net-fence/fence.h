/* SPDX-License-Identifier: GPL-2.0-only */
/* What the BPF programs and the loader both have to know. */
#ifndef LINUX_RG_FENCE_H
#define LINUX_RG_FENCE_H

#define FENCE_COMM 16
#define FENCE_EXEMPT 16 /* users that the radio fence can leave out */
#define FENCE_ALLOW 8 /* interfaces that one egress pin can name */
#define FENCE_SEEN 256 /* entries of the list of who ran into a fence */
#define FENCE_GENL_IDS 1024 /* GENL_MAX_ID + 1 */

/* NL80211_CMD_GET_FTM_RESPONDER_STATS and NL80211_CMD_PEER_MEASUREMENT_START.
 * The numbers are part of the netlink ABI and are not renumbered.
 */
#define FENCE_NL80211_GET_FTM_RESPONDER_STATS 130
#define FENCE_NL80211_PMSR_START 131

/* Executables allowed to start fine timing. The loader fills the map. */
#define FENCE_FTM_BINS 16

/* Executables allowed to create Bluetooth sockets. The loader fills the map. */
#define FENCE_BT_BINS 16

/* Executables allowed to read uevents and the neighbor table. */
#define FENCE_NETLINK_BINS 8

#define FENCE_AF_BLUETOOTH 31
#define FENCE_BTPROTO_L2CAP 0
#define FENCE_BTPROTO_HCI 1
#define FENCE_BTPROTO_SCO 2
#define FENCE_BTPROTO_RFCOMM 3

/* dev is new_encode_dev(inode->i_sb->s_dev). The program encodes s_dev the
 * same way before it looks an inode up. On Btrfs, stat.st_dev is not s_dev.
 */
struct ftm_bin {
	__u32 dev;
	__u32 pad;
	__u64 ino;
};

struct bt_bin {
	__u32 dev;
	__u32 pad;
	__u64 ino;
};

#ifndef __always_inline
#define __always_inline inline __attribute__((__always_inline__))
#endif

/* new_encode_dev() in include/linux/kdev_t.h. major is 12 bits, minor 20. */
static __always_inline __u32 fence_encode_dev(__u32 dev)
{
	__u32 major = dev >> 20;
	__u32 minor = dev & 0xfffff;

	return (minor & 0xff) | (major << 8) | ((minor & ~0xff) << 12);
}

/* The ways that a fence closes. Each one has a counter. */
enum fence_way {
	WAY_NL80211_SEND,
	WAY_NL80211_RECEIVE,
	WAY_WEXT_IOCTL,
	WAY_WEXT_EVENT,
	WAY_HCI_SOCKET,
	WAY_PACKET_SOCKET,
	WAY_EGRESS,
	WAY_GROUP_JOIN,
	WAY_SOCKET_FAMILY,
	WAY_FTM_START,
	WAY_BT_SOCKET,
	WAY_NETLINK_UEVENT,
	WAY_NETLINK_NEIGH,
	WAY_COUNT,
};

/* Who ran into a fence. For a packet, only the owner of the socket is known. */
struct fence_who {
	__u32 way;
	__u32 uid;
	char comm[FENCE_COMM];
};

#endif
