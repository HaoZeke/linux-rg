/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __SCX_RG_SEAT_H
#define __SCX_RG_SEAT_H

#define RG_SEAT_MAX_CPUS	256	/* a power of two */
#define RG_SEAT_MAX_CGRP_DEPTH	16
#define RG_SEAT_MAX_CGRPS	16384

#define RG_SEAT_DEFAULT_SLICE_US 2000ULL

enum rg_seat_stat_idx {
	RG_STAT_ENQUEUE		= 0,
	RG_STAT_KEEP		= 1,
	RG_STAT_BALANCE		= 2,
	RG_STAT_STEAL		= 3,
	RG_STAT_THROTTLED	= 4,
	RG_STAT_UNTHROTTLED	= 5,
	RG_STAT_NR_STATS	= 6,
};

#ifndef __BPF__
#include <stdint.h>

struct rg_seat_config {
	uint32_t nr_cpus;
	uint32_t verbose;
	uint64_t slice_ns;
	uint32_t cpu_to_llc[RG_SEAT_MAX_CPUS];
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
