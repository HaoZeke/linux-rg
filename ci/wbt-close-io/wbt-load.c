/* Time direct reads while a buffered writer keeps writeback running.
 *
 * The writer dirties pages until balance_dirty_pages() sleeps, which is
 * what makes wb_recent_wait() true. The reads are O_DIRECT, so they miss
 * the page cache and refresh close_io(). During that window the program
 * samples the writeback-throttling background inflight and wb_normal.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t stop_writer;

static void die(const char *what)
{
	fprintf(stderr, "FAIL  %s: %s\n", what, strerror(errno));
	exit(1);
}

static uint64_t nowns(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		die("clock_gettime");
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void sleep_until(uint64_t deadline)
{
	struct timespec ts;
	uint64_t now = nowns();
	uint64_t left;

	if (now >= deadline)
		return;
	left = deadline - now;
	ts.tv_sec = (time_t)(left / 1000000000ull);
	ts.tv_nsec = (long)(left % 1000000000ull);
	while (nanosleep(&ts, &ts) != 0) {
		if (errno != EINTR)
			die("nanosleep");
	}
}

static int cmp_u64(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a;
	uint64_t y = *(const uint64_t *)b;

	return (x > y) - (x < y);
}

/* v is sorted. pct is 0..100. */
static uint64_t percentile(const uint64_t *v, size_t n, unsigned pct)
{
	size_t i = (n * pct) / 100;

	if (n == 0)
		return 0;
	if (i >= n)
		i = n - 1;
	return v[i];
}

static int selftest(void)
{
	uint64_t v[] = {100, 10, 40, 20, 30};
	uint64_t sum = 0;
	size_t i;

	qsort(v, 5, sizeof v[0], cmp_u64);
	for (i = 0; i < 5; i++)
		sum += v[i];
	if (v[0] != 10 || percentile(v, 5, 95) != 100 || sum / 5 != 40) {
		fprintf(stderr, "FAIL  percentile\n");
		return 1;
	}
	printf("wbt-load selftest: passed\n");
	return 0;
}

struct writer_arg {
	const char *path;
	size_t chunk;
};

static void *writer(void *arg)
{
	struct writer_arg *wa = arg;
	int fd;
	char *buf;

	fd = open(wa->path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
	if (fd < 0)
		die("open writer");
	buf = malloc(wa->chunk);
	if (!buf)
		die("malloc writer");
	memset(buf, 0x61, wa->chunk);
	while (!stop_writer) {
		ssize_t n = write(fd, buf, wa->chunk);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			die("write");
		}
		if ((size_t)n != wa->chunk)
			die("short write");
	}
	free(buf);
	if (close(fd) != 0)
		die("close writer");
	return NULL;
}

static int read_u(const char *path, unsigned *out)
{
	char buf[64];
	char *end = NULL;
	ssize_t n;
	int fd;
	unsigned long v;

	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	n = read(fd, buf, sizeof buf - 1);
	close(fd);
	if (n <= 0)
		return -1;
	buf[n] = '\0';
	v = strtoul(buf, &end, 10);
	if (end == buf)
		return -1;
	*out = (unsigned)v;
	return 0;
}

/* The first line is the background queue: "0: inflight N". */
static int read_bg_inflight(const char *path, unsigned *out)
{
	char buf[128];
	ssize_t n;
	int fd;
	unsigned v;

	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	n = read(fd, buf, sizeof buf - 1);
	close(fd);
	if (n <= 0)
		return -1;
	buf[n] = '\0';
	if (sscanf(buf, "0: inflight %u", &v) != 1)
		return -1;
	*out = v;
	return 0;
}

static void usage(void)
{
	fprintf(stderr,
		"usage: wbt-load KERNEL READFILE WRITEFILE SECS INTERVAL_MS CHUNK DEBUGDIR\n");
}

