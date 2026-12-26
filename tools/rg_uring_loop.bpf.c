// SPDX-License-Identifier: GPL-2.0
/* io_uring_bpf_ops loop. One io_uring_enter runs this until the map says
 * the message target is done. Each step submits a batch of linked
 * socketpair send/recv pairs and waits for that batch's last CQE.
 * bpf_io_uring_submit_sqes is sleepable, so the program is struct_ops.s.
 */
#include <vmlinux.h>
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include "uring_layout.h"

char _license[] SEC("license") = "GPL";

extern int bpf_io_uring_submit_sqes(struct iou_ctx *loop_ctx, __u32 nr) __ksym;
extern __u8 *bpf_io_uring_get_region(struct iou_ctx *loop_ctx, __u32 region_id,
				     const size_t rdwr_buf_size) __ksym;

struct {
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__uint(max_entries, 1);
	__type(key, __u32);
	__type(value, struct rg_loop_cfg);
} rg_loop SEC(".maps");

static struct rg_loop_cfg *rg_cfg(void)
{
	__u32 key = 0;

	return bpf_map_lookup_elem(&rg_loop, &key);
}

static void rg_fill_sqe(struct rg_sqe *sqe, __u8 op, __u8 flags, __s32 fd,
			__u64 addr, __u32 len, __u64 user_data)
{
	sqe->opcode = op;
	sqe->flags = flags;
	sqe->ioprio = 0;
	sqe->fd = fd;
	sqe->off = 0;
	sqe->addr = addr;
	sqe->len = len;
	sqe->msg_flags = RG_MSG_NOSIGNAL;
	sqe->user_data = user_data;
}

static int rg_fill_batch(struct rg_sqe *sqes, __u32 tail, __u32 nmsg,
			 struct rg_loop_cfg *cfg)
{
	__u32 i, base, slot;
	__u64 b0, b1;

	if (nmsg > RG_BATCH_MAX)
		return -1;
	for (i = 0; i < RG_BATCH_MAX; i++) {
		if (i >= nmsg)
			break;
		base = tail + i * RG_OPS_PER_MSG;
		b0 = cfg->bufs + (__u64)i * 2 * cfg->len;
		b1 = b0 + cfg->len;
		slot = base & (RG_SQ_ENTRIES - 1);
		rg_fill_sqe(&sqes[slot], RG_OP_SEND, RG_SQE_IO_LINK, cfg->fd0,
			    b0, cfg->len, cfg->done + i);
		slot = (base + 1) & (RG_SQ_ENTRIES - 1);
		rg_fill_sqe(&sqes[slot], RG_OP_RECV, RG_SQE_IO_LINK, cfg->fd1,
			    b0, cfg->len, cfg->done + i);
		slot = (base + 2) & (RG_SQ_ENTRIES - 1);
		rg_fill_sqe(&sqes[slot], RG_OP_SEND, RG_SQE_IO_LINK, cfg->fd1,
			    b1, cfg->len, cfg->done + i);
		slot = (base + 3) & (RG_SQ_ENTRIES - 1);
		rg_fill_sqe(&sqes[slot], RG_OP_RECV, 0, cfg->fd0, b1, cfg->len,
			    cfg->done + i);
	}
	return 0;
}

SEC("struct_ops.s/loop_step")
int BPF_PROG(rg_loop_step, struct iou_ctx *loop, struct iou_loop_params *lp)
{
	struct rg_loop_cfg *cfg, local;
	struct rg_rings *rings;
	struct rg_sqe *sqes;
	__u8 *raw;
	__u32 nmsg, nsqes, sq_tail, cq_tail, last;
	__s32 res, submitted;

	cfg = rg_cfg();
	if (!cfg)
		return RG_IOU_STOP;
	local = *cfg;
	if (local.err)
		return RG_IOU_STOP;
	if (local.done >= local.target)
		return RG_IOU_STOP;

	if (local.inflight) {
		raw = bpf_io_uring_get_region(loop, RG_IOU_REGION_CQ, RG_RING_VIEW);
		if (!raw)
			return RG_IOU_STOP;
		rings = (struct rg_rings *)raw;
		cq_tail = rings->cq_tail;
		if (cq_tail < local.cq_goal) {
			lp->cq_wait_idx = local.cq_goal;
			return RG_IOU_CONTINUE;
		}
		last = (local.cq_goal - 1) & (RG_SQ_ENTRIES - 1);
		res = rings->cqes[last].res;
		rings->cq_head = rings->cq_tail;
		cfg = rg_cfg();
		if (!cfg)
			return RG_IOU_STOP;
		if (res != (__s32)local.len) {
			cfg->err = res < 0 ? res : -22;
			cfg->last_ret = res;
			return RG_IOU_STOP;
		}
		cfg->done = local.done + local.inflight;
		cfg->inflight = 0;
		local.done = cfg->done;
		local.inflight = 0;
		if (local.done >= local.target)
			return RG_IOU_STOP;
	}

	nmsg = local.batch;
	if (!nmsg || nmsg > RG_BATCH_MAX)
		nmsg = 1;
	if (local.done + nmsg > local.target)
		nmsg = local.target - local.done;
	if (!nmsg)
		return RG_IOU_STOP;
	nsqes = nmsg * RG_OPS_PER_MSG;

	raw = bpf_io_uring_get_region(loop, RG_IOU_REGION_CQ, RG_RING_VIEW);
	if (!raw)
		return RG_IOU_STOP;
	rings = (struct rg_rings *)raw;
	sq_tail = rings->sq_tail;
	cq_tail = rings->cq_tail;

	raw = bpf_io_uring_get_region(loop, RG_IOU_REGION_SQ, RG_SQ_VIEW);
	if (!raw)
		return RG_IOU_STOP;
	sqes = (struct rg_sqe *)raw;
	cfg = rg_cfg();
	if (!cfg)
		return RG_IOU_STOP;
	if (rg_fill_batch(sqes, sq_tail, nmsg, cfg))
		return RG_IOU_STOP;

	raw = bpf_io_uring_get_region(loop, RG_IOU_REGION_CQ, RG_RING_VIEW);
	if (!raw)
		return RG_IOU_STOP;
	rings = (struct rg_rings *)raw;
	rings->sq_tail = sq_tail + nsqes;

	submitted = bpf_io_uring_submit_sqes(loop, nsqes);
	cfg = rg_cfg();
	if (!cfg)
		return RG_IOU_STOP;
	cfg->submits += 1;
	cfg->last_ret = submitted;
	if (submitted != (__s32)nsqes) {
		cfg->err = submitted < 0 ? submitted : -22;
		return RG_IOU_STOP;
	}
	cfg->inflight = nmsg;
	cfg->cq_goal = cq_tail + nsqes;
	lp->cq_wait_idx = cq_tail + nsqes;
	return RG_IOU_CONTINUE;
}

SEC(".struct_ops.link")
struct io_uring_bpf_ops rg_uring_loop = {
	.loop_step = (void *)rg_loop_step,
};
