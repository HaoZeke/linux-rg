/* SPDX-License-Identifier: GPL-2.0 */
/*
 * scx_rg_seat: cgroup-aware workstation sched_ext scheduler with one run
 * queue per CPU.
 *
 * Ordering: each CPU has its own DSQ and its own virtual clock, and orders its
 * tasks by start-time fair queueing. No vtime is shared between CPUs, so what a
 * cgroup runs on one CPU never delays its tasks on another.
 *
 * Weights: a task is a leaf of the cgroup tree. Its weight is its cgroup's
 * cpu.weight, multiplied by its share of the runnable siblings at each level
 * below the top one. A cgroup with N busy tasks spreads its weight over N.
 *
 * Placement: a CPU's load is the sum of the weights of its tasks. A task that
 * is queued goes to the least loaded CPU that it may use, and a CPU that runs
 * out of work takes a task from another one, from its own LLC first.
 *
 * cpu.max: budgets are charged per tick and on every stop. A task of a cgroup
 * without budget waits on that cgroup's throttle DSQ for a bpf_timer.
 *
 * Every field of rg_task_ctx is written with the task's rq locked. The timer
 * only moves tasks between DSQs and leaves the accounting to rg_running().
 */
#include <scx/common.bpf.h>
#include "rg_seat.h"

#ifndef PF_EXITING
#define PF_EXITING		0x00000004
#endif

char _license[] SEC("license") = "GPL";

#define DSQ_CPU_BASE		0x1000ULL
#define DSQ_THROTTLE_FLAG	(1ULL << 61)
#define DSQ_THROTTLE_ID_MASK	(DSQ_THROTTLE_FLAG - 1)
#define RUNTIME_INF_US		(~0ULL)
#define MIN_TIMER_DELAY_NS	100000ULL

/* Fixed point of the weights, and the weight at which vtime is wall time. */
#define RG_WEIGHT_SHIFT		20
#define RG_WEIGHT_DFL		(100ULL << RG_WEIGHT_SHIFT)

/* A task whose turn comes round more slowly than this gets shorter slices. */
#define RG_TURN_TARGET_NS	250000000ULL
/* Ends at the next tick, so there is no gain from less. */
#define RG_MIN_SLICE_NS		(slice_ns / 4)
/*
 * A task waits for at most RG_MAX_WAIT_NS, 4.3 s, and half a slice of each task
 * before it. The watchdog allows 30 s.
 *
 * The pace and the share have 8 fractional bits. The limits keep the products
 * within 64 bits.
 */
#define RG_MAX_WAIT_SHIFT	32
#define RG_MAX_WAIT_NS		(1ULL << RG_MAX_WAIT_SHIFT)
#define RG_PACE_SHIFT		8
#define RG_SHARE_MAX		((2 * RG_MAX_WAIT_NS << RG_PACE_SHIFT) / slice_ns)
#define RG_PACE_MAX		(1ULL << 34)
#define RG_SPAN_MAX		(1ULL << 52)
#define RG_CHARGE_MAX_NS	(1ULL << 28)

/* Above any real load, and far enough from the maximum to add to it. */
#define RG_LOAD_NONE		(~0ULL >> 1)

/* How often a CPU looks for a less loaded one. */
#define RG_SCAN_NS		500000ULL
/* A busy task moves only after it has been better off elsewhere for this long. */
#define RG_SETTLE_NS		5000000ULL
/* How often equally loaded CPUs swap a task, so that 3 hogs share 2 CPUs. */
#define RG_ROTATE_NS		50000000ULL
/* A CPU that lets its tasks wait and runs none for this long gives them up. */
#define RG_CPU_STUCK_NS		50000000ULL

const volatile u32 nr_cpus = 1;
const volatile u64 slice_ns = RG_SEAT_DEFAULT_SLICE_US * 1000ULL;
const volatile u32 cpu_to_llc[RG_SEAT_MAX_CPUS] = {};

UEI_DEFINE(uei);

struct rg_cpu {
	u64 vnow;		/* highest start tag served, only moves forward */
	u64 vlast;		/* highest start tag queued */
	u64 span;		/* furthest that a task was queued ahead of vnow */
	u64 span_prev;		/* the same for the round before */
	u64 vround;		/* the round ends when vnow gets here */
	s64 load;		/* weights of the queued and running tasks */
	u64 ran_ns;		/* last run, or first wait in an empty queue */
	u64 scan_ns;
	u64 rotate_ns;
	u32 peer;
} __attribute__((aligned(64)));

static struct rg_cpu cpus[RG_SEAT_MAX_CPUS];

extern struct rq runqueues __ksym;

struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__type(key, u32);
	__type(value, u64);
	__uint(max_entries, RG_STAT_NR_STATS);
} stats SEC(".maps");

struct rg_cgrp_ctx {
	u64 cgid;
	u64 throttle_dsq;
	u32 weight;
	u32 active_weight;	/* what the parent's weight_sum holds for us */
	s64 weight_sum;		/* runnable tasks and active child cgroups */
	u64 bw_period_ns;
	u64 bw_quota_ns;
	u64 bw_burst_ns;
	s64 bw_budget_ns;
	u64 bw_period_start_ns;
	u64 throttled_until_ns;
	u64 timer_deadline_ns;
	u32 has_timer;
};

