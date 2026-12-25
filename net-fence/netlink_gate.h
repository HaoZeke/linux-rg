/* SPDX-License-Identifier: GPL-2.0-only */
/* Allow and deny rules for the netlink privacy gate.
 *
 * Linux 7.4 include/uapi/linux/netlink.h:
 *   NETLINK_ROUTE is 0, NETLINK_KOBJECT_UEVENT is 15.
 * Linux 7.4 include/uapi/linux/rtnetlink.h:
 *   RTM_NEWNEIGH is 28, so RTM_GETNEIGH is 30.
 *
 * Root (uid 0) and an allowlisted executable are left alone. Everyone
 * else in the fenced cgroup cannot open a uevent socket and cannot
 * send RTM_GETNEIGH. Other netlink families and other route messages
 * stay open.
 */
#ifndef LINUX_RG_NETLINK_GATE_H
#define LINUX_RG_NETLINK_GATE_H

#define NL_GATE_ROUTE 0
#define NL_GATE_UEVENT 15
#define NL_GATE_GETNEIGH 30

#define NL_GATE_ALLOW 0
#define NL_GATE_DENY_UEVENT 1
#define NL_GATE_DENY_NEIGH 2

struct nl_gate_query {
	unsigned int uid;
	unsigned int protocol;
	unsigned int nlmsg_type;
	unsigned int kern;
	unsigned int is_send;
	unsigned int allow_bin;
	unsigned int enabled;
};

/* Root and an allowlisted executable are not fenced. A kernel socket
 * is not fenced. The gate can be left unloaded, which is enabled == 0.
 */
static inline int nl_gate_privileged(const struct nl_gate_query *q)
{
	if (!q || !q->enabled || q->kern)
		return 1;
	return q->uid == 0 || q->allow_bin;
}

static inline int nl_gate_decide(const struct nl_gate_query *q)
{
	if (nl_gate_privileged(q))
		return NL_GATE_ALLOW;
	if (!q->is_send && q->protocol == NL_GATE_UEVENT)
		return NL_GATE_DENY_UEVENT;
	if (q->is_send && q->protocol == NL_GATE_ROUTE &&
	    q->nlmsg_type == NL_GATE_GETNEIGH)
		return NL_GATE_DENY_NEIGH;
	return NL_GATE_ALLOW;
}

#endif
