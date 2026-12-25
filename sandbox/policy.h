/* SPDX-License-Identifier: GPL-2.0-only */
/* Opcode numbers and the task restriction passed to io_uring_register. */
#ifndef LINUX_RG_SANDBOX_POLICY_H
#define LINUX_RG_SANDBOX_POLICY_H

#include <stdint.h>

/* Linux 7.3.11, include/uapi/linux/io_uring.h. ci/sandbox/uapi-selfcheck
 * compares these with the headers of the tree under test. */
#define SANDBOX_OP_NOP 0
#define SANDBOX_OP_READV 1
#define SANDBOX_OP_WRITEV 2
#define SANDBOX_OP_READ_FIXED 4
#define SANDBOX_OP_WRITE_FIXED 5
#define SANDBOX_OP_READ 22
#define SANDBOX_OP_WRITE 23
#define SANDBOX_OP_MSG_RING 40
#define SANDBOX_OP_FUTEX_WAIT 51
#define SANDBOX_OP_FUTEX_WAKE 52
#define SANDBOX_OP_FUTEX_WAITV 53

#define SANDBOX_REG_RESTRICTIONS 11
#define SANDBOX_RESTRICTION_SQE_OP 1
#define SANDBOX_RESTRICTION_SQE_FLAGS_ALLOWED 2

/* IOSQE bits 0 through 6. sqe_flags in the restriction is one byte. */
#define SANDBOX_SQE_FLAGS 0x7f

struct sandbox_restriction {
	uint16_t opcode;
	union {
		uint8_t register_op;
		uint8_t sqe_op;
		uint8_t sqe_flags;
	};
	uint8_t resv;
	uint32_t resv2[3];
};

struct sandbox_task_restriction {
	uint16_t flags;
	uint16_t nr_res;
	uint32_t resv[3];
	struct sandbox_restriction restrictions[];
};

_Static_assert(sizeof(struct sandbox_restriction) == 16, "restriction");
_Static_assert(sizeof(struct sandbox_task_restriction) == 16, "task restriction");

#endif
