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
_Static_assert(IORING_REGISTER_RESTRICTIONS == SANDBOX_REG_RESTRICTIONS, "register");
_Static_assert(IORING_RESTRICTION_SQE_OP == SANDBOX_RESTRICTION_SQE_OP, "sqe op");
_Static_assert(IORING_RESTRICTION_SQE_FLAGS_ALLOWED == SANDBOX_RESTRICTION_SQE_FLAGS_ALLOWED,
	       "sqe flags");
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
