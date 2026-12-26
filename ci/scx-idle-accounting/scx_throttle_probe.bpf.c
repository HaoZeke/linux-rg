// SPDX-License-Identifier: GPL-2.0
/*
 * Minimal sched_ext BPF probe for verifying patch 0089
 * (softirq: Treat an interrupted idle task as idle in tick_irq_exit()).
 *
 * Parks runnable tasks of cpu.max-throttled cgroups on a per-cgroup throttle
 * DSQ until their bpf_timer replenishes the period budget. While parked, the
 * CPU enters the idle loop with rq->nr_running > 0, which triggers the
 * tick_irq_exit() idle over-accounting bug on kernels without patch 0089.
 */

#include <scx/common.bpf.h>

char _license[] SEC("license") = "GPL";

UEI_DEFINE(uei);

#define SLICE_NS		2000000ULL	/* 2 ms */
#define MIN_TIMER_DELAY_NS	500000ULL	/* 500 us */
#define MAX_CGRPS		1024
#define DSQ_THROTTLE_FLAG	(1ULL << 48)
#define DSQ_THROTTLE_ID_MASK	((1ULL << 48) - 1)
#define RUNTIME_INF_US		((u64)-1)

struct probe_cgrp_ctx {
	u64 cgid;
	u64 throttle_dsq;
	u64 bw_period_ns;
	u64 bw_quota_ns;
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
	__type(value, struct probe_cgrp_ctx);
} cgrp_ctx SEC(".maps");

struct probe_cgrp_timer {
	struct bpf_timer timer;
	u64 cgid;
};

struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, MAX_CGRPS);
	__type(key, u64);
	__type(value, struct probe_cgrp_timer);
} cgrp_timers SEC(".maps");

struct probe_task_ctx {
	u64 last_charge_ns;
};

struct {
	__uint(type, BPF_MAP_TYPE_TASK_STORAGE);
	__uint(map_flags, BPF_F_NO_PREALLOC);
	__type(key, int);
	__type(value, struct probe_task_ctx);
} task_ctx SEC(".maps");

static __always_inline u64 make_throttle_dsq(u64 cgid)
{
	return DSQ_THROTTLE_FLAG | (cgid & DSQ_THROTTLE_ID_MASK);
}

static __always_inline void replenish_if_due(struct probe_cgrp_ctx *cgc, u64 now)
{
	u64 period = READ_ONCE(cgc->bw_period_ns);
	u64 quota = READ_ONCE(cgc->bw_quota_ns);
	u64 start = READ_ONCE(cgc->bw_period_start_ns);
	u64 elapsed, periods;

	if (!period || !quota)
		return;
	if (!start || now < start) {
		WRITE_ONCE(cgc->bw_period_start_ns, now);
		WRITE_ONCE(cgc->bw_budget_ns, (s64)quota);
		WRITE_ONCE(cgc->throttled_until_ns, 0);
		return;
	}
	elapsed = now - start;
	if (elapsed < period)
		return;
	periods = elapsed / period;
	WRITE_ONCE(cgc->bw_period_start_ns, start + periods * period);
	WRITE_ONCE(cgc->bw_budget_ns, (s64)quota);
	WRITE_ONCE(cgc->throttled_until_ns, 0);
}

static __noinline void drain_dsq_to_global(u64 dsq)
{
	struct task_struct *p;

	bpf_for_each(scx_dsq, p, dsq, 0) {
		s32 cpu;

		if (!scx_bpf_dsq_move(BPF_FOR_EACH_ITER, p, SCX_DSQ_GLOBAL, 0))
			break;
		cpu = scx_bpf_pick_idle_cpu(p->cpus_ptr, 0);
		if (cpu >= 0)
			scx_bpf_kick_cpu(cpu, SCX_KICK_IDLE);
	}
}

