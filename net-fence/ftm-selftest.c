/* SPDX-License-Identifier: GPL-2.0-only */
/* The supplicant allowlist and the fine-timing command number. */
#include <linux/types.h>
#include <stdio.h>
#include <string.h>
#include "supplicant.h"

static int failures;

static void expect(int got, int want, const char *name)
{
	if (got == want)
		return;
	fprintf(stderr, "FAIL: %s got %d want %d\n", name, got, want);
	failures++;
}

static void set_comm(char *comm, const char *name)
{
	memset(comm, 0, FENCE_COMM);
	memcpy(comm, name, strlen(name));
}

int main(void)
{
	char comm[FENCE_COMM];

	set_comm(comm, "wpa_supplicant");
	expect(fence_is_supplicant(comm), 1, "wpa_supplicant");
	set_comm(comm, "iwd");
	expect(fence_is_supplicant(comm), 1, "iwd");
	set_comm(comm, "iw");
	expect(fence_is_supplicant(comm), 0, "iw");
	set_comm(comm, "iwd2");
	expect(fence_is_supplicant(comm), 0, "iwd2");
	set_comm(comm, "wpa_supplicant2");
	expect(fence_is_supplicant(comm), 0, "wpa_supplicant2");
	set_comm(comm, "WPA_supplicant");
	expect(fence_is_supplicant(comm), 0, "uppercase");
	set_comm(comm, "wpa_supplican");
	expect(fence_is_supplicant(comm), 0, "short");
	set_comm(comm, "");
	expect(fence_is_supplicant(comm), 0, "empty");

	memset(comm, 'A', sizeof(comm));
	memcpy(comm, "iwd", 3);
	expect(fence_is_supplicant(comm), 0, "iwd without NUL");
	memset(comm, 'A', sizeof(comm));
	memcpy(comm, "wpa_supplicant", 14);
	expect(fence_is_supplicant(comm), 0, "wpa_supplicant without NUL");

	if (FENCE_NL80211_PMSR_START != 131) {
		fprintf(stderr, "FAIL: command number %d\n", FENCE_NL80211_PMSR_START);
		failures++;
	}
	if (WAY_FTM_START + 1 != WAY_COUNT) {
		fprintf(stderr, "FAIL: ftm way is not the last counter\n");
		failures++;
	}
	if (strlen("wpa_supplicant") != 14 || strlen("iwd") != 3) {
		fprintf(stderr, "FAIL: supplicant name length\n");
		failures++;
	}
	return failures ? 1 : 0;
}
