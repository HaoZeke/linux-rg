/* SPDX-License-Identifier: GPL-2.0 */
/*
 * scx_rg_seat: cgroup-aware, topology-aware workstation sched_ext scheduler.
 *
 * Enforces:
 * - Hierarchical cgroup v2 cpu.weight via compounded active-sibling shares
 *   and per-cgroup virtual runtime (cvtime) on a shared weighted DSQ.
 * - Hierarchical cgroup v2 cpu.max (period, quota, burst) via per-tick and
 *   stopping accounting, immediate slice expiration on budget exhaustion,
 *   per-cgroup throttle DSQs, and bpf_timer replenishment + reschedule IPI.
 * - Topology-aware per-LLC dispatch queues for cache-affine low-contention
 *   interactive tasks and safe high-priority routing for kthreads.
 * - Clean SysRq-S / user-exit-info detach fallback back to EEVDF+BORE.
 */
#include <scx/common.bpf.h>
#include "rg_seat.h"

#ifndef PF_EXITING
#define PF_EXITING		0x00000004
#endif

char _license[] SEC("license") = "GPL";

enum {
	DSQ_GLOBAL		= 1,
	DSQ_WEIGHTED		= 2,
	DSQ_LLC_BASE		= 64,
	DSQ_THROTTLE_FLAG	= (1ULL << 61),
	DSQ_THROTTLE_ID_MASK	= ((1ULL << 61) - 1),
	RUNTIME_INF_US		= (~0ULL),
	MIN_TIMER_DELAY_NS	= 100000ULL,
};

/* Configured by the safe-Rust userspace loader from sysfs before load. */
const volatile u32 nr_cpus = 1;
const volatile u32 nr_llcs = 1;
const volatile u64 slice_ns = RG_SEAT_DEFAULT_SLICE_US * 1000ULL;
const volatile u32 cpu_to_llc[RG_SEAT_MAX_CPUS] = {};
const volatile u32 cpu_capacity[RG_SEAT_MAX_CPUS] = {};

#define RG_VTIME_FLOOR_UPDATE_NS	5000000ULL
#define RG_CPU_ACTIVE_STALE_NS		50000000ULL
#define RG_UNCONTENDED_LEAD_CAP_NS	200000000ULL
#define RG_MAX_UNCONTENDED_LEAD_NS	500000000ULL
#define RG_RESCUE_WAIT_NS		1000000000ULL
#define RG_CGRP_STALL_NS		1500000000ULL
#define RG_TASK_WATCHDOG_RESCUE_NS	12000000000ULL
#define RG_RESCUE_SCAN_NS		20000000ULL

static u64 vtime_floor;
static u64 vtime_floor_ts;
static u64 cpu_active_vt[RG_SEAT_MAX_CPUS];
static u64 cpu_active_ts[RG_SEAT_MAX_CPUS];
static u32 cpu_uncontended[RG_SEAT_MAX_CPUS];
static u64 rescue_last_ns[RG_SEAT_MAX_CPUS];
static u32 rescue_scan_cnt[RG_SEAT_MAX_CPUS];
static u64 hweight_gen = 1;

UEI_DEFINE(uei);

struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__type(key, u32);
	__type(value, u64);
	__uint(max_entries, RG_STAT_NR_STATS);
} stats SEC(".maps");

static __always_inline void stat_inc(enum rg_seat_stat_idx idx)
{
	u32 key = idx;
	u64 *cnt = bpf_map_lookup_elem(&stats, &key);

	if (cnt)
		(*cnt)++;
}

struct rg_cgrp_ctx {
	u64 cgid;
	u64 throttle_dsq;
	u32 weight;
	u32 hweight;
	u64 hweight_gen;
	u32 nr_active;
	u32 nr_inflight;
	u32 child_weight_sum;
	u64 cvtime;
	u64 last_run_ns;
	u64 bw_period_ns;
	u64 bw_quota_ns;
	u64 bw_burst_ns;
	s64 bw_budget_ns;
	u64 bw_period_start_ns;
	u64 throttled_until_ns;
	u64 timer_deadline_ns;
	u64 nr_throttled;
	u32 has_timer;
	u32 level;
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
	u64 enq_ns;
	u64 last_charge_ns;
	u64 cgid;
	u32 is_active;
	u32 in_flight;
};

struct {
	__uint(type, BPF_MAP_TYPE_TASK_STORAGE);
	__uint(map_flags, BPF_F_NO_PREALLOC);
	__type(key, int);
	__type(value, struct rg_task_ctx);
} task_ctx SEC(".maps");

static __always_inline u64 make_throttle_dsq(u64 cgid)
{
	return DSQ_THROTTLE_FLAG | (cgid & DSQ_THROTTLE_ID_MASK);
}

static __always_inline u32 cpu_llc_id(s32 cpu)
{
	u32 idx, llc;

	if (cpu < 0)
		return 0;
	idx = (u32)cpu;
	barrier_var(idx);
	if (idx >= RG_SEAT_MAX_CPUS)
		return 0;
	llc = cpu_to_llc[idx];
	if (llc >= nr_llcs || llc >= RG_SEAT_MAX_LLCS)
		return 0;
	return llc;
}

static __always_inline u64 llc_dsq_id(u32 llc)
{
	if (llc >= RG_SEAT_MAX_LLCS)
		llc = 0;
	return DSQ_LLC_BASE + (u64)llc;
}

static __always_inline struct rg_cgrp_ctx *find_cgrp_ctx(struct cgroup *cgrp)
{
	if (!cgrp)
		return NULL;
	return bpf_cgrp_storage_get(&cgrp_ctx, cgrp, 0, 0);
}

static __always_inline struct rg_cgrp_ctx *find_ancestor_ctx(struct cgroup *cgrp,
							    int level)
{
	struct cgroup *anc;
	struct rg_cgrp_ctx *cgc;

	anc = bpf_cgroup_ancestor(cgrp, level);
	if (!anc)
		return NULL;
	cgc = find_cgrp_ctx(anc);
	bpf_cgroup_release(anc);
	return cgc;
}

static __always_inline u64 div_round_up_u64(u64 num, u64 den)
{
	if (!den)
		return num;
	return (num + den - 1) / den;
}

/*
 * Replenish a cgroup's cpu.max budget whenever one or more periods have
 * elapsed. Retains bounded negative overshoot carry-over so multi-CPU burst
 * overshoots average out to the configured quota/period ratio.
 */
