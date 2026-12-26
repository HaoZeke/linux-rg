// SPDX-License-Identifier: GPL-2.0-only
/* Checks the decisions in policy.h. The BPF program uses the same functions. */
#include <limits.h>
#include <stdio.h>
#include "policy.h"

#define SECOND 1000000000ULL

static int failed;

static void check(int ok, const char *what)
{
	if (ok)
		return;
	printf("FAIL  %s\n", what);
	failed++;
}

int main(void)
{
	const unsigned long long idle = 30 * SECOND, stale = 5 * SECOND;
	unsigned long long now = 1000 * SECOND, usage, limit = 8192, high;
	struct role_state role = { .active_ns = now - 31 * SECOND, .sampled_ns = now };
	unsigned int delay, last = 0;

	check(policy_withdraw(now, &role, idle, stale), "an idle role keeps memory.low");
	role.active_ns = now - 29 * SECOND;
	check(!policy_withdraw(now, &role, idle, stale), "a role in use loses memory.low");
	/* Another CPU can set a time after this one took its own. */
	role.active_ns = now + 1;
	check(!policy_withdraw(now, &role, idle, stale), "a time in the future counts as idle");
	role.active_ns = now - 31 * SECOND;
	role.sampled_ns = now + 1;
	check(policy_withdraw(now, &role, idle, stale), "a sample in the future counts as stale");
	role.sampled_ns = now - 6 * SECOND;
	check(!policy_withdraw(now, &role, idle, stale), "a loader that hangs is trusted");
	role.sampled_ns = 0;
	check(!policy_withdraw(now, &role, idle, stale), "a role without a sample is idle");
	role.sampled_ns = now;
	role.held = 1;
	check(!policy_withdraw(now, &role, idle, stale), "a held role loses memory.low");
	role.held = 0;
	check(policy_withdraw(now, &role, idle, stale), "a role that is let go keeps memory.low");

	high = policy_mark(limit, 85);
	check(high == 6963, "85 percent of 8192 pages");
	check(policy_mark(1ULL << 40, 99) < 1ULL << 40, "the mark of a huge limit overflows");
	for (usage = 0; usage <= limit + 64; usage++) {
		delay = policy_delay_ms(usage, limit, high);
		check(delay >= last, "more usage gives less delay");
		check(delay <= POLICY_MAX_DELAY_MS, "the delay is above its maximum");
		check(!delay || usage > high, "a delay below the high mark");
		last = delay;
	}
	check(last == POLICY_MAX_DELAY_MS, "no full delay at the limit");
	check(!policy_delay_ms(high + (limit - high) / 2, limit, high),
	      "a delay in the first half");
	check(policy_delay_ms(high + (limit - high) / 2 + 1, limit, high) == 1,
	      "no delay after the first half");
	check(!policy_delay_ms(ULLONG_MAX, 0, 0), "a delay without a limit");
	check(policy_delay_ms(1, 1, 0) == POLICY_MAX_DELAY_MS, "a limit of one page");

	printf("memcg policy selftest: %s\n", failed ? "fail" : "pass");
	return failed != 0;
}