int main(int argc, char **argv)
{
	const char *kernel;
	const char *readfile;
	const char *writefile;
	const char *debugdir;
	char normal_path[256];
	char inflight_path[256];
	int secs;
	int interval_ms;
	size_t chunk;
	size_t cap;
	size_t nlat = 0;
	uint64_t *lats;
	uint64_t sum = 0;
	uint64_t end;
	unsigned long blocks;
	unsigned wb_min = 0;
	unsigned wb_max = 0;
	unsigned inf_max = 0;
	unsigned over = 0;
	unsigned samples = 0;
	int have_wb = 0;
	int rfd;
	off_t sz;
	void *rbuf = NULL;
	pthread_t th;
	struct writer_arg wa;

	if (argc == 2 && strcmp(argv[1], "--selftest") == 0)
		return selftest();
	if (argc != 8) {
		usage();
		return 2;
	}
	kernel = argv[1];
	readfile = argv[2];
	writefile = argv[3];
	secs = atoi(argv[4]);
	interval_ms = atoi(argv[5]);
	chunk = (size_t)strtoul(argv[6], NULL, 10);
	debugdir = argv[7];
	if (secs < 1 || interval_ms < 1 || chunk < 4096) {
		fprintf(stderr, "FAIL  bad arguments\n");
		return 1;
	}
	if (snprintf(normal_path, sizeof normal_path, "%s/wb_normal",
		     debugdir) >= (int)sizeof normal_path)
		die("debug path");
	if (snprintf(inflight_path, sizeof inflight_path, "%s/inflight",
		     debugdir) >= (int)sizeof inflight_path)
		die("debug path");

	rfd = open(readfile, O_RDONLY | O_DIRECT);
	if (rfd < 0)
		die("open read file");
	sz = lseek(rfd, 0, SEEK_END);
	if (sz < 4096)
		die("read file is short");
	blocks = (unsigned long)(sz / 4096);
	if (posix_memalign(&rbuf, 4096, 4096) != 0)
		die("posix_memalign");
	memset(rbuf, 0, 4096);

	wa.path = writefile;
	wa.chunk = chunk;
	if (pthread_create(&th, NULL, writer, &wa) != 0)
		die("pthread_create");

	/* The writer has to reach balance_dirty_pages before the reads. */
	sleep(2);

	cap = (size_t)secs * 1000u / (unsigned)interval_ms + 8u;
	lats = calloc(cap, sizeof *lats);
	if (!lats)
		die("calloc");

	srand((unsigned)nowns());
	end = nowns() + (uint64_t)secs * 1000000000ull;
	while (nowns() < end && nlat < cap) {
		uint64_t t0 = nowns();
		uint64_t t1;
		unsigned long block = (unsigned long)(rand() % blocks);
		ssize_t n = pread(rfd, rbuf, 4096, (off_t)block * 4096);
		unsigned wb = 0;
		unsigned inf = 0;

		t1 = nowns();
		if (n != 4096)
			die("pread");
		lats[nlat++] = (t1 - t0) / 1000ull;
		if (read_u(normal_path, &wb) == 0 &&
		    read_bg_inflight(inflight_path, &inf) == 0) {
			if (!have_wb || wb < wb_min)
				wb_min = wb;
			if (wb > wb_max)
				wb_max = wb;
			if (inf > inf_max)
				inf_max = inf;
			if (inf > wb)
				over++;
			samples++;
			have_wb = 1;
		}
		sleep_until(t0 + (uint64_t)interval_ms * 1000000ull);
	}

	stop_writer = 1;
	if (pthread_join(th, NULL) != 0)
		die("pthread_join");
	if (nlat == 0)
		die("no reads");

	{
		size_t i;

		for (i = 0; i < nlat; i++)
			sum += lats[i];
	}
	qsort(lats, nlat, sizeof *lats, cmp_u64);
	printf("wbt-close-io: result kernel=%s reads=%zu read_min_us=%" PRIu64
	       " read_mean_us=%" PRIu64 " read_p95_us=%" PRIu64
	       " wb_normal_min=%u wb_normal_max=%u inflight_max=%u"
	       " over_normal=%u samples=%u\n",
	       kernel, nlat, lats[0], sum / nlat, percentile(lats, nlat, 95),
	       wb_min, wb_max, inf_max, over, samples);
	fflush(stdout);
	free(lats);
	free(rbuf);
	close(rfd);
	return 0;
}
