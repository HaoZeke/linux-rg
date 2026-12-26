// SPDX-License-Identifier: GPL-2.0-only
/* Three struct memcg_bpf_ops that count, and answer what hooks-test.c asks for. */
#define BPF_NO_KFUNC_PROTOTYPES
#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include <bpf/bpf_core_read.h>
#include "hooks.h"

char LICENSE[] SEC("license") = "GPL";

#define GFP_KERNEL_FLAGS                                                      \
	((1U << ___GFP_DIRECT_RECLAIM_BIT) | (1U << ___GFP_KSWAPD_RECLAIM_BIT) | \
	 (1U << ___GFP_IO_BIT) | (1U << ___GFP_FS_BIT))
#define NOTHING_YET (-1000000)

extern struct cgroup *bpf_cgroup_from_id(u64 cgid) __ksym;
extern void bpf_cgroup_release(struct cgroup *cgrp) __ksym;
extern struct mem_cgroup *bpf_get_mem_cgroup(struct cgroup_subsys_state *css) __ksym;
extern void bpf_put_mem_cgroup(struct mem_cgroup *memcg) __ksym;
extern long bpf_try_to_free_mem_cgroup_pages(struct mem_cgroup *memcg,
					     unsigned long nr_pages, gfp_t gfp_mask,
					     unsigned int reclaim_options,
					     int swappiness) __ksym;
extern int bpf_wq_init(struct bpf_wq *wq, void *p__map, unsigned int flags) __ksym;
extern int bpf_wq_start(struct bpf_wq *wq, unsigned int flags) __ksym;
extern int bpf_wq_set_callback(struct bpf_wq *wq,
			       int (*callback_fn)(void *map, int *key, void *value),
			       unsigned int flags) __ksym;

/* The bits differ from one configuration to another. */
const volatile unsigned int gfp_kernel = GFP_KERNEL_FLAGS;

__u64 answer_id;		/* the cgroup that the next three are for */
int low_verdict, min_verdict;
unsigned int delay_ms;
__u64 work_id;			/* the cgroup that the bpf_wq reclaims from */
long work_result = NOTHING_YET;

struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, 1024);
	__type(key, __u64);
	__type(value, struct hook_counts);
} counts SEC(".maps");

struct work_item {
	struct bpf_wq work;
};

struct {
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__uint(max_entries, 1);
	__type(key, __u32);
	__type(value, struct work_item);
} works SEC(".maps");

static __always_inline struct hook_counts *count(struct mem_cgroup *memcg, int owner)
{
	__u64 id = BPF_CORE_READ(memcg, css.cgroup, kn, id);
	struct hook_counts zero = {}, *entry;

	entry = bpf_map_lookup_elem(&counts, &id);
	if (!entry) {
		bpf_map_update_elem(&counts, &id, &zero, BPF_NOEXIST);
		entry = bpf_map_lookup_elem(&counts, &id);
	}
	if (entry)
		entry->owner = owner;
	return entry;
}

#define COUNT(owner, field)                                                   \
	do {                                                                  \
		struct hook_counts *entry = count(memcg, owner);              \
									      \
		if (entry)                                                    \
			__sync_fetch_and_add(&entry->field, 1);               \
	} while (0)

static __always_inline bool is_answered(struct mem_cgroup *memcg)
{
	return BPF_CORE_READ(memcg, css.cgroup, kn, id) == answer_id;
}

static long reclaim(__u64 id, unsigned long nr_pages, gfp_t gfp_mask,
		    unsigned int options, int swappiness)
{
	struct mem_cgroup *memcg;
	struct cgroup *cgrp;
	long ret = -1;

	cgrp = bpf_cgroup_from_id(id);
	if (!cgrp)
		return ret;
	memcg = bpf_get_mem_cgroup(&cgrp->self);
	if (memcg) {
		ret = bpf_try_to_free_mem_cgroup_pages(memcg, nr_pages, gfp_mask,
						       options, swappiness);
		bpf_put_mem_cgroup(memcg);
	}
	bpf_cgroup_release(cgrp);
	return ret;
}