static __noinline void rg_cgrp_try_replenish(struct rg_cgrp_ctx *cgc, u64 now)
{
	u64 period, quota, burst, start, next_start, elapsed, periods, cap;
	s64 add_ns, new_budget;

	quota = READ_ONCE(cgc->bw_quota_ns);
	period = READ_ONCE(cgc->bw_period_ns);
	if (!quota || !period) {
		WRITE_ONCE(cgc->throttled_until_ns, 0);
		return;
	}

	start = READ_ONCE(cgc->bw_period_start_ns);
	if (!start || now < start) {
		if (__sync_bool_compare_and_swap(&cgc->bw_period_start_ns,
						 start, now)) {
			WRITE_ONCE(cgc->bw_budget_ns, (s64)quota);
			WRITE_ONCE(cgc->throttled_until_ns, 0);
		}
		return;
	}

	elapsed = now - start;
	if (elapsed < period) {
		if (READ_ONCE(cgc->bw_budget_ns) > 0)
			WRITE_ONCE(cgc->throttled_until_ns, 0);
		return;
	}

	periods = elapsed / period;
	next_start = start + periods * period;

	/* Only one CPU advances the period and credits budget per interval. */
	if (!__sync_bool_compare_and_swap(&cgc->bw_period_start_ns,
					  start, next_start))
		return;

	burst = READ_ONCE(cgc->bw_burst_ns);
	cap = quota + burst;
	if (cap < quota)
		cap = quota;

	if (periods >= 4) {
		WRITE_ONCE(cgc->bw_budget_ns, (s64)cap);
		new_budget = (s64)cap;
	} else {
		add_ns = (s64)(periods * quota);
		new_budget = __sync_add_and_fetch(&cgc->bw_budget_ns, add_ns);
		if (new_budget > (s64)cap) {
			__sync_sub_and_fetch(&cgc->bw_budget_ns,
					     new_budget - (s64)cap);
			new_budget = (s64)cap;
		}
	}

	if (new_budget > 0) {
		WRITE_ONCE(cgc->throttled_until_ns, 0);
	} else {
		WRITE_ONCE(cgc->throttled_until_ns, next_start + period);
	}
}

static __noinline void rg_kick_idle_cpus(void)
{
	u32 i, n = nr_cpus;

	if (n > RG_SEAT_MAX_CPUS)
		n = RG_SEAT_MAX_CPUS;
	bpf_for(i, 0, n) {
		scx_bpf_kick_cpu((s32)i, SCX_KICK_IDLE);
	}
}

/*
 * Move all tasks waiting on @cgc->throttle_dsq back to DSQ_WEIGHTED.
 * Callable from unlocked contexts (bpf_timer callback, sleepable cgroup ops)
 * so arbitrarily many concurrently throttled cgroups drain without any
 * fixed slot-table limit.
 */
static __noinline bool rg_drain_cgrp_throttle_dsq(struct rg_cgrp_ctx *cgc)
{
	struct task_struct *p;
	u64 cvt = READ_ONCE(cgc->cvtime);
	bool moved = false;

	bpf_for_each(scx_dsq, p, cgc->throttle_dsq, 0) {
		scx_bpf_dsq_move_set_slice(BPF_FOR_EACH_ITER, slice_ns);
		scx_bpf_dsq_move_set_vtime(BPF_FOR_EACH_ITER, cvt);
		if (scx_bpf_dsq_move_vtime(BPF_FOR_EACH_ITER, p, DSQ_WEIGHTED, 0))
			moved = true;
	}
	return moved;
}

static __noinline bool rg_drain_dsq_to_global(u64 dsq)
{
	struct task_struct *p;
	bool moved = false;

	bpf_for_each(scx_dsq, p, dsq, 0) {
		scx_bpf_dsq_move_set_slice(BPF_FOR_EACH_ITER, slice_ns);
		if (scx_bpf_dsq_move(BPF_FOR_EACH_ITER, p, DSQ_GLOBAL, 0))
			moved = true;
	}
	return moved;
}

static __noinline void rg_arm_cgrp_timer(struct rg_cgrp_ctx *cgc, u64 now,
					 bool force)
{
	struct rg_cgrp_timer *ct;
	u64 cgid = cgc->cgid;
	u64 until, target, cur, delay;

	until = READ_ONCE(cgc->throttled_until_ns);
	if (!force && (!until || until <= now))
		return;

	if (until > now + MIN_TIMER_DELAY_NS)
		target = until;
	else
		target = now + MIN_TIMER_DELAY_NS;

	/*
	 * Avoid pushing out an already-armed future timer, while always
	 * re-arming if the previous deadline has already arrived (cur <= now),
	 * which closes the ops.enqueue buffered-insert vs timer-callback race.
	 */
	cur = READ_ONCE(cgc->timer_deadline_ns);
	if (cur > now && target >= cur)
		return;

	ct = bpf_map_lookup_elem(&cgrp_timers, &cgid);
	if (!ct)
		return;

	delay = target - now;
	if (delay < MIN_TIMER_DELAY_NS)
		delay = MIN_TIMER_DELAY_NS;
	WRITE_ONCE(cgc->timer_deadline_ns, target);
	if (bpf_timer_start(&ct->timer, delay, 0))
		WRITE_ONCE(cgc->timer_deadline_ns, 0);
}

static int rg_bw_timer_cb(void *map, u64 *key, struct rg_cgrp_timer *ct)
{
	struct cgroup *cgrp;
	struct rg_cgrp_ctx *cgc;
	u64 now, until, delay;
	bool moved;

	cgrp = bpf_cgroup_from_id(ct->cgid);
	if (!cgrp) {
		u64 dsq = make_throttle_dsq(ct->cgid);

		/* Removed cgroup: exiting tasks can still be parked here. */
		rg_drain_dsq_to_global(dsq);
		rg_kick_idle_cpus();
		if (scx_bpf_dsq_nr_queued(dsq) > 0)
			bpf_timer_start(&ct->timer, MIN_TIMER_DELAY_NS, 0);
		return 0;
	}

	cgc = find_cgrp_ctx(cgrp);
	if (!cgc) {
		u64 dsq = make_throttle_dsq(ct->cgid);

		rg_drain_dsq_to_global(dsq);
		rg_kick_idle_cpus();
		if (scx_bpf_dsq_nr_queued(dsq) > 0)
			bpf_timer_start(&ct->timer, MIN_TIMER_DELAY_NS, 0);
		bpf_cgroup_release(cgrp);
		return 0;
	}

	WRITE_ONCE(cgc->timer_deadline_ns, 0);
	now = bpf_ktime_get_ns();
	rg_cgrp_try_replenish(cgc, now);

	if (READ_ONCE(cgc->bw_quota_ns) > 0 &&
	    READ_ONCE(cgc->bw_budget_ns) <= 0) {
		until = READ_ONCE(cgc->throttled_until_ns);
		if (until <= now + MIN_TIMER_DELAY_NS)
			until = now + MIN_TIMER_DELAY_NS;
		delay = until - now;
		WRITE_ONCE(cgc->timer_deadline_ns, until);
		if (bpf_timer_start(&ct->timer, delay, 0))
			WRITE_ONCE(cgc->timer_deadline_ns, 0);
		bpf_cgroup_release(cgrp);
		return 0;
	}

	moved = rg_drain_cgrp_throttle_dsq(cgc);
	if (moved) {
		stat_inc(RG_STAT_THROTTLE_WAKE);
		rg_kick_idle_cpus();
	}

	if (scx_bpf_dsq_nr_queued(cgc->throttle_dsq) > 0) {
		WRITE_ONCE(cgc->timer_deadline_ns, now + MIN_TIMER_DELAY_NS);
		if (bpf_timer_start(&ct->timer, MIN_TIMER_DELAY_NS, 0))
			WRITE_ONCE(cgc->timer_deadline_ns, 0);
	}

	bpf_cgroup_release(cgrp);
	return 0;
}

/*
 * Check whether @cgrp or any ancestor is currently bandwidth-throttled.
 * Returns the throttling cgroup's context (which owns the throttle DSQ/timer),
 * or NULL if unthrottled.
 */