struct {
	__uint(type, BPF_MAP_TYPE_CGRP_STORAGE);
	__uint(map_flags, BPF_F_NO_PREALLOC);
	__type(key, int);
	__type(value, struct rg_cgrp_ctx);
} cgrp_ctx SEC(".maps");

struct rg_cgrp_timer {
	struct bpf_timer timer;
	u64 cgid;
};

struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, RG_SEAT_MAX_CGRPS);
	__type(key, u64);
	__type(value, struct rg_cgrp_timer);
} cgrp_timers SEC(".maps");

struct rg_task_ctx {
	u64 vtime;		/* start tag on @home's clock */
	u64 weight;
	s64 load;		/* what cpus[load_cpu].load holds for us */
	u64 charged_ns;
	u64 moved_ns;
	u64 crowded_ns;		/* since when another CPU has looked better */
	u32 home;
	u32 load_cpu;
	u32 active_weight;	/* what the cgroup's weight_sum holds for us */
	u32 fresh;
	u32 throttled;
};

struct {
	__uint(type, BPF_MAP_TYPE_TASK_STORAGE);
	__uint(map_flags, BPF_F_NO_PREALLOC);
	__type(key, int);
	__type(value, struct rg_task_ctx);
} task_ctx SEC(".maps");

static __always_inline void stat_inc(enum rg_seat_stat_idx idx)
{
	u32 key = idx;
	u64 *cnt = bpf_map_lookup_elem(&stats, &key);

	if (cnt)
		(*cnt)++;
}

static __always_inline struct rg_cpu *cpu_ctx(u32 cpu)
{
	return &cpus[cpu & (RG_SEAT_MAX_CPUS - 1)];
}

static __always_inline u32 cpu_llc(u32 cpu)
{
	return cpu_to_llc[cpu & (RG_SEAT_MAX_CPUS - 1)];
}

static __always_inline u64 cpu_dsq(u32 cpu)
{
	return DSQ_CPU_BASE + cpu;
}

static __always_inline u64 make_throttle_dsq(u64 cgid)
{
	return DSQ_THROTTLE_FLAG | (cgid & DSQ_THROTTLE_ID_MASK);
}

static __always_inline struct rg_task_ctx *find_task_ctx(struct task_struct *p)
{
	return bpf_task_storage_get(&task_ctx, p, 0, 0);
}

static __always_inline struct rg_cgrp_ctx *find_cgrp_ctx(struct cgroup *cgrp)
{
	return bpf_cgrp_storage_get(&cgrp_ctx, cgrp, 0, 0);
}

static __always_inline struct rg_cgrp_ctx *find_ancestor_ctx(struct cgroup *cgrp,
							     int level)
{
	struct cgroup *anc = bpf_cgroup_ancestor(cgrp, level);
	struct rg_cgrp_ctx *cgc;

	if (!anc)
		return NULL;
	cgc = find_cgrp_ctx(anc);
	bpf_cgroup_release(anc);
	return cgc;
}

/* Tasks below the deepest tracked level count as tasks of that level. */
static __always_inline int cgrp_depth(struct cgroup *cgrp)
{
	int level = cgrp->level;

	return level < RG_SEAT_MAX_CGRP_DEPTH ? level : RG_SEAT_MAX_CGRP_DEPTH;
}

/*
 * cpu.max
 */

/* Credit the periods that have passed since the last replenishment. */
static __noinline void rg_cgrp_try_replenish(struct rg_cgrp_ctx *cgc, u64 now)
{
	u64 period, quota, start, next_start, periods, cap;
	s64 budget;

	quota = READ_ONCE(cgc->bw_quota_ns);
	period = READ_ONCE(cgc->bw_period_ns);
	if (!quota || !period)
		return;

	start = READ_ONCE(cgc->bw_period_start_ns);
	if (now < start || now - start < period)
		return;

	periods = (now - start) / period;
	next_start = start + periods * period;

	/* Only one CPU advances the period and credits its budget. */
	if (!__sync_bool_compare_and_swap(&cgc->bw_period_start_ns, start,
					  next_start))
		return;

	cap = quota + READ_ONCE(cgc->bw_burst_ns);
	if (periods >= 4) {
		budget = cap;
		WRITE_ONCE(cgc->bw_budget_ns, budget);
	} else {
		/* Overshoot of the last period is paid back from this one. */
		budget = __sync_add_and_fetch(&cgc->bw_budget_ns,
					      periods * quota);
		if (budget > (s64)cap)
			__sync_fetch_and_sub(&cgc->bw_budget_ns,
					     budget - (s64)cap);
	}
	WRITE_ONCE(cgc->throttled_until_ns, budget > 0 ? 0 : next_start + period);
}

static __noinline void rg_arm_cgrp_timer(struct rg_cgrp_ctx *cgc, u64 now)
{
	struct rg_cgrp_timer *ct;
	u64 cgid = cgc->cgid;
	u64 target = READ_ONCE(cgc->throttled_until_ns);
	u64 cur = READ_ONCE(cgc->timer_deadline_ns);

	if (target < now + MIN_TIMER_DELAY_NS)
		target = now + MIN_TIMER_DELAY_NS;
	/*
	 * Never push out a timer that is still to fire. One whose deadline has
	 * passed is armed again, because its callback may have run before the
	 * insertion that ops.enqueue() has buffered.
	 */
	if (cur > now && target >= cur)
		return;

	ct = bpf_map_lookup_elem(&cgrp_timers, &cgid);
	if (!ct)
		return;
	WRITE_ONCE(cgc->timer_deadline_ns, target);
	if (bpf_timer_start(&ct->timer, target - now, 0))
		WRITE_ONCE(cgc->timer_deadline_ns, 0);
}

