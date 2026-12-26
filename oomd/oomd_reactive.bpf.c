// SPDX-License-Identifier: GPL-2.0-only
/*
 * An OOM policy for whole cgroups. It runs under oom_lock when an allocation
 * failed, before the kernel selects a task, and when oomd_psi declares an OOM.
 *
 * Every cgroup that holds a task it may kill is a candidate. The one with the
 * highest priority dies, and among equals the one that uses more memory. A
 * cgroup below one with memory.oom.group counts and dies as that whole group.
 *
 * Three extended attributes set the priority, on the scale of oom_score_adj:
 *   user.oomd_omit=1          -1000, never chosen, nor is a cgroup below it
 *   user.oomd_avoid=1         -500
 *   user.oomd_priority=N      N, from -1000 to 1000
 * The lowest value of a cgroup counts. One without a value has that of its
 * nearest ancestor, and 0 without any. The attributes of a cgroup that anyone
 * but root can write are ignored, or a user could exempt his own processes.
 *
 * The root cgroup is no candidate, because its usage is that of the system.
 * With no candidate left the program returns 0, and the kernel selects a task
 * as it does without this program.
 *
 * The rules and the names of the attributes are those of the oomd_reactive
 * program that Roman Gushchin and Ben Gardon posted with bpf_oom_ops. That one
 * walks down from the root and compares siblings, and samples pgscan every
 * second. This one compares all candidates and does nothing between two OOMs.
 */
#include "oomd.bpf.h"

char LICENSE[] SEC("license") = "GPL";

#define PF_KTHREAD 0x00200000
#define CSS_ONLINE (1U << 1)
#define CSS_TASK_ITER_PROCS (1U << 0)
#define CSS_TASK_ITER_WITH_DEAD (1U << 2)
#define MMF_OOM_SKIP 21
#define S_ISVTX 01000
#define S_IWGRP 00020
#define S_IWOTH 00002

int bpf_iter_css_new(struct bpf_iter_css *it, struct cgroup_subsys_state *start,
		     unsigned int flags) __ksym;
struct cgroup_subsys_state *bpf_iter_css_next(struct bpf_iter_css *it) __ksym;
void bpf_iter_css_destroy(struct bpf_iter_css *it) __ksym;
int bpf_iter_css_task_new(struct bpf_iter_css_task *it,
			  struct cgroup_subsys_state *css, unsigned int flags) __ksym;
struct task_struct *bpf_iter_css_task_next(struct bpf_iter_css_task *it) __ksym;
void bpf_iter_css_task_destroy(struct bpf_iter_css_task *it) __ksym;
struct task_struct *bpf_task_acquire(struct task_struct *p) __ksym;
void bpf_task_release(struct task_struct *p) __ksym;
unsigned long bpf_mem_cgroup_usage(struct mem_cgroup *memcg) __ksym;
int bpf_cgroup_read_xattr(struct cgroup *cgroup, const char *name__str,
			  struct bpf_dynptr *value_p) __ksym;
int bpf_oom_kill_process(struct oom_control *oc, struct task_struct *task,
			 const char *message__str) __ksym;

/* oomd_psi declares an OOM: a cgroup below this priority is left alone. */
const volatile __s32 declared_min_priority = OOMD_DEFAULT_MIN_PRIORITY;

/* oom_lock serializes the program, so one buffer is enough. */
static char value[16];

struct candidate {
	__u64 holder;	/* the cgroup of the tasks */
	__u64 cgroup;	/* what dies with them */
	__u64 usage;
	int priority;
	bool found;
};

static __always_inline bool mm_is_alive(struct mm_struct *mm)
{
	return mm && !(BPF_CORE_READ(mm, flags.__mm_flags[0]) & (1UL << MMF_OOM_SKIP));
}

/* The tasks that bpf_oom_kill_process() accepts. */
static __always_inline bool may_kill(struct task_struct *task)
{
	struct mm_struct *mm = BPF_CORE_READ(task, mm);

	if ((BPF_CORE_READ(task, flags) & PF_KTHREAD) || BPF_CORE_READ(task, tgid) == 1)
		return false;
	if (!mm_is_alive(mm))
		return false;
	if (BPF_CORE_READ(task, vfork_done) && BPF_CORE_READ(task, real_parent, mm) == mm)
		return false;
	return BPF_CORE_READ(task, signal, oom_score_adj) > OOMD_PRIORITY_OMIT;
}

