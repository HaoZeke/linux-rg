/* SPDX-License-Identifier: GPL-2.0-only */
/* The device encoding and the fine-timing command numbers. */
#include <linux/nl80211.h>
#include <linux/types.h>
#include <stdio.h>
#include <sys/sysmacros.h>
#include "fence.h"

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

int main(void)
{
	encode(0, 0);
	encode(8, 1);
	encode(8, 256);
	encode(259, 1);
	encode(4095, 1048575);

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
	if (WAY_FTM_START + 1 != WAY_COUNT) {
		fprintf(stderr, "FAIL: ftm way is not the last counter\n");
		failures++;
	}
	return failures ? 1 : 0;
}
