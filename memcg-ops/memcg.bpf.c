// SPDX-License-Identifier: GPL-2.0-only
/*
 * Memory policy for the seat, the local inference, the coding agents and the
 * herdr server, on the struct memcg_bpf_ops of 0087.
 *
 * The seat and the inference lose their memory.low while nobody uses them, so
 * the cache of an idle desktop or model does not hold back the others. They get
 * it back with the first batch of pages that they charge, or as soon as the
 * loader sees them on a CPU. memory.min always holds.
 *
 * The herdr server keeps its memory.low for as long as it runs. It waits for
 * input most of the time, and the agents wait for it. The loader sets held.
 *
 * The agents have a limit. When they come near it, a bpf_wq reclaims from them
 * down to the low mark, so that they do not stop in reclaim of their own. It
 * never reclaims from another role.
 */
#define BPF_NO_KFUNC_PROTOTYPES
#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include <bpf/bpf_core_read.h>
#include "policy.h"

char LICENSE[] SEC("license") = "GPL";

#define PAGE_SHIFT 12

#define GFP_KERNEL_FLAGS                                                      \
	((1U << ___GFP_DIRECT_RECLAIM_BIT) | (1U << ___GFP_KSWAPD_RECLAIM_BIT) | \
	 (1U << ___GFP_IO_BIT) | (1U << ___GFP_FS_BIT))
#define MEMCG_RECLAIM_MAY_SWAP (1U << 1)
#define MEMCG_RECLAIM_PROACTIVE (1U << 2)

/* One run of the callback reclaims up to 16 MiB, then it queues itself again. */
#define RECLAIM_BATCH 64
#define RECLAIM_ROUNDS 64
#define RECLAIM_FAILURES 4

extern struct cgroup *bpf_cgroup_from_id(u64 cgid) __ksym;
extern void bpf_cgroup_release(struct cgroup *cgrp) __ksym;
extern struct mem_cgroup *bpf_get_mem_cgroup(struct cgroup_subsys_state *css) __ksym;
extern void bpf_put_mem_cgroup(struct mem_cgroup *memcg) __ksym;
extern unsigned long bpf_mem_cgroup_usage(struct mem_cgroup *memcg) __ksym;
extern long bpf_try_to_free_mem_cgroup_pages(struct mem_cgroup *memcg,
					     unsigned long nr_pages, gfp_t gfp_mask,
					     unsigned int reclaim_options,
					     int swappiness) __ksym;
extern int bpf_wq_init(struct bpf_wq *wq, void *p__map, unsigned int flags) __ksym;
extern int bpf_wq_start(struct bpf_wq *wq, unsigned int flags) __ksym;
extern int bpf_wq_set_callback(struct bpf_wq *wq,
			       int (*callback_fn)(void *map, int *key, void *value),
			       unsigned int flags) __ksym;

const volatile __u64 idle_ns;
const volatile __u64 stale_ns;
const volatile __u32 high_percent = 100;
const volatile __u32 low_percent = 100;

struct role_state roles[ROLE_COUNT];

struct reclaim_work {
	struct bpf_wq work;
};

struct {
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__uint(max_entries, 1);
	__type(key, __u32);
	__type(value, struct reclaim_work);
} reclaim_works SEC(".maps");

static __always_inline int protection(struct role_state *role)
{
	if (!policy_withdraw(bpf_ktime_get_ns(), role, idle_ns, stale_ns))
		return MEMCG_BPF_DEFAULT;
	__sync_fetch_and_add(&role->withdrawn, 1);
	return MEMCG_BPF_WITHDRAW;
}

static __always_inline void in_use(struct role_state *role)
{
	role->active_ns = bpf_ktime_get_ns();
}

SEC("struct_ops/seat_below_low")
int BPF_PROG(seat_below_low, struct mem_cgroup *memcg, unsigned long elow,
	     unsigned long usage)
{
	return protection(&roles[ROLE_SEAT]);
}

SEC("struct_ops/seat_charged")
unsigned int BPF_PROG(seat_charged, struct mem_cgroup *memcg, unsigned int nr_pages)
{
	in_use(&roles[ROLE_SEAT]);
	return 0;
}

SEC("struct_ops/seat_online")
void BPF_PROG(seat_online, struct mem_cgroup *memcg)
{
	in_use(&roles[ROLE_SEAT]);
}

SEC("struct_ops/llm_below_low")
int BPF_PROG(llm_below_low, struct mem_cgroup *memcg, unsigned long elow,
	     unsigned long usage)
{
	return protection(&roles[ROLE_LLM]);
}

SEC("struct_ops/llm_charged")
unsigned int BPF_PROG(llm_charged, struct mem_cgroup *memcg, unsigned int nr_pages)
{
	in_use(&roles[ROLE_LLM]);
	return 0;
}

SEC("struct_ops/llm_online")
void BPF_PROG(llm_online, struct mem_cgroup *memcg)
{
	in_use(&roles[ROLE_LLM]);
}

SEC("struct_ops/herdr_below_low")
int BPF_PROG(herdr_below_low, struct mem_cgroup *memcg, unsigned long elow,
	     unsigned long usage)
{
	return protection(&roles[ROLE_HERDR]);
}

SEC("struct_ops/herdr_charged")
unsigned int BPF_PROG(herdr_charged, struct mem_cgroup *memcg, unsigned int nr_pages)
{
	in_use(&roles[ROLE_HERDR]);
	return 0;
}

SEC("struct_ops/herdr_online")
void BPF_PROG(herdr_online, struct mem_cgroup *memcg)
{
	in_use(&roles[ROLE_HERDR]);
}