static __noinline struct rg_cgrp_ctx *rg_find_throttling_cgrp(
	struct cgroup *cgrp, u64 now)
{
	u32 max_lvl = cgrp->level;
	int lvl;

	if (max_lvl >= RG_SEAT_MAX_CGRP_DEPTH)
		max_lvl = RG_SEAT_MAX_CGRP_DEPTH - 1;

	bpf_for(lvl, 1, (int)max_lvl + 1) {
		struct rg_cgrp_ctx *anc = find_ancestor_ctx(cgrp, lvl);

		if (!anc)
			continue;
		if (!READ_ONCE(anc->bw_quota_ns))
			continue;
		rg_cgrp_try_replenish(anc, now);
		if (READ_ONCE(anc->bw_budget_ns) <= 0) {
			u64 until = READ_ONCE(anc->throttled_until_ns);

			if (!until || until <= now) {
				until = READ_ONCE(anc->bw_period_start_ns) +
					READ_ONCE(anc->bw_period_ns);
				if (until <= now)
					until = now + MIN_TIMER_DELAY_NS;
				WRITE_ONCE(anc->throttled_until_ns, until);
			}
			return anc;
		}
	}
	return NULL;
}

static __noinline bool rg_cgrp_has_bw_limit(struct cgroup *cgrp)
{
	u32 max_lvl = cgrp->level;
	int lvl;

	if (max_lvl >= RG_SEAT_MAX_CGRP_DEPTH)
		max_lvl = RG_SEAT_MAX_CGRP_DEPTH - 1;

	bpf_for(lvl, 1, (int)max_lvl + 1) {
		struct rg_cgrp_ctx *anc = find_ancestor_ctx(cgrp, lvl);

		if (anc && READ_ONCE(anc->bw_quota_ns) > 0)
			return true;
	}
	return false;
}

static __noinline void rg_refresh_hweight(struct cgroup *cgrp,
					  struct rg_cgrp_ctx *cgc)
{
	u64 gen = READ_ONCE(hweight_gen);
	u64 hw = RG_SEAT_HWEIGHT_ONE;
	u32 max_lvl = cgrp->level;
	int lvl;

	if (READ_ONCE(cgc->hweight_gen) == gen && READ_ONCE(cgc->hweight) > 0)
		return;

	if (max_lvl >= RG_SEAT_MAX_CGRP_DEPTH)
		max_lvl = RG_SEAT_MAX_CGRP_DEPTH - 1;

	bpf_for(lvl, 1, (int)max_lvl + 1) {
		struct rg_cgrp_ctx *cur = find_ancestor_ctx(cgrp, lvl);
		struct rg_cgrp_ctx *par = find_ancestor_ctx(cgrp, lvl - 1);
		u32 w, sum;

		if (!cur || !par)
			break;
		w = READ_ONCE(cur->weight);
		if (!w)
			w = 1;
		sum = READ_ONCE(par->child_weight_sum);
		if (sum < w)
			sum = w;
		hw = div_round_up_u64(hw * (u64)w, (u64)sum);
		if (!hw)
			hw = 1;
	}

	WRITE_ONCE(cgc->hweight, (u32)hw);
	WRITE_ONCE(cgc->hweight_gen, gen);
}

static __always_inline void rg_note_cpu_vt(s32 cpu, u64 vt, u64 now)
{
	u32 idx = (u32)cpu;

	barrier_var(idx);
	if (idx >= RG_SEAT_MAX_CPUS || !vt)
		return;
	WRITE_ONCE(cpu_active_vt[idx], vt);
	WRITE_ONCE(cpu_active_ts[idx], now);
}

static __always_inline void rg_clear_cpu_vt(s32 cpu)
{
	u32 idx = (u32)cpu;

	barrier_var(idx);
	if (idx >= RG_SEAT_MAX_CPUS)
		return;
	WRITE_ONCE(cpu_active_ts[idx], 0);
	WRITE_ONCE(cpu_uncontended[idx], 0);
}

/*
 * Track the minimum active cgroup vtime across queued and recently running
 * CPUs so newly waking or root cgroups anchor at the true floor rather than a
 * runaway low-weight cgroup's maximum.
 */
static __noinline void rg_update_vtime_floor(u64 now)
{
	struct task_struct *head;
	u64 last_ts = READ_ONCE(vtime_floor_ts);
	u64 min_vt = 0;
	u32 n = nr_cpus;
	u32 c;

	if (last_ts && now > last_ts && now - last_ts < RG_VTIME_FLOOR_UPDATE_NS)
		return;
	WRITE_ONCE(vtime_floor_ts, now);

	head = scx_bpf_dsq_peek(DSQ_WEIGHTED);
	if (head && head->scx.dsq_vtime)
		min_vt = head->scx.dsq_vtime;

	if (n > RG_SEAT_MAX_CPUS)
		n = RG_SEAT_MAX_CPUS;
	bpf_for(c, 0, n) {
		u32 idx = c;
		u64 ts, vt;

		barrier_var(idx);
		if (idx >= RG_SEAT_MAX_CPUS)
			break;
		ts = READ_ONCE(cpu_active_ts[idx]);
		if (!ts || now < ts || now - ts >= RG_CPU_ACTIVE_STALE_NS)
			continue;
		vt = READ_ONCE(cpu_active_vt[idx]);
		if (vt && (!min_vt || time_before(vt, min_vt)))
			min_vt = vt;
	}

	if (min_vt)
		WRITE_ONCE(vtime_floor, min_vt);
}

static __noinline void rg_cgrp_activate(struct cgroup *cgrp)
{
	u32 max_lvl = cgrp->level;
	u64 floor = READ_ONCE(vtime_floor);
	u64 now = bpf_ktime_get_ns();
	u64 lag_cap = slice_ns * 2;
	int lvl;

	if (max_lvl >= RG_SEAT_MAX_CGRP_DEPTH)
		max_lvl = RG_SEAT_MAX_CGRP_DEPTH - 1;

	bpf_for(lvl, 0, (int)max_lvl) {
		int cur_lvl = (int)max_lvl - lvl;
		struct rg_cgrp_ctx *cur = find_ancestor_ctx(cgrp, cur_lvl);
		struct rg_cgrp_ctx *par = find_ancestor_ctx(cgrp, cur_lvl - 1);
		u64 cvt;

		if (!cur || !par)
			break;
		if (__sync_fetch_and_add(&cur->nr_active, 1) > 0)
			break;
		/*
		 * Clamp a newly woken cgroup in both directions around the
		 * active floor so idle credit cannot starve siblings and stale
		 * uncontended lead cannot starve the waking cgroup.
		 */
		cvt = READ_ONCE(cur->cvtime);
		if (floor > lag_cap && time_before(cvt, floor - lag_cap))
			WRITE_ONCE(cur->cvtime, floor - lag_cap);
		else if (floor && time_before(floor + RG_UNCONTENDED_LEAD_CAP_NS, cvt))
			WRITE_ONCE(cur->cvtime, floor + RG_UNCONTENDED_LEAD_CAP_NS);
		WRITE_ONCE(cur->last_run_ns, now);
		__sync_fetch_and_add(&par->child_weight_sum,
				     READ_ONCE(cur->weight));
		__sync_fetch_and_add(&hweight_gen, 1);
	}
}