/*
 * Walk @cgrp from the top level down. Returns the task's weight in @weight,
 * charges @delta_ns to every cpu.max on the way, and returns the topmost cgroup
 * without budget, or NULL.
 */
static __noinline struct rg_cgrp_ctx *rg_walk(struct cgroup *cgrp, u32 task_weight,
					      u64 delta_ns, u64 now, u64 *weight)
{
	struct rg_cgrp_ctx *cgc, *throttler = NULL;
	int lvl, depth = cgrp_depth(cgrp);
	u64 w = 0, sum = 0, own;

	bpf_for(lvl, 1, depth + 1) {
		s64 budget;

		cgc = find_ancestor_ctx(cgrp, lvl);
		if (!cgc)
			break;

		own = READ_ONCE(cgc->weight);
		if (lvl == 1)
			w = own << RG_WEIGHT_SHIFT;
		else
			w = w * own / (sum > own ? sum : own);
		sum = READ_ONCE(cgc->weight_sum);
		if ((s64)sum < 0)
			sum = 0;

		if (!READ_ONCE(cgc->bw_quota_ns))
			continue;
		rg_cgrp_try_replenish(cgc, now);
		budget = delta_ns ?
			__sync_sub_and_fetch(&cgc->bw_budget_ns, delta_ns) :
			READ_ONCE(cgc->bw_budget_ns);
		if (budget <= 0 && !throttler) {
			WRITE_ONCE(cgc->throttled_until_ns,
				   READ_ONCE(cgc->bw_period_start_ns) +
				   READ_ONCE(cgc->bw_period_ns));
			throttler = cgc;
		}
	}

	own = task_weight ?: 1;
	if (depth < 1)
		w = own << RG_WEIGHT_SHIFT;
	else
		w = w * own / (sum > own ? sum : own);
	*weight = w ?: 1;
	return throttler;
}

/*
 * Weights and load
 */

/*
 * Make @cgc's entry in its parent's weight_sum match its state, and return the
 * change that the caller has to add there. Whoever writes the entry last looks
 * at the state again, so concurrent callers cannot leave a stale one.
 */
static __noinline s64 rg_sync_active_weight(struct rg_cgrp_ctx *cgc)
{
	s64 diff = 0;
	int i;

	bpf_for(i, 0, 8) {
		u32 want = READ_ONCE(cgc->weight_sum) > 0 ?
			READ_ONCE(cgc->weight) : 0;

		if (READ_ONCE(cgc->active_weight) == want)
			break;
		diff += (s64)want -
			__sync_lock_test_and_set(&cgc->active_weight, want);
	}
	return diff;
}

/* Add @diff to the weight_sum at @level, and tell the levels above it. */
static __noinline void rg_add_weight(struct cgroup *cgrp, int level, s64 diff)
{
	int i;

	/* Top-level weights are used as they are, so the root needs no sum. */
	bpf_for(i, 0, RG_SEAT_MAX_CGRP_DEPTH) {
		int lvl = level - i;
		struct rg_cgrp_ctx *cgc;
		s64 old;

		if (lvl < 1 || !diff)
			break;
		cgc = find_ancestor_ctx(cgrp, lvl);
		if (!cgc)
			break;
		old = __sync_fetch_and_add(&cgc->weight_sum, diff);
		if (lvl == 1 || (old > 0) == (old + diff > 0))
			break;
		diff = rg_sync_active_weight(cgc);
	}
}

static __always_inline void rg_task_activate(struct task_struct *p,
					     struct rg_task_ctx *tc,
					     struct cgroup *cgrp)
{
	if (tc->active_weight || cgrp->level < 1)
		return;
	tc->active_weight = p->scx.weight ?: 1;
	rg_add_weight(cgrp, cgrp_depth(cgrp), tc->active_weight);
}

static __always_inline void rg_task_deactivate(struct rg_task_ctx *tc,
					       struct cgroup *cgrp)
{
	if (!tc->active_weight)
		return;
	rg_add_weight(cgrp, cgrp_depth(cgrp), -(s64)tc->active_weight);
	tc->active_weight = 0;
}

static __always_inline void rg_set_load(struct rg_task_ctx *tc, u32 cpu, s64 load)
{
	if (tc->load_cpu == cpu && tc->load == load)
		return;
	if (tc->load)
		__sync_fetch_and_sub(&cpu_ctx(tc->load_cpu)->load, tc->load);
	if (load)
		__sync_fetch_and_add(&cpu_ctx(cpu)->load, load);
	tc->load_cpu = cpu;
	tc->load = load;
}

static __always_inline u64 cpu_load(u32 cpu)
{
	s64 load = READ_ONCE(cpu_ctx(cpu)->load);

	return load > 0 ? load : 0;
}

static __always_inline void rg_raise(u64 *val, u64 to)
{
	int i;

	bpf_for(i, 0, 1024) {
		u64 old = READ_ONCE(*val);

		if (!time_before(old, to) ||
		    __sync_bool_compare_and_swap(val, old, to))
			break;
	}
}

