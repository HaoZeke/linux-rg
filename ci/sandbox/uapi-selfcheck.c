// SPDX-License-Identifier: GPL-2.0-only
/* The policy numbers are the io_uring numbers of this kernel tree. */
#include <linux/io_uring.h>
#include <stddef.h>
#include "policy.h"

_Static_assert(IORING_OP_NOP == SANDBOX_OP_NOP, "nop");
_Static_assert(IORING_OP_READV == SANDBOX_OP_READV, "readv");
_Static_assert(IORING_OP_WRITEV == SANDBOX_OP_WRITEV, "writev");
_Static_assert(IORING_OP_READ_FIXED == SANDBOX_OP_READ_FIXED, "read fixed");
_Static_assert(IORING_OP_WRITE_FIXED == SANDBOX_OP_WRITE_FIXED, "write fixed");
_Static_assert(IORING_OP_READ == SANDBOX_OP_READ, "read");
_Static_assert(IORING_OP_WRITE == SANDBOX_OP_WRITE, "write");
_Static_assert(IORING_OP_MSG_RING == SANDBOX_OP_MSG_RING, "msg ring");
_Static_assert(IORING_OP_FUTEX_WAIT == SANDBOX_OP_FUTEX_WAIT, "futex wait");
_Static_assert(IORING_OP_FUTEX_WAKE == SANDBOX_OP_FUTEX_WAKE, "futex wake");
_Static_assert(IORING_OP_FUTEX_WAITV == SANDBOX_OP_FUTEX_WAITV, "futex waitv");
_Static_assert(IORING_REGISTER_BUFFERS == SANDBOX_REG_BUFFERS, "buffers");
_Static_assert(IORING_UNREGISTER_BUFFERS == SANDBOX_REG_UNREG_BUFFERS, "unreg buffers");
_Static_assert(IORING_REGISTER_FILES == SANDBOX_REG_FILES, "files");
_Static_assert(IORING_UNREGISTER_FILES == SANDBOX_REG_UNREG_FILES, "unreg files");
_Static_assert(IORING_REGISTER_FILES_UPDATE == SANDBOX_REG_FILES_UPDATE, "files update");
_Static_assert(IORING_REGISTER_PROBE == SANDBOX_REG_PROBE, "probe");
_Static_assert(IORING_REGISTER_PERSONALITY == SANDBOX_REG_PERSONALITY, "personality");
_Static_assert(IORING_REGISTER_RESTRICTIONS == SANDBOX_REG_RESTRICTIONS, "register");
_Static_assert(IORING_REGISTER_ENABLE_RINGS == SANDBOX_REG_ENABLE_RINGS, "enable");
_Static_assert(IORING_REGISTER_FILES2 == SANDBOX_REG_FILES2, "files2");
_Static_assert(IORING_REGISTER_FILES_UPDATE2 == SANDBOX_REG_FILES_UPDATE2, "files update2");
_Static_assert(IORING_REGISTER_BUFFERS2 == SANDBOX_REG_BUFFERS2, "buffers2");
_Static_assert(IORING_REGISTER_BUFFERS_UPDATE == SANDBOX_REG_BUFFERS_UPDATE, "buffers update");
_Static_assert(IORING_REGISTER_PBUF_RING == SANDBOX_REG_PBUF_RING, "pbuf");
_Static_assert(IORING_UNREGISTER_PBUF_RING == SANDBOX_REG_UNREG_PBUF_RING, "unreg pbuf");
_Static_assert(IORING_REGISTER_FILE_ALLOC_RANGE == SANDBOX_REG_FILE_ALLOC_RANGE, "file range");
_Static_assert(IORING_REGISTER_PBUF_STATUS == SANDBOX_REG_PBUF_STATUS, "pbuf status");
_Static_assert(IORING_REGISTER_SEND_MSG_RING == SANDBOX_REG_SEND_MSG_RING, "send msg ring");
_Static_assert(IORING_RESTRICTION_REGISTER_OP == SANDBOX_RESTRICTION_REGISTER_OP, "register op");
_Static_assert(IORING_RESTRICTION_SQE_OP == SANDBOX_RESTRICTION_SQE_OP, "sqe op");
_Static_assert(IORING_RESTRICTION_SQE_FLAGS_ALLOWED == SANDBOX_RESTRICTION_SQE_FLAGS_ALLOWED,
	       "sqe flags");
_Static_assert(IORING_SETUP_R_DISABLED == SANDBOX_SETUP_R_DISABLED, "r disabled");
_Static_assert(sizeof(struct io_uring_restriction) == sizeof(struct sandbox_restriction),
	       "restriction size");
_Static_assert(sizeof(struct io_uring_task_restriction) == sizeof(struct sandbox_task_restriction),
	       "task restriction size");
_Static_assert(offsetof(struct io_uring_task_restriction, restrictions) ==
		       offsetof(struct sandbox_task_restriction, restrictions),
	       "restrictions");
_Static_assert(IOSQE_CQE_SKIP_SUCCESS == (1U << 6), "last sqe flag");
_Static_assert((IOSQE_FIXED_FILE | IOSQE_IO_DRAIN | IOSQE_IO_LINK | IOSQE_IO_HARDLINK |
		IOSQE_ASYNC | IOSQE_BUFFER_SELECT | IOSQE_CQE_SKIP_SUCCESS) == SANDBOX_SQE_FLAGS,
	       "sqe flag mask");

int main(void)
{
	return 0;
}
