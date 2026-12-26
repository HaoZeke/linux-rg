/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * What the memory policy decides, for memcg.bpf.c, linux-rg-memcg.c and
 * policy-selftest.c. Memory is in pages and time in nanoseconds.
 */
#ifndef MEMCG_POLICY_H
#define MEMCG_POLICY_H

enum memcg_role {
	ROLE_SEAT,
	ROLE_LLM,
	ROLE_AGENT,
	ROLE_HERDR,
	ROLE_COUNT,
};

#define POLICY_NSEC_PER_MSEC 1000000ULL

/* The longest sleep of a charge that is about to reach the limit. */
#define POLICY_MAX_DELAY_MS 20U

/* The program does not try again for this long when nothing can be reclaimed. */
#define POLICY_BACKOFF_NS (100 * POLICY_NSEC_PER_MSEC)

struct role_state {
	/* written by the loader; cgroup_id is 0 while the role has no cgroup */
	unsigned long long cgroup_id;
	unsigned long long level;	/* depth below the root of the hierarchy */
	unsigned long long limit;	/* min(memory.high, memory.max), 0 is none */
	unsigned long long sampled_ns;	/* when the loader last looked */
	unsigned long long held;	/* memory.low stays, however long it is idle */

	/* written by both */
	unsigned long long active_ns;

	/* written by the program */
	unsigned long long retry_ns;
	unsigned int reclaiming;
	unsigned int pad;
	unsigned long long withdrawn;	/* checks that found memory.low withdrawn */
	unsigned long long runs;	/* how often the reclaim was started */
	unsigned long long reclaimed;	/* pages */
	unsigned long long delays;	/* charges that had to sleep */
};

/*
 * Whether memory.low is withdrawn from a role that nobody uses. The answer is no
 * when the loader has not looked for stale_ns. It is stopped or hangs then, and
 * a role that computes without allocating would seem to be idle. It is also no for
 * a role that is held: a server that waits for input is not idle.
 */
static inline int policy_withdraw(unsigned long long now,
				  const struct role_state *role,
				  unsigned long long idle_ns,
				  unsigned long long stale_ns)
{
	if (role->held)
		return 0;
	if (!role->sampled_ns || (long long)(now - role->sampled_ns) > (long long)stale_ns)
		return 0;
	return (long long)(now - role->active_ns) > (long long)idle_ns;
}

static inline unsigned long long policy_mark(unsigned long long limit,
					     unsigned int percent)
{
	return limit * percent / 100;
}

/*
 * How long a charge sleeps while the reclaim is behind. Nothing up to the middle
 * between the high mark and the limit, then more with each page.
 */
static inline unsigned int policy_delay_ms(unsigned long long usage,
					   unsigned long long limit,
					   unsigned long long high_mark)
{
	unsigned long long start = high_mark + (limit - high_mark) / 2;

	if (limit <= high_mark || usage <= start)
		return 0;
	if (usage >= limit)
		return POLICY_MAX_DELAY_MS;
	return 1 + (usage - start) * (POLICY_MAX_DELAY_MS - 1) / (limit - start);
}

#endif