/*
 * A task is about to be queued on @cpu with start tag @vtime. Its distance from
 * the clock sets the pace of the clock until it is served, see rg_vtime().
 *
 * Call this before the insertion. One from ops.enqueue() happens only after the
 * callback has returned, so there is no "after" here. vlast goes first, because
 * rg_end_round() reads the two in the opposite order.
 */
static __noinline int rg_note_queued(u32 cpu, u64 vtime)
{
	struct rg_cpu *cpuc = cpu_ctx(cpu);
	s64 ahead = vtime - READ_ONCE(cpuc->vnow);

	/* The time without a task to run does not make the CPU a stuck one. */
	if (!scx_bpf_dsq_nr_queued(cpu_dsq(cpu)))
		WRITE_ONCE(cpuc->ran_ns, bpf_ktime_get_ns());
	if (ahead <= 0)
		return 0;
	rg_raise(&cpuc->vlast, vtime);
	rg_raise(&cpuc->span, (u64)ahead < RG_SPAN_MAX ? ahead : RG_SPAN_MAX);
	return 0;
}

/*
 * A round ends when the clock has passed every tag that was queued before the
 * round began. A task is served in the round it was queued in or in the next
 * one, so its span counts for as long as it waits and not much longer.
 */
static __always_inline void rg_end_round(struct rg_cpu *me)
{
	if (time_before(me->vnow, me->vround))
		return;
	me->span_prev = __sync_lock_test_and_set(&me->span, 0);
	me->vround = READ_ONCE(me->vlast);
}

/*
 * Virtual time that @ns of service costs a task of @weight on @cpu.
 *
 * A heavy task pays more than its weight asks for when the clock would
 * otherwise be too slow for a task that waits. The pace is constant while that
 * task waits. One that followed the distance still to go would slow down on the
 * way, and take longer the further away the task is.
 *
 * All that compete have to pass the task that waits. Each gets its share of
 * RG_MAX_WAIT_NS for that, so the weights stay as they are, but at least half a
 * slice. That is two of the shortest slices, the most that rg_place() lets a
 * task owe, so no task is queued further ahead than the span.
 */
static __always_inline u64 rg_vtime(u64 ns, u64 weight, u32 cpu)
{
	struct rg_cpu *cpuc = cpu_ctx(cpu);
	u64 span = READ_ONCE(cpuc->span), prev = READ_ONCE(cpuc->span_prev);
	u64 cost, pace, share;

	if (ns > RG_CHARGE_MAX_NS)
		ns = RG_CHARGE_MAX_NS;
	if (!weight)
		weight = 1;
	cost = ns * RG_WEIGHT_DFL / weight;

	if (span < prev)
		span = prev;
	share = (cpu_load(cpu) << RG_PACE_SHIFT) / weight;
	if (share > RG_SHARE_MAX)
		share = RG_SHARE_MAX;
	if (share < 1 << RG_PACE_SHIFT)
		share = 1 << RG_PACE_SHIFT;
	pace = (span >> 16) * share >> (RG_MAX_WAIT_SHIFT - 16);
	if (pace > RG_PACE_MAX)
		pace = RG_PACE_MAX;
	pace = pace * ns >> RG_PACE_SHIFT;
	return cost > pace ? cost : pace;
}

/*
 * A light task gets short slices also while its CPU has no heavy one. Such a
 * task may arrive at any time, and then a long slice takes long to pay back.
 */
static __always_inline u64 rg_slice(u64 weight, u32 cpu)
{
	u64 load = cpu_load(cpu);
	u64 slice;

	if (load < RG_WEIGHT_DFL)
		load = RG_WEIGHT_DFL;
	if (load <= weight)
		return slice_ns;
	slice = RG_TURN_TARGET_NS / (load / (weight ?: 1));
	if (slice > slice_ns)
		return slice_ns;
	return slice > RG_MIN_SLICE_NS ? slice : RG_MIN_SLICE_NS;
}

/*
 * Where a task goes on @cpu's clock. It keeps what it still owes on the clock
 * of its last CPU, at most two of its slices, and never gets credit for having
 * slept. A new task starts one slice behind, so that a stream of new tasks
 * cannot hold the clock back.
 */
static __always_inline u64 rg_place(struct rg_task_ctx *tc, u32 cpu)
{
	struct rg_cpu *cpuc = cpu_ctx(cpu);
	u64 vslice = rg_vtime(rg_slice(tc->weight, cpu), tc->weight, cpu);
	s64 lag = tc->fresh ? (s64)vslice :
		(s64)(tc->vtime - READ_ONCE(cpu_ctx(tc->home)->vnow));

	if (lag < 0)
		lag = 0;
	else if (lag > (s64)(2 * vslice))
		lag = 2 * vslice;
	return READ_ONCE(cpuc->vnow) + lag;
}

/* Returns true if the task's cgroup has just run out of cpu.max budget. */
static __noinline bool rg_charge(struct task_struct *p, struct rg_task_ctx *tc,
				 u64 now)
{
	struct rg_cgrp_ctx *throttler = NULL;
	u32 cpu = tc->home;
	struct cgroup *cgrp;
	u64 delta, weight;

	if (!tc->charged_ns || now <= tc->charged_ns)
		return false;
	delta = now - tc->charged_ns;
	tc->charged_ns = now;

	if (!(p->flags & PF_KTHREAD)) {
		cgrp = scx_bpf_task_cgroup(p);
		if (!cgrp)
			return false;
		throttler = rg_walk(cgrp, p->scx.weight, delta, now, &weight);
		tc->weight = weight;
		if (throttler)
			rg_arm_cgrp_timer(throttler, now);
		bpf_cgroup_release(cgrp);
	}
	tc->vtime += rg_vtime(delta, tc->weight, cpu);
	return throttler != NULL;
}

