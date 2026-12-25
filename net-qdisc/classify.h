/* SPDX-License-Identifier: GPL-2.0 */
/* Shared by the qdisc program and the host unit test.
 * seat traffic is strictly ahead of everything else. agent traffic, and
 * anything that matches neither signal, stays on the fair EDT path.
 * A cgroup id wins over a socket mark so a marked socket that moved
 * cgroup follows the cgroup. Id 0 and mark 0 are never a match.
 */
#ifndef RG_SLICE_CLASS_H
#define RG_SLICE_CLASS_H

#define RG_CLASS_BULK 0
#define RG_CLASS_SEAT 1

/* 'seat' and 'agen' as socket marks the loader applies by default. */
#define RG_MARK_SEAT 0x73656174u
#define RG_MARK_AGENT 0x6167656eu

static inline int rg_slice_class(unsigned long long cgid,
				  unsigned long long seat_cgid,
				  unsigned long long agent_cgid,
				  unsigned int mark,
				  unsigned int seat_mark,
				  unsigned int agent_mark)
{
	if (seat_cgid && cgid == seat_cgid)
		return RG_CLASS_SEAT;
	if (agent_cgid && cgid == agent_cgid)
		return RG_CLASS_BULK;
	if (seat_mark && mark == seat_mark)
		return RG_CLASS_SEAT;
	if (agent_mark && mark == agent_mark)
		return RG_CLASS_BULK;
	return RG_CLASS_BULK;
}

#endif