static __always_inline void arm_cgrp_timer(struct probe_cgrp_ctx *cgc, u64 now)
{
	u64 cgid = cgc->cgid;
	u64 until = READ_ONCE(cgc->throttled_until_ns);
	u64 cur_dl = READ_ONCE(cgc->timer_deadline_ns);
	u64 delay;
	struct probe_cgrp_timer *ct;

	if (!until || !READ_ONCE(cgc->has_timer))
		return;
	if (cur_dl && cur_dl <= until)
		return;

	delay = until > now ? until - now : MIN_TIMER_DELAY_NS;
	if (delay < MIN_TIMER_DELAY_NS)
		delay = MIN_TIMER_DELAY_NS;

	ct = bpf_map_lookup_elem(&cgrp_timers, &cgid);
	if (!ct)
		return;
	WRITE_ONCE(cgc->timer_deadline_ns, until);
	bpf_timer_start(&ct->timer, delay, 0);
}

static int bw_timer_cb(void *map, u64 *key, struct probe_cgrp_timer *ct)
{
	struct cgroup *cgrp;
	struct probe_cgrp_ctx *cgc;
	u64 now = bpf_ktime_get_ns();

	cgrp = bpf_cgroup_from_id(ct->cgid);
	if (!cgrp) {
		drain_dsq_to_global(make_throttle_dsq(ct->cgid));
		return 0;
	}
	cgc = bpf_cgrp_storage_get(&cgrp_ctx, cgrp, 0, 0);
	if (!cgc) {
		bpf_cgroup_release(cgrp);
		drain_dsq_to_global(make_throttle_dsq(ct->cgid));
		return 0;
	}

	WRITE_ONCE(cgc->timer_deadline_ns, 0);
	replenish_if_due(cgc, now);

	if (READ_ONCE(cgc->throttled_until_ns) > now) {
		arm_cgrp_timer(cgc, now);
		bpf_cgroup_release(cgrp);
		return 0;
	}

	drain_dsq_to_global(cgc->throttle_dsq);
	bpf_cgroup_release(cgrp);
	return 0;
}

static __noinline bool charge_cgrp(struct probe_cgrp_ctx *cgc, u64 delta_ns,
				   u64 now)
{
	u64 quota, period;
	s64 rem;

	if (!delta_ns)
		return false;
	if (delta_ns > 500000000ULL)
		delta_ns = SLICE_NS;

	quota = READ_ONCE(cgc->bw_quota_ns);
	period = READ_ONCE(cgc->bw_period_ns);
	if (!quota || !period)
		return false;

	replenish_if_due(cgc, now);
	rem = __sync_sub_and_fetch(&cgc->bw_budget_ns, (s64)delta_ns);
	if (rem <= 0) {
		u64 until = READ_ONCE(cgc->bw_period_start_ns) + period;

		if (until <= now)
			until = now + MIN_TIMER_DELAY_NS;
		WRITE_ONCE(cgc->throttled_until_ns, until);
		arm_cgrp_timer(cgc, now);
		return true;
	}
	return false;
}

s32 BPF_STRUCT_OPS(probe_select_cpu, struct task_struct *p, s32 prev_cpu,
		   u64 wake_flags)
{
	bool is_idle = false;
	s32 cpu = scx_bpf_select_cpu_dfl(p, prev_cpu, wake_flags, &is_idle);

	if ((p->flags & (PF_KTHREAD | PF_EXITING)) && is_idle)
		scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, SLICE_NS, 0);
	return cpu;
}