/*
 * Placement
 */

static __always_inline bool rg_has_rt(u32 cpu)
{
	struct rq *rq = bpf_per_cpu_ptr(&runqueues, cpu);

	return rq && rq->rt.rt_nr_running;
}

/*
 * The CPU whose queue @p should join, given that it is on @cpu now. Moving pays
 * when the other CPU's load is lower than what @p competes with here. When the
 * two are equal, moving only swaps who has to share, and doing that now and
 * then is what makes 3 hogs get 2/3 of 2 CPUs each.
 *
 * A task that wakes up moves at once. One that was running waits a few slices,
 * because its competitor is often a kworker that is gone after some
 * microseconds.
 *
 * Migration-disabled tasks never get here: sched_ext keeps them on their CPU.
 */
static __noinline u32 rg_pick_cpu(struct task_struct *p, struct rg_task_ctx *tc,
				  u32 cpu, bool woken, u64 now)
{
	struct rg_cpu *here = cpu_ctx(cpu);
	const struct cpumask *idle;
	u64 near_load = RG_LOAD_NONE, far_load = RG_LOAD_NONE;
	u64 load = cpu_load(cpu);
	u32 c, llc = cpu_llc(cpu), near = cpu, far = cpu, to;
	u64 other_load, margin = tc->weight / 8;

	if (tc->load_cpu == cpu && load >= (u64)tc->load)
		load -= tc->load;
	if (p->nr_cpus_allowed == 1)
		return cpu;
	/* @p gets hardly any time here, so any other CPU is better. */
	if (rg_has_rt(cpu))
		load += RG_LOAD_NONE / 2;
	if (!load)
		return cpu;
	if (now - READ_ONCE(here->scan_ns) < RG_SCAN_NS)
		return cpu;
	WRITE_ONCE(here->scan_ns, now);

	idle = scx_bpf_get_idle_cpumask();
	bpf_for(c, 0, nr_cpus) {
		u64 other;

		if (c == cpu || !bpf_cpumask_test_cpu(c, p->cpus_ptr))
			continue;
		other = cpu_load(c);
		/* Without load and not idle: offline, or busy with RT tasks. */
		if (!other && !bpf_cpumask_test_cpu(c, idle))
			continue;
		if (cpu_llc(c) == llc) {
			if (other < near_load) {
				near_load = other;
				near = c;
			}
		} else if (other < far_load) {
			far_load = other;
			far = c;
		}
	}
	scx_bpf_put_idle_cpumask(idle);

	/* Another LLC has to be clearly better than this one. */
	to = near_load <= far_load + margin ? near : far;
	other_load = to == near ? near_load : far_load;
	if (!other_load)
		return to;
	if (other_load > load + margin) {
		tc->crowded_ns = 0;
		return cpu;
	}
	if (!tc->crowded_ns)
		tc->crowded_ns = now;
	if (!woken && now - tc->crowded_ns < RG_SETTLE_NS)
		return cpu;
	if (other_load + margin < load)
		return to;

	if (now - READ_ONCE(here->rotate_ns) < RG_ROTATE_NS ||
	    now - tc->moved_ns < 2 * RG_ROTATE_NS)
		return cpu;
	WRITE_ONCE(here->rotate_ns, now);
	WRITE_ONCE(cpu_ctx(to)->rotate_ns, now);
	return to;
}

s32 BPF_STRUCT_OPS(rg_select_cpu, struct task_struct *p, s32 prev_cpu,
		   u64 wake_flags)
{
	bool is_idle = false;

	/* rg_enqueue() does the rest, because it has to check cpu.max first. */
	return scx_bpf_select_cpu_dfl(p, prev_cpu, wake_flags, &is_idle);
}