/*
 * The usage of the cgroup of @role in pages, for a @memcg in it. The limit is on
 * that cgroup, and @memcg can be any one below.
 */
static __always_inline __u64 role_usage(struct mem_cgroup *memcg,
					const struct role_state *role)
{
	struct cgroup *cgrp = BPF_CORE_READ(memcg, css.cgroup), *top = NULL;
	__u32 id = bpf_core_enum_value(enum cgroup_subsys_id, memory_cgrp_id);
	struct cgroup_subsys_state *css = NULL;

	if (role->level > (__u64)BPF_CORE_READ(cgrp, level))
		return 0;
	bpf_probe_read_kernel(&top, sizeof(top),
			      (void *)cgrp + bpf_core_field_offset(cgrp->ancestors) +
				      role->level * sizeof(top));
	if (!top || BPF_CORE_READ(top, kn, id) != role->cgroup_id)
		return 0;
	bpf_probe_read_kernel(&css, sizeof(css),
			      (void *)top + bpf_core_field_offset(top->subsys) +
				      id * sizeof(css));
	if (!css)
		return 0;
	memcg = (void *)css - bpf_core_field_offset(memcg->css);
	return BPF_CORE_READ(memcg, memory.usage.counter);
}

SEC("struct_ops/agent_charged")
unsigned int BPF_PROG(agent_charged, struct mem_cgroup *memcg, unsigned int nr_pages)
{
	struct role_state *role = &roles[ROLE_AGENT];
	__u64 limit = role->limit, high_mark, usage;
	struct reclaim_work *reclaim;
	unsigned int delay;
	__u32 key = 0;

	if (!limit)
		return 0;
	high_mark = policy_mark(limit, high_percent);
	usage = role_usage(memcg, role);
	if (usage <= high_mark)
		return 0;

	if (!role->reclaiming) {
		if ((__s64)(bpf_ktime_get_ns() - role->retry_ns) < 0)
			return 0;
		if (!__sync_val_compare_and_swap(&role->reclaiming, 0, 1)) {
			reclaim = bpf_map_lookup_elem(&reclaim_works, &key);
			if (!reclaim || bpf_wq_start(&reclaim->work, 0)) {
				role->reclaiming = 0;
				return 0;
			}
			__sync_fetch_and_add(&role->runs, 1);
		}
	}

	delay = policy_delay_ms(usage, limit, high_mark);
	if (delay)
		__sync_fetch_and_add(&role->delays, 1);
	return delay;
}

/* True when the reclaim has to go on. */
static __always_inline bool reclaim_some(struct role_state *role,
					 struct mem_cgroup *memcg)
{
	int i, failures = 0;
	long freed;

	bpf_for(i, 0, RECLAIM_ROUNDS) {
		__u64 usage = bpf_mem_cgroup_usage(memcg) >> PAGE_SHIFT;

		if (usage <= policy_mark(role->limit, low_percent) || !role->limit)
			return false;
		freed = bpf_try_to_free_mem_cgroup_pages(memcg, RECLAIM_BATCH,
							 GFP_KERNEL_FLAGS,
							 MEMCG_RECLAIM_MAY_SWAP |
								 MEMCG_RECLAIM_PROACTIVE,
							 -1);
		if (freed > 0) {
			__sync_fetch_and_add(&role->reclaimed, freed);
			failures = 0;
		} else if (++failures == RECLAIM_FAILURES) {
			role->retry_ns = bpf_ktime_get_ns() + POLICY_BACKOFF_NS;
			return false;
		}
	}
	return true;
}

static int reclaim_callback(void *map, int *key, void *value)
{
	struct role_state *role = &roles[ROLE_AGENT];
	struct reclaim_work *reclaim = value;
	struct mem_cgroup *memcg;
	struct cgroup *cgrp;
	bool more = false;

	cgrp = bpf_cgroup_from_id(role->cgroup_id);
	if (cgrp) {
		memcg = bpf_get_mem_cgroup(&cgrp->self);
		if (memcg) {
			more = reclaim_some(role, memcg);
			bpf_put_mem_cgroup(memcg);
		}
		bpf_cgroup_release(cgrp);
	}
	if (!more || bpf_wq_start(&reclaim->work, 0))
		role->reclaiming = 0;
	return 0;
}

/* The loader runs this once, before it attaches anything. */
SEC("syscall")
int prepare(void *ctx)
{
	struct reclaim_work *reclaim;
	__u32 key = 0;
	int err;

	reclaim = bpf_map_lookup_elem(&reclaim_works, &key);
	if (!reclaim)
		return -1;
	err = bpf_wq_init(&reclaim->work, &reclaim_works, 0);
	return err ?: bpf_wq_set_callback(&reclaim->work, reclaim_callback, 0);
}

SEC(".struct_ops.link")
struct memcg_bpf_ops seat_ops = {
	.below_low = (void *)seat_below_low,
	.memcg_charged = (void *)seat_charged,
	.handle_cgroup_online = (void *)seat_online,
};

SEC(".struct_ops.link")
struct memcg_bpf_ops llm_ops = {
	.below_low = (void *)llm_below_low,
	.memcg_charged = (void *)llm_charged,
	.handle_cgroup_online = (void *)llm_online,
};

SEC(".struct_ops.link")
struct memcg_bpf_ops agent_ops = {
	.memcg_charged = (void *)agent_charged,
};

SEC(".struct_ops.link")
struct memcg_bpf_ops herdr_ops = {
	.below_low = (void *)herdr_below_low,
	.memcg_charged = (void *)herdr_charged,
	.handle_cgroup_online = (void *)herdr_online,
};
