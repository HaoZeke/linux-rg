// SPDX-License-Identifier: GPL-2.0-only
/* Unit tests for agent-taint header helpers and struct layouts. */
#include <linux/types.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/sysmacros.h>
#include "agent-taint.h"
#include "mountinfo.h"

static void check(int ok, const char *what)
{
	if (!ok) {
		fprintf(stderr, "FAIL: %s\n", what);
		exit(1);
	}
}

int main(void)
{
	const char *mountinfo =
		"22 1 0:21 / /sys rw,nosuid,nodev,noexec - sysfs sysfs rw\n"
		"30 1 259:2 /@ / rw,relatime - btrfs /dev/nvme0n1p2 rw,subvol=/@\n"
		"45 30 0:38 / /tmp rw,nosuid,nodev - tmpfs tmpfs rw\n";
	__u32 dev = 0;

	/* Verify struct sizes and alignment shared between BPF and userspace. */
	check(sizeof(struct agent_taint_inode_key) == 16, "inode_key size");
	check(sizeof(struct agent_taint_state) == 24, "taint_state size");
	check(sizeof(struct agent_taint_event) == 80, "taint_event size");
	check(offsetof(struct agent_taint_event, comm) == 64, "event comm offset");

	/* Verify kernel s_dev -> new_encode_dev() matches glibc makedev(). */
	check(agent_taint_encode_dev((0U << 20) | 38U) == (__u32)makedev(0, 38),
	      "encode tmpfs dev 0:38");
	check(agent_taint_encode_dev((259U << 20) | 2U) == (__u32)makedev(259, 2),
	      "encode nvme dev 259:2");
	check(agent_taint_encode_dev((8U << 20) | 300U) == (__u32)makedev(8, 300),
	      "encode high minor dev 8:300");

	/* Verify mountinfo lookup extracts superblock MAJOR:MINOR. */
	check(fence_mountinfo_text(mountinfo, 30, &dev) == 1, "mountinfo btrfs hit");
	check(dev == (__u32)makedev(259, 2), "mountinfo btrfs dev 259:2");
	check(fence_mountinfo_text(mountinfo, 45, &dev) == 1, "mountinfo tmpfs hit");
	check(dev == (__u32)makedev(0, 38), "mountinfo tmpfs dev 0:38");
	check(fence_mountinfo_text(mountinfo, 999, &dev) == 0, "mountinfo miss");

	puts("agent-taint unit checks: ok");
	return 0;
}
