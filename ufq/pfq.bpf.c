// SPDX-License-Identifier: GPL-2.0-only
/*
 * PFQ (Priority Fair Queue) CO-RE BPF policy for the UFQ blk-mq I/O scheduler.
 *
 * Strictly prioritizes foreground interactive reads (seat cgroup and small
 * synchronous reads) over background sequential write floods (agent cgroup
 * and bulk writes), applies per-cgroup virtual-time fair queueing within
 * each tier, caps background in-flight depth while foreground reads are
 * active to avoid device-ring head-of-line blocking, and enforces an
 * age-based anti-starvation floor for background I/O.
 */
#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include <bpf/bpf_core_read.h>
#include "ufq_common.h"

char _license[] SEC("license") = "GPL";

#define UFQ_ENQ_TAIL		0U
#define UFQ_ENQ_HEAD		1U
#define UFQ_OPS_F_MERGE		1ULL

/* Local CO-RE flavor matching kernel struct ufq_ops (built-in or module BTF). */
struct ufq_ops___local {
	int (*init)(struct request_queue *q);
	void (*exit)(struct request_queue *q);
	int (*insert)(struct request *rq, struct blk_mq_hw_ctx *hctx,
		      __u32 flags);
	int (*dispatch)(struct blk_mq_hw_ctx *hctx);
	void (*finish)(struct request *rq);
	int (*merge)(struct request_queue *q, struct bio *bio,
		     unsigned int nr_segs);
	__u64 flags;
	char name[32];
};

extern int bpf_ufq_enqueue(struct request *rq, __u32 qid, __u32 flags) __ksym;
extern int bpf_ufq_enqueue_vtime(struct request *rq, __u32 qid, __u64 vtime) __ksym;
extern int bpf_ufq_dispatch(struct blk_mq_hw_ctx *hctx, __u32 qid) __ksym;
extern int bpf_ufq_dispatch_oldest(struct blk_mq_hw_ctx *hctx, __u32 qid) __ksym;
extern __u32 bpf_ufq_queue_nr_queued(struct blk_mq_hw_ctx *hctx, __u32 qid) __ksym;
extern __u32 bpf_ufq_queue_inflight(struct blk_mq_hw_ctx *hctx, __u32 qid) __ksym;
extern __u32 bpf_ufq_total_inflight(struct blk_mq_hw_ctx *hctx) __ksym;
extern __u64 bpf_ufq_queue_peek_vtime(struct blk_mq_hw_ctx *hctx, __u32 qid) __ksym;
extern __u64 bpf_ufq_queue_peek_age_ns(struct blk_mq_hw_ctx *hctx, __u32 qid) __ksym;
extern __u64 bpf_ufq_rq_cgroup_id(struct request *rq) __ksym;
extern __u64 bpf_ufq_rq_cgroup_ancestor_id(struct request *rq, __u32 depth) __ksym;
extern __u64 bpf_ufq_bio_cgroup_id(struct bio *bio) __ksym;
extern __u64 bpf_ufq_bio_cgroup_ancestor_id(struct bio *bio, __u32 depth) __ksym;
extern __u32 bpf_ufq_rq_qid(struct request *rq) __ksym;
extern __u64 bpf_ufq_rq_queue_id(struct request *rq) __ksym;
extern __u64 bpf_ufq_hctx_queue_id(struct blk_mq_hw_ctx *hctx) __ksym;
extern __u64 bpf_ufq_queue_id(struct request_queue *q) __ksym;
extern int bpf_ufq_bio_merge(struct request_queue *q, struct bio *bio,
			     unsigned int nr_segs, __u32 qid) __ksym;

struct {
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__uint(max_entries, 1);
	__type(key, __u32);
	__type(value, struct pfq_config);
} pfq_config_map SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, 256);
	__type(key, __u64);
	__type(value, __u32);
} pfq_cg_class_map SEC(".maps");

struct pfq_vtime_key {
	__u64 cgid;
	__u32 qid;
	__u32 pad;
};

struct {
	__uint(type, BPF_MAP_TYPE_LRU_HASH);
	__uint(max_entries, 2048);
	__type(key, struct pfq_vtime_key);
	__type(value, __u64);
} pfq_cg_vtime_map SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_LRU_HASH);
	__uint(max_entries, 256);
	__type(key, __u64);
	__type(value, struct pfq_dev_state);
} pfq_dev_state_map SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__uint(max_entries, 1);
	__type(key, __u32);
	__type(value, struct pfq_stats);
} pfq_stats_map SEC(".maps");