void BPF_STRUCT_OPS(rg_enqueue, struct task_struct *p, u64 enq_flags)
{
	struct rg_cgrp_ctx *throttler;
	u32 to, cpu = scx_bpf_task_cpu(p);
	u64 weight, now = bpf_ktime_get_ns();
	struct rg_task_ctx *tc;
	struct cgroup *cgrp;

	tc = find_task_ctx(p);
	if (!tc) {
		scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, slice_ns, enq_flags);
		return;
	}
	tc->throttled = 0;

	/* Kernel threads count as tasks of the root cgroup, without cpu.max. */
	if (p->flags & PF_KTHREAD) {
		tc->weight = (u64)(p->scx.weight ?: 1) << RG_WEIGHT_SHIFT;
	} else {
		cgrp = scx_bpf_task_cgroup(p);
		if (!cgrp) {
			scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, slice_ns, enq_flags);
			return;
		}
		rg_task_activate(p, tc, cgrp);
		throttler = rg_walk(cgrp, p->scx.weight, 0, now, &weight);
		tc->weight = weight;
		/* An exiting task must be able to finish and free its cgroup. */
		if (throttler && throttler->has_timer &&
		    !(p->flags & PF_EXITING)) {
			tc->vtime = rg_place(tc, cpu);
			tc->fresh = 0;
			tc->home = cpu;
			rg_set_load(tc, cpu, 0);
			rg_task_deactivate(tc, cgrp);
			stat_inc(RG_STAT_THROTTLED);
			scx_bpf_dsq_insert(p, throttler->throttle_dsq, slice_ns,
					   enq_flags);
			rg_arm_cgrp_timer(throttler, now);
			bpf_cgroup_release(cgrp);
			return;
		}
		bpf_cgroup_release(cgrp);
	}

	/* Nothing else to run here, and the CPU would go idle without @p. */
	if (enq_flags & SCX_ENQ_LAST) {
		scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, slice_ns, enq_flags);
		return;
	}

	to = rg_pick_cpu(p, tc, cpu, tc->fresh || (enq_flags & SCX_ENQ_WAKEUP),
			 now);
	if (to != cpu) {
		tc->moved_ns = now;
		tc->crowded_ns = 0;
		stat_inc(RG_STAT_BALANCE);
	}
	tc->vtime = rg_place(tc, to);
	tc->fresh = 0;
	tc->home = to;
	rg_set_load(tc, to, tc->weight);
	rg_note_queued(to, tc->vtime);
	stat_inc(RG_STAT_ENQUEUE);
	scx_bpf_dsq_insert_vtime(p, cpu_dsq(to), rg_slice(tc->weight, to),
				 tc->vtime, enq_flags);
	if (to != cpu)
		scx_bpf_kick_cpu(to, SCX_KICK_IDLE);
}

/*
 * Take a task that waits on another CPU, from the same LLC if possible. The
 * load does not say whether one waits: it leaves out those that a timer has
 * queued.
 */
static __noinline bool rg_steal(u32 cpu)
{
	u32 i, n = nr_cpus, llc = cpu_llc(cpu);

	bpf_for(i, 0, 2 * n) {
		u32 c = (cpu + i) % n;

		if (c == cpu || (cpu_llc(c) == llc) != (i < n) ||
		    scx_bpf_dsq_nr_queued(cpu_dsq(c)) <= 0)
			continue;
		if (scx_bpf_dsq_move_to_local(cpu_dsq(c), 0)) {
			stat_inc(RG_STAT_STEAL);
			return true;
		}
	}
	return false;
}

/*
 * Real-time and deadline tasks can take a CPU away for long. Its waiting tasks
 * are not lost: every dispatch looks at one other CPU in turn.
 */
static __always_inline bool rg_adopt(struct rg_cpu *me, u32 cpu, u64 now)
{
	u32 c = (me->peer + 1) % nr_cpus;
	struct rg_cpu *peer = cpu_ctx(c);

	me->peer = c;
	if (c == cpu || scx_bpf_dsq_nr_queued(cpu_dsq(c)) <= 0 ||
	    (s64)(now - READ_ONCE(peer->ran_ns)) < (s64)RG_CPU_STUCK_NS)
		return false;
	if (!scx_bpf_dsq_move_to_local(cpu_dsq(c), 0))
		return false;
	stat_inc(RG_STAT_STEAL);
	return true;
}

void BPF_STRUCT_OPS(rg_dispatch, s32 cpu, struct task_struct *prev)
{
	struct rg_cpu *me = cpu_ctx(cpu);
	u64 now = bpf_ktime_get_ns();
	struct rg_task_ctx *tc = NULL;
	struct task_struct *head;

	if (rg_adopt(me, cpu, now))
		return;

	if (prev && (prev->scx.flags & SCX_TASK_QUEUED))
		tc = find_task_ctx(prev);
	if (tc && tc->throttled)
		tc = NULL;

	/* Its own CPU's queue holds only tasks that may run here. */
	head = scx_bpf_dsq_peek(cpu_dsq(cpu));
	rg_end_round(me);
	if (head && (!tc || !time_before(tc->vtime, head->scx.dsq_vtime)) &&
	    scx_bpf_dsq_move_to_local(cpu_dsq(cpu), 0))
		return;

	if (prev && tc) {
		if (time_before(me->vnow, tc->vtime))
			WRITE_ONCE(me->vnow, tc->vtime);
		tc->crowded_ns = 0;
		/* The weight changes with a cgroup move or another sibling. */
		rg_set_load(tc, cpu, tc->weight);
		scx_bpf_task_set_slice(prev, rg_slice(tc->weight, cpu));
		stat_inc(RG_STAT_KEEP);
		return;
	}

	rg_steal(cpu);
}

void BPF_STRUCT_OPS(rg_running, struct task_struct *p)
{
	struct rg_task_ctx *tc = find_task_ctx(p);
	u32 cpu = scx_bpf_task_cpu(p);
	struct rg_cpu *me = cpu_ctx(cpu);
	u64 now = bpf_ktime_get_ns();
	struct cgroup *cgrp;

	if (!tc)
		return;

	WRITE_ONCE(me->ran_ns, now);
	tc->charged_ns = now;
	tc->throttled = 0;

	/* Catch up with a move that did not go through rg_enqueue(). */
	if (!tc->active_weight && !(p->flags & PF_KTHREAD)) {
		cgrp = scx_bpf_task_cgroup(p);
		if (cgrp) {
			rg_task_activate(p, tc, cgrp);
			bpf_cgroup_release(cgrp);
		}
	}
	if (tc->home != cpu || tc->fresh) {
		tc->vtime = rg_place(tc, cpu);
		tc->fresh = 0;
		tc->home = cpu;
		tc->moved_ns = now;
	}
	rg_set_load(tc, cpu, tc->weight);

	if (time_before(me->vnow, tc->vtime))
		WRITE_ONCE(me->vnow, tc->vtime);
}