static __always_inline bool only_root_writes(struct cgroup *cgrp)
{
	struct kernfs_node *kn = BPF_CORE_READ(cgrp, kn);
	struct kernfs_iattrs *iattr = BPF_CORE_READ(kn, iattr);
	__u16 mode = BPF_CORE_READ(kn, mode);

	/* Without iattr the owner and the group are root. */
	if (iattr && BPF_CORE_READ(iattr, ia_uid.val))
		return false;
	if (mode & S_ISVTX)
		return true;
	return !(mode & S_IWOTH) &&
	       !((mode & S_IWGRP) && iattr && BPF_CORE_READ(iattr, ia_gid.val));
}

/* A number, and nothing after it but one newline or one NUL. */
static __always_inline bool parse(int size, long *number)
{
	long used;

	if (size <= 0 || size > (int)sizeof(value))
		return false;
	used = bpf_strtol(value, size, 10, number);
	if (used <= 0 || used > size)
		return false;
	if (used == size)
		return true;
	used &= sizeof(value) - 1;
	return used + 1 == size && (value[used] == '\n' || !value[used]);
}

#define READ(cgrp, name, number)						\
({										\
	struct bpf_dynptr ptr;							\
										\
	bpf_dynptr_from_mem(value, sizeof(value), 0, &ptr);			\
	parse(bpf_cgroup_read_xattr(cgrp, name, &ptr), number);			\
})

/* The priority that the attributes of @cgrp set. */
static __always_inline bool own_priority(struct cgroup *cgrp, int *priority)
{
	int lowest = OOMD_PRIORITY_MAX + 1;
	long number = 0;

	if (!only_root_writes(cgrp))
		return false;
	if (READ(cgrp, "user.oomd_omit", &number) && number == 1)
		lowest = OOMD_PRIORITY_OMIT;
	if (READ(cgrp, "user.oomd_avoid", &number) && number == 1 &&
	    lowest > OOMD_PRIORITY_AVOID)
		lowest = OOMD_PRIORITY_AVOID;
	if (READ(cgrp, "user.oomd_priority", &number) &&
	    number >= OOMD_PRIORITY_OMIT && number <= OOMD_PRIORITY_MAX &&
	    lowest > (int)number)
		lowest = (int)number;
	if (lowest > OOMD_PRIORITY_MAX)
		return false;
	*priority = lowest;
	return true;
}

/*
 * What dies with a task of @start: @start, or the highest cgroup at or below
 * @base with memory.oom.group. Returns false if @start or an ancestor is
 * omitted.
 */
static __always_inline bool rank(struct mem_cgroup *start, __u64 base,
				 struct candidate *out)
{
	bool marked = false, above = false, first = true;
	struct cgroup_subsys_state *pos;

	bpf_for_each(css, pos, &start->css, BPF_CGROUP_ITER_ANCESTORS_UP) {
		struct cgroup *cgrp = pos->cgroup;
		struct mem_cgroup *memcg;
		int priority = 0;
		__u64 id;

		if (!cgrp)
			return false;
		id = BPF_CORE_READ(cgrp, kn, id);
		memcg = bpf_get_mem_cgroup(pos);
		if (!memcg)
			return false;
		if (first)
			out->holder = id;
		if (first || (!above && BPF_CORE_READ(memcg, oom_group))) {
			out->cgroup = id;
			out->usage = bpf_mem_cgroup_usage(memcg);
			out->priority = OOMD_PRIORITY_DEFAULT;
			marked = false;
		}
		bpf_put_mem_cgroup(memcg);
		first = false;
		if (id == base)
			above = true;
		if (!own_priority(cgrp, &priority))
			continue;
		if (priority <= OOMD_PRIORITY_OMIT)
			return false;
		if (!marked) {
			out->priority = priority;
			marked = true;
		}
	}
	return true;
}

static __always_inline bool has_victim(struct mem_cgroup *memcg)
{
	struct task_struct *task;

	/* The leader of a process can be gone, so look at each thread. */
	bpf_for_each(css_task, task, &memcg->css, 0)
		if (may_kill(task))
			return true;
	return false;
}

/* A task that was killed before and still holds its memory. */
static __always_inline bool has_dying(struct mem_cgroup *memcg)
{
	struct task_struct *task;

	bpf_for_each(css_task, task, &memcg->css,
		     CSS_TASK_ITER_PROCS | CSS_TASK_ITER_WITH_DEAD)
		if (mm_is_alive(BPF_CORE_READ(task, signal, oom_mm)))
			return true;
	return false;
}

