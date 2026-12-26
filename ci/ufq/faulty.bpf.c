// SPDX-License-Identifier: GPL-2.0-only
/*
 * Deliberately faulty UFQ BPF policies for guest watchdog regression tests:
 *   -DFAULTY_MODE_NEVER_DISPATCH: enqueues reads on q0 and writes on q3,
 *       dispatch() always returns 0 (exercises idle watchdog oldest drain).
 *   -DFAULTY_MODE_FAR_VTIME: enqueues reads at vtime=now and writes at
 *       vtime=now+1e15 on q0, dispatch() pops q0 by smallest vtime
 *       (exercises 5s starvation watchdog oldest drain).
 *   -DFAULTY_MODE_HEAD_STARVE: enqueues reads with UFQ_ENQ_HEAD (flags=1)
 *       and writes at tail (flags=0) on q0, dispatch() pops q0
 *       (exercises 5s starvation watchdog across head_list/fifo_list).
 *   -DFAULTY_MODE_FB_STARVE: declines reads to fallback_list (return 0) and
 *       enqueues writes on q0, dispatch() pops q0
 *       (exercises 5s starvation watchdog ahead of fallback_list drain).
 *   -DFAULTY_MODE_QID_STARVE: enqueues reads on q1, high-sector writes on q0,
 *       and low-sector writes on q5, dispatch() only pops q1
 *       (exercises 5s starvation watchdog selecting globally oldest qid).
 */
#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>

char _license[] SEC("license") = "GPL";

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

#define IS_READ(rq) (((rq)->cmd_flags & 0xffU) == 0U)

SEC("struct_ops/faulty_insert")
int BPF_PROG(faulty_insert, struct request *rq, struct blk_mq_hw_ctx *hctx,
	     __u32 flags)
{
	(void)hctx;
	(void)flags;
#ifdef FAULTY_MODE_FAR_VTIME
	__u64 now = bpf_ktime_get_ns();

	if (IS_READ(rq))
		return bpf_ufq_enqueue_vtime(rq, 0, now);
	return bpf_ufq_enqueue_vtime(rq, 0, now + 1000000000000000ULL);
#elif defined(FAULTY_MODE_HEAD_STARVE)
	return bpf_ufq_enqueue(rq, 0, IS_READ(rq) ? 1U : 0U);
#elif defined(FAULTY_MODE_FB_STARVE)
	if (IS_READ(rq))
		return 0;
	return bpf_ufq_enqueue(rq, 0, 0);
#elif defined(FAULTY_MODE_QID_STARVE)
	return bpf_ufq_enqueue(rq,
			       IS_READ(rq) ? 1U :
			       (rq->__sector >= 65536ULL ? 0U : 5U),
			       0);
#else
	if (IS_READ(rq))
		return bpf_ufq_enqueue(rq, 0, 0);
	return bpf_ufq_enqueue(rq, 3, 0);
#endif
}

SEC("struct_ops/faulty_dispatch")
int BPF_PROG(faulty_dispatch, struct blk_mq_hw_ctx *hctx)
{
#if defined(FAULTY_MODE_FAR_VTIME) || defined(FAULTY_MODE_HEAD_STARVE) || \
	defined(FAULTY_MODE_FB_STARVE)
	return bpf_ufq_dispatch(hctx, 0);
#elif defined(FAULTY_MODE_QID_STARVE)
	return bpf_ufq_dispatch(hctx, 1);
#else
	(void)hctx;
	return 0;
#endif
}

SEC("struct_ops/faulty_finish")
void BPF_PROG(faulty_finish, struct request *rq)
{
	(void)rq;
}

SEC(".struct_ops.link")
struct ufq_ops___local faulty_ops = {
	.insert		= (void *)faulty_insert,
	.dispatch	= (void *)faulty_dispatch,
	.finish		= (void *)faulty_finish,
#ifdef FAULTY_MODE_FAR_VTIME
	.name		= "faulty_vtime",
#elif defined(FAULTY_MODE_HEAD_STARVE)
	.name		= "faulty_head",
#elif defined(FAULTY_MODE_FB_STARVE)
	.name		= "faulty_fb",
#elif defined(FAULTY_MODE_QID_STARVE)
	.name		= "faulty_qid",
#else
	.name		= "faulty_stall",
#endif
};