void BPF_STRUCT_OPS(rg_tick, struct task_struct *p)
{
	struct rg_task_ctx *tc = find_task_ctx(p);
	u64 now = bpf_ktime_get_ns();

	if (!tc)
		return;
	WRITE_ONCE(cpu_ctx(tc->home)->ran_ns, now);
	if (rg_charge(p, tc, now)) {
		tc->throttled = 1;
		scx_bpf_task_set_slice(p, 0);
	}
}

void BPF_STRUCT_OPS(rg_stopping, struct task_struct *p, bool runnable)
{
	struct rg_task_ctx *tc = find_task_ctx(p);

	if (!tc)
		return;
	rg_charge(p, tc, bpf_ktime_get_ns());
	tc->charged_ns = 0;
}

void BPF_STRUCT_OPS(rg_quiescent, struct task_struct *p, u64 deq_flags)
{
	struct rg_task_ctx *tc = find_task_ctx(p);
	struct cgroup *cgrp;

	if (!tc)
		return;
	rg_set_load(tc, tc->load_cpu, 0);
	if (!tc->active_weight)
		return;
	/* Also called before a cgroup move, while @p is still in the old one. */
	cgrp = scx_bpf_task_cgroup(p);
	if (cgrp) {
		rg_task_deactivate(tc, cgrp);
		bpf_cgroup_release(cgrp);
	}
}

s32 BPF_STRUCT_OPS_SLEEPABLE(rg_init_task, struct task_struct *p,
			     struct scx_init_task_args *args)
{
	struct rg_task_ctx *tc;

	tc = bpf_task_storage_get(&task_ctx, p, 0,
				  BPF_LOCAL_STORAGE_GET_F_CREATE);
	if (!tc)
		return -ENOMEM;
	tc->weight = RG_WEIGHT_DFL;
	tc->fresh = 1;
	return 0;
}

/*
 * Move every task that waits on @dsq back to the queue of the CPU that it last
 * ran on, and wake the CPUs only then. With all of them queued, each CPU starts
 * with the task that is due, and one without a task takes over from another.
 * Callers do not hold the tasks' rq locks, so this must not write to
 * rg_task_ctx.
 */
static __noinline bool rg_drain_throttle_dsq(u64 dsq)
{
	struct task_struct *p;
	bool moved = false;
	u32 c;

	bpf_for_each(scx_dsq, p, dsq, 0) {
		struct rg_task_ctx *tc = find_task_ctx(p);
		s32 cpu = scx_bpf_task_cpu(p);
		u64 vtime;

		if (!tc)
			continue;
		vtime = rg_place(tc, cpu);
		rg_note_queued(cpu, vtime);
		scx_bpf_dsq_move_set_slice(BPF_FOR_EACH_ITER,
					   rg_slice(tc->weight, cpu));
		scx_bpf_dsq_move_set_vtime(BPF_FOR_EACH_ITER, vtime);
		if (scx_bpf_dsq_move_vtime(BPF_FOR_EACH_ITER, p, cpu_dsq(cpu), 0))
			moved = true;
	}
	if (moved) {
		bpf_for(c, 0, nr_cpus)
			scx_bpf_kick_cpu(c, SCX_KICK_IDLE);
	}
	return moved;
}

static int rg_bw_timer_cb(void *map, u64 *key, struct rg_cgrp_timer *ct)
{
	u64 dsq = make_throttle_dsq(ct->cgid);
	struct rg_cgrp_ctx *cgc;
	struct cgroup *cgrp;
	u64 now;

	cgrp = bpf_cgroup_from_id(ct->cgid);
	if (!cgrp) {
		/* The cgroup is gone, but tasks may still wait for it. */
		rg_drain_throttle_dsq(dsq);
		if (scx_bpf_dsq_nr_queued(dsq) > 0)
			bpf_timer_start(&ct->timer, MIN_TIMER_DELAY_NS, 0);
		return 0;
	}

	cgc = find_cgrp_ctx(cgrp);
	if (cgc) {
		now = bpf_ktime_get_ns();
		WRITE_ONCE(cgc->timer_deadline_ns, 0);
		rg_cgrp_try_replenish(cgc, now);
		if ((!READ_ONCE(cgc->bw_quota_ns) ||
		     READ_ONCE(cgc->bw_budget_ns) > 0) &&
		    rg_drain_throttle_dsq(dsq))
			stat_inc(RG_STAT_UNTHROTTLED);
		if (scx_bpf_dsq_nr_queued(dsq) > 0)
			rg_arm_cgrp_timer(cgc, now);
	}
	bpf_cgroup_release(cgrp);
	return 0;
}

