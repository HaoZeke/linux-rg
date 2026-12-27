/* SPDX-License-Identifier: GPL-2.0 */
/* What take_snap() of fwn_probe.bpf.c copies from a runqueue. */
#ifndef FWN_PROBE_H
#define FWN_PROBE_H

struct rq_snap {
	unsigned long long clock_task;
	unsigned long long clock_pelt;
	unsigned long long lost_idle_time;
	unsigned long long cfs_util_sum;
	unsigned long long cfs_util_avg;
	unsigned long long rt_util_avg;
};

#endif
