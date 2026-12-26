/* Timed saves beside bulk writes and direct reads.
 *
 *   work --percentile P          nearest rank of the numbers on stdin
 *   work --dir DIR --seconds S --round N --arm ARM
 *        [--bulk-mib N] [--read-mib N] [--buffered-read]
 *
 * Two threads write 1 MiB at a time. The main thread writes 16 KiB and
 * calls fsync, then waits until 50 ms have passed since the previous
 * save was due. Another thread reads 4 KiB. The reads are direct unless
 * --buffered-read is set, which the benchmark campaign does not pass.
 *
 * One JSON object is written to stdout.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MIB (1024 * 1024)
#define SAVE_BYTES (16 * 1024)
#define READ_BYTES 4096
#define SAVE_MS 50
#define READ_CAP 2000000

static void die(const char *what)
{
	fprintf(stderr, "work: %s: %s\n", what, strerror(errno));
	exit(1);
}

static void die_msg(const char *what)
{
	fprintf(stderr, "work: %s\n", what);
	exit(1);
}

static int cmp_u64(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a;
	uint64_t y = *(const uint64_t *)b;

	return (x > y) - (x < y);
}

/* ceil(p/100 * n), clamped to 1..n. The value is sorted[rank - 1]. */
static uint64_t nearest_rank(uint64_t *sorted, size_t n, unsigned p)
{
	uint64_t rank;

	if (n == 0 || p < 1 || p > 100)
		die_msg("percentile");
	qsort(sorted, n, sizeof *sorted, cmp_u64);
	rank = ((uint64_t)n * p + 99u) / 100u;
	if (rank < 1)
		rank = 1;
	if (rank > n)
		rank = n;
	return sorted[rank - 1];
}

static int percentile_main(const char *text)
{
	unsigned long p;
	uint64_t *vals = NULL;
	size_t n = 0, cap = 0;
	char *end = NULL;
	uint64_t value;

	errno = 0;
	p = strtoul(text, &end, 10);
	if (errno || end == text || *end || p < 1 || p > 100)
		die_msg("percentile is 1 to 100");
	for (;;) {
		if (scanf("%" SCNu64, &value) != 1)
			break;
		if (n == cap) {
			size_t next = cap ? cap * 2 : 64;
			uint64_t *grown = realloc(vals, next * sizeof *grown);

			if (!grown)
				die("realloc");
			vals = grown;
			cap = next;
		}
		vals[n++] = value;
	}
	if (n == 0)
		die_msg("no samples");
	printf("%" PRIu64 "\n", nearest_rank(vals, n, (unsigned)p));
	free(vals);
	return 0;
}

static void mono(struct timespec *ts)
{
	if (clock_gettime(CLOCK_MONOTONIC, ts) != 0)
		die("clock_gettime");
}

static int ts_cmp(const struct timespec *a, const struct timespec *b)
{
	if (a->tv_sec != b->tv_sec)
		return a->tv_sec < b->tv_sec ? -1 : 1;
	if (a->tv_nsec != b->tv_nsec)
		return a->tv_nsec < b->tv_nsec ? -1 : 1;
	return 0;
}

static void ts_add_ms(struct timespec *ts, long ms)
{
	ts->tv_sec += ms / 1000;
	ts->tv_nsec += (ms % 1000) * 1000000L;
	if (ts->tv_nsec >= 1000000000L) {
		ts->tv_nsec -= 1000000000L;
		ts->tv_sec++;
	}
}

static uint64_t elapsed_ns(const struct timespec *a, const struct timespec *b)
{
	time_t ds = b->tv_sec - a->tv_sec;
	long dns = b->tv_nsec - a->tv_nsec;

	if (dns < 0) {
		ds--;
		dns += 1000000000L;
	}
	if (ds < 0)
		return 0;
	return (uint64_t)ds * 1000000000ULL + (uint64_t)dns;
}

static void *alloc_aligned(size_t n)
{
	void *buf = NULL;

	if (posix_memalign(&buf, 4096, n) != 0)
		die("posix_memalign");
	memset(buf, 0xa5, n);
	return buf;
}

