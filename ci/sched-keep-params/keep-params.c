/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Call sched_setattr() on this thread with SCHED_FLAG_KEEP_PARAMS and a
 * policy other than the one the thread is running. The thread starts as
 * SCHED_OTHER. The first call asks for SCHED_BATCH. The second asks for
 * SCHED_DEADLINE with a 10 ms runtime and a 100 ms period. Both calls
 * keep the flag. sched_getscheduler() is read after each call.
 *
 * The numbers below are the syscall ABI. This file does not include a
 * kernel tree, so the same binary runs on a kernel that does not have
 * the check.
 */
#define _GNU_SOURCE

#include <errno.h>
#include <inttypes.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef SCHED_BATCH
#define SCHED_BATCH 3
#endif
#ifndef SCHED_DEADLINE
#define SCHED_DEADLINE 6
#endif
#ifndef SCHED_RESET_ON_FORK
#define SCHED_RESET_ON_FORK 0x40000000
#endif

#define SCHED_FLAG_KEEP_PARAMS 0x10u
#define RUNTIME_NS 10000000ull
#define DEADLINE_NS 100000000ull
#define PERIOD_NS 100000000ull

struct keep_attr {
	uint32_t size;
	uint32_t sched_policy;
	uint64_t sched_flags;
	int32_t sched_nice;
	uint32_t sched_priority;
	uint64_t sched_runtime;
	uint64_t sched_deadline;
	uint64_t sched_period;
	uint32_t sched_util_min;
	uint32_t sched_util_max;
};

_Static_assert(sizeof(struct keep_attr) == 56, "sched_attr ABI size");

static void fail(const char *what)
{
	printf("FAIL  %s\n", what);
}

static int read_kind(char *kind, size_t kind_len)
{
	FILE *file;
	char line[4096];
	char *at;
	size_t n;

	file = fopen("/proc/cmdline", "r");
	if (!file)
		return -1;
	if (!fgets(line, sizeof(line), file)) {
		fclose(file);
		return -1;
	}
	fclose(file);
	at = strstr(line, "keepparams.kernel=");
	if (!at)
		return -1;
	at += strlen("keepparams.kernel=");
	n = 0;
	while (at[n] && at[n] != ' ' && at[n] != '\n' && n + 1 < kind_len) {
		kind[n] = at[n];
		n++;
	}
	kind[n] = '\0';
	if (strcmp(kind, "old") != 0 && strcmp(kind, "new") != 0)
		return -1;
	return 0;
}

static int pin_online(int *cpus)
{
	long n;
	long cpu;
	cpu_set_t *set;
	size_t size;
	int rc;

	n = sysconf(_SC_NPROCESSORS_ONLN);
	if (n < 1)
		return -1;
	set = CPU_ALLOC(n);
	if (!set)
		return -1;
	size = CPU_ALLOC_SIZE(n);
	CPU_ZERO_S(size, set);
	for (cpu = 0; cpu < n; cpu++)
		CPU_SET_S((int)cpu, size, set);
	rc = sched_setaffinity(0, size, set);
	CPU_FREE(set);
	if (rc != 0)
		return -1;
	*cpus = (int)n;
	return 0;
}

static int policy_now(void)
{
	int policy;

	policy = sched_getscheduler(0);
	if (policy < 0)
		return -1;
	return policy & ~SCHED_RESET_ON_FORK;
}

static int set_policy(uint32_t policy, uint64_t runtime, uint64_t deadline,
		      uint64_t period, int *err_out, int *pol_out)
{
	struct keep_attr attr;
	int ret;

	memset(&attr, 0, sizeof(attr));
	attr.size = sizeof(attr);
	attr.sched_policy = policy;
	attr.sched_flags = SCHED_FLAG_KEEP_PARAMS;
	attr.sched_runtime = runtime;
	attr.sched_deadline = deadline;
	attr.sched_period = period;
	errno = 0;
	ret = (int)syscall(SYS_sched_setattr, 0, &attr, 0);
	*err_out = ret == 0 ? 0 : errno;
	*pol_out = policy_now();
	return ret;
}

int main(void)
{
	char kind[16];
	int cpus = 0;
	int policy;
	int batch;
	int batch_err = 0;
	int batch_pol = -1;
	int dl;
	int dl_err = 0;
	int dl_pol = -1;
	int failed = 0;

	if (read_kind(kind, sizeof(kind)) != 0) {
		fail("keepparams.kernel is missing");
		return 1;
	}
	if (pin_online(&cpus) != 0) {
		fail("sched_setaffinity");
		return 1;
	}
	policy = policy_now();
	if (policy < 0) {
		fail("sched_getscheduler");
		return 1;
	}
	batch = set_policy(SCHED_BATCH, 0, 0, 0, &batch_err, &batch_pol);
	if (batch_pol < 0) {
		fail("policy after SCHED_BATCH");
		failed++;
	}
	dl = set_policy(SCHED_DEADLINE, RUNTIME_NS, DEADLINE_NS, PERIOD_NS,
			&dl_err, &dl_pol);
	if (dl_pol < 0) {
		fail("policy after SCHED_DEADLINE");
		failed++;
	}
	printf("sched-keep-params: result kernel=%s cpus=%d policy=%d batch=%d batch_errno=%d batch_policy=%d dl=%d dl_errno=%d dl_policy=%d runtime_ns=%" PRIu64 " deadline_ns=%" PRIu64 " period_ns=%" PRIu64 "\n",
	       kind, cpus, policy, batch, batch_err, batch_pol, dl, dl_err,
	       dl_pol, (uint64_t)RUNTIME_NS, (uint64_t)DEADLINE_NS,
	       (uint64_t)PERIOD_NS);
	fflush(stdout);

	if (policy != SCHED_OTHER || cpus < 1)
		failed++;
	if (strcmp(kind, "old") == 0) {
		if (batch != 0 || batch_err != 0 || batch_pol != SCHED_OTHER ||
		    dl != 0 || dl_err != 0 || dl_pol != SCHED_OTHER)
			failed++;
	} else if (batch != -1 || batch_err != EINVAL ||
		   batch_pol != SCHED_OTHER || dl != -1 || dl_err != EINVAL ||
		   dl_pol != SCHED_OTHER)
		failed++;
	return failed ? 1 : 0;
}
