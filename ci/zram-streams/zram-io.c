// SPDX-License-Identifier: GPL-2.0-only
/*
 * I/O on a zram device with known content in each page.
 *
 *   zram-io fill DEV FIRST COUNT SEED
 *   zram-io verify DEV FIRST COUNT SEED
 *   zram-io mixed DEV PAGES SECONDS READERS WRITERS HOGS RNICE WNICE GAP_US
 *   zram-io writeback DEV SYSFS CHUNK PASSES
 *
 * A page holds random bytes, repeated text, and its own number and seed at
 * both ends, so a page with old or foreign content does not compare equal.
 * All I/O is O_DIRECT. With GAP_US 0 a reader starts a read when the last one
 * is done, so one long wait counts as one read. Otherwise a read is due every
 * GAP_US, and its latency counts from that time: a long wait also delays the
 * reads that came due during it. Results are key=value words on stdout.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define PAGE 4096
#define RANDOM_BYTES 1024
#define MAX_THREADS 256
/* 16 linear steps for each power of two: a step is at most 6 percent. */
#define SUB_BITS 4
#define BUCKETS (64 << SUB_BITS)

static int dev_fd;
static uint64_t total_pages;
static uint64_t gap_ns;
static atomic_uint_fast64_t stop_ns;
static pthread_barrier_t start_line;

static void die(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	printf("zs: FAIL ");
	vprintf(fmt, ap);
	printf("\n");
	va_end(ap);
	exit(1);
}

static uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

static uint64_t next_random(uint64_t *state)
{
	uint64_t z = (*state += 0x9e3779b97f4a7c15u);

	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9u;
	z = (z ^ (z >> 27)) * 0x94d049bb133111ebu;
	return z ^ (z >> 31);
}

static void make_page(uint8_t *page, uint64_t index, uint64_t seed)
{
	static const char text[] =
		"The quick brown fox jumps over the lazy dog, page after page. ";
	uint64_t state = index * 0x100000001b3u ^ seed << 40;
	uint64_t stamp[2] = { index, seed };
	size_t i;

	for (i = 0; i < RANDOM_BYTES; i += 8) {
		uint64_t word = next_random(&state);

		memcpy(page + i, &word, 8);
	}
	for (; i < PAGE; i++)
		page[i] = (uint8_t)text[(i + index) % (sizeof(text) - 1)];
	memcpy(page, stamp, sizeof(stamp));
	memcpy(page + PAGE - sizeof(stamp), stamp, sizeof(stamp));
}

static uint8_t *alloc_pages(size_t count)
{
	void *mem;

	if (posix_memalign(&mem, PAGE, count * PAGE))
		die("no memory");
	memset(mem, 0, count * PAGE);
	return mem;
}

static uint64_t number(const char *text)
{
	char *end;
	uint64_t value;

	errno = 0;
	value = strtoull(text, &end, 0);
	if (errno || *end || end == text)
		die("not a number: %s", text);
	return value;
}

struct range {
	uint64_t first, count, seed, sum;
	int write;
};

static uint64_t fnv(uint64_t hash, const uint8_t *data)
{
	uint64_t word;
	size_t i;

	for (i = 0; i < PAGE; i += 8) {
		memcpy(&word, data + i, 8);
		hash = (hash ^ word) * 0x100000001b3u;
	}
	return hash;
}

static void *range_thread(void *arg)
{
	struct range *r = arg;
	uint8_t *want = alloc_pages(1), *got = alloc_pages(1);
	uint64_t i;

	for (i = r->first; i < r->first + r->count; i++) {
		make_page(want, i, r->seed);
		if (r->write) {
			if (pwrite(dev_fd, want, PAGE, (off_t)(i * PAGE)) != PAGE)
				die("write of page %llu: %s",
				    (unsigned long long)i, strerror(errno));
			continue;
		}
		if (pread(dev_fd, got, PAGE, (off_t)(i * PAGE)) != PAGE)
			die("read of page %llu: %s", (unsigned long long)i,
			    strerror(errno));
		if (memcmp(want, got, PAGE))
			die("page %llu has the wrong content",
			    (unsigned long long)i);
		/* The sum over pages does not depend on the thread count. */
		r->sum += fnv(0xcbf29ce484222325u, got);
	}
	free(want);
	free(got);
	return NULL;
}

/* Write or check a range with a thread for each CPU. Return the checksum. */
static uint64_t run_range(int write, uint64_t first, uint64_t count,
			  uint64_t seed)
{
	long cpus = sysconf(_SC_NPROCESSORS_ONLN);
	pthread_t thread[MAX_THREADS];
	struct range part[MAX_THREADS];
	uint64_t sum = 0, done = 0;
	long i;

	if (cpus > MAX_THREADS)
		cpus = MAX_THREADS;
	for (i = 0; i < cpus; i++) {
		uint64_t end = count * (uint64_t)(i + 1) / (uint64_t)cpus;

		part[i] = (struct range){ first + done, end - done, seed, 0, write };
		done = end;
		if (pthread_create(&thread[i], NULL, range_thread, &part[i]))
			die("pthread_create");
	}
	for (i = 0; i < cpus; i++) {
		pthread_join(thread[i], NULL);
		sum += part[i].sum;
	}
	return sum;
}

