/* SPDX-License-Identifier: GPL-2.0-only */
/* What the BPF programs and the user programs of this directory share. */
#ifndef FAULT_H
#define FAULT_H

#define PAGE_BYTES 4096UL
#define IMAGE_PAGES 1024	/* 16 threads with 64 pages each */

struct image_page {
	unsigned char bytes[PAGE_BYTES];
};

struct record {
	unsigned long address;
	unsigned char page[PAGE_BYTES];
};

#endif
