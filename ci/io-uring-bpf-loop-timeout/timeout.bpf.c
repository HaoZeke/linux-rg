// SPDX-License-Identifier: GPL-2.0
/* One loop_step. No submission queue entry is written, so no completion
 * is pending. On a kernel whose iou_loop_params has timeout_ns, the first
 * step arms an absolute deadline and the next step records wait_res.
 * On a kernel without that field the first step only asks for a completion
 * index that will not arrive, and the kernel keeps sleeping.
 */
#include <vmlinux.h>
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include "timeout.h"

char _license[] SEC("license") = "GPL";

struct {
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__uint(max_entries, 1);
	__type(key, __u32);
	__type(value, struct rg_timeout_sample);
} sample SEC(".maps");

/* 0 is IOU_LOOP_CONTINUE. 1 is IOU_LOOP_STOP. */
SEC("struct_ops/loop_step")
int BPF_PROG(rg_loop_step, struct iou_ctx *loop, struct iou_loop_params *lp)
{
	struct rg_timeout_sample *s;
	__u32 key = 0;
#ifdef RG_LOOP_TIMEOUT
	__u64 now;
	__s32 wr;
#endif

	(void)loop;
#ifdef RG_LOOP_TIMEOUT
	now = bpf_ktime_get_ns();
	wr = lp->wait_res;
#endif
	s = bpf_map_lookup_elem(&sample, &key);
	if (!s)
		return 1;
	s->steps += 1;
	if (s->steps > 1) {
#ifdef RG_LOOP_TIMEOUT
		s->wait_res = wr;
		s->bpf_elapsed_ns = now - s->armed_ns;
		if (wr == -RG_ETIME)
			s->etime = 1;
#endif
		return 1;
	}
	lp->cq_wait_idx = 1;
#ifdef RG_LOOP_TIMEOUT
	lp->timeout_ns = now + RG_TIMEOUT_NS;
	s->armed_ns = now;
	s->timeout_ns = lp->timeout_ns;
	s->delta_ns = RG_TIMEOUT_NS;
	s->armed = 1;
#endif
	return 0;
}

SEC(".struct_ops.link")
struct io_uring_bpf_ops rg_timeout = {
	.loop_step = (void *)rg_loop_step,
};