static __noinline void rg_cgrp_deactivate(struct cgroup *cgrp)
{
	u32 max_lvl = cgrp->level;
	int lvl;

	if (max_lvl >= RG_SEAT_MAX_CGRP_DEPTH)
		max_lvl = RG_SEAT_MAX_CGRP_DEPTH - 1;

	bpf_for(lvl, 0, (int)max_lvl) {
		int cur_lvl = (int)max_lvl - lvl;
		struct rg_cgrp_ctx *cur = find_ancestor_ctx(cgrp, cur_lvl);
		struct rg_cgrp_ctx *par = find_ancestor_ctx(cgrp, cur_lvl - 1);
		u32 prev;

		if (!cur || !par)
			break;
		prev = __sync_fetch_and_sub(&cur->nr_active, 1);
		if (prev == 0) {
			/* Guard against concurrent move/init underflow. */
			__sync_fetch_and_add(&cur->nr_active, 1);
			break;
		}
		if (prev > 1)
			break;
		if (READ_ONCE(par->child_weight_sum) >= READ_ONCE(cur->weight))
			__sync_fetch_and_sub(&par->child_weight_sum,
					     READ_ONCE(cur->weight));
		else
			WRITE_ONCE(par->child_weight_sum, 0);
		__sync_fetch_and_add(&hweight_gen, 1);
	}
}

/*
 * Charge execution time @delta_ns to @cgrp's virtual runtime (weighted by its
 * hierarchical share) and to every bandwidth-limited ancestor's cpu.max budget.
 * Returns true if any ancestor just ran out of bandwidth budget.
 */
static __noinline bool rg_charge_runtime(struct cgroup *cgrp,
					 struct rg_cgrp_ctx *cgc,
					 u64 delta_ns, u64 now, s32 cpu)
{
	u32 hw, max_lvl, idx;
	u64 vdelta, new_cvt, floor, vslice, lead_cap;
	bool throttled = false, uncontended;
	int lvl;

	if (!delta_ns)
		return false;
	/* Clamp bogus huge deltas (e.g. first charge or clock jump). */
	if (delta_ns > 500000000ULL)
		delta_ns = slice_ns;

	rg_refresh_hweight(cgrp, cgc);
	hw = READ_ONCE(cgc->hweight);
	if (!hw)
		hw = 1;

	vdelta = div_round_up_u64(delta_ns * RG_SEAT_HWEIGHT_ONE, (u64)hw);
	new_cvt = __sync_add_and_fetch(&cgc->cvtime, vdelta);
	WRITE_ONCE(cgc->last_run_ns, now);

	/*
	 * When nobody competed for @cpu on its last dispatch, cap how far
	 * @cgc->cvtime can sprint ahead of vtime_floor so a later burst of
	 * competition cannot starve @cgc for seconds. Rely strictly on
	 * cpu_uncontended[@cpu] rather than DSQ_WEIGHTED emptiness: right
	 * after rg_dispatch() pops the sole waiting competitor, DSQ_WEIGHTED
	 * is momentarily empty even though @cpu is contended.
	 */
	uncontended = false;
	idx = (u32)cpu;
	barrier_var(idx);
	if (idx < RG_SEAT_MAX_CPUS && READ_ONCE(cpu_uncontended[idx]))
		uncontended = true;

	floor = READ_ONCE(vtime_floor);
	if (uncontended && floor) {
		vslice = div_round_up_u64(slice_ns * RG_SEAT_HWEIGHT_ONE,
					  (u64)hw);
		lead_cap = vslice * 4;
		if (lead_cap < RG_UNCONTENDED_LEAD_CAP_NS)
			lead_cap = RG_UNCONTENDED_LEAD_CAP_NS;
		if (lead_cap > RG_MAX_UNCONTENDED_LEAD_NS)
			lead_cap = RG_MAX_UNCONTENDED_LEAD_NS;
		if (time_before(floor + lead_cap, new_cvt)) {
			new_cvt = floor + lead_cap;
			WRITE_ONCE(cgc->cvtime, new_cvt);
		}
	}

	rg_note_cpu_vt(cpu, new_cvt, now);
	rg_update_vtime_floor(now);

	max_lvl = cgrp->level;
	if (max_lvl >= RG_SEAT_MAX_CGRP_DEPTH)
		max_lvl = RG_SEAT_MAX_CGRP_DEPTH - 1;

	bpf_for(lvl, 1, (int)max_lvl + 1) {
		struct rg_cgrp_ctx *anc = find_ancestor_ctx(cgrp, lvl);
		u64 quota, period;
		s64 rem;

		if (!anc)
			continue;
		quota = READ_ONCE(anc->bw_quota_ns);
		period = READ_ONCE(anc->bw_period_ns);
		if (!quota || !period)
			continue;

		rg_cgrp_try_replenish(anc, now);
		rem = __sync_sub_and_fetch(&anc->bw_budget_ns, (s64)delta_ns);
		if (rem <= 0) {
			u64 until = READ_ONCE(anc->bw_period_start_ns) + period;

			if (until <= now)
				until = now + MIN_TIMER_DELAY_NS;
			WRITE_ONCE(anc->throttled_until_ns, until);
			__sync_fetch_and_add(&anc->nr_throttled, 1);
			rg_arm_cgrp_timer(anc, now, false);
			throttled = true;
		}
	}

	return throttled;
}

s32 BPF_STRUCT_OPS(rg_select_cpu, struct task_struct *p, s32 prev_cpu,
		   u64 wake_flags)
{
	bool is_idle = false;
	s32 cpu;
	struct cgroup *cgrp;

	cpu = scx_bpf_select_cpu_dfl(p, prev_cpu, wake_flags, &is_idle);

	/*
	 * Kernel threads bypass cgroup accounting and dispatch locally when an
	 * idle CPU is available so system work never stalls behind user tasks.
	 */
	if (p->flags & PF_KTHREAD) {
		if (is_idle) {
			stat_inc(RG_STAT_KTHREAD_DISPATCH);
			scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, slice_ns, 0);
		}
		return cpu;
	}

	/*
	 * Direct-dispatch root-cgroup tasks to SCX_DSQ_LOCAL when an idle CPU
	 * is available and no weighted cgroup work is pending.
	 * Non-root cgroup tasks always flow through rg_enqueue() so cvtime
	 * ordering and cpu.max limits are strictly enforced.
	 */
	if (is_idle && scx_bpf_dsq_nr_queued(DSQ_WEIGHTED) == 0) {
		cgrp = scx_bpf_task_cgroup(p);
		if (cgrp) {
			bool direct = (cgrp->level == 0) &&
				      !rg_cgrp_has_bw_limit(cgrp);

			bpf_cgroup_release(cgrp);
			if (direct) {
				stat_inc(RG_STAT_LOCAL_DISPATCH);
				scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, slice_ns, 0);
			}
		}
	}

	return cpu;
}

static __always_inline void rg_task_clear_inflight(struct rg_task_ctx *taskc,
						   struct rg_cgrp_ctx *cgc)
{
	if (taskc && __sync_lock_test_and_set(&taskc->in_flight, 0)) {
		if (cgc && READ_ONCE(cgc->nr_inflight) > 0)
			__sync_fetch_and_sub(&cgc->nr_inflight, 1);
	}
}

