// SPDX-License-Identifier: GPL-2.0
/*
 * Opens a counter for this process and prints what the kernel says.
 *
 *   perf-open software|hardware [perfmon]
 *
 * With perfmon, root becomes uid 65534 first and keeps only CAP_PERFMON.
 */
#include <errno.h>
#include <linux/capability.h>
#include <linux/perf_event.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>

static int keep_only_perfmon(void)
{
	struct __user_cap_header_struct header = {
		.version = _LINUX_CAPABILITY_VERSION_3,
	};
	struct __user_cap_data_struct data[2] = { 0 };

	data[CAP_TO_INDEX(CAP_PERFMON)].permitted = CAP_TO_MASK(CAP_PERFMON);
	data[CAP_TO_INDEX(CAP_PERFMON)].effective = CAP_TO_MASK(CAP_PERFMON);
	if (prctl(PR_SET_KEEPCAPS, 1, 0, 0, 0) || setgid(65534) || setuid(65534))
		return -1;
	return syscall(SYS_capset, &header, data);
}

int main(int argc, char **argv)
{
	struct perf_event_attr attr = {
		.size = sizeof(attr),
		.exclude_kernel = 1,
		.exclude_hv = 1,
	};
	volatile unsigned int spin;
	uint64_t count;
	int fd;

	if (argc > 1 && !strcmp(argv[1], "software")) {
		attr.type = PERF_TYPE_SOFTWARE;
		attr.config = PERF_COUNT_SW_TASK_CLOCK;
	} else if (argc > 1 && !strcmp(argv[1], "hardware")) {
		attr.type = PERF_TYPE_HARDWARE;
		attr.config = PERF_COUNT_HW_CPU_CYCLES;
	} else {
		fprintf(stderr, "usage: perf-open software|hardware [perfmon]\n");
		return 2;
	}
	if (argc > 2 && keep_only_perfmon()) {
		perror("CAP_PERFMON");
		return 2;
	}

	fd = syscall(SYS_perf_event_open, &attr, 0, -1, -1, 0);
	if (fd < 0) {
		printf("perf_event_open: %s\n", strerror(errno));
		return 1;
	}
	for (spin = 0; spin < 1000000; spin++)
		;
	if (read(fd, &count, sizeof(count)) != sizeof(count)) {
		perror("read");
		return 1;
	}
	printf("perf_event_open: opened, count %llu\n", (unsigned long long)count);
	return 0;
}