static __always_inline void rg_apply_bandwidth(struct rg_cgrp_ctx *cgc,
					       u64 period_us, u64 quota_us,
					       u64 burst_us)
{
	if (quota_us == RUNTIME_INF_US || !quota_us || !period_us) {
		WRITE_ONCE(cgc->bw_quota_ns, 0);
		WRITE_ONCE(cgc->throttled_until_ns, 0);
		return;
	}

	WRITE_ONCE(cgc->bw_period_ns, period_us * 1000);
	WRITE_ONCE(cgc->bw_burst_ns, burst_us * 1000);
	WRITE_ONCE(cgc->bw_period_start_ns, bpf_ktime_get_ns());
	WRITE_ONCE(cgc->bw_budget_ns, (s64)(quota_us * 1000));
	WRITE_ONCE(cgc->throttled_until_ns, 0);
	WRITE_ONCE(cgc->bw_quota_ns, quota_us * 1000);
}

s32 BPF_STRUCT_OPS_SLEEPABLE(rg_cgroup_init, struct cgroup *cgrp,
			     struct scx_cgroup_init_args *args)
{
	struct rg_cgrp_timer empty_timer = {};
	struct rg_cgrp_timer *ct;
	struct rg_cgrp_ctx *cgc;
	u64 cgid = cgrp->kn->id;
	u64 dsq = make_throttle_dsq(cgid);
	s32 ret;

	ret = scx_bpf_create_dsq(dsq, -1);
	if (ret) {
		scx_bpf_error("failed to create throttle DSQ %llu (%d)", dsq, ret);
		return ret;
	}

	cgc = bpf_cgrp_storage_get(&cgrp_ctx, cgrp, 0,
				   BPF_LOCAL_STORAGE_GET_F_CREATE);
	if (!cgc) {
		scx_bpf_destroy_dsq(dsq);
		return -ENOMEM;
	}

	cgc->cgid = cgid;
	cgc->throttle_dsq = dsq;
	cgc->weight = args->weight ?: 100;
	rg_apply_bandwidth(cgc, args->bw_period_us, args->bw_quota_us,
			   args->bw_burst_us);

	/* Without a timer the cgroup's cpu.max is not enforced. */
	empty_timer.cgid = cgid;
	if (bpf_map_update_elem(&cgrp_timers, &cgid, &empty_timer, BPF_ANY))
		return 0;
	ct = bpf_map_lookup_elem(&cgrp_timers, &cgid);
	if (ct && !bpf_timer_init(&ct->timer, &cgrp_timers, CLOCK_MONOTONIC) &&
	    !bpf_timer_set_callback(&ct->timer, rg_bw_timer_cb))
		cgc->has_timer = 1;
	return 0;
}

void BPF_STRUCT_OPS(rg_cgroup_exit, struct cgroup *cgrp)
{
	u64 cgid = cgrp->kn->id;
	u64 dsq = make_throttle_dsq(cgid);

	rg_drain_throttle_dsq(dsq);
	bpf_map_delete_elem(&cgrp_timers, &cgid);
	scx_bpf_destroy_dsq(dsq);
}

void BPF_STRUCT_OPS(rg_cgroup_set_weight, struct cgroup *cgrp, u32 weight)
{
	struct rg_cgrp_ctx *cgc = find_cgrp_ctx(cgrp);
	int level = cgrp->level;

	if (!cgc)
		return;
	WRITE_ONCE(cgc->weight, weight ?: 1);
	if (level > 1 && level <= RG_SEAT_MAX_CGRP_DEPTH)
		rg_add_weight(cgrp, level - 1, rg_sync_active_weight(cgc));
}

void BPF_STRUCT_OPS_SLEEPABLE(rg_cgroup_set_bandwidth, struct cgroup *cgrp,
			      u64 period_us, u64 quota_us, u64 burst_us)
{
	struct rg_cgrp_ctx *cgc = find_cgrp_ctx(cgrp);

	if (!cgc)
		return;
	rg_apply_bandwidth(cgc, period_us, quota_us, burst_us);
	if (scx_bpf_dsq_nr_queued(cgc->throttle_dsq) > 0)
		rg_arm_cgrp_timer(cgc, bpf_ktime_get_ns());
}

s32 BPF_STRUCT_OPS_SLEEPABLE(rg_init)
{
	u32 cpu;
	s32 ret;

	bpf_for(cpu, 0, nr_cpus) {
		ret = scx_bpf_create_dsq(cpu_dsq(cpu), -1);
		if (ret) {
			scx_bpf_error("failed to create the DSQ of CPU %u (%d)",
				      cpu, ret);
			return ret;
		}
	}
	return 0;
}

void BPF_STRUCT_OPS(rg_exit, struct scx_exit_info *ei)
{
	UEI_RECORD(uei, ei);
}

SCX_OPS_DEFINE(rg_seat_ops,
	       .select_cpu		= (void *)rg_select_cpu,
	       .enqueue			= (void *)rg_enqueue,
	       .dispatch		= (void *)rg_dispatch,
	       .tick			= (void *)rg_tick,
	       .running			= (void *)rg_running,
	       .stopping		= (void *)rg_stopping,
	       .quiescent		= (void *)rg_quiescent,
	       .init_task		= (void *)rg_init_task,
	       .cgroup_init		= (void *)rg_cgroup_init,
	       .cgroup_exit		= (void *)rg_cgroup_exit,
	       .cgroup_set_weight	= (void *)rg_cgroup_set_weight,
	       .cgroup_set_bandwidth	= (void *)rg_cgroup_set_bandwidth,
	       .init			= (void *)rg_init,
	       .exit			= (void *)rg_exit,
	       .flags			= SCX_OPS_ENQ_LAST | SCX_OPS_ENQ_EXITING,
	       .name			= "rg_seat");
