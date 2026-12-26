/* SPDX-License-Identifier: GPL-2.0 */
/* Shared by the qdisc program and the host unit test.
 * The first RG_CG_DEPTH ids are the socket's cgroup, then its parents,
 * closest first. A child of the seat cgroup, such as seat/app.scope, is
 * seat. A closer match wins, so a cgroup id beats a mark, and id 0 and
 * mark 0 never match. Anything else is bulk.
 */
#ifndef RG_SLICE_CLASS_H
#define RG_SLICE_CLASS_H

#define RG_CLASS_BULK 0
#define RG_CLASS_SEAT 1
#define RG_CG_DEPTH 16

/* 'seat' and 'agen' as socket marks the loader applies by default. */
#define RG_MARK_SEAT 0x73656174u
#define RG_MARK_AGENT 0x6167656eu

static inline int rg_slice_from_ids(const unsigned long long *ids,
				    unsigned long long seat_cgid,
				    unsigned long long agent_cgid,
				    unsigned int mark,
				    unsigned int seat_mark,
				    unsigned int agent_mark)
{
	int i;

	for (i = 0; i < RG_CG_DEPTH; i++) {
		unsigned long long id = ids[i];

		if (seat_cgid && id == seat_cgid)
			return RG_CLASS_SEAT;
		if (agent_cgid && id == agent_cgid)
			return RG_CLASS_BULK;
	}
	if (seat_mark && mark == seat_mark)
		return RG_CLASS_SEAT;
	if (agent_mark && mark == agent_mark)
		return RG_CLASS_BULK;
	return RG_CLASS_BULK;
}

static inline int rg_slice_class(unsigned long long cgid,
				  unsigned long long seat_cgid,
				  unsigned long long agent_cgid,
				  unsigned int mark,
				  unsigned int seat_mark,
				  unsigned int agent_mark)
{
	unsigned long long ids[RG_CG_DEPTH] = {0};

	ids[0] = cgid;
	return rg_slice_from_ids(ids, seat_cgid, agent_cgid,
				 mark, seat_mark, agent_mark);
}

#endif