void BPF_STRUCT_OPS(rg_enqueue, struct task_struct *p, u64 enq_flags)
{
	struct cgroup *cgrp;
	struct rg_cgrp_ctx *cgc, *throt;
	struct rg_task_ctx *taskc;
	u64 now, cvt, vslice, task_vt;
	u32 hw, seq = 0;

	/* Kthreads go to SCX_DSQ_LOCAL on SCX_ENQ_LAST, else DSQ_GLOBAL. */
	if (p->flags & PF_KTHREAD) {
		stat_inc(RG_STAT_KTHREAD_DISPATCH);
		if (enq_flags & SCX_ENQ_LAST)
			scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, slice_ns, enq_flags);
		else
			scx_bpf_dsq_insert(p, DSQ_GLOBAL, slice_ns, enq_flags);
		return;
	}

	/* Never park dying tasks in a throttle DSQ during do_exit(). */
	if (p->flags & PF_EXITING) {
		u64 dst = (enq_flags & SCX_ENQ_LAST) ? SCX_DSQ_LOCAL : DSQ_GLOBAL;

		scx_bpf_dsq_insert(p, dst, slice_ns, enq_flags);
		return;
	}

	cgrp = scx_bpf_task_cgroup(p);
	if (!cgrp) {
		u64 dst = (enq_flags & SCX_ENQ_LAST) ? SCX_DSQ_LOCAL : DSQ_GLOBAL;

		scx_bpf_dsq_insert(p, dst, slice_ns, enq_flags);
		return;
	}

	cgc = find_cgrp_ctx(cgrp);
	if (!cgc) {
		u64 dst = (enq_flags & SCX_ENQ_LAST) ? SCX_DSQ_LOCAL : DSQ_GLOBAL;

		bpf_cgroup_release(cgrp);
		scx_bpf_dsq_insert(p, dst, slice_ns, enq_flags);
		return;
	}

	now = bpf_ktime_get_ns();

	/*
	 * Enforce cpu.max bandwidth limits before checking SCX_ENQ_LAST so a
	 * throttled task running alone on a CPU yields into tickless idle.
	 * Only park when the throttling cgroup has an active bpf_timer so no
	 * task can ever be permanently stranded.
	 */
	throt = rg_find_throttling_cgrp(cgrp, now);
	if (throt && READ_ONCE(throt->has_timer)) {
		stat_inc(RG_STAT_THROTTLED_ENQ);
		scx_bpf_dsq_insert(p, throt->throttle_dsq, slice_ns, enq_flags);
		rg_arm_cgrp_timer(throt, now, true);
		bpf_cgroup_release(cgrp);
		return;
	}

	/*
	 * With SCX_OPS_ENQ_LAST enabled, an unthrottled task arriving with
	 * SCX_ENQ_LAST is the sole runnable task left on this CPU: dispatch it
	 * directly to SCX_DSQ_LOCAL so the CPU never enters idle with a
	 * runnable task stranded in a shared DSQ.
	 */
	if (enq_flags & SCX_ENQ_LAST) {
		stat_inc(RG_STAT_LOCAL_DISPATCH);
		scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, slice_ns, enq_flags);
		bpf_cgroup_release(cgrp);
		return;
	}

	/*
	 * Root cgroup tasks when uncontended use the topology LLC DSQ for
	 * cache affinity; non-root or contended tasks use DSQ_WEIGHTED ordered
	 * by per-cgroup virtual runtime (cvtime).
	 */
	if (cgrp->level == 0 && scx_bpf_dsq_nr_queued(DSQ_WEIGHTED) == 0) {
		u32 llc = cpu_llc_id(scx_bpf_task_cpu(p));

		stat_inc(RG_STAT_LLC_DISPATCH);
		scx_bpf_dsq_insert(p, llc_dsq_id(llc), slice_ns, enq_flags);
		bpf_cgroup_release(cgrp);
		return;
	}

	rg_refresh_hweight(cgrp, cgc);
	hw = READ_ONCE(cgc->hweight);
	if (!hw)
		hw = 1;
	vslice = div_round_up_u64(slice_ns * RG_SEAT_HWEIGHT_ONE, (u64)hw);

	cvt = READ_ONCE(cgc->cvtime);
	if (cgrp->level == 0) {
		u64 floor = READ_ONCE(vtime_floor);
		u64 lag_cap = slice_ns * 2;

		if (floor > lag_cap && time_before(cvt, floor - lag_cap)) {
			cvt = floor - lag_cap;
			WRITE_ONCE(cgc->cvtime, cvt);
		} else if (floor &&
			   time_before(floor + RG_UNCONTENDED_LEAD_CAP_NS, cvt)) {
			cvt = floor + RG_UNCONTENDED_LEAD_CAP_NS;
			WRITE_ONCE(cgc->cvtime, cvt);
		}
	}

	/*
	 * Space concurrent tasks of the same cgroup by one weighted vslice so
	 * a low-weight cgroup with N runnable tasks cannot burst N slices at
	 * the same vtime before higher-weight siblings catch up.
	 */
	taskc = bpf_task_storage_get(&task_ctx, p, 0, 0);
	if (taskc && __sync_bool_compare_and_swap(&taskc->in_flight, 0, 1))
		seq = __sync_fetch_and_add(&cgc->nr_inflight, 1);
	else
		seq = READ_ONCE(cgc->nr_inflight);
	if (seq > 1024)
		seq = 1024;

	task_vt = cvt + (u64)seq * vslice;
	if (taskc)
		WRITE_ONCE(taskc->enq_ns, now);

	stat_inc(RG_STAT_WEIGHTED_ENQ);
	scx_bpf_dsq_insert_vtime(p, DSQ_WEIGHTED, slice_ns, task_vt, enq_flags);
	bpf_cgroup_release(cgrp);
}

/*
 * Decide whether the still-runnable @prev task should keep running its next
 * slice on @cpu instead of popping a higher-vtime task from DSQ_WEIGHTED.
 * Never keeps a task whose cgroup hierarchy is currently bandwidth-throttled.
 */
static __noinline bool rg_should_keep_prev(struct task_struct *prev, s32 cpu,
					   u64 now)
{
	struct rg_task_ctx *taskc;
	struct cgroup *cgrp;
	struct rg_cgrp_ctx *cgc;
	struct task_struct *head;
	u64 cgid, prev_vt, head_vt = 0;
	u32 scanned = 0, idx;
	bool found = false, capped = false, early_stop = false;

	if (!prev || cpu < 0 || (prev->flags & PF_KTHREAD))
		return false;
	if (!(prev->scx.flags & SCX_TASK_QUEUED))
		return false;

	taskc = bpf_task_storage_get(&task_ctx, prev, 0, 0);
	if (!taskc)
		return false;

	cgid = READ_ONCE(taskc->cgid);
	if (!cgid)
		return false;

	cgrp = bpf_cgroup_from_id(cgid);
	if (!cgrp)
		return false;

	if (rg_find_throttling_cgrp(cgrp, now)) {
		bpf_cgroup_release(cgrp);
		return false;
	}

	cgc = find_cgrp_ctx(cgrp);
	if (!cgc) {
		bpf_cgroup_release(cgrp);
		return false;
	}

	prev_vt = READ_ONCE(cgc->cvtime);
	bpf_cgroup_release(cgrp);

	/*
	 * Compare @prev against the first queued task in DSQ_WEIGHTED that can
	 * run on @cpu (the exact task scx_bpf_dsq_move_to_local() would pick).
	 * Since DSQ_WEIGHTED is sorted by dsq_vtime, stop early once entries
	 * exceed @prev_vt so >64 tasks pinned elsewhere cannot defeat weights.
	 */
	bpf_for_each(scx_dsq, head, DSQ_WEIGHTED, 0) {
		if (bpf_cpumask_test_cpu((u32)cpu, head->cpus_ptr)) {
			head_vt = head->scx.dsq_vtime;
			found = true;
			break;
		}
		if (time_before(prev_vt, head->scx.dsq_vtime)) {
			early_stop = true;
			break;
		}
		if (++scanned >= 64) {
			capped = true;
			break;
		}
	}

	idx = (u32)cpu;
	barrier_var(idx);
	if (idx < RG_SEAT_MAX_CPUS)
		WRITE_ONCE(cpu_uncontended[idx],
			   (!found && !capped && !early_stop) ? 1 : 0);

	if (capped)
		return false;
	if (!found)
		return true;
	return time_before(prev_vt, head_vt);
}

