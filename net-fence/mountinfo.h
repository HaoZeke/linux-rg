/* SPDX-License-Identifier: GPL-2.0-only */
/* Column 3 of /proc/self/mountinfo is MAJOR:MINOR of the superblock.
 * glibc makedev() of that pair is new_encode_dev(inode->i_sb->s_dev).
 * On Btrfs, stat.st_dev is an anonymous device and is not this value.
 */
#ifndef LINUX_RG_MOUNTINFO_H
#define LINUX_RG_MOUNTINFO_H

#include <linux/types.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysmacros.h>

/* One mountinfo row. Returns 1 and stores the encoded superblock device
 * when the first column is mnt_id. Later columns, including a mount point
 * with escaped spaces, are not read.
 */
static inline int fence_mountinfo_line(const char *line, unsigned long long mnt_id, __u32 *dev)
{
	unsigned long long id, parent;
	unsigned int major, minor;

	if (!line || sscanf(line, "%llu %llu %u:%u", &id, &parent, &major, &minor) != 4)
		return 0;
	(void)parent;
	if (id != mnt_id)
		return 0;
	*dev = (__u32)makedev(major, minor);
	return 1;
}

/* text is a whole mountinfo file. The first matching mount id wins. */
static inline int fence_mountinfo_text(const char *text, unsigned long long mnt_id, __u32 *dev)
{
	const char *line = text;

	if (!text)
		return 0;
	while (*line) {
		if (fence_mountinfo_line(line, mnt_id, dev))
			return 1;
		line = strchr(line, '\n');
		if (!line)
			return 0;
		line++;
	}
	return 0;
}

#endif
