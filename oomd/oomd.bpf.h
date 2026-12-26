/* SPDX-License-Identifier: GPL-2.0-only */
/* The kfuncs and types that both programs use. */
#ifndef LINUX_RG_OOMD_BPF_H
#define LINUX_RG_OOMD_BPF_H

/* pahole decides which prototypes vmlinux.h has. The ones here are enough. */
#define BPF_NO_KFUNC_PROTOTYPES
#include "vmlinux.h"
#include <bpf/bpf_core_read.h>
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include "oomd.h"

#define EBUSY 16

void bpf_rcu_read_lock(void) __ksym;
void bpf_rcu_read_unlock(void) __ksym;
struct cgroup *bpf_cgroup_from_id(__u64 cgid) __ksym;
void bpf_cgroup_release(struct cgroup *cgrp) __ksym;
struct mem_cgroup *bpf_get_root_mem_cgroup(void) __ksym;
struct mem_cgroup *bpf_get_mem_cgroup(struct cgroup_subsys_state *css) __ksym;
void bpf_put_mem_cgroup(struct mem_cgroup *memcg) __ksym;

/* The loader gives the map of oomd_reactive to oomd_psi. */
struct {
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__uint(max_entries, 1);
	__type(key, __u32);
	__type(value, struct oomd_stats);
} stats SEC(".maps");

static __always_inline struct oomd_stats *oomd_stats(void)
{
	__u32 zero = 0;

	return bpf_map_lookup_elem(&stats, &zero);
}

static __always_inline struct mem_cgroup *oomd_memcg_from_id(__u64 cgid)
{
	struct cgroup *cgrp = bpf_cgroup_from_id(cgid);
	struct mem_cgroup *memcg;

	if (!cgrp)
		return NULL;
	bpf_rcu_read_lock();
	memcg = bpf_get_mem_cgroup(&cgrp->self);
	bpf_rcu_read_unlock();
	bpf_cgroup_release(cgrp);
	return memcg;
}

#endif