/*
 * Backstop against stale vtime leads across dynamic affinity or cpuset changes:
 * periodically scan from the tail of DSQ_WEIGHTED (highest vtime first).
 * - If the task's cgroup itself has not run for >= RG_CGRP_STALL_NS (1.5 s),
 *   dispatch the task and pull its cgroup's cvtime back to the competing
 *   cgroup's vtime so stale lead is forgotten.
 * - If the cgroup IS actively running (e.g. a low-weight cgroup with 150+ busy
 *   tasks whose normal per-task turn exceeds 1 s), never reset cvtime; only
 *   dispatch an individual task if it approaches RG_TASK_WATCHDOG_RESCUE_NS
 *   (12 s) so it cannot trip the 30 s SCX watchdog while still charging its
 *   cgroup's cvtime normally.
 */
static __noinline bool rg_rescue_starved(struct task_struct *prev, s32 cpu,
					 u64 now)
{
	struct task_struct *p;
	struct rg_task_ctx *tc;
	u64 base = 0, last, id;
	u32 idx = (u32)cpu;
	bool rescued = false;

	barrier_var(idx);
	if (idx >= RG_SEAT_MAX_CPUS)
		return false;

	last = READ_ONCE(rescue_last_ns[idx]);
	if (last && now > last && now - last < RG_RESCUE_SCAN_NS)
		return false;
	WRITE_ONCE(rescue_last_ns[idx], now);
	WRITE_ONCE(rescue_scan_cnt[idx], 0);

	if (prev) {
		tc = bpf_task_storage_get(&task_ctx, prev, 0, 0);
		id = tc ? READ_ONCE(tc->cgid) : 0;
		if (id) {
			struct cgroup *cg = bpf_cgroup_from_id(id);

			if (cg) {
				struct rg_cgrp_ctx *c = find_cgrp_ctx(cg);

				if (c)
					base = READ_ONCE(c->cvtime);
				bpf_cgroup_release(cg);
			}
		}
	}
	if (!base)
		base = READ_ONCE(vtime_floor);

	bpf_for_each(scx_dsq, p, DSQ_WEIGHTED, SCX_DSQ_ITER_REV) {
		u64 enq, wait_ns;
		bool cgrp_stalled = false, stale_task_vt = false;

		if (__sync_fetch_and_add(&rescue_scan_cnt[idx], 1) >= 256)
			break;
		if (!bpf_cpumask_test_cpu(idx, p->cpus_ptr))
			continue;
		tc = bpf_task_storage_get(&task_ctx, p, 0, 0);
		if (!tc)
			continue;
		enq = READ_ONCE(tc->enq_ns);
		if (!enq || now <= enq)
			continue;
		wait_ns = now - enq;
		if (wait_ns < RG_RESCUE_WAIT_NS)
			continue;
		id = READ_ONCE(tc->cgid);
		if (id) {
			struct cgroup *cg = bpf_cgroup_from_id(id);

			if (cg) {
				struct rg_cgrp_ctx *c = find_cgrp_ctx(cg);

				if (c) {
					u64 last_run = READ_ONCE(c->last_run_ns);
					u64 cgrp_stall = !last_run ? wait_ns :
						(now > last_run ? now - last_run : 0);
					u64 c_vt = READ_ONCE(c->cvtime);
					u32 c_hw = READ_ONCE(c->hweight);
					u64 c_vslice, max_legit_vt;

					if (!c_hw)
						c_hw = 1;
					c_vslice = div_round_up_u64(
						slice_ns * RG_SEAT_HWEIGHT_ONE,
						(u64)c_hw);
					max_legit_vt = c_vt +
						(u64)(READ_ONCE(c->nr_inflight) + 4) * c_vslice +
						RG_MAX_UNCONTENDED_LEAD_NS;

					cgrp_stalled = (cgrp_stall >= RG_CGRP_STALL_NS);
					stale_task_vt = (c_vt &&
						time_before(max_legit_vt,
							    p->scx.dsq_vtime));
				}
				bpf_cgroup_release(cg);
			}
		} else {
			cgrp_stalled = (wait_ns >= RG_CGRP_STALL_NS);
		}
		if (!cgrp_stalled && !stale_task_vt &&
		    wait_ns < RG_TASK_WATCHDOG_RESCUE_NS)
			continue;
		if (!scx_bpf_dsq_move(BPF_FOR_EACH_ITER, p,
				      SCX_DSQ_LOCAL_ON | idx, 0))
			continue;
		WRITE_ONCE(tc->enq_ns, 0);
		if (id) {
			struct cgroup *cg = bpf_cgroup_from_id(id);

			if (cg) {
				struct rg_cgrp_ctx *c = find_cgrp_ctx(cg);

				if (c) {
					WRITE_ONCE(c->last_run_ns, now);
					if (cgrp_stalled && base &&
					    time_before(base,
							READ_ONCE(c->cvtime)))
						WRITE_ONCE(c->cvtime, base);
				}
				bpf_cgroup_release(cg);
			}
		}
		rescued = true;
		break;
	}
	return rescued;
}

void BPF_STRUCT_OPS(rg_dispatch, s32 cpu, struct task_struct *prev)
{
	u32 my_llc = cpu_llc_id(cpu);
	u32 llc, n_llcs, idx = (u32)cpu;
	u64 now = bpf_ktime_get_ns();

	barrier_var(idx);
	if (idx < RG_SEAT_MAX_CPUS)
		WRITE_ONCE(cpu_uncontended[idx], 0);

	rg_update_vtime_floor(now);

	/* 1. Promptly dispatch kthreads / global rescue tasks. */
	if (scx_bpf_dsq_move_to_local(DSQ_GLOBAL, 0))
		return;

	/* 2. Prefer tasks from this CPU's own LLC topology DSQ. */
	if (scx_bpf_dsq_move_to_local(llc_dsq_id(my_llc), 0))
		return;

	/* 2b. Rescue any eligible task waiting past RG_RESCUE_WAIT_NS. */
	if (rg_rescue_starved(prev, cpu, now))
		return;

	/*
	 * 3. If @prev is still runnable, unthrottled, and has a lower cgroup
	 *    vtime than an eligible head of DSQ_WEIGHTED, keep @prev running
	 *    so lower-weight queued siblings cannot steal the CPU at slice
	 *    boundaries.
	 */
	if (prev && rg_should_keep_prev(prev, cpu, now)) {
		scx_bpf_task_set_slice(prev, slice_ns);
		return;
	}

	/* 4. Dispatch lowest-cvtime task from the weighted cgroup DSQ. */
	if (scx_bpf_dsq_move_to_local(DSQ_WEIGHTED, 0))
		return;

	/* 5. Work-steal from peer LLC DSQs across CCDs / clusters. */
	n_llcs = nr_llcs;
	if (n_llcs > RG_SEAT_MAX_LLCS)
		n_llcs = RG_SEAT_MAX_LLCS;
	bpf_for(llc, 0, n_llcs) {
		if (llc == my_llc)
			continue;
		if (scx_bpf_dsq_move_to_local(llc_dsq_id(llc), 0)) {
			stat_inc(RG_STAT_STEAL_DISPATCH);
			return;
		}
	}
}