void BPF_STRUCT_OPS(probe_enqueue, struct task_struct *p, u64 enq_flags)
{
	struct cgroup *cgrp;
	struct probe_cgrp_ctx *cgc;
	u64 now;

	if (p->flags & (PF_KTHREAD | PF_EXITING)) {
		u64 dst = (enq_flags & SCX_ENQ_LAST) ? SCX_DSQ_LOCAL : SCX_DSQ_GLOBAL;

		scx_bpf_dsq_insert(p, dst, SLICE_NS, enq_flags);
		return;
	}

	cgrp = scx_bpf_task_cgroup(p);
	if (!cgrp) {
		u64 dst = (enq_flags & SCX_ENQ_LAST) ? SCX_DSQ_LOCAL : SCX_DSQ_GLOBAL;

		scx_bpf_dsq_insert(p, dst, SLICE_NS, enq_flags);
		return;
	}

	cgc = bpf_cgrp_storage_get(&cgrp_ctx, cgrp, 0, 0);
	now = bpf_ktime_get_ns();
	if (cgc && READ_ONCE(cgc->bw_quota_ns) && READ_ONCE(cgc->has_timer)) {
		replenish_if_due(cgc, now);
		if (READ_ONCE(cgc->throttled_until_ns) > now) {
			scx_bpf_dsq_insert(p, cgc->throttle_dsq, SLICE_NS, enq_flags);
			arm_cgrp_timer(cgc, now);
			bpf_cgroup_release(cgrp);
			return;
		}
	}
	bpf_cgroup_release(cgrp);

	if (enq_flags & SCX_ENQ_LAST)
		scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, SLICE_NS, enq_flags);
	else
		scx_bpf_dsq_insert(p, SCX_DSQ_GLOBAL, SLICE_NS, enq_flags);
}

void BPF_STRUCT_OPS(probe_running, struct task_struct *p)
{
	struct probe_task_ctx *tc;

	tc = bpf_task_storage_get(&task_ctx, p, 0, BPF_LOCAL_STORAGE_GET_F_CREATE);
	if (tc)
		tc->last_charge_ns = bpf_ktime_get_ns();
}

void BPF_STRUCT_OPS(probe_tick, struct task_struct *p)
{
	struct probe_task_ctx *tc;
	struct cgroup *cgrp;
	struct probe_cgrp_ctx *cgc;
	u64 now, delta;

	if (p->flags & PF_KTHREAD)
		return;

	tc = bpf_task_storage_get(&task_ctx, p, 0, 0);
	if (!tc || !tc->last_charge_ns)
		return;
	now = bpf_ktime_get_ns();
	if (now <= tc->last_charge_ns)
		return;
	delta = now - tc->last_charge_ns;
	tc->last_charge_ns = now;

	cgrp = scx_bpf_task_cgroup(p);
	if (!cgrp)
		return;
	cgc = bpf_cgrp_storage_get(&cgrp_ctx, cgrp, 0, 0);
	if (cgc && charge_cgrp(cgc, delta, now))
		scx_bpf_task_set_slice(p, 0);
	bpf_cgroup_release(cgrp);
}

void BPF_STRUCT_OPS(probe_stopping, struct task_struct *p, bool runnable)
{
	struct probe_task_ctx *tc;
	struct cgroup *cgrp;
	struct probe_cgrp_ctx *cgc;
	u64 now, delta;

	if (p->flags & PF_KTHREAD)
		return;

	tc = bpf_task_storage_get(&task_ctx, p, 0, 0);
	if (!tc || !tc->last_charge_ns)
		return;
	now = bpf_ktime_get_ns();
	delta = now > tc->last_charge_ns ? now - tc->last_charge_ns : 0;
	tc->last_charge_ns = 0;

	cgrp = scx_bpf_task_cgroup(p);
	if (!cgrp)
		return;
	cgc = bpf_cgrp_storage_get(&cgrp_ctx, cgrp, 0, 0);
	if (cgc)
		charge_cgrp(cgc, delta, now);
	bpf_cgroup_release(cgrp);
}

