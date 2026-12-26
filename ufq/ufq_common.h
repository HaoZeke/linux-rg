/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef LINUX_RG_UFQ_COMMON_H
#define LINUX_RG_UFQ_COMMON_H

/*
 * Priority Fair Queue (PFQ) policy definitions shared between the CO-RE BPF
 * scheduler (pfq.bpf.c) and the userspace loader (linux-rg-ufq.c).
 */

#define PFQ_Q_SEAT	0U
#define PFQ_Q_READ	1U
#define PFQ_Q_SYNC	2U
#define PFQ_Q_BG	3U
#define PFQ_NR_QUEUES	4U

#define PFQ_CLASS_DEFAULT	0U
#define PFQ_CLASS_SEAT		1U
#define PFQ_CLASS_AGENT		2U

#define PFQ_DEFAULT_BG_MAX_INFLIGHT_FG		1U
#define PFQ_DEFAULT_BG_MAX_INFLIGHT_IDLE	4U
#define PFQ_DEFAULT_FG_WINDOW_MS		250U
#define PFQ_DEFAULT_BG_STARVE_MS		250U
#define PFQ_DEFAULT_SEAT_READ_MAX_BYTES		16384U
#define PFQ_DEFAULT_FG_READ_BURST		8U

#define PFQ_PIN_DIR_DEFAULT	"/sys/fs/bpf/linux-rg-ufq"

#ifdef __BPF__
typedef __u32 pfq_u32;
typedef __u64 pfq_u64;
#else
#include <stdint.h>
typedef uint32_t pfq_u32;
typedef uint64_t pfq_u64;
#endif

struct pfq_config {
	pfq_u32 bg_max_inflight_fg;
	pfq_u32 bg_max_inflight_idle;
	pfq_u32 fg_window_ms;
	pfq_u32 bg_starve_ms;
	pfq_u32 seat_read_max_bytes;
	pfq_u32 fg_read_burst;
};

struct pfq_dev_state {
	pfq_u64 last_fg_ns;
	pfq_u64 last_bg_boost_ns;
	pfq_u32 fg_burst;
	pfq_u32 pad;
};

struct pfq_stats {
	pfq_u64 inserted[PFQ_NR_QUEUES];
	pfq_u64 dispatched[PFQ_NR_QUEUES];
	pfq_u64 finished[PFQ_NR_QUEUES];
	pfq_u64 merged[PFQ_NR_QUEUES];
	pfq_u64 bg_throttled;
	pfq_u64 bg_starve_boost;
	pfq_u64 total_lat_ns[PFQ_NR_QUEUES];
};

#endif /* LINUX_RG_UFQ_COMMON_H */
