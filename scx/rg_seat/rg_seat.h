/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __SCX_RG_SEAT_H
#define __SCX_RG_SEAT_H

#define RG_SEAT_MAX_CPUS	256
#define RG_SEAT_MAX_LLCS	64
#define RG_SEAT_MAX_CGRP_DEPTH	8
#define RG_SEAT_MAX_CGRPS	16384

#define RG_SEAT_HWEIGHT_ONE	65536ULL
#define RG_SEAT_DEFAULT_SLICE_US 2000ULL

enum rg_seat_stat_idx {
	RG_STAT_LOCAL_DISPATCH	= 0,
	RG_STAT_LLC_DISPATCH	= 1,
	RG_STAT_WEIGHTED_ENQ	= 2,
	RG_STAT_THROTTLED_ENQ	= 3,
	RG_STAT_THROTTLE_WAKE	= 4,
	RG_STAT_STEAL_DISPATCH	= 5,
	RG_STAT_KTHREAD_DISPATCH = 6,
	RG_STAT_NR_STATS	= 7,
};

#ifndef __BPF__
#include <stdint.h>

struct rg_seat_config {
	uint32_t nr_cpus;
	uint32_t nr_llcs;
	uint64_t slice_ns;
	uint32_t verbose;
	uint32_t cpu_to_llc[RG_SEAT_MAX_CPUS];
	uint32_t cpu_capacity[RG_SEAT_MAX_CPUS];
};

struct rg_seat_stats {
	uint64_t counters[RG_STAT_NR_STATS];
};

struct rg_seat_exit_status {
	int exited;
	int kind;
	int64_t exit_code;
	char reason[128];
	char msg[256];
};

struct rg_seat_handle;

struct rg_seat_handle *rg_seat_attach(const struct rg_seat_config *cfg,
				      char *err_buf, size_t err_buf_len);
int rg_seat_poll_exited(struct rg_seat_handle *h,
			struct rg_seat_exit_status *out);
int rg_seat_read_stats(struct rg_seat_handle *h, struct rg_seat_stats *out);
void rg_seat_detach(struct rg_seat_handle *h,
		    struct rg_seat_exit_status *out);
int rg_seat_install_signals(void);
int rg_seat_exit_requested(void);
#endif /* !__BPF__ */

#endif /* __SCX_RG_SEAT_H */
