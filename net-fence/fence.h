/* SPDX-License-Identifier: GPL-2.0-only */
/* What the BPF programs and the loader both have to know. */
#ifndef LINUX_RG_FENCE_H
#define LINUX_RG_FENCE_H

#define FENCE_COMM 16
#define FENCE_EXEMPT 16 /* users that the radio fence can leave out */
#define FENCE_ALLOW 8 /* interfaces that one egress pin can name */
#define FENCE_SEEN 256 /* entries of the list of who ran into a fence */
#define FENCE_GENL_IDS 1024 /* GENL_MAX_ID + 1 */

/* NL80211_CMD_PEER_MEASUREMENT_START in include/uapi/linux/nl80211.h.
 * The number is part of the netlink ABI and is not renumbered.
 */
#define FENCE_NL80211_PMSR_START 131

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
	WAY_COUNT,
};

/* Who ran into a fence. For a packet, only the owner of the socket is known. */
struct fence_who {
	__u32 way;
	__u32 uid;
	char comm[FENCE_COMM];
};

#endif
