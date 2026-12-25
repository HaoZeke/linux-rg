// SPDX-License-Identifier: GPL-2.0-only
/*
 * One sleepable BPF_PROG_TYPE_SYSCALL call into Linux 7.4
 * bpf_proactive_reclaim(). The kfunc is registered only for that program
 * type and is KF_SLEEPABLE. Linux 7.4 does not register a struct_ops
 * for this file.
 *
 * clang -target bpf has no libc. The integer names are the ones
 * tools/lib/bpf/bpf_helper_defs.h uses from the 7.4 UAPI.
 *
 * size must be at least one page. 4096 is the x86_64 page. swappiness -1
 * uses the memory cgroup's own value. SWAPPINESS_ANON_ONLY is 201.
 */
typedef unsigned char __u8;
typedef unsigned short __u16;
typedef unsigned int __u32;
typedef unsigned long long __u64;
typedef signed char __s8;
typedef signed short __s16;
typedef signed int __s32;
typedef signed long long __s64;
typedef __u16 __le16;
typedef __u16 __be16;
typedef __u32 __le32;
typedef __u32 __be32;
typedef __u64 __le64;
typedef __u64 __be64;
typedef __u16 __sum16;
typedef __u32 __wsum;

#include "bpf_helpers.h"

struct mem_cgroup;

extern struct mem_cgroup *bpf_get_root_mem_cgroup(void) __ksym;
extern void bpf_put_mem_cgroup(struct mem_cgroup *memcg) __ksym;
extern long bpf_proactive_reclaim(struct mem_cgroup *memcg,
				   unsigned long size, int swappiness) __ksym;

char LICENSE[] SEC("license") = "GPL";

SEC("syscall")
int proactive_reclaim(void *ctx)
{
	struct mem_cgroup *memcg;
	long reclaimed;

	(void)ctx;
	memcg = bpf_get_root_mem_cgroup();
	if (!memcg)
		return 1;
	reclaimed = bpf_proactive_reclaim(memcg, 4096UL, -1);
	bpf_put_mem_cgroup(memcg);
	return reclaimed < 0 ? 1 : 0;
}
