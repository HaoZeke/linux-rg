/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SNAPBPF_WS_H
#define SNAPBPF_WS_H

#include <stddef.h>

/* Text working set. The first line is SNAPBPF1. Each later line is
 * "dev ino offset len path". path is the rest of the line and may contain
 * spaces. "-" is a page whose path was not known.
 */
struct snap_range {
	unsigned long long dev;
	unsigned long long ino;
	unsigned long long offset;
	unsigned int len;
	char path[512];
};

int snap_ranges_read(const char *path, struct snap_range **out, size_t *n);
int snap_ranges_write(const char *path, const struct snap_range *ranges, size_t n);
void snap_ranges_merge(struct snap_range *ranges, size_t *n);

#endif
