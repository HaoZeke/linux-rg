/* SPDX-License-Identifier: GPL-2.0 */
/* Shared by the BPF loop_step and the guest probe.
 * RG_TIMEOUT_NS is how far ahead of bpf_ktime_get_ns() the patched
 * program places timeout_ns. RG_ALARM_SEC is the signal that ends the
 * wait on a kernel that does not implement that field. RG_ETIME is the
 * positive errno the kernel stores, negated, in wait_res.
 */
#ifndef RG_IO_URING_TIMEOUT_H
#define RG_IO_URING_TIMEOUT_H

#define RG_TIMEOUT_NS 100000000ULL
#define RG_ALARM_SEC 3
#define RG_ETIME 62

#ifdef __BPF__
/* Fixed-width types come from vmlinux.h. */
#else
#include <linux/types.h>
#endif

struct rg_timeout_sample {
	__u32 steps;
	__s32 wait_res;
	__u32 etime;
	__u32 armed;
	__u64 armed_ns;
	__u64 bpf_elapsed_ns;
	__u64 delta_ns;
	__u64 timeout_ns;
};

#endif