/* Sets @best to the candidate, or returns true if a victim is still exiting. */
static __always_inline bool scan(struct mem_cgroup *base, int min_priority,
				 struct candidate *best)
{
	__u64 base_id = BPF_CORE_READ(base, css.cgroup, kn, id);
	struct cgroup_subsys_state *pos;
	bool dying = false;

	bpf_rcu_read_lock();
	bpf_for_each(css, pos, &base->css, BPF_CGROUP_ITER_DESCENDANTS_PRE) {
		struct candidate one = {};
		struct mem_cgroup *memcg;

		if (!(BPF_CORE_READ(pos, flags) & CSS_ONLINE) ||
		    !BPF_CORE_READ(pos, nr_populated_csets))
			continue;
		memcg = bpf_get_mem_cgroup(pos);
		if (!memcg)
			continue;
		dying = has_dying(memcg);
		if (!dying && BPF_CORE_READ(pos, parent) &&
		    has_victim(memcg) && rank(memcg, base_id, &one) &&
		    one.priority >= min_priority &&
		    (!best->found || one.priority > best->priority ||
		     (one.priority == best->priority && one.usage > best->usage))) {
			*best = one;
			best->found = true;
		}
		bpf_put_mem_cgroup(memcg);
		if (dying)
			break;
	}
	bpf_rcu_read_unlock();
	return dying;
}

/*
 * Kill every task in the cgroup. With memory.oom.group the first kill takes
 * the whole group, and the others are dying when their turn comes. The count
 * is in the map only: the verifier would follow each value of a local one.
 */
static __always_inline bool kill_tasks(struct oom_control *oc, __u64 cgroup,
				       struct oomd_stats *st)
{
	struct mem_cgroup *memcg = oomd_memcg_from_id(cgroup);
	__u64 before = st->tasks;
	struct task_struct *task;

	if (!memcg)
		return false;
	bpf_for_each(css_task, task, &memcg->css, 0) {
		struct task_struct *victim;

		if (!may_kill(task) || mm_is_alive(BPF_CORE_READ(task, signal, oom_mm)))
			continue;
		victim = bpf_task_acquire(task);
		if (!victim)
			continue;
		if (!bpf_oom_kill_process(oc, victim, "Out of memory (linux-rg-oomd)"))
			st->tasks++;
		bpf_task_release(victim);
	}
	bpf_put_mem_cgroup(memcg);
	return st->tasks != before;
}

SEC("struct_ops.s/handle_out_of_memory")
int BPF_PROG(handle_oom, struct oom_control *oc, struct cgroup *attached)
{
	bool declared = BPF_CORE_READ(oc, bpf_declared);
	int constraint = BPF_CORE_READ(oc, constraint);
	int min_priority = declared ? declared_min_priority : OOMD_PRIORITY_OMIT + 1;
	struct oomd_stats *st = oomd_stats();
	struct mem_cgroup *base = oc->memcg;
	int try, ret = 0;

	if (!st)
		return 0;
	st->events++;
	st->declared += declared;

	/* The kernel knows which task has memory on the node that is full. */
	if (constraint == CONSTRAINT_CPUSET || constraint == CONSTRAINT_MEMORY_POLICY)
		goto out;

	base = base ? bpf_get_mem_cgroup(&base->css) : bpf_get_root_mem_cgroup();
	if (!base)
		goto out;

	/* A candidate can exit on its own before its turn. */
	bpf_for(try, 0, 3) {
		struct candidate best = {};

		if (scan(base, min_priority, &best)) {
			st->waited++;
			ret = 1;
			break;
		}
		if (!best.found)
			break;
		if (kill_tasks(oc, best.holder, st)) {
			st->handled++;
			st->last_cgroup = best.cgroup;
			st->last_priority = best.priority;
			st->last_kill_ns = bpf_ktime_get_ns();
			ret = 1;
			break;
		}
	}
	bpf_put_mem_cgroup(base);
out:
	if (ret)
		return 1;
	/* A declared OOM can wait for a real one, and the kernel cannot. */
	if (declared)
		return 1;
	st->fallback++;
	return 0;
}

SEC(".struct_ops.link")
struct bpf_oom_ops linux_rg_oomd = {
	.handle_out_of_memory = (void *)handle_oom,
	.name = "linux_rg_oomd",
};