static int write_full(int fd, const void *buf, size_t n, off_t off)
{
	const char *p = buf;

	while (n) {
		ssize_t wrote = pwrite(fd, p, n, off);

		if (wrote < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (wrote == 0) {
			errno = EIO;
			return -1;
		}
		p += wrote;
		n -= (size_t)wrote;
		off += wrote;
	}
	return 0;
}

static int prepare(const char *path, size_t bytes, int fill)
{
	int fd, rc;
	char *buf;

	fd = open(path, O_CREAT | O_RDWR | O_TRUNC, 0644);
	if (fd < 0)
		die(path);
	rc = posix_fallocate(fd, 0, (off_t)bytes);
	if (rc != 0 && !fill && ftruncate(fd, (off_t)bytes) != 0)
		die(path);
	if (fill) {
		buf = alloc_aligned(MIB);
		for (size_t off = 0; off < bytes; off += MIB) {
			size_t chunk = bytes - off;

			if (chunk > MIB)
				chunk = MIB;
			if (write_full(fd, buf, chunk, (off_t)off) != 0)
				die(path);
		}
		free(buf);
		if (fsync(fd) != 0)
			die(path);
	}
	if (close(fd) != 0)
		die(path);
	return 0;
}

static void drop_caches(void)
{
	int fd;
	ssize_t wrote;

	sync();
	fd = open("/proc/sys/vm/drop_caches", O_WRONLY);
	if (fd < 0 || (wrote = write(fd, "3\n", 2)) != 2) {
		if (fd >= 0)
			close(fd);
		/* A direct read does not use the page cache. Root still has
		 * to be able to drop it, so a guest cannot hide a warm cache.
		 */
		if (geteuid() == 0)
			die("drop_caches");
		return;
	}
	close(fd);
	(void)wrote;
}

struct bulk {
	char path[4096];
	size_t bytes;
	atomic_int *stop;
	uint64_t wrote;
};

static void *bulk_thread(void *arg)
{
	struct bulk *job = arg;
	int fd;
	char *buf;
	size_t off = 0;

	fd = open(job->path, O_RDWR);
	if (fd < 0)
		die(job->path);
	buf = alloc_aligned(MIB);
	while (atomic_load(job->stop) == 0) {
		if (write_full(fd, buf, MIB, (off_t)off) != 0)
			die(job->path);
		job->wrote += MIB;
		off += MIB;
		if (off >= job->bytes)
			off = 0;
	}
	free(buf);
	close(fd);
	return NULL;
}

struct reader {
	int fd;
	size_t bytes;
	int direct;
	atomic_int *stop;
	uint64_t *samples;
	uint64_t count;
	uint64_t rng;
};

static uint64_t xorshift(uint64_t *s)
{
	uint64_t x = *s;

	if (x == 0)
		x = 0x9e3779b97f4a7c15ULL;
	x ^= x >> 12;
	x ^= x << 25;
	x ^= x >> 27;
	*s = x;
	return x * 0x2545F4914F6CDD1DULL;
}

static void *read_thread(void *arg)
{
	struct reader *job = arg;
	char *buf = alloc_aligned(READ_BYTES);
	size_t blocks = job->bytes / READ_BYTES;

	if (blocks == 0)
		die_msg("read file");
	while (atomic_load(job->stop) == 0) {
		off_t off = (off_t)(xorshift(&job->rng) % blocks) * READ_BYTES;
		struct timespec a, b;
		ssize_t got;
		uint64_t us;

		mono(&a);
		do {
			got = pread(job->fd, buf, READ_BYTES, off);
		} while (got < 0 && errno == EINTR);
		mono(&b);
		if (got != READ_BYTES) {
			fprintf(stderr, "work: %s read failed: %s\n",
				job->direct ? "direct" : "buffered",
				got < 0 ? strerror(errno) : "short read");
			exit(1);
		}
		us = (elapsed_ns(&a, &b) + 500) / 1000;
		if (job->count < READ_CAP) {
			job->samples[job->count] = us;
		} else {
			uint64_t j = xorshift(&job->rng) % (job->count + 1);

			if (j < READ_CAP)
				job->samples[j] = us;
		}
		job->count++;
	}
	free(buf);
	return NULL;
}

static void join_path(char *dest, size_t n, const char *dir, const char *name)
{
	int wrote = snprintf(dest, n, "%s/%s", dir, name);

	if (wrote < 0 || (size_t)wrote >= n)
		die_msg("path");
}

static int measure(const char *dir, int seconds, int round, const char *arm,
		   int bulk_mib, int read_mib, int buffered)
{
	char bulk_a[4096], bulk_b[4096], save_path[4096], read_path[4096];
	size_t bulk_bytes = (size_t)bulk_mib * MIB;
	size_t read_bytes = (size_t)read_mib * MIB;
	atomic_int stop = 0;
	struct bulk jobs[2];
	struct reader reads;
	pthread_t threads[3];
	int save_fd, read_fd, flags, i, nthreads = 0;
	char *save_buf;
	uint64_t *saves = NULL;
	size_t nsaves = 0, save_cap = 0;
	struct timespec start, next, end, t0, t1, span0, span1;
	uint64_t elapsed_us, wrote, median, p99, read_p99, stored;

	join_path(bulk_a, sizeof bulk_a, dir, "bulk-a");
	join_path(bulk_b, sizeof bulk_b, dir, "bulk-b");
	join_path(save_path, sizeof save_path, dir, "save");
	join_path(read_path, sizeof read_path, dir, "readfile");
	prepare(bulk_a, bulk_bytes, 0);
	prepare(bulk_b, bulk_bytes, 0);
	prepare(save_path, SAVE_BYTES, 1);
	prepare(read_path, read_bytes, 1);

	save_fd = open(save_path, O_RDWR);
	if (save_fd < 0)
		die(save_path);
	flags = O_RDONLY;
	if (!buffered)
		flags |= O_DIRECT;
	read_fd = open(read_path, flags);
	if (read_fd < 0) {
		fprintf(stderr, "work: %s read failed: %s\n",
			buffered ? "buffered" : "direct", strerror(errno));
		exit(1);
	}
	drop_caches();

	for (i = 0; i < 2; i++) {
		snprintf(jobs[i].path, sizeof jobs[i].path, "%s", i ? bulk_b : bulk_a);
		jobs[i].bytes = bulk_bytes;
		jobs[i].stop = &stop;
		jobs[i].wrote = 0;
		if (pthread_create(&threads[nthreads++], NULL, bulk_thread, &jobs[i]) != 0)
			die("pthread_create");
	}
	reads.fd = read_fd;
	reads.bytes = read_bytes;
	reads.direct = !buffered;
	reads.stop = &stop;
	reads.samples = calloc(READ_CAP, sizeof *reads.samples);
	reads.count = 0;
	reads.rng = 0x123456789abcdefULL;
	if (!reads.samples)
		die("calloc");
	if (pthread_create(&threads[nthreads++], NULL, read_thread, &reads) != 0)
		die("pthread_create");

	save_buf = alloc_aligned(SAVE_BYTES);
	mono(&span0);
	mono(&start);
	next = start;
	end = start;
	end.tv_sec += seconds;
	while (ts_cmp(&start, &end) < 0) {
		uint64_t us;

		mono(&start);
		if (ts_cmp(&start, &end) >= 0)
			break;
		while (ts_cmp(&start, &next) < 0) {
			int rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);

			if (rc == 0)
				break;
			if (rc != EINTR)
				die_msg("clock_nanosleep");
			mono(&start);
		}
		mono(&t0);
		if (ts_cmp(&t0, &end) >= 0)
			break;
		if (write_full(save_fd, save_buf, SAVE_BYTES, 0) != 0)
			die(save_path);
		if (fsync(save_fd) != 0)
			die("fsync");
		mono(&t1);
		us = (elapsed_ns(&t0, &t1) + 500) / 1000;
		if (nsaves == save_cap) {
			size_t next_cap = save_cap ? save_cap * 2 : 64;
			uint64_t *grown = realloc(saves, next_cap * sizeof *grown);

			if (!grown)
				die("realloc");
			saves = grown;
			save_cap = next_cap;
		}
		if (nsaves == 100000)
			die_msg("too many saves");
		saves[nsaves++] = us;
		ts_add_ms(&next, SAVE_MS);
	}
	atomic_store(&stop, 1);
	for (i = 0; i < nthreads; i++)
		pthread_join(threads[i], NULL);
	mono(&span1);
	elapsed_us = elapsed_ns(&span0, &span1) / 1000;
	if (elapsed_us == 0)
		elapsed_us = 1;
	if (nsaves == 0)
		die_msg("no saves");
	if (reads.count == 0)
		die_msg("no reads");
	wrote = jobs[0].wrote + jobs[1].wrote;
	if (wrote == 0)
		die_msg("no bulk writes");
	median = nearest_rank(saves, nsaves, 50);
	p99 = nearest_rank(saves, nsaves, 99);
	stored = reads.count < READ_CAP ? reads.count : READ_CAP;
	read_p99 = nearest_rank(reads.samples, (size_t)stored, 99);
	printf("{\"kind\":\"run\",\"round\":%d,\"arm\":\"%s\",\"seconds\":%d,"
	       "\"direct\":%d,\"saves\":%zu,\"fsync_median_us\":%" PRIu64 ","
	       "\"fsync_p99_us\":%" PRIu64 ",\"read_count\":%" PRIu64 ","
	       "\"read_p99_us\":%" PRIu64 ",\"bulk_bytes\":%" PRIu64 ","
	       "\"elapsed_us\":%" PRIu64 "}\n",
	       round, arm, seconds, buffered ? 0 : 1, nsaves, median, p99,
	       reads.count, read_p99, wrote, elapsed_us);
	free(save_buf);
	free(saves);
	free(reads.samples);
	close(save_fd);
	close(read_fd);
	return 0;
}

