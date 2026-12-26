// SPDX-License-Identifier: GPL-2.0-only
/*
 * Declares an OOM before an allocation fails. The kernel folds the memory
 * pressure of a cgroup into its averages every two seconds, and this program
 * looks at the 10-second average of "full". Once that reaches the threshold,
 * a worker calls bpf_out_of_memory() for the cgroup, or for the system when
 * the pressure is that of the root. The policy that is attached then chooses,
 * here oomd_reactive.
 *
 * The averages of all cgroups come by here, but the policy is attached to one
 * cgroup and acts for that one and those below it. The pressure of any other
 * is ignored: without a policy the kernel would kill a task of its choice.
 *
 * The trigger and its name are from the oomd_psi program that Roman Gushchin
 * and Ben Gardon posted with bpf_oom_ops. The pause after a kill is shared by
 * all cgroups here: the averages of the ancestors of a victim stay high for a
 * while, and each of them would ask for another one.
 */
#include "oomd.bpf.h"

char LICENSE[] SEC("license") = "GPL";

#define FSHIFT 11
#define NSEC_PER_MSEC 1000000ULL

#define READ_ONCE(x) (*(const volatile typeof(x) *)&(x))

/* The kernel sets no limit. A cgroup that is deeper is out of scope. */
#define MAX_DEPTH 4096

int bpf_wq_init(struct bpf_wq *wq, void *p__const_map, unsigned int flags) __ksym;
int bpf_wq_start(struct bpf_wq *wq, unsigned int flags) __ksym;
int bpf_wq_set_callback(struct bpf_wq *wq,
			int (callback_fn)(void *map, int *key, void *value),
			unsigned int flags) __ksym;
int bpf_out_of_memory(struct mem_cgroup *memcg__nullable, int order, u64 flags) __ksym;

const volatile __u32 threshold_percent = 60;
const volatile __u32 cooldown_ms = OOMD_DEFAULT_COOLDOWN_MS;
/* The cgroup of the policy. 0 is the system here, as it is in a psi_group. */
const volatile __u64 scope;

struct work {
	struct bpf_wq wq;
	__u64 cgroup;
};

struct {
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__uint(max_entries, 1);
	__type(key, __u32);
	__type(value, struct work);
} works SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__uint(map_flags, BPF_F_MMAPABLE);
	__uint(max_entries, 1);
	__type(key, __u32);
	__type(value, struct oomd_gate);
} gate SEC(".maps");

static __always_inline struct oomd_gate *oomd_gate(void)
{
	__u32 zero = 0;

	return bpf_map_lookup_elem(&gate, &zero);
}

static __always_inline bool in_cooldown(void)
{
	struct oomd_stats *st = oomd_stats();
	__u64 last;

	if (!st)
		return true;
	last = st->last_kill_ns;
	return last && bpf_ktime_get_ns() - last < cooldown_ms * NSEC_PER_MSEC;
}

static __always_inline bool in_scope(struct psi_group *group)
{
	int depth;

	bpf_for(depth, 0, MAX_DEPTH) {
		if (BPF_CORE_READ(group, cgroup_id) == scope)
			return true;
		group = BPF_CORE_READ(group, parent);
		if (!group)
			break;
	}
	return false;
}

static int declare(void *map, int *key, void *value)
{
	struct oomd_gate *gate = oomd_gate();
	struct mem_cgroup *memcg = NULL;
	struct work *work = value;

	if (!gate)
		return 0;
	if (!READ_ONCE(gate->armed) || in_cooldown())
		goto out;
	if (work->cgroup) {
		memcg = oomd_memcg_from_id(work->cgroup);
		if (!memcg)
			goto out;
	}
	bpf_out_of_memory(memcg, 0, 0);
	if (memcg)
		bpf_put_mem_cgroup(memcg);
out:
	__sync_lock_test_and_set(&gate->pending, 0);
	return 0;
}

/* pahole up to 1.25 writes a two-dimensional array as one dimension. */
static __always_inline __u64 full_avg10(struct psi_group *group)
{
	__u32 state = bpf_core_enum_value(enum psi_states, PSI_MEM_FULL);
	unsigned long avg = 0;

	bpf_probe_read_kernel(&avg, sizeof(avg),
			      (const char *)group + bpf_core_field_offset(group->avg) +
			      state * 3 * sizeof(avg));
	return avg >> FSHIFT;
}

SEC("tp_btf/psi_avgs_work_tp")
int BPF_PROG(on_averages, struct psi_group *group)
{
	struct oomd_gate *gate = oomd_gate();
	struct work *work;
	__u32 zero = 0;
	int err = 1;

	if (full_avg10(group) < threshold_percent || in_cooldown() || !in_scope(group))
		return 0;
	work = bpf_map_lookup_elem(&works, &zero);
	if (!gate || !work || !__sync_bool_compare_and_swap(&gate->pending, 0, 1))
		return 0;
	if (!READ_ONCE(gate->armed))
		goto out;
	work->cgroup = BPF_CORE_READ(group, cgroup_id);
	err = bpf_wq_init(&work->wq, &works, 0);
	if (!err || err == -EBUSY)
		err = bpf_wq_set_callback(&work->wq, declare, 0);
	if (!err)
		err = bpf_wq_start(&work->wq, 0);
out:
	if (err)
		__sync_lock_test_and_set(&gate->pending, 0);
	return 0;
}