static __always_inline void apply_bw(struct probe_cgrp_ctx *cgc, u64 period_us,
				     u64 quota_us)
{
	u64 now = bpf_ktime_get_ns();

	if (quota_us == RUNTIME_INF_US || !quota_us || !period_us) {
		WRITE_ONCE(cgc->bw_period_ns, 0);
		WRITE_ONCE(cgc->bw_quota_ns, 0);
		WRITE_ONCE(cgc->bw_budget_ns, 0);
		WRITE_ONCE(cgc->throttled_until_ns, 0);
		return;
	}
	WRITE_ONCE(cgc->bw_period_ns, period_us * 1000ULL);
	WRITE_ONCE(cgc->bw_quota_ns, quota_us * 1000ULL);
	WRITE_ONCE(cgc->bw_period_start_ns, now);
	WRITE_ONCE(cgc->bw_budget_ns, (s64)(quota_us * 1000ULL));
	WRITE_ONCE(cgc->throttled_until_ns, 0);
}

s32 BPF_STRUCT_OPS_SLEEPABLE(probe_cgroup_init, struct cgroup *cgrp,
			     struct scx_cgroup_init_args *args)
{
	struct probe_cgrp_ctx *cgc;
	struct probe_cgrp_timer empty = {};
	struct probe_cgrp_timer *ct;
	u64 cgid = cgrp->kn->id;
	u64 dsq = make_throttle_dsq(cgid);
	s32 ret;

	ret = scx_bpf_create_dsq(dsq, -1);
	if (ret)
		return ret;

	cgc = bpf_cgrp_storage_get(&cgrp_ctx, cgrp, 0,
				   BPF_LOCAL_STORAGE_GET_F_CREATE);
	if (!cgc) {
		scx_bpf_destroy_dsq(dsq);
		return -ENOMEM;
	}

	cgc->cgid = cgid;
	cgc->throttle_dsq = dsq;
	cgc->timer_deadline_ns = 0;
	cgc->has_timer = 0;
	apply_bw(cgc, args->bw_period_us, args->bw_quota_us);

	empty.cgid = cgid;
	if (!bpf_map_update_elem(&cgrp_timers, &cgid, &empty, BPF_ANY)) {
		ct = bpf_map_lookup_elem(&cgrp_timers, &cgid);
		if (ct &&
		    !bpf_timer_init(&ct->timer, &cgrp_timers, CLOCK_MONOTONIC) &&
		    !bpf_timer_set_callback(&ct->timer, bw_timer_cb))
			cgc->has_timer = 1;
	}
	return 0;
}

void BPF_STRUCT_OPS(probe_cgroup_exit, struct cgroup *cgrp)
{
	u64 cgid = cgrp->kn->id;
	u64 dsq = make_throttle_dsq(cgid);

	drain_dsq_to_global(dsq);
	bpf_map_delete_elem(&cgrp_timers, &cgid);
	scx_bpf_destroy_dsq(dsq);
}

void BPF_STRUCT_OPS(probe_cgroup_set_bandwidth, struct cgroup *cgrp,
		    u64 period_us, u64 quota_us, u64 burst_us)
{
	struct probe_cgrp_ctx *cgc = bpf_cgrp_storage_get(&cgrp_ctx, cgrp, 0, 0);

	if (!cgc)
		return;
	apply_bw(cgc, period_us, quota_us);
	drain_dsq_to_global(cgc->throttle_dsq);
}

s32 BPF_STRUCT_OPS_SLEEPABLE(probe_init)
{
	return 0;
}

void BPF_STRUCT_OPS(probe_exit, struct scx_exit_info *ei)
{
	UEI_RECORD(uei, ei);
}

SCX_OPS_DEFINE(throttle_probe_ops,
	       .select_cpu		= (void *)probe_select_cpu,
	       .enqueue			= (void *)probe_enqueue,
	       .running			= (void *)probe_running,
	       .tick			= (void *)probe_tick,
	       .stopping		= (void *)probe_stopping,
	       .cgroup_init		= (void *)probe_cgroup_init,
	       .cgroup_exit		= (void *)probe_cgroup_exit,
	       .cgroup_set_bandwidth	= (void *)probe_cgroup_set_bandwidth,
	       .init			= (void *)probe_init,
	       .exit			= (void *)probe_exit,
	       .flags			= SCX_OPS_ENQ_LAST,
	       .name			= "scx_idle_probe");