void BPF_STRUCT_OPS(rg_runnable, struct task_struct *p, u64 enq_flags)
{
	struct rg_task_ctx *taskc;
	struct cgroup *cgrp;

	if (p->flags & PF_KTHREAD)
		return;

	taskc = bpf_task_storage_get(&task_ctx, p, 0, 0);
	if (!taskc || taskc->is_active)
		return;

	cgrp = scx_bpf_task_cgroup(p);
	if (!cgrp)
		return;

	taskc->is_active = 1;
	taskc->cgid = cgrp->kn->id;
	rg_cgrp_activate(cgrp);
	bpf_cgroup_release(cgrp);
}

void BPF_STRUCT_OPS(rg_running, struct task_struct *p)
{
	struct rg_task_ctx *taskc;
	struct cgroup *cgrp;
	struct rg_cgrp_ctx *cgc;
	u64 now = bpf_ktime_get_ns();
	u64 vt = 0;

	taskc = bpf_task_storage_get(&task_ctx, p, 0, 0);
	if (taskc) {
		taskc->last_charge_ns = now;
		WRITE_ONCE(taskc->enq_ns, 0);
	}

	if (p->flags & PF_KTHREAD)
		return;

	cgrp = scx_bpf_task_cgroup(p);
	if (cgrp) {
		cgc = find_cgrp_ctx(cgrp);
		if (cgc) {
			vt = READ_ONCE(cgc->cvtime);
			WRITE_ONCE(cgc->last_run_ns, now);
		}
		bpf_cgroup_release(cgrp);
	}
	if (!vt)
		vt = p->scx.dsq_vtime;
	if (vt) {
		rg_note_cpu_vt(scx_bpf_task_cpu(p), vt, now);
		if (!READ_ONCE(vtime_floor))
			WRITE_ONCE(vtime_floor, vt);
	}
}

void BPF_STRUCT_OPS(rg_tick, struct task_struct *p)
{
	struct rg_task_ctx *taskc;
	struct cgroup *cgrp;
	struct rg_cgrp_ctx *cgc;
	u64 now, delta;

	if (p->flags & PF_KTHREAD)
		return;

	now = bpf_ktime_get_ns();

	taskc = bpf_task_storage_get(&task_ctx, p, 0, 0);
	if (!taskc || !taskc->last_charge_ns)
		return;

	if (now <= taskc->last_charge_ns)
		return;
	delta = now - taskc->last_charge_ns;
	taskc->last_charge_ns = now;

	cgrp = scx_bpf_task_cgroup(p);
	if (!cgrp)
		return;
	cgc = find_cgrp_ctx(cgrp);
	if (cgc) {
		if (rg_charge_runtime(cgrp, cgc, delta, now,
				      scx_bpf_task_cpu(p)))
			scx_bpf_task_set_slice(p, 0);
	}
	bpf_cgroup_release(cgrp);
}

void BPF_STRUCT_OPS(rg_stopping, struct task_struct *p, bool runnable)
{
	struct rg_task_ctx *taskc;
	struct cgroup *cgrp;
	struct rg_cgrp_ctx *cgc;
	s32 cpu = scx_bpf_task_cpu(p);
	u64 now, delta;

	if (p->flags & PF_KTHREAD)
		return;

	taskc = bpf_task_storage_get(&task_ctx, p, 0, 0);
	if (!taskc || !taskc->last_charge_ns) {
		if (!runnable)
			rg_clear_cpu_vt(cpu);
		return;
	}

	now = bpf_ktime_get_ns();
	delta = now > taskc->last_charge_ns ? now - taskc->last_charge_ns : 0;
	taskc->last_charge_ns = 0;

	cgrp = scx_bpf_task_cgroup(p);
	if (cgrp) {
		cgc = find_cgrp_ctx(cgrp);
		if (cgc) {
			rg_charge_runtime(cgrp, cgc, delta, now, cpu);
			rg_task_clear_inflight(taskc, cgc);
		}
		bpf_cgroup_release(cgrp);
	}
	if (!runnable)
		rg_clear_cpu_vt(cpu);
}

void BPF_STRUCT_OPS(rg_quiescent, struct task_struct *p, u64 deq_flags)
{
	struct rg_task_ctx *taskc;
	struct cgroup *cgrp;
	struct rg_cgrp_ctx *cgc;

	if (p->flags & PF_KTHREAD)
		return;

	taskc = bpf_task_storage_get(&task_ctx, p, 0, 0);
	if (!taskc)
		return;

	cgrp = scx_bpf_task_cgroup(p);
	if (!cgrp)
		return;
	cgc = find_cgrp_ctx(cgrp);
	rg_task_clear_inflight(taskc, cgc);
	if (taskc->is_active) {
		taskc->is_active = 0;
		rg_cgrp_deactivate(cgrp);
	}
	bpf_cgroup_release(cgrp);
}

s32 BPF_STRUCT_OPS_SLEEPABLE(rg_init_task, struct task_struct *p,
			     struct scx_init_task_args *args)
{
	struct rg_task_ctx *taskc;

	taskc = bpf_task_storage_get(&task_ctx, p, 0,
				     BPF_LOCAL_STORAGE_GET_F_CREATE);
	if (!taskc)
		return -ENOMEM;

	taskc->enq_ns = 0;
	taskc->last_charge_ns = 0;
	taskc->is_active = 0;
	taskc->in_flight = 0;
	taskc->cgid = args->cgroup ? args->cgroup->kn->id : 0;
	return 0;
}

static __always_inline void rg_apply_bandwidth(struct rg_cgrp_ctx *cgc,
					       u64 period_us, u64 quota_us,
					       u64 burst_us)
{
	u64 now = bpf_ktime_get_ns();

	if (quota_us == RUNTIME_INF_US || quota_us == 0 || period_us == 0) {
		WRITE_ONCE(cgc->bw_period_ns, 0);
		WRITE_ONCE(cgc->bw_quota_ns, 0);
		WRITE_ONCE(cgc->bw_burst_ns, 0);
		WRITE_ONCE(cgc->bw_budget_ns, 0);
		WRITE_ONCE(cgc->throttled_until_ns, 0);
		return;
	}

	WRITE_ONCE(cgc->bw_period_ns, period_us * 1000ULL);
	WRITE_ONCE(cgc->bw_quota_ns, quota_us * 1000ULL);
	WRITE_ONCE(cgc->bw_burst_ns, burst_us * 1000ULL);
	WRITE_ONCE(cgc->bw_period_start_ns, now);
	WRITE_ONCE(cgc->bw_budget_ns, (s64)(quota_us * 1000ULL));
	WRITE_ONCE(cgc->throttled_until_ns, 0);
}

