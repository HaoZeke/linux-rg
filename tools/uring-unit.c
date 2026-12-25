/* SPDX-License-Identifier: GPL-2.0 */
#include <stdio.h>
#include <stddef.h>

#include <linux/io_uring.h>

#include "uring_layout.h"

int main(void)
{
	if (rg_standard_enters(RG_TARGET_MSGS, RG_BATCH_MAX) != 12500) {
		fprintf(stderr, "standard enters %u\n",
			rg_standard_enters(RG_TARGET_MSGS, RG_BATCH_MAX));
		return 1;
	}
	if (RG_IOU_CONTINUE != 0 || RG_IOU_STOP != 1)
		return 1;
	if (IORING_OP_SEND != RG_OP_SEND || IORING_OP_RECV != RG_OP_RECV)
		return 1;
	if (IOSQE_IO_LINK != RG_SQE_IO_LINK)
		return 1;
	if (sizeof(struct io_uring_sqe) != sizeof(struct rg_sqe))
		return 1;
	if (offsetof(struct io_uring_sqe, addr) != offsetof(struct rg_sqe, addr))
		return 1;
	if (offsetof(struct io_uring_sqe, len) != offsetof(struct rg_sqe, len))
		return 1;
	if (offsetof(struct io_uring_sqe, user_data) != offsetof(struct rg_sqe, user_data))
		return 1;
	if (offsetof(struct io_uring_cqe, res) != offsetof(struct rg_cqe, res))
		return 1;
	printf("uring-unit: ok\n");
	return 0;
}