#define PFQ_OP_MASK	0xffU
#define PFQ_FLAG(bit)	(1ULL << (bit))

static __always_inline void pfq_load_config(struct pfq_config *out)
{
	__u32 key = 0;
	struct pfq_config *cfg = bpf_map_lookup_elem(&pfq_config_map, &key);

	if (cfg && cfg->seat_read_max_bytes != 0) {
		*out = *cfg;
		return;
	}
	out->bg_max_inflight_fg = PFQ_DEFAULT_BG_MAX_INFLIGHT_FG;
	out->bg_max_inflight_idle = PFQ_DEFAULT_BG_MAX_INFLIGHT_IDLE;
	out->fg_window_ms = PFQ_DEFAULT_FG_WINDOW_MS;
	out->bg_starve_ms = PFQ_DEFAULT_BG_STARVE_MS;
	out->seat_read_max_bytes = PFQ_DEFAULT_SEAT_READ_MAX_BYTES;
	out->fg_read_burst = PFQ_DEFAULT_FG_READ_BURST;
}

static __always_inline struct pfq_stats *pfq_get_stats(void)
{
	__u32 key = 0;

	return bpf_map_lookup_elem(&pfq_stats_map, &key);
}

#define PFQ_MAX_CGROUP_DEPTH	16U

static __always_inline __u32 pfq_lookup_rq_class(struct request *rq)
{
	__u32 d;

	for (d = 0; d < PFQ_MAX_CGROUP_DEPTH; d++) {
		__u64 id = bpf_ufq_rq_cgroup_ancestor_id(rq, d);
		__u32 *cls;

		if (id == 0)
			break;
		cls = bpf_map_lookup_elem(&pfq_cg_class_map, &id);
		if (cls)
			return *cls;
	}
	return PFQ_CLASS_DEFAULT;
}

static __always_inline __u32 pfq_lookup_bio_class(struct bio *bio)
{
	__u32 d;

	for (d = 0; d < PFQ_MAX_CGROUP_DEPTH; d++) {
		__u64 id = bpf_ufq_bio_cgroup_ancestor_id(bio, d);
		__u32 *cls;

		if (id == 0)
			break;
		cls = bpf_map_lookup_elem(&pfq_cg_class_map, &id);
		if (cls)
			return *cls;
	}
	return PFQ_CLASS_DEFAULT;
}

static __always_inline __u32 pfq_classify(__u64 opf, __u32 bytes,
					  __u32 cg_class,
					  const struct pfq_config *cfg)
{
	__u32 op = (__u32)(opf & PFQ_OP_MASK);
	bool is_read = (op == REQ_OP_READ);
	bool is_write = (op == REQ_OP_WRITE || op == REQ_OP_WRITE_ZEROES ||
			 op == REQ_OP_DISCARD);
	bool is_meta_sync = (op == REQ_OP_FLUSH) ||
		((opf & (PFQ_FLAG(__REQ_META) | PFQ_FLAG(__REQ_PRIO) |
			 PFQ_FLAG(__REQ_FUA) | PFQ_FLAG(__REQ_PREFLUSH))) != 0);
	bool is_sync_write = is_write && ((opf & PFQ_FLAG(__REQ_SYNC)) != 0);

	if (cg_class == PFQ_CLASS_SEAT) {
		if (is_read || is_meta_sync)
			return PFQ_Q_SEAT;
		return PFQ_Q_SYNC;
	}

	if (cg_class == PFQ_CLASS_AGENT) {
		if (is_write)
			return PFQ_Q_BG;
		return PFQ_Q_SYNC;
	}

	if (is_read) {
		if (!(opf & PFQ_FLAG(__REQ_RAHEAD)) &&
		    bytes <= cfg->seat_read_max_bytes)
			return PFQ_Q_SEAT;
		return PFQ_Q_READ;
	}

	if (is_meta_sync || is_sync_write)
		return PFQ_Q_SYNC;

	if (is_write)
		return PFQ_Q_BG;

	return PFQ_Q_SYNC;
}

#define PFQ_VTIME_MAX_LEAD_NS	100000000ULL /* cap virtual-time lead at 100 ms */

