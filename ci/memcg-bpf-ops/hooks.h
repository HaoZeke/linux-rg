/* SPDX-License-Identifier: GPL-2.0-only */
/* What hooks.bpf.c and hooks-test.c share. */
#ifndef HOOKS_H
#define HOOKS_H

/* How often each callback ran for one cgroup. */
struct hook_counts {
	unsigned long long online, offline, low, min, charged, uncharged;
	unsigned long long owner;	/* 1 for ops_a and 2 for ops_b, the last one */
};

struct reclaim_args {
	unsigned long long cgroup_id;
	unsigned long nr_pages;
	unsigned int gfp_mask;
	unsigned int options;
	int swappiness;
};

#endif
