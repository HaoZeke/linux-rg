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

/* io_uring_register opcodes. The same number is the register_op in a
 * restriction and the opcode of the syscall. */
#define SANDBOX_REG_BUFFERS 0
#define SANDBOX_REG_UNREG_BUFFERS 1
#define SANDBOX_REG_FILES 2
#define SANDBOX_REG_UNREG_FILES 3
#define SANDBOX_REG_FILES_UPDATE 6
#define SANDBOX_REG_PROBE 8
#define SANDBOX_REG_PERSONALITY 9
#define SANDBOX_REG_RESTRICTIONS 11
#define SANDBOX_REG_ENABLE_RINGS 12
#define SANDBOX_REG_FILES2 13
#define SANDBOX_REG_FILES_UPDATE2 14
#define SANDBOX_REG_BUFFERS2 15
#define SANDBOX_REG_BUFFERS_UPDATE 16
#define SANDBOX_REG_PBUF_RING 22
#define SANDBOX_REG_UNREG_PBUF_RING 23
#define SANDBOX_REG_FILE_ALLOC_RANGE 25
#define SANDBOX_REG_PBUF_STATUS 26
#define SANDBOX_REG_SEND_MSG_RING 31

#define SANDBOX_RESTRICTION_REGISTER_OP 0
#define SANDBOX_RESTRICTION_SQE_OP 1
#define SANDBOX_RESTRICTION_SQE_FLAGS_ALLOWED 2

/* IORING_SETUP_R_DISABLED. A ring created this way still inherits the task list. */
#define SANDBOX_SETUP_R_DISABLED (1U << 6)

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
