/* SPDX-License-Identifier: GPL-2.0-only */
/* The device encoding and the fine-timing command numbers. */
#include <linux/nl80211.h>
#include <linux/types.h>
#include <stdio.h>
#include <sys/sysmacros.h>
#include "fence.h"
#include "mountinfo.h"

static int failures;

static void expect_u32(__u32 got, unsigned long long want, const char *name)
{
	if (got == want)
		return;
	fprintf(stderr, "FAIL: %s got %u want %llu\n", name, got, want);
	failures++;
}

/* Kernel dev_t: 12-bit major, 20-bit minor. Not glibc makedev(). */
static __u32 kernel_dev(unsigned int major, unsigned int minor)
{
	return (major << 20) | minor;
}

static void encode(unsigned int major, unsigned int minor)
{
	char name[64];

	snprintf(name, sizeof(name), "major %u minor %u", major, minor);
	expect_u32(fence_encode_dev(kernel_dev(major, minor)), makedev(major, minor), name);
}

/* A Btrfs subvolume's stat device is anonymous. Column 3 of the matching
 * mount id is the superblock, which is what the BPF program encodes.
 */
static void mountinfo(void)
{
	const char *text =
		"12 11 0:46 / /run rw - tmpfs tmpfs rw\n"
		"46 11 259:1 / /home/my\\040dir rw,relatime - btrfs /dev/mapper/root rw,subvol=@\n"
		"47 46 259:1 / /home rw - btrfs /dev/mapper/root rw,subvol=@home\n";
	__u32 dev = 0;

	if (!fence_mountinfo_text(text, 46, &dev)) {
		fprintf(stderr, "FAIL: mount 46 missing\n");
		failures++;
	} else {
		expect_u32(dev, makedev(259, 1), "btrfs superblock");
		expect_u32(dev, fence_encode_dev(kernel_dev(259, 1)), "btrfs encoded s_dev");
		if (dev == (__u32)makedev(0, 46)) {
			fprintf(stderr, "FAIL: mountinfo returned the anonymous device\n");
			failures++;
		}
	}
	dev = 0;
	if (!fence_mountinfo_text(text, 12, &dev)) {
		fprintf(stderr, "FAIL: mount 12 missing\n");
		failures++;
	} else {
		expect_u32(dev, makedev(0, 46), "tmpfs row");
	}
	dev = 0;
	if (!fence_mountinfo_text(text, 47, &dev)) {
		fprintf(stderr, "FAIL: mount 47 missing\n");
		failures++;
	} else {
		expect_u32(dev, makedev(259, 1), "second subvolume");
	}
	if (fence_mountinfo_text(text, 99, &dev)) {
		fprintf(stderr, "FAIL: unknown mount id matched\n");
		failures++;
	}
	if (!fence_mountinfo_line("7 1 8:256 / / rw - ext4 /dev/sda rw\n", 7, &dev)) {
		fprintf(stderr, "FAIL: wide minor missing\n");
		failures++;
	} else {
		expect_u32(dev, fence_encode_dev(kernel_dev(8, 256)), "wide minor");
	}
	if (fence_mountinfo_line("7 1 8:256 / / rw - ext4 /dev/sda rw\n", 1, &dev)) {
		fprintf(stderr, "FAIL: parent id was treated as the mount id\n");
		failures++;
	}
}

int main(void)
{
	encode(0, 0);
	encode(8, 1);
	encode(8, 256);
	encode(259, 1);
	encode(4095, 1048575);
	mountinfo();

	if (sizeof(struct ftm_bin) != 16) {
		fprintf(stderr, "FAIL: ftm key is %zu bytes\n", sizeof(struct ftm_bin));
		failures++;
	}
	if (FENCE_NL80211_GET_FTM_RESPONDER_STATS != NL80211_CMD_GET_FTM_RESPONDER_STATS ||
	    FENCE_NL80211_PMSR_START != NL80211_CMD_PEER_MEASUREMENT_START) {
		fprintf(stderr, "FAIL: command numbers\n");
		failures++;
	}
	if (FENCE_NL80211_GET_FTM_RESPONDER_STATS != 130 || FENCE_NL80211_PMSR_START != 131) {
		fprintf(stderr, "FAIL: command abi\n");
		failures++;
	}
	if (WAY_FTM_START != 9 || WAY_BT_SOCKET != 10 ||
	    WAY_NETLINK_UEVENT != 11 || WAY_NETLINK_NEIGH != 12 ||
	    WAY_COUNT != 13) {
		fprintf(stderr, "FAIL: fence counters moved\n");
		failures++;
	}
	return failures ? 1 : 0;
}
