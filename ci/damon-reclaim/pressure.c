/* Cold anonymous memory plus a small active set.
 * stdout is eight measured lines and nothing else:
 *   ARM.nr_reclaim_tried_regions=N
 *   ARM.bytes_reclaim_tried_regions=N
 *   ARM.nr_reclaimed_regions=N
 *   ARM.bytes_reclaimed_regions=N
 *   ARM.major_faults=N
 *   ARM.active_p95_ns=N
 *   ARM.active_p99_ns=N
 *   ARM.rss_reclaimed_bytes=N
 * rss_reclaimed_bytes is VmRSS before the hold minus VmRSS after it.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>

enum { MAX_SAMPLES = 8192 };

static volatile unsigned long sink;

static void die(const char *what)
{
	fprintf(stderr, "pressure: %s\n", what);
	exit(1);
}

static unsigned long long nsec_between(const struct timespec *a,
		const struct timespec *b)
{
	time_t sec = b->tv_sec - a->tv_sec;
	long nsec = b->tv_nsec - a->tv_nsec;

	if (nsec < 0) {
		sec--;
		nsec += 1000000000L;
	}
	if (sec < 0)
		return 0;
	return (unsigned long long)sec * 1000000000ull + (unsigned long long)nsec;
}

static int cmp_u64(const void *a, const void *b)
{
	unsigned long long x = *(const unsigned long long *)a;
	unsigned long long y = *(const unsigned long long *)b;

	if (x < y)
		return -1;
	if (x > y)
		return 1;
	return 0;
}

static unsigned long long percentile(unsigned long long *v, size_t n,
		unsigned pct)
{
	size_t rank;

	if (n == 0)
		return 0;
	rank = (pct * n + 99) / 100;
	if (rank == 0)
		rank = 1;
	if (rank > n)
		rank = n;
	return v[rank - 1];
}

static void touch_range(unsigned char *base, size_t bytes, int dirty, long page)
{
	size_t i;
	size_t pages = bytes / (size_t)page;

	for (i = 0; i < pages; i++) {
		unsigned char *p = base + i * (size_t)page;
		unsigned char v = *p;

		sink += v;
		if (dirty)
			*p = (unsigned char)(v + 1);
	}
}

static long long vm_rss_kb(void)
{
	FILE *f = fopen("/proc/self/status", "r");
	char line[256];
	long long kb = -1;

	if (!f)
		die("cannot read VmRSS");
	while (fgets(line, sizeof line, f)) {
		if (sscanf(line, "VmRSS: %lld", &kb) == 1)
			break;
	}
	fclose(f);
	if (kb < 0)
		die("VmRSS missing");
	return kb;
}

static unsigned long long read_u64_file(const char *dir, const char *name)
{
	char path[512];
	FILE *f;
	unsigned long long v;
	int n;

	n = snprintf(path, sizeof path, "%s/%s", dir, name);
	if (n < 0 || (size_t)n >= sizeof path)
		die("parameter path is too long");
	f = fopen(path, "r");
	if (!f) {
		fprintf(stderr, "pressure: cannot read %s: %s\n", path,
			strerror(errno));
		exit(1);
	}
	if (fscanf(f, "%llu", &v) != 1) {
		fprintf(stderr, "pressure: bad number in %s\n", path);
		fclose(f);
		exit(1);
	}
	fclose(f);
	return v;
}

static unsigned long number_arg(const char *text, const char *name)
{
	char *end = NULL;
	unsigned long v;

	errno = 0;
	v = strtoul(text, &end, 10);
	if (errno || !end || *end || end == text) {
		fprintf(stderr, "pressure: bad %s\n", name);
		exit(2);
	}
	return v;
}

static int arm_ok(const char *arm)
{
	const unsigned char *p;

	if (!arm || !*arm)
		return 0;
	for (p = (const unsigned char *)arm; *p; p++) {
		if (!((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
		      (*p >= '0' && *p <= '9') || *p == '_' || *p == '-'))
			return 0;
	}
	return 1;
}

int main(int argc, char **argv)
{
	const char *arm;
	const char *sysfs;
	unsigned long cold_mib, hot_mib, hold_sec;
	size_t cold_bytes, hot_bytes;
	long page;
	unsigned char *cold;
	unsigned char *hot;
	unsigned long long *samples;
	size_t n = 0;
	struct timespec start, t0, t1;
	struct rusage before_faults, after_faults;
	long long rss_before, rss_after, rss_reclaimed, major;
	struct rlimit limit;
	unsigned long long tried, tried_bytes, reclaimed, reclaimed_bytes;
	unsigned long long p95, p99;

	if (argc != 5 && argc != 6) {
		fprintf(stderr,
			"usage: pressure ARM COLD_MIB HOT_MIB HOLD_SEC [SYSFS]\n");
		return 2;
	}
	arm = argv[1];
	if (!arm_ok(arm))
		die("arm name is not a token");
	cold_mib = number_arg(argv[2], "COLD_MIB");
	hot_mib = number_arg(argv[3], "HOT_MIB");
	hold_sec = number_arg(argv[4], "HOLD_SEC");
	sysfs = argc == 6 ? argv[5] : "/sys/module/damon_reclaim/parameters";
	if (cold_mib == 0 || hot_mib == 0 || cold_mib > 65536 || hot_mib > 65536)
		die("sizes must be 1..65536 MiB");
	if (hold_sec == 0 || hold_sec > 3600)
		die("hold must be 1..3600 seconds");

	page = sysconf(_SC_PAGESIZE);
	if (page < 1)
		page = 4096;
	cold_bytes = (size_t)cold_mib << 20;
	hot_bytes = (size_t)hot_mib << 20;
	cold = mmap(NULL, cold_bytes, PROT_READ | PROT_WRITE,
		MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	hot = mmap(NULL, hot_bytes, PROT_READ | PROT_WRITE,
		MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (cold == MAP_FAILED || hot == MAP_FAILED)
		die("mmap failed");
	(void)madvise(cold, cold_bytes, MADV_NOHUGEPAGE);
	(void)madvise(hot, hot_bytes, MADV_NOHUGEPAGE);
	touch_range(cold, cold_bytes, 1, page);
	touch_range(hot, hot_bytes, 1, page);
	limit.rlim_cur = RLIM_INFINITY;
	limit.rlim_max = RLIM_INFINITY;
	if (setrlimit(RLIMIT_MEMLOCK, &limit) == 0)
		(void)mlock(hot, hot_bytes);

	rss_before = vm_rss_kb();
	if (getrusage(RUSAGE_SELF, &before_faults) != 0)
		die("getrusage failed");
	samples = calloc(MAX_SAMPLES, sizeof(*samples));
	if (!samples)
		die("cannot store samples");
	if (clock_gettime(CLOCK_MONOTONIC, &start) != 0)
		die("clock_gettime failed");
	for (;;) {
		if (clock_gettime(CLOCK_MONOTONIC, &t0) != 0)
			die("clock_gettime failed");
		touch_range(hot, hot_bytes, 0, page);
		if (clock_gettime(CLOCK_MONOTONIC, &t1) != 0)
			die("clock_gettime failed");
		if (n < MAX_SAMPLES)
			samples[n++] = nsec_between(&t0, &t1);
		if (nsec_between(&start, &t1) >= hold_sec * 1000000000ull)
			break;
	}
	if (n == 0)
		die("no active-set samples");
	/* One second for the reclaim thread to publish counters. */
	sleep(1);
	tried = read_u64_file(sysfs, "nr_reclaim_tried_regions");
	tried_bytes = read_u64_file(sysfs, "bytes_reclaim_tried_regions");
	reclaimed = read_u64_file(sysfs, "nr_reclaimed_regions");
	reclaimed_bytes = read_u64_file(sysfs, "bytes_reclaimed_regions");
	rss_after = vm_rss_kb();
	rss_reclaimed = (rss_before - rss_after) * 1024;
	touch_range(cold, cold_bytes, 0, page);
	if (getrusage(RUSAGE_SELF, &after_faults) != 0)
		die("getrusage failed");
	major = (long long)after_faults.ru_majflt - (long long)before_faults.ru_majflt;
	qsort(samples, n, sizeof(*samples), cmp_u64);
	p95 = percentile(samples, n, 95);
	p99 = percentile(samples, n, 99);

	printf("%s.nr_reclaim_tried_regions=%llu\n", arm, tried);
	printf("%s.bytes_reclaim_tried_regions=%llu\n", arm, tried_bytes);
	printf("%s.nr_reclaimed_regions=%llu\n", arm, reclaimed);
	printf("%s.bytes_reclaimed_regions=%llu\n", arm, reclaimed_bytes);
	printf("%s.major_faults=%lld\n", arm, major);
	printf("%s.active_p95_ns=%llu\n", arm, p95);
	printf("%s.active_p99_ns=%llu\n", arm, p99);
	printf("%s.rss_reclaimed_bytes=%lld\n", arm, rss_reclaimed);
	fflush(stdout);
	if (sink)
		return 0;
	return 0;
}