s32 BPF_STRUCT_OPS_SLEEPABLE(rg_cgroup_init, struct cgroup *cgrp,
			     struct scx_cgroup_init_args *args)
{
	struct rg_cgrp_ctx *cgc;
	struct rg_cgrp_timer empty_timer = {};
	struct rg_cgrp_timer *ct;
	u64 cgid = cgrp->kn->id;
	u64 throt_dsq = make_throttle_dsq(cgid);
	s32 ret;

	ret = scx_bpf_create_dsq(throt_dsq, -1);
	if (ret) {
		scx_bpf_error("scx_bpf_create_dsq(%llu) failed (%d)",
			      throt_dsq, ret);
		return ret;
	}

	cgc = bpf_cgrp_storage_get(&cgrp_ctx, cgrp, 0,
				   BPF_LOCAL_STORAGE_GET_F_CREATE);
	if (!cgc) {
		scx_bpf_destroy_dsq(throt_dsq);
		return -ENOMEM;
	}

	cgc->cgid = cgid;
	cgc->throttle_dsq = throt_dsq;
	cgc->weight = args->weight ?: 100;
	cgc->hweight = (u32)RG_SEAT_HWEIGHT_ONE;
	cgc->hweight_gen = 0;
	cgc->nr_active = 0;
	cgc->nr_inflight = 0;
	cgc->child_weight_sum = 0;
	cgc->cvtime = READ_ONCE(vtime_floor);
	cgc->last_run_ns = bpf_ktime_get_ns();
	cgc->level = cgrp->level;
	cgc->timer_deadline_ns = 0;
	cgc->nr_throttled = 0;
	cgc->has_timer = 0;

	rg_apply_bandwidth(cgc, args->bw_period_us, args->bw_quota_us,
			   args->bw_burst_us);

	empty_timer.cgid = cgid;
	ret = bpf_map_update_elem(&cgrp_timers, &cgid, &empty_timer, BPF_ANY);
	if (!ret) {
		ct = bpf_map_lookup_elem(&cgrp_timers, &cgid);
		if (ct) {
			ct->cgid = cgid;
			if (!bpf_timer_init(&ct->timer, &cgrp_timers,
					    CLOCK_MONOTONIC) &&
			    !bpf_timer_set_callback(&ct->timer,
						    rg_bw_timer_cb))
				cgc->has_timer = 1;
		}
	}

	__sync_fetch_and_add(&hweight_gen, 1);
	return 0;
}

void BPF_STRUCT_OPS(rg_cgroup_exit, struct cgroup *cgrp)
{
	u64 cgid = cgrp->kn->id;
	u64 dsq = make_throttle_dsq(cgid);

	if (rg_drain_dsq_to_global(dsq))
		rg_kick_idle_cpus();
	bpf_map_delete_elem(&cgrp_timers, &cgid);
	scx_bpf_destroy_dsq(dsq);
	__sync_fetch_and_add(&hweight_gen, 1);
}

void BPF_STRUCT_OPS(rg_cgroup_set_weight, struct cgroup *cgrp, u32 weight)
{
	struct rg_cgrp_ctx *cgc = find_cgrp_ctx(cgrp);
	u32 old_w;

	if (!cgc)
		return;
	if (!weight)
		weight = 1;

	old_w = __sync_lock_test_and_set(&cgc->weight, weight);
	if (old_w != weight && READ_ONCE(cgc->nr_active) > 0 && cgrp->level > 0) {
		struct rg_cgrp_ctx *par = find_ancestor_ctx(cgrp, cgrp->level - 1);

		if (par) {
			if (weight > old_w)
				__sync_fetch_and_add(&par->child_weight_sum,
						     weight - old_w);
			else if (READ_ONCE(par->child_weight_sum) >= (old_w - weight))
				__sync_fetch_and_sub(&par->child_weight_sum,
						     old_w - weight);
			else
				WRITE_ONCE(par->child_weight_sum, weight);
		}
	}
	__sync_fetch_and_add(&hweight_gen, 1);
}

void BPF_STRUCT_OPS_SLEEPABLE(rg_cgroup_set_bandwidth, struct cgroup *cgrp,
			      u64 period_us, u64 quota_us, u64 burst_us)
{
	struct rg_cgrp_ctx *cgc = find_cgrp_ctx(cgrp);

	if (!cgc)
		return;
	rg_apply_bandwidth(cgc, period_us, quota_us, burst_us);
	if (scx_bpf_dsq_nr_queued(cgc->throttle_dsq) > 0)
		rg_arm_cgrp_timer(cgc, bpf_ktime_get_ns(), true);
}

void BPF_STRUCT_OPS(rg_cgroup_move, struct task_struct *p,
		    struct cgroup *from, struct cgroup *to)
{
	struct rg_task_ctx *taskc;

	if (p->flags & PF_KTHREAD)
		return;

	taskc = bpf_task_storage_get(&task_ctx, p, 0, 0);
	if (!taskc)
		return;

	if (taskc->is_active) {
		rg_task_clear_inflight(taskc, find_cgrp_ctx(from));
		rg_cgrp_deactivate(from);
		rg_cgrp_activate(to);
	}
	taskc->cgid = to->kn->id;
}

s32 BPF_STRUCT_OPS_SLEEPABLE(rg_init)
{
	s32 ret;
	u32 llc, n_llcs;

	ret = scx_bpf_create_dsq(DSQ_GLOBAL, -1);
	if (ret) {
		scx_bpf_error("failed to create DSQ_GLOBAL (%d)", ret);
		return ret;
	}

	ret = scx_bpf_create_dsq(DSQ_WEIGHTED, -1);
	if (ret) {
		scx_bpf_error("failed to create DSQ_WEIGHTED (%d)", ret);
		return ret;
	}

	n_llcs = nr_llcs;
	if (n_llcs == 0)
		n_llcs = 1;
	if (n_llcs > RG_SEAT_MAX_LLCS)
		n_llcs = RG_SEAT_MAX_LLCS;

	bpf_for(llc, 0, n_llcs) {
		ret = scx_bpf_create_dsq(llc_dsq_id(llc), -1);
		if (ret) {
			scx_bpf_error("failed to create LLC DSQ %u (%d)",
				      llc, ret);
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
	       .runnable		= (void *)rg_runnable,
	       .running			= (void *)rg_running,
	       .stopping		= (void *)rg_stopping,
	       .quiescent		= (void *)rg_quiescent,
	       .init_task		= (void *)rg_init_task,
	       .cgroup_init		= (void *)rg_cgroup_init,
	       .cgroup_exit		= (void *)rg_cgroup_exit,
	       .cgroup_set_weight	= (void *)rg_cgroup_set_weight,
	       .cgroup_set_bandwidth	= (void *)rg_cgroup_set_bandwidth,
	       .cgroup_move		= (void *)rg_cgroup_move,
	       .init			= (void *)rg_init,
	       .exit			= (void *)rg_exit,
	       .flags			= SCX_OPS_ENQ_LAST | SCX_OPS_ENQ_EXITING,
	       .name			= "rg_seat");
