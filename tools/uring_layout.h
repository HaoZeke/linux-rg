/* SPDX-License-Identifier: GPL-2.0 */
/* Layout the BPF loop and the userspace benchmark both write.
 * The numbers are Linux 7.4's io_uring ABI. The unit test checks them
 * against the host uapi header. The benchmark also checks the offsets
 * the kernel publishes in io_uring_params before it installs the loop.
 */
#ifndef RG_URING_LAYOUT_H
#define RG_URING_LAYOUT_H

#ifdef __BPF__
/* Fixed-width types come from vmlinux.h. */
#else
#include <linux/types.h>
#endif

#define RG_SQ_ENTRIES 64
#define RG_BATCH_MAX 8
#define RG_OPS_PER_MSG 4
#define RG_MSG_LEN 64
#define RG_TARGET_MSGS 100000

#define RG_OP_SEND 26
#define RG_OP_RECV 27
#define RG_SQE_IO_LINK 4
#define RG_MSG_NOSIGNAL 0x4000

#define RG_IOU_CONTINUE 0
#define RG_IOU_STOP 1
#define RG_IOU_REGION_CQ 1
#define RG_IOU_REGION_SQ 2

/* Bytes of the CQ region the program maps. cqes[] starts at byte 64. */
#define RG_RING_VIEW 1088
#define RG_SQ_VIEW 4096

struct rg_sqe {
	__u8 opcode;
	__u8 flags;
	__u16 ioprio;
	__s32 fd;
	__u64 off;
	__u64 addr;
	__u32 len;
	__u32 msg_flags;
	__u64 user_data;
	__u8 rest[24];
};

struct rg_cqe {
	__u64 user_data;
	__s32 res;
	__u32 flags;
};

/* First 64 bytes are the published ring header. Pad covers sq_dropped
 * through cq_overflow, which this program does not write. cqes[] is
 * cacheline-aligned at byte 64 on x86_64. The benchmark refuses to run
 * if io_uring_params says otherwise.
 */
struct rg_rings {
	__u32 sq_head;
	__u32 sq_tail;
	__u32 cq_head;
	__u32 cq_tail;
	__u32 sq_mask;
	__u32 cq_mask;
	__u32 sq_entries;
	__u32 cq_entries;
	__u32 pad[8];
	struct rg_cqe cqes[RG_SQ_ENTRIES];
};

struct rg_loop_cfg {
	__u64 bufs;
	__u32 target;
	__u32 batch;
	__s32 fd0;
	__s32 fd1;
	__u32 len;
	__u32 done;
	__u32 inflight;
	__u32 submits;
	__s32 last_ret;
	__s32 err;
	__u32 cq_goal;
	__u32 unused;
};

static inline unsigned rg_standard_enters(unsigned msgs, unsigned batch)
{
	if (!batch)
		return 0;
	return (msgs + batch - 1) / batch;
}

#ifdef __cplusplus
#else
_Static_assert(sizeof(struct rg_sqe) == 64, "sqe is one slot");
_Static_assert(sizeof(struct rg_cqe) == 16, "cqe");
_Static_assert(sizeof(struct rg_rings) == RG_RING_VIEW, "ring view");
#endif

#endif