static __always_inline __u64 pfq_next_vtime(__u64 cgid, __u32 bytes,
					    __u32 qid, __u64 now_ns)
{
	struct pfq_vtime_key vkey = {
		.cgid = cgid,
		.qid = qid,
		.pad = 0,
	};
	__u64 *prev = bpf_map_lookup_elem(&pfq_cg_vtime_map, &vkey);
	__u64 base = prev ? *prev : now_ns;
	__u64 sectors = ((__u64)bytes + 511ULL) >> 9;
	__u64 cost;

	if (sectors == 0)
		sectors = 1;
	/*
	 * Weight virtual cost by tier: seat gets 1x, read 2x, sync 4x,
	 * background 16x, keeping virtual finish times fair across cgroups
	 * while capping lead so veteran writers cannot starve behind newcomers.
	 */
	if (qid == PFQ_Q_SEAT)
		cost = sectors << 10;
	else if (qid == PFQ_Q_READ)
		cost = sectors << 11;
	else if (qid == PFQ_Q_SYNC)
		cost = sectors << 12;
	else
		cost = sectors << 14;

	if (base < now_ns)
		base = now_ns;
	if (base > now_ns + PFQ_VTIME_MAX_LEAD_NS)
		base = now_ns + PFQ_VTIME_MAX_LEAD_NS;
	base += cost;
	bpf_map_update_elem(&pfq_cg_vtime_map, &vkey, &base, BPF_ANY);
	return base;
}

static __always_inline void pfq_mark_fg(__u64 dev_id, __u64 now_ns)
{
	struct pfq_dev_state *st = bpf_map_lookup_elem(&pfq_dev_state_map, &dev_id);

	if (st) {
		st->last_fg_ns = now_ns;
	} else {
		struct pfq_dev_state init = {
			.last_fg_ns = now_ns,
			.fg_burst = 0,
		};

		bpf_map_update_elem(&pfq_dev_state_map, &dev_id, &init, BPF_ANY);
	}
}

SEC("struct_ops/pfq_init")
int BPF_PROG(pfq_init, struct request_queue *q)
{
	(void)q;
	return 0;
}

SEC("struct_ops/pfq_exit")
void BPF_PROG(pfq_exit, struct request_queue *q)
{
	__u64 dev_id = bpf_ufq_queue_id(q);

	if (dev_id != 0)
		bpf_map_delete_elem(&pfq_dev_state_map, &dev_id);
}

SEC("struct_ops/pfq_insert")
int BPF_PROG(pfq_insert, struct request *rq, struct blk_mq_hw_ctx *hctx,
	     __u32 flags)
{
	struct pfq_config cfg;
	struct pfq_stats *stats;
	__u64 opf = rq->cmd_flags;
	__u32 bytes = rq->__data_len;
	__u64 cgid = bpf_ufq_rq_cgroup_id(rq);
	__u32 cg_class = pfq_lookup_rq_class(rq);
	__u64 now_ns = bpf_ktime_get_ns();
	__u32 qid;
	int ret;

	(void)hctx;
	pfq_load_config(&cfg);
	qid = pfq_classify(opf, bytes, cg_class, &cfg);

	if (qid == PFQ_Q_SEAT || qid == PFQ_Q_READ)
		pfq_mark_fg(bpf_ufq_rq_queue_id(rq), now_ns);

	if (flags & UFQ_ENQ_HEAD) {
		ret = bpf_ufq_enqueue(rq, qid, UFQ_ENQ_HEAD);
	} else if (qid == PFQ_Q_SEAT) {
		ret = bpf_ufq_enqueue(rq, qid, UFQ_ENQ_TAIL);
	} else {
		__u64 vtime = pfq_next_vtime(cgid, bytes, qid, now_ns);

		ret = bpf_ufq_enqueue_vtime(rq, qid, vtime);
	}

	if (ret == 0) {
		stats = pfq_get_stats();
		if (stats && qid < PFQ_NR_QUEUES)
			stats->inserted[qid]++;
	}
	return ret;
}

static __always_inline int pfq_try_dispatch(struct blk_mq_hw_ctx *hctx,
					    __u32 qid, struct pfq_stats *stats)
{
	int ret = bpf_ufq_dispatch(hctx, qid);

	if (ret == 1 && stats && qid < PFQ_NR_QUEUES)
		stats->dispatched[qid]++;
	return ret;
}

static __always_inline int pfq_try_dispatch_oldest(struct blk_mq_hw_ctx *hctx,
						   __u32 qid,
						   struct pfq_stats *stats)
{
	int ret = bpf_ufq_dispatch_oldest(hctx, qid);

	if (ret == 1 && stats && qid < PFQ_NR_QUEUES)
		stats->dispatched[qid]++;
	return ret;
}