static int integer(const char *text, int min, int max, const char *what)
{
	char *end = NULL;
	long value;

	errno = 0;
	value = strtol(text, &end, 10);
	if (errno || end == text || *end || value < min || value > max)
		die_msg(what);
	return (int)value;
}

int main(int argc, char **argv)
{
	const char *dir = NULL, *arm = NULL;
	int seconds = -1, round = -1, bulk_mib = 256, read_mib = 64, buffered = 0;
	int i;

	if (argc >= 3 && strcmp(argv[1], "--percentile") == 0)
		return percentile_main(argv[2]);
	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--buffered-read") == 0) {
			buffered = 1;
		} else if (strcmp(argv[i], "--dir") == 0 && i + 1 < argc) {
			dir = argv[++i];
		} else if (strcmp(argv[i], "--seconds") == 0 && i + 1 < argc) {
			seconds = integer(argv[++i], 1, 600, "seconds");
		} else if (strcmp(argv[i], "--round") == 0 && i + 1 < argc) {
			round = integer(argv[++i], 1, 1000, "round");
		} else if (strcmp(argv[i], "--arm") == 0 && i + 1 < argc) {
			arm = argv[++i];
		} else if (strcmp(argv[i], "--bulk-mib") == 0 && i + 1 < argc) {
			bulk_mib = integer(argv[++i], 1, 4096, "bulk-mib");
		} else if (strcmp(argv[i], "--read-mib") == 0 && i + 1 < argc) {
			read_mib = integer(argv[++i], 1, 4096, "read-mib");
		} else {
			die_msg("usage: work --dir DIR --seconds S --round N --arm ARM");
		}
	}
	if (!dir || !arm || seconds < 0 || round < 0)
		die_msg("usage: work --dir DIR --seconds S --round N --arm ARM");
	if (strcmp(arm, "default") != 0 && strcmp(arm, "no_write_workqueue") != 0)
		die_msg("arm");
	return measure(dir, seconds, round, arm, bulk_mib, read_mib, buffered);
}