struct worker {
	enum { READER, WRITER, HOG } kind;
	int nice;
	uint64_t rng, ops, max;
	uint64_t *hist;
};

static unsigned int bucket_of(uint64_t ns)
{
	unsigned int top;

	if (ns < (1u << SUB_BITS))
		return (unsigned int)ns;
	top = 63u - (unsigned int)__builtin_clzll(ns);
	return ((top - SUB_BITS + 1) << SUB_BITS) +
	       (unsigned int)((ns >> (top - SUB_BITS)) & ((1u << SUB_BITS) - 1));
}

/* The largest value that bucket_of() puts in the bucket. */
static uint64_t bucket_end(unsigned int bucket)
{
	unsigned int group = bucket >> SUB_BITS, sub = bucket & ((1u << SUB_BITS) - 1);

	if (!group)
		return bucket;
	return ((((uint64_t)1 << SUB_BITS) + sub + 1) << (group - 1)) - 1;
}

static uint64_t percentile(const uint64_t *hist, uint64_t count, double part,
			   uint64_t max)
{
	uint64_t want = (uint64_t)((double)count * part), seen = 0;
	unsigned int i;

	for (i = 0; i < BUCKETS; i++) {
		seen += hist[i];
		if (seen > want)
			return bucket_end(i) < max ? bucket_end(i) : max;
	}
	return 0;
}

static void *mixed_thread(void *arg)
{
	struct worker *w = arg;
	uint64_t half = total_pages / 2, stamp[2], due, stop;
	uint8_t *page = alloc_pages(1);

	if (setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), w->nice))
		die("setpriority");
	make_page(page, half, 1);
	pthread_barrier_wait(&start_line);
	due = now_ns();
	for (;;) {
		uint64_t index, start, took;

		stop = atomic_load_explicit(&stop_ns, memory_order_relaxed);
		/* Reads that were due before the end still count. */
		if (stop && (w->kind != READER || !gap_ns || due >= stop))
			break;
		if (w->kind == HOG) {
			for (volatile int i = 0; i < 10000; i++)
				;
			continue;
		}
		index = next_random(&w->rng) % half;
		if (w->kind == WRITER) {
			/* Readers use the first half, writers the second. */
			index += half;
			stamp[0] = index;
			stamp[1] = 1;
			memcpy(page, stamp, sizeof(stamp));
			if (pwrite(dev_fd, page, PAGE, (off_t)(index * PAGE)) != PAGE)
				die("write: %s", strerror(errno));
			w->ops++;
			continue;
		}
		start = now_ns();
		if (gap_ns) {
			struct timespec at = {
				.tv_sec = (time_t)(due / 1000000000u),
				.tv_nsec = (long)(due % 1000000000u),
			};

			if (start < due)
				clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME,
						&at, NULL);
			start = due;
			due += gap_ns;
		}
		if (pread(dev_fd, page, PAGE, (off_t)(index * PAGE)) != PAGE)
			die("read: %s", strerror(errno));
		took = now_ns() - start;
		memcpy(stamp, page + PAGE - sizeof(stamp), sizeof(stamp));
		if (stamp[0] != index || stamp[1] != 1)
			die("page %llu has the wrong content",
			    (unsigned long long)index);
		w->hist[bucket_of(took)]++;
		w->ops++;
		if (took > w->max)
			w->max = took;
	}
	free(page);
	return NULL;
}

