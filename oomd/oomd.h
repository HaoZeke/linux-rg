/* SPDX-License-Identifier: GPL-2.0-only */
/* What the two BPF programs and the loader share. */
#ifndef LINUX_RG_OOMD_H
#define LINUX_RG_OOMD_H

/*
 * The scale of oom_score_adj. A higher priority dies first, and a cgroup at
 * the lower end is never chosen.
 */
#define OOMD_PRIORITY_OMIT (-1000)
#define OOMD_PRIORITY_AVOID (-500)
#define OOMD_PRIORITY_DEFAULT 0
#define OOMD_PRIORITY_MAX 1000

#define OOMD_DEFAULT_MIN_PRIORITY 1
#define OOMD_DEFAULT_COOLDOWN_MS 15000

struct oomd_stats {
	__u64 events;		/* OOM events that the policy was asked about */
	__u64 declared;		/* those that the PSI trigger declared */
	__u64 handled;		/* events in which it killed a cgroup */
	__u64 waited;		/* events with a victim still exiting */
	__u64 fallback;		/* events that it left to the kernel */
	__u64 tasks;		/* tasks killed */
	__u64 last_cgroup;	/* the id of the last cgroup killed */
	__s64 last_priority;	/* and its priority */
	__u64 last_kill_ns;	/* and when, on CLOCK_MONOTONIC */
};

/*
 * An event that is declared while no policy is attached goes to the kernel,
 * which kills a task of its own choice. So the loader sets armed after all is
 * attached. Before it detaches a policy it clears armed and then waits until
 * pending is 0. The trigger sets pending before it reads armed.
 */
struct oomd_gate {
	__u32 armed;
	__u32 pending;		/* an event is queued or being handled */
};

#endif
