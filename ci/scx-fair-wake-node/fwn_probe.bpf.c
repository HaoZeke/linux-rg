// SPDX-License-Identifier: GPL-2.0
/*
 * A sched_ext scheduler that takes all tasks, for the checks of patch 0103.
 * Each CPU runs its own queue in FIFO order. The rest of this file records what
 * the kernel tells the scheduler and what the runqueues hold.
 */
#include <scx/common.bpf.h>
#include "fwn_probe.h"

char _license[] SEC("license") = "GPL";

UEI_DEFINE(uei);

#define MAX_NODES	4

/*
 * Load of the fair class at the switch. The kernel calls ops.enable() for each
 * task when it moves the task out of the fair class, the oldest task first. The
 * hog may exit at visit hog_at.
 */
bool armed;
u64 visits;
u64 hog_at;
bool hog_die;
s32 hog_pid;
u64 hog_exit_ns;
u64 last_visit_ns;
bool hog_switched;

struct rq_snap snap;
s32 snap_cpu;

/* Flags of a wakeup. */
s32 wakee_pid;
s32 wake_target;
u64 wake_direct[2];	/* select_cpu() ran, enqueued by the waker */
u64 wake_queued[2];	/* select_cpu() ran, enqueued by the target CPU */
u64 wake_early[2];	/* select_cpu() did not run */

/* Nodes that a search for an idle CPU looks at. */
s32 pick_pid;
s32 pick_allowed;
s32 pick_cpu;
bool pick_active;
u64 node_mask[MAX_NODES];
u64 node_visits[MAX_NODES];

struct wake_ctx {
	bool selected;
	u32 waker_cpu;
};

struct {
	__uint(type, BPF_MAP_TYPE_TASK_STORAGE);
	__uint(map_flags, BPF_F_NO_PREALLOC);
	__type(key, int);
	__type(value, struct wake_ctx);
} wake_ctxs SEC(".maps");

s32 BPF_STRUCT_OPS(fwn_select_cpu, struct task_struct *p, s32 prev_cpu,
		   u64 wake_flags)
{
	struct wake_ctx *wc;
	bool idle = false;

	if (p->pid != wakee_pid)
		return scx_bpf_select_cpu_dfl(p, prev_cpu, wake_flags, &idle);

	wc = bpf_task_storage_get(&wake_ctxs, p, 0, BPF_LOCAL_STORAGE_GET_F_CREATE);
	if (wc) {
		wc->selected = true;
		wc->waker_cpu = bpf_get_smp_processor_id();
	}
	return wake_target;
}

void BPF_STRUCT_OPS(fwn_enqueue, struct task_struct *p, u64 enq_flags)
{
	struct wake_ctx *wc;

	if (p->pid == wakee_pid && (enq_flags & SCX_ENQ_WAKEUP)) {
		u32 flag = !!(enq_flags & SCX_ENQ_CPU_SELECTED);

		wc = bpf_task_storage_get(&wake_ctxs, p, 0,
					   BPF_LOCAL_STORAGE_GET_F_CREATE);
		if (wc) {
			if (!wc->selected)
				__sync_fetch_and_add(&wake_early[flag & 1], 1);
			else if (wc->waker_cpu == bpf_get_smp_processor_id())
				__sync_fetch_and_add(&wake_direct[flag & 1], 1);
			else
				__sync_fetch_and_add(&wake_queued[flag & 1], 1);
			wc->selected = false;
		}
	}
	scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, SCX_SLICE_DFL, enq_flags);
}

void BPF_STRUCT_OPS(fwn_enable, struct task_struct *p)
{
	if (!armed)
		return;
	if (p->pid == hog_pid)
		hog_switched = true;
	last_visit_ns = bpf_ktime_get_ns();
	if (++visits >= hog_at)
		hog_die = true;
}

void BPF_STRUCT_OPS(fwn_exit, struct scx_exit_info *ei)
{
	UEI_RECORD(uei, ei);
}

SCX_OPS_DEFINE(fwn_ops,
	       .select_cpu	= (void *)fwn_select_cpu,
	       .enqueue		= (void *)fwn_enqueue,
	       .enable		= (void *)fwn_enable,
	       .exit		= (void *)fwn_exit,
	       .flags		= SCX_OPS_ALLOW_QUEUED_WAKEUP |
				  SCX_OPS_BUILTIN_IDLE_PER_NODE,
	       .timeout_ms	= 30000,
	       .name		= "fwn");

SEC("tp_btf/sched_process_exit")
int BPF_PROG(hog_exit, struct task_struct *p)
{
	if (p->pid == hog_pid)
		hog_exit_ns = bpf_ktime_get_ns();
	return 0;
}

SEC("syscall")
int take_snap(void *unused)
{
	const struct rq *rq = bpf_per_cpu_ptr(&runqueues, snap_cpu);

	if (!rq)
		return -1;
	snap.clock_task = rq->clock_task;
	snap.clock_pelt = rq->clock_pelt;
	snap.lost_idle_time = rq->lost_idle_time;
	snap.cfs_util_sum = rq->cfs.avg.util_sum;
	snap.cfs_util_avg = rq->cfs.avg.util_avg;
	snap.rt_util_avg = rq->avg_rt.util_avg;
	return 0;
}

/* The mask of idle CPUs that the kernel keeps for a node identifies the node. */
SEC("syscall")
int find_masks(void *unused)
{
	int node;

	bpf_for(node, 0, MAX_NODES) {
		const struct cpumask *mask;

		if (node >= (int)__COMPAT_scx_bpf_nr_node_ids())
			break;
		mask = scx_bpf_get_idle_cpumask_node(node);
		if (node >= 0 && node < MAX_NODES)
			node_mask[node] = (u64)mask;
		scx_bpf_put_idle_cpumask(mask);
	}
	return 0;
}

/* From node 0, look for an idle CPU among pick_allowed only. */
SEC("syscall")
int pick(void *unused)
{
	struct bpf_cpumask *allowed = bpf_cpumask_create();

	if (!allowed)
		return -1;
	bpf_cpumask_set_cpu(pick_allowed, allowed);
	pick_active = true;
	pick_cpu = scx_bpf_pick_idle_cpu_node(cast_mask(allowed), 0, 0);
	pick_active = false;
	bpf_cpumask_release(allowed);
	/* The CPU sets its idle bit again when it re-enters the idle task. */
	scx_bpf_kick_cpu(pick_allowed, SCX_KICK_IDLE);
	return 0;
}

SEC("kprobe/cpumask_any_and_distribute")
int BPF_KPROBE(look_at_node, const struct cpumask *a)
{
	int node;

	if (!pick_active || (s32)bpf_get_current_pid_tgid() != pick_pid)
		return 0;
	bpf_for(node, 0, MAX_NODES)
		if (node >= 0 && node < MAX_NODES && node_mask[node] &&
		    node_mask[node] == (u64)a)
			node_visits[node]++;
	return 0;
}