static void mixed(int argc, char **argv)
{
	unsigned int seconds, count[3], total, i, j;
	pthread_t thread[MAX_THREADS];
	struct worker worker[MAX_THREADS] = { 0 };
	uint64_t *hist, start, ran, reads = 0, writes = 0, max = 0;
	struct timespec wait;
	double secs;
	int nice_of[3];

	if (argc != 8)
		die("usage: mixed DEV PAGES SECONDS READERS WRITERS HOGS RNICE WNICE GAP_US");
	total_pages = number(argv[0]);
	seconds = (unsigned int)number(argv[1]);
	for (i = 0; i < 3; i++)
		count[i] = (unsigned int)number(argv[2 + i]);
	nice_of[READER] = atoi(argv[5]);
	nice_of[WRITER] = atoi(argv[6]);
	nice_of[HOG] = 0;
	gap_ns = number(argv[7]) * 1000;
	total = count[0] + count[1] + count[2];
	if (total > MAX_THREADS || total_pages < 2)
		die("too many threads or too few pages");

	/* A hog must not keep the thread that ends the run from its CPU. */
	if (setpriority(PRIO_PROCESS, 0, -20))
		die("setpriority");
	pthread_barrier_init(&start_line, NULL, total + 1);
	for (i = 0; i < total; i++) {
		struct worker *w = &worker[i];

		w->kind = i < count[0] ? READER : i < count[0] + count[1] ? WRITER : HOG;
		w->nice = nice_of[w->kind];
		w->rng = i + 1;
		w->hist = calloc(BUCKETS, sizeof(*w->hist));
		if (!w->hist || pthread_create(&thread[i], NULL, mixed_thread, w))
			die("pthread_create");
	}
	pthread_barrier_wait(&start_line);
	start = now_ns();
	wait = (struct timespec){ .tv_sec = seconds };
	nanosleep(&wait, NULL);
	ran = now_ns();
	atomic_store(&stop_ns, ran);
	ran -= start;
	hist = calloc(BUCKETS, sizeof(*hist));
	if (!hist)
		die("no memory");
	for (i = 0; i < total; i++) {
		pthread_join(thread[i], NULL);
		if (worker[i].kind == WRITER)
			writes += worker[i].ops;
		if (worker[i].kind != READER)
			continue;
		reads += worker[i].ops;
		if (worker[i].max > max)
			max = worker[i].max;
		for (j = 0; j < BUCKETS; j++)
			hist[j] += worker[i].hist[j];
	}
	secs = (double)ran / 1e9;
	printf("readers=%u writers=%u hogs=%u seconds=%.2f read_iops=%.0f read_mib_s=%.1f write_mib_s=%.1f",
	       count[0], count[1], count[2], secs, (double)reads / secs,
	       (double)reads / secs / 256, (double)writes / secs / 256);
	printf(" read_p50_us=%.1f read_p99_us=%.1f read_p999_us=%.1f read_max_us=%.1f\n",
	       (double)percentile(hist, reads, 0.5, max) / 1e3,
	       (double)percentile(hist, reads, 0.99, max) / 1e3,
	       (double)percentile(hist, reads, 0.999, max) / 1e3, (double)max / 1e3);
}

static void write_attr(const char *sysfs, const char *name, const char *value)
{
	char path[256];
	int fd;

	snprintf(path, sizeof(path), "%s/%s", sysfs, name);
	fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0 || write(fd, value, strlen(value)) != (ssize_t)strlen(value))
		die("%s > %s: %s", value, path, strerror(errno));
	close(fd);
}

static uint64_t backing_pages(const char *sysfs)
{
	unsigned long long count = 0;
	char path[256];
	FILE *file;

	snprintf(path, sizeof(path), "%s/bd_stat", sysfs);
	file = fopen(path, "re");
	if (!file || fscanf(file, "%llu", &count) != 1)
		die("%s", path);
	fclose(file);
	return count;
}

/*
 * Each pass fills CHUNK new pages, marks all of the device idle, and times
 * the writeback of the idle pages. The number of blocks in use before the
 * pass is what a search from block 0 has to walk over.
 */
static void writeback(int argc, char **argv)
{
	uint64_t chunk, passes, pass, used, start, took, all = 0;

	if (argc != 3)
		die("usage: writeback DEV SYSFS CHUNK PASSES");
	chunk = number(argv[1]);
	passes = number(argv[2]);
	for (pass = 0; pass < passes; pass++) {
		run_range(1, pass * chunk, chunk, 1);
		write_attr(argv[0], "idle", "all");
		used = backing_pages(argv[0]);
		start = now_ns();
		write_attr(argv[0], "writeback", "idle");
		took = now_ns() - start;
		all += took;
		if (backing_pages(argv[0]) != used + chunk)
			die("pass %llu left pages in memory",
			    (unsigned long long)pass);
		printf("zs: writeback pass=%llu used_blocks=%llu pages=%llu ms=%.1f us_per_page=%.2f\n",
		       (unsigned long long)pass, (unsigned long long)used,
		       (unsigned long long)chunk, (double)took / 1e6,
		       (double)took / 1e3 / (double)chunk);
	}
	printf("zs: writeback-total pages=%llu ms=%.1f\n",
	       (unsigned long long)(chunk * passes), (double)all / 1e6);
}

int main(int argc, char **argv)
{
	uint64_t first, count, sum;
	int write;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc < 3)
		die("usage: zram-io fill|verify|mixed|writeback DEV ...");
	dev_fd = open(argv[2], O_RDWR | O_DIRECT | O_CLOEXEC);
	if (dev_fd < 0)
		die("open %s: %s", argv[2], strerror(errno));
	argc -= 3;
	if (!strcmp(argv[1], "mixed")) {
		mixed(argc, argv + 3);
		return 0;
	}
	if (!strcmp(argv[1], "writeback")) {
		writeback(argc, argv + 3);
		return 0;
	}
	write = !strcmp(argv[1], "fill");
	if ((!write && strcmp(argv[1], "verify")) || argc != 3)
		die("usage: zram-io fill|verify DEV FIRST COUNT SEED");
	first = number(argv[3]);
	count = number(argv[4]);
	sum = run_range(write, first, count, number(argv[5]));
	if (!write)
		printf("pages=%llu checksum=%016llx\n", (unsigned long long)count,
		       (unsigned long long)sum);
	return 0;
}