static int work_callback(void *map, int *key, void *value)
{
	work_result = reclaim(work_id, 1024, GFP_KERNEL_FLAGS, 0, -1);
	return 0;
}

SEC("struct_ops/a_online")
void BPF_PROG(a_online, struct mem_cgroup *memcg)
{
	struct work_item *item;
	__u32 key = 0;

	COUNT(1, online);
	if (!work_id)
		return;
	/* The callback then belongs to a program of a memcg_bpf_ops. */
	item = bpf_map_lookup_elem(&works, &key);
	if (item && !bpf_wq_init(&item->work, &works, 0) &&
	    !bpf_wq_set_callback(&item->work, work_callback, 0))
		bpf_wq_start(&item->work, 0);
}

SEC("struct_ops/a_offline")
void BPF_PROG(a_offline, struct mem_cgroup *memcg)
{
	COUNT(1, offline);
}

SEC("struct_ops/a_low")
int BPF_PROG(a_low, struct mem_cgroup *memcg, unsigned long elow, unsigned long usage)
{
	COUNT(1, low);
	return is_answered(memcg) ? low_verdict : MEMCG_BPF_DEFAULT;
}

SEC("struct_ops/a_min")
int BPF_PROG(a_min, struct mem_cgroup *memcg, unsigned long emin, unsigned long usage)
{
	COUNT(1, min);
	return is_answered(memcg) ? min_verdict : MEMCG_BPF_DEFAULT;
}

SEC("struct_ops/a_charged")
unsigned int BPF_PROG(a_charged, struct mem_cgroup *memcg, unsigned int nr_pages)
{
	COUNT(1, charged);
	return is_answered(memcg) ? delay_ms : 0;
}

SEC("struct_ops/a_uncharged")
void BPF_PROG(a_uncharged, struct mem_cgroup *memcg, unsigned int nr_pages)
{
	COUNT(1, uncharged);
}

SEC("struct_ops/b_charged")
unsigned int BPF_PROG(b_charged, struct mem_cgroup *memcg, unsigned int nr_pages)
{
	COUNT(2, charged);
	return 0;
}

SEC("struct_ops/c_charged")
unsigned int BPF_PROG(c_charged, struct mem_cgroup *memcg, unsigned int nr_pages)
{
	COUNT(3, charged);
	return 0;
}

SEC(".struct_ops.link")
struct memcg_bpf_ops ops_a = {
	.handle_cgroup_online = (void *)a_online,
	.handle_cgroup_offline = (void *)a_offline,
	.below_low = (void *)a_low,
	.below_min = (void *)a_min,
	.memcg_charged = (void *)a_charged,
	.memcg_uncharged = (void *)a_uncharged,
};

SEC(".struct_ops.link")
struct memcg_bpf_ops ops_b = {
	.memcg_charged = (void *)b_charged,
};

SEC(".struct_ops.link")
struct memcg_bpf_ops ops_c = {
	.memcg_charged = (void *)c_charged,
};

SEC("syscall")
long try_reclaim(struct reclaim_args *args)
{
	return reclaim(args->cgroup_id, args->nr_pages, args->gfp_mask,
		       args->options, args->swappiness);
}

/* The verifier has to refuse the programs below. */

SEC("?struct_ops/direct_charged")
unsigned int BPF_PROG(direct_charged, struct mem_cgroup *memcg, unsigned int nr_pages)
{
	return bpf_try_to_free_mem_cgroup_pages(memcg, nr_pages, GFP_KERNEL_FLAGS, 0, -1);
}

SEC("?.struct_ops.link")
struct memcg_bpf_ops ops_direct = {
	.memcg_charged = (void *)direct_charged,
};

SEC("?struct_ops.s/sleepable_charged")
unsigned int BPF_PROG(sleepable_charged, struct mem_cgroup *memcg, unsigned int nr_pages)
{
	return 0;
}

SEC("?.struct_ops.link")
struct memcg_bpf_ops ops_sleepable = {
	.memcg_charged = (void *)sleepable_charged,
};

SEC("?fentry.s/bpf_fentry_test1")
int BPF_PROG(tracing_reclaim, int a)
{
	return reclaim(1, 1, GFP_KERNEL_FLAGS, 0, -1) & 0;
}
