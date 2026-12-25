/* Cold anonymous memory plus a small active set.
 *
 * The cold buffer is anonymous only. This guest does not build a
 * file-backed page cache, so the counters are anonymous reclaim.
 * The active set is not locked: touching it is what should keep it.
 *
 * stdout is eleven measured lines and nothing else:
 *   ARM.nr_reclaim_tried_regions=N
 *   ARM.bytes_reclaim_tried_regions=N
 *   ARM.nr_reclaimed_regions=N
 *   ARM.bytes_reclaimed_regions=N
 *   ARM.nr_quota_exceeds=N
 *   ARM.major_faults=N
 *   ARM.active_major_faults=N
 *   ARM.cold_refaults=N
 *   ARM.active_p95_ns=N
 *   ARM.active_p99_ns=N
 *   ARM.rss_reclaimed_bytes=N
 *
 * The four region counters and nr_quota_exceeds are the change in the
 * sysfs files across this arm. major_faults is active_major_faults plus
 * cold_refaults. active_major_faults counts the hold. cold_refaults
 * counts the read of the cold buffer after the hold.
 * active_p95_ns and active_p99_ns are the hot-set scan latency for
 * samples taken at WINDOW_US and later. The probe is paced across the
 * whole hold, about every 10 ms, and never discards that window.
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

/* One sample at least this far apart, unless the hold is very long. */
enum { MIN_INTERVAL_NS = 10000000 }; /* 10 ms */
enum { TARGET_SAMPLES = 2000 };

static volatile unsigned long sink;

struct sample {
	unsigned long long at;
	unsigned long long lat;
};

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

static struct timespec nsec_after(const struct timespec *base,
		unsigned long long add)
{
	struct timespec out = *base;

	out.tv_sec += (time_t)(add / 1000000000ull);
	out.tv_nsec += (long)(add % 1000000000ull);
	if (out.tv_nsec >= 1000000000L) {
		out.tv_sec++;
		out.tv_nsec -= 1000000000L;
	}
	return out;
}

static void sleep_until(const struct timespec *abs)
{
	int rc;

	do {
		rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, abs, NULL);
	} while (rc == EINTR);
	if (rc != 0)
		die("clock_nanosleep failed");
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
	rank = ((unsigned long long)pct * n + 99) / 100;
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

static int read_u64_file(const char *dir, const char *name, unsigned long long *out)
{
	char path[512];
	FILE *f;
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
	if (fscanf(f, "%llu", out) != 1) {
		fprintf(stderr, "pressure: bad number in %s\n", path);
		fclose(f);
		exit(1);
	}
	fclose(f);
	return 0;
}