SEC("struct_ops/pfq_dispatch")
int BPF_PROG(pfq_dispatch, struct blk_mq_hw_ctx *hctx)
{
	struct pfq_config cfg;
	struct pfq_stats *stats = pfq_get_stats();
	__u64 dev_id = bpf_ufq_hctx_queue_id(hctx);
	struct pfq_dev_state *st = bpf_map_lookup_elem(&pfq_dev_state_map, &dev_id);
	__u64 now_ns = bpf_ktime_get_ns();
	__u32 seat_q = bpf_ufq_queue_nr_queued(hctx, PFQ_Q_SEAT);
	__u32 read_q = bpf_ufq_queue_nr_queued(hctx, PFQ_Q_READ);
	__u32 sync_q = bpf_ufq_queue_nr_queued(hctx, PFQ_Q_SYNC);
	__u32 bg_q = bpf_ufq_queue_nr_queued(hctx, PFQ_Q_BG);
	__u32 fg_inflight = bpf_ufq_queue_inflight(hctx, PFQ_Q_SEAT) +
			    bpf_ufq_queue_inflight(hctx, PFQ_Q_READ);
	__u32 bg_inflight = bpf_ufq_queue_inflight(hctx, PFQ_Q_BG);
	__u64 fg_window_ns;
	__u64 fg_anticipate_ns;
	__u64 bg_starve_ns;
	__u64 sync_starve_ns;
	__u64 bg_age_ns = 0;
	bool fg_active;
	bool fg_recent;
	__u32 bg_cap;
	__u32 bg_cap_fg;
	int ret;

	pfq_load_config(&cfg);
	fg_window_ns = (__u64)cfg.fg_window_ms * 1000000ULL;
	fg_anticipate_ns = 30000000ULL;
	if (fg_anticipate_ns > fg_window_ns)
		fg_anticipate_ns = fg_window_ns;
	bg_starve_ns = (__u64)cfg.bg_starve_ms * 1000000ULL;
	sync_starve_ns = bg_starve_ns >> 1;
	if (sync_starve_ns < 1000000ULL)
		sync_starve_ns = 1000000ULL;
	bg_cap_fg = cfg.bg_max_inflight_fg ? cfg.bg_max_inflight_fg : 1U;

	fg_recent = (seat_q > 0) || (read_q > 0) || (fg_inflight > 0);
	fg_active = fg_recent;
	if (!fg_active && st && st->last_fg_ns != 0 && now_ns >= st->last_fg_ns) {
		__u64 delta = now_ns - st->last_fg_ns;

		if (delta < fg_anticipate_ns)
			fg_recent = true;
		if (delta < fg_window_ns)
			fg_active = true;
	}

	/*
	 * Bounded anti-starvation floors run BEFORE strict foreground tiers
	 * and do not require fg_inflight == 0, so overlapping foreground
	 * reads (multi-reader or iodepth > 1) can never starve sync or
	 * background writes past their age deadlines.
	 */
	if (sync_q > 0) {
		__u64 sync_age_ns = bpf_ufq_queue_peek_age_ns(hctx, PFQ_Q_SYNC);

		if (sync_age_ns >= sync_starve_ns) {
			ret = pfq_try_dispatch_oldest(hctx, PFQ_Q_SYNC, stats);
			if (ret == 1) {
				if (st)
					st->fg_burst = 0;
				return 1;
			}
		}
	}

	if (bg_q > 0 && bg_inflight < bg_cap_fg) {
		bool boost_ready = !st || st->last_bg_boost_ns == 0 ||
			(now_ns >= st->last_bg_boost_ns &&
			 (now_ns - st->last_bg_boost_ns) >= bg_starve_ns);

		bg_age_ns = bpf_ufq_queue_peek_age_ns(hctx, PFQ_Q_BG);
		if (bg_age_ns >= bg_starve_ns && boost_ready) {
			ret = pfq_try_dispatch_oldest(hctx, PFQ_Q_BG, stats);
			if (ret == 1) {
				if (st) {
					st->fg_burst = 0;
					st->last_bg_boost_ns = now_ns;
				}
				if (stats)
					stats->bg_starve_boost++;
				return 1;
			}
		}
	}

	/* Strict priority tiers: SEAT > READ > SYNC. */
	if (seat_q > 0) {
		ret = pfq_try_dispatch(hctx, PFQ_Q_SEAT, stats);
		if (ret == 1) {
			if (st) {
				st->last_fg_ns = now_ns;
				st->fg_burst++;
			}
			return 1;
		}
	}

	if (read_q > 0) {
		ret = pfq_try_dispatch(hctx, PFQ_Q_READ, stats);
		if (ret == 1) {
			if (st) {
				st->last_fg_ns = now_ns;
				st->fg_burst++;
			}
			return 1;
		}
	}

	if (sync_q > 0) {
		ret = pfq_try_dispatch(hctx, PFQ_Q_SYNC, stats);
		if (ret == 1)
			return 1;
	}

	/*
	 * Background tier: while a synchronous foreground reader is actively
	 * issuing reads within the anticipation window, hold back bulk writes
	 * (anti-starvation above still guarantees bounded dispatch once
	 * bg_age_ns reaches bg_starve_ms). Once foreground pauses, dispatch
	 * up to bg_cap in-flight requests.
	 */
	if (bg_q > 0) {
		bg_cap = fg_active ? bg_cap_fg : cfg.bg_max_inflight_idle;
		if (bg_cap == 0)
			bg_cap = 1;

		if (fg_recent) {
			if (stats)
				stats->bg_throttled++;
			return 0;
		}

		if (bg_inflight < bg_cap ||
		    bpf_ufq_total_inflight(hctx) == 0) {
			ret = pfq_try_dispatch(hctx, PFQ_Q_BG, stats);
			if (ret == 1) {
				if (st)
					st->fg_burst = 0;
				return 1;
			}
		} else if (stats) {
			stats->bg_throttled++;
		}
	}

	return 0;
}

