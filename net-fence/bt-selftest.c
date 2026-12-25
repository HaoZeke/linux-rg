/* SPDX-License-Identifier: GPL-2.0-only */
/* The Bluetooth allowlist key, protocol constants, and way counter. */
#include <linux/types.h>
#include <stdio.h>
#include <sys/socket.h>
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

static __u32 kernel_dev(unsigned int major, unsigned int minor)
{
	return (major << 20) | minor;
}

int main(void)
{
	const char *text =
		"46 11 259:1 / / rw,relatime - btrfs /dev/mapper/root rw,subvol=@\n";
	__u32 dev = 0;

	if (sizeof(struct bt_bin) != 16) {
		fprintf(stderr, "FAIL: bt_bin key is %zu bytes\n", sizeof(struct bt_bin));
		failures++;
	}
	if (FENCE_AF_BLUETOOTH != AF_BLUETOOTH || FENCE_AF_BLUETOOTH != 31) {
		fprintf(stderr, "FAIL: AF_BLUETOOTH mismatch\n");
		failures++;
	}
	if (FENCE_BTPROTO_L2CAP != 0 || FENCE_BTPROTO_HCI != 1 ||
	    FENCE_BTPROTO_SCO != 2 || FENCE_BTPROTO_RFCOMM != 3) {
		fprintf(stderr, "FAIL: Bluetooth protocol ABI mismatch\n");
		failures++;
	}
	if (WAY_BT_SOCKET != 10 || WAY_BT_SOCKET >= WAY_COUNT) {
		fprintf(stderr, "FAIL: bt way is not a counter\n");
		failures++;
	}
	if (!fence_mountinfo_text(text, 46, &dev)) {
		fprintf(stderr, "FAIL: mount 46 missing\n");
		failures++;
	} else {
		expect_u32(dev, fence_encode_dev(kernel_dev(259, 1)), "btrfs encoded s_dev");
	}
	return failures ? 1 : 0;
}