static unsigned long long counter_delta(const char *dir, const char *name,
		unsigned long long before)
{
	unsigned long long after;

	read_u64_file(dir, name, &after);
	if (after < before) {
		fprintf(stderr, "pressure: %s went backwards\n", name);
		exit(1);
	}
	return after - before;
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
	unsigned long cold_mib, hot_mib, hold_sec, window_us;
	unsigned long long hold_ns, interval, window_ns, elapsed, mark;
	unsigned long long tried_before, tried_bytes_before, reclaimed_before;
	unsigned long long reclaimed_bytes_before, quota_before;
	unsigned long long tried, tried_bytes, reclaimed, reclaimed_bytes, quota;
	size_t cold_bytes, hot_bytes, cap, n, m, i;
	long page;
	unsigned char *cold;
	unsigned char *hot;
	struct sample *samples;
	unsigned long long *lats;
	struct timespec start, t0, t1, wake;
	struct rusage faults_before, faults_hold, faults_after;
	long long rss_before, rss_after, rss_reclaimed;
	long long active_major, cold_major, major;
	unsigned long long p95, p99;

	if (argc < 5 || argc > 7) {
		fprintf(stderr,
			"usage: pressure ARM COLD_MIB HOT_MIB HOLD_SEC [SYSFS [WINDOW_US]]\n");
		return 2;
	}
	arm = argv[1];
	if (!arm_ok(arm))
		die("arm name is not a token");
	cold_mib = number_arg(argv[2], "COLD_MIB");
	hot_mib = number_arg(argv[3], "HOT_MIB");
	hold_sec = number_arg(argv[4], "HOLD_SEC");
	sysfs = argc >= 6 ? argv[5] : "/sys/module/damon_reclaim/parameters";
	window_us = argc == 7 ? number_arg(argv[6], "WINDOW_US") : 0;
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

	hold_ns = (unsigned long long)hold_sec * 1000000000ull;
	interval = hold_ns / TARGET_SAMPLES;
	if (interval < MIN_INTERVAL_NS)
		interval = MIN_INTERVAL_NS;
	cap = (size_t)(hold_ns / interval) + 2;
	window_ns = (unsigned long long)window_us * 1000ull;
	if (window_ns >= hold_ns)
		window_ns = 0;
	samples = calloc(cap, sizeof(*samples));
	lats = calloc(cap, sizeof(*lats));
	if (!samples || !lats)
		die("cannot store samples");

	read_u64_file(sysfs, "nr_reclaim_tried_regions", &tried_before);
	read_u64_file(sysfs, "bytes_reclaim_tried_regions", &tried_bytes_before);
	read_u64_file(sysfs, "nr_reclaimed_regions", &reclaimed_before);
	read_u64_file(sysfs, "bytes_reclaimed_regions", &reclaimed_bytes_before);
	read_u64_file(sysfs, "nr_quota_exceeds", &quota_before);
	rss_before = vm_rss_kb();
	if (getrusage(RUSAGE_SELF, &faults_before) != 0)
		die("getrusage failed");
	if (clock_gettime(CLOCK_MONOTONIC, &start) != 0)
		die("clock_gettime failed");

	n = 0;
	mark = interval;
	for (;;) {
		if (clock_gettime(CLOCK_MONOTONIC, &t0) != 0)
			die("clock_gettime failed");
		touch_range(hot, hot_bytes, 0, page);
		if (clock_gettime(CLOCK_MONOTONIC, &t1) != 0)
			die("clock_gettime failed");
		elapsed = nsec_between(&start, &t1);
		if (n >= cap)
			die("sample buffer filled before the hold ended");
		samples[n].at = elapsed;
		samples[n].lat = nsec_between(&t0, &t1);
		n++;
		if (elapsed >= hold_ns)
			break;
		while (mark <= elapsed)
			mark += interval;
		if (mark > hold_ns)
			mark = hold_ns;
		wake = nsec_after(&start, mark);
		sleep_until(&wake);
	}
	if (n == 0)
		die("no active-set samples");

	/* One second for the reclaim thread to publish counters. */
	sleep(1);
	tried = counter_delta(sysfs, "nr_reclaim_tried_regions", tried_before);
	tried_bytes = counter_delta(sysfs, "bytes_reclaim_tried_regions",
		tried_bytes_before);
	reclaimed = counter_delta(sysfs, "nr_reclaimed_regions", reclaimed_before);
	reclaimed_bytes = counter_delta(sysfs, "bytes_reclaimed_regions",
		reclaimed_bytes_before);
	quota = counter_delta(sysfs, "nr_quota_exceeds", quota_before);
	rss_after = vm_rss_kb();
	rss_reclaimed = (rss_before - rss_after) * 1024;
	if (getrusage(RUSAGE_SELF, &faults_hold) != 0)
		die("getrusage failed");
	touch_range(cold, cold_bytes, 0, page);
	if (getrusage(RUSAGE_SELF, &faults_after) != 0)
		die("getrusage failed");
	active_major = (long long)faults_hold.ru_majflt -
		(long long)faults_before.ru_majflt;
	cold_major = (long long)faults_after.ru_majflt -
		(long long)faults_hold.ru_majflt;
	major = active_major + cold_major;

	m = 0;
	for (i = 0; i < n; i++) {
		if (samples[i].at >= window_ns)
			lats[m++] = samples[i].lat;
	}
	if (m == 0)
		die("no samples in the reclaim window");
	qsort(lats, m, sizeof(*lats), cmp_u64);
	p95 = percentile(lats, m, 95);
	p99 = percentile(lats, m, 99);

	printf("%s.nr_reclaim_tried_regions=%llu\n", arm, tried);
	printf("%s.bytes_reclaim_tried_regions=%llu\n", arm, tried_bytes);
	printf("%s.nr_reclaimed_regions=%llu\n", arm, reclaimed);
	printf("%s.bytes_reclaimed_regions=%llu\n", arm, reclaimed_bytes);
	printf("%s.nr_quota_exceeds=%llu\n", arm, quota);
	printf("%s.major_faults=%lld\n", arm, major);
	printf("%s.active_major_faults=%lld\n", arm, active_major);
	printf("%s.cold_refaults=%lld\n", arm, cold_major);
	printf("%s.active_p95_ns=%llu\n", arm, p95);
	printf("%s.active_p99_ns=%llu\n", arm, p99);
	printf("%s.rss_reclaimed_bytes=%lld\n", arm, rss_reclaimed);
	fflush(stdout);
	if (sink)
		return 0;
	return 0;
}
