// SPDX-License-Identifier: GPL-2.0-only
/* Programs that the verifier has to refuse, each for the one call it makes. */
#define BPF_NO_KFUNC_PROTOTYPES
#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>

char LICENSE[] SEC("license") = "GPL";

#define __arena __attribute__((address_space(1)))
#define PAGE 4096

int bpf_copy_from_user_str(void *dst, __u32 dst__sz, const void *unsafe_ptr__ign,
			   __u64 flags) __ksym;
void __arena *bpf_arena_alloc_pages(void *map, void __arena *addr, __u32 page_cnt,
				    int node_id, __u64 flags) __ksym;

struct {
	__uint(type, BPF_MAP_TYPE_ARENA);
	__uint(map_flags, BPF_F_MMAPABLE);
	__uint(max_entries, 1);
} arena SEC(".maps");

/* A helper that reads user memory, which can fault. */
SEC("?struct_ops.s/handle_out_of_memory")
int BPF_PROG(helper, struct oom_control *oc, struct cgroup *attached)
{
	char byte = 0;

	bpf_copy_from_user(&byte, sizeof(byte), (void *)PAGE);
	return byte;
}

/* A kfunc that can sleep and is not on the list of the hook. */
SEC("?struct_ops.s/handle_out_of_memory")
int BPF_PROG(kfunc, struct oom_control *oc, struct cgroup *attached)
{
	char text[2] = {};

	bpf_copy_from_user_str(text, sizeof(text), (void *)PAGE, 0);
	return text[0];
}

/* A kfunc without KF_SLEEPABLE, which allocates and waits in this program. */
SEC("?struct_ops.s/handle_out_of_memory")
int BPF_PROG(dual, struct oom_control *oc, struct cgroup *attached)
{
	return !!bpf_arena_alloc_pages(&arena, NULL, 1, -1, 0);
}

#define OPS(name)						\
	SEC("?.struct_ops.link")				\
	struct bpf_oom_ops ops_##name = {			\
		.handle_out_of_memory = (void *)name,		\
	}

OPS(helper);
OPS(kfunc);
OPS(dual);