SEC("struct_ops/pfq_finish")
void BPF_PROG(pfq_finish, struct request *rq)
{
	struct pfq_stats *stats = pfq_get_stats();
	__u32 qid = bpf_ufq_rq_qid(rq);
	__u64 now_ns = bpf_ktime_get_ns();
	__u64 start_ns = rq->start_time_ns;

	if (qid == PFQ_Q_SEAT || qid == PFQ_Q_READ)
		pfq_mark_fg(bpf_ufq_rq_queue_id(rq), now_ns);

	if (!stats || qid >= PFQ_NR_QUEUES)
		return;
	stats->finished[qid]++;
	if (start_ns != 0 && now_ns >= start_ns)
		stats->total_lat_ns[qid] += (now_ns - start_ns);
}

SEC("struct_ops/pfq_merge")
int BPF_PROG(pfq_merge, struct request_queue *q, struct bio *bio,
	     unsigned int nr_segs)
{
	struct pfq_config cfg;
	struct pfq_stats *stats;
	__u64 opf = bio->bi_opf;
	__u32 bytes = bio->bi_iter.bi_size;
	__u32 cg_class = pfq_lookup_bio_class(bio);
	__u32 qid;
	int ret;

	pfq_load_config(&cfg);
	qid = pfq_classify(opf, bytes, cg_class, &cfg);

	/*
	 * Avoid coalescing already-large background writes into multi-hundred
	 * KiB requests that would cause long head-of-line stalls for
	 * foreground interactive reads.
	 */
	if (qid == PFQ_Q_BG) {
		__u64 dev_id = bpf_ufq_queue_id(q);
		struct pfq_dev_state *st =
			bpf_map_lookup_elem(&pfq_dev_state_map, &dev_id);
		__u64 now_ns = bpf_ktime_get_ns();
		__u64 fg_window_ns = (__u64)cfg.fg_window_ms * 1000000ULL;

		if (bytes >= 65536U)
			return 0;
		if (st && st->last_fg_ns != 0 &&
		    now_ns >= st->last_fg_ns &&
		    (now_ns - st->last_fg_ns) < fg_window_ns)
			return 0;
	}
	ret = bpf_ufq_bio_merge(q, bio, nr_segs, qid);
	if (ret == 1) {
		stats = pfq_get_stats();
		if (stats && qid < PFQ_NR_QUEUES)
			stats->merged[qid]++;
	}
	return ret;
}

SEC(".struct_ops.link")
struct ufq_ops___local pfq_ops = {
	.init		= (void *)pfq_init,
	.exit		= (void *)pfq_exit,
	.insert		= (void *)pfq_insert,
	.dispatch	= (void *)pfq_dispatch,
	.finish		= (void *)pfq_finish,
	.merge		= (void *)pfq_merge,
	.flags		= UFQ_OPS_F_MERGE,
	.name		= "pfq",
};
