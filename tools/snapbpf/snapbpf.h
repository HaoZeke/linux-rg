/* SPDX-License-Identifier: GPL-2.0-only */
/* One page the traced command pulled into the cache. dev is the kernel
 * dev_t of the superblock, zero-extended. offset and len are bytes.
 */
#ifndef SNAPBPF_H
#define SNAPBPF_H

struct snap_key {
	__u64 dev;
	__u64 ino;
	__u64 offset;
};

struct snap_val {
	__u32 len;
	__u32 hits;
};

#endif
