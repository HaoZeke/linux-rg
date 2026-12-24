/* Time FUSE calls and print one JSON record per workload.
 *
 *   work prep ROOT
 *   work run ROUND MODE MNT PID
 *
 * MODE is std or uring. Each workload runs until it has lasted 2 seconds
 * and made 800 calls, and stops at 8 seconds. Attribute cache and the page
 * cache are off in the daemon flags, so each call reaches the daemon.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define NMETA 4096
#define NSMALL 2048
#define SMALL_B 4096
#define LARGE (128 * 1024 * 1024)
#define SEQ_B (1024 * 1024)
#define RAND4 4096
#define RAND128 (128 * 1024)
#define MIN_SEC 2.0
#define MAX_SEC 8.0
#define MIN_OPS 800
#define MAX_SAMPLES 1000000

struct ctx {
	const char *mnt;
	char *buf;
	size_t buf_n;
	int fd;
	int idx;
	uint64_t off;
	uint64_t bytes;
	uint64_t rng;
};

static atomic_int sampling;
static atomic_int waiting_peak;

static uint64_t xorshift(uint64_t *s)
{
	uint64_t x = *s;

	x ^= x >> 12;
	x ^= x << 25;
	x ^= x >> 27;
	*s = x;
	return x * 0x2545F4914F6CDD1DULL;
}

static uint64_t elapsed_ns(const struct timespec *a, const struct timespec *b)
{
	time_t ds = b->tv_sec - a->tv_sec;
	long dns = b->tv_nsec - a->tv_nsec;

	if (dns < 0) {
		ds--;
		dns += 1000000000L;
	}
	return (uint64_t)ds * 1000000000ULL + (uint64_t)dns;
}

static double elapsed_s(const struct timespec *a, const struct timespec *b)
{
	return (double)elapsed_ns(a, b) / 1e9;
}

static int mkdir_p(char *path)
{
	char *p;

	for (p = path + 1; *p; p++) {
		if (*p != '/')
			continue;
		*p = 0;
		if (mkdir(path, 0755) != 0 && errno != EEXIST)
			return -1;
		*p = '/';
	}
	if (mkdir(path, 0755) != 0 && errno != EEXIST)
		return -1;
	return 0;
}

static void meta_path(char *buf, size_t n, const char *root, int i)
{
	snprintf(buf, n,
		 "%s/meta/software/linux/x86_64/stack%d/pkg%d/ver%d/lib/python/site/p%d/f%04d",
		 root, i % 4, (i / 4) % 8, (i / 32) % 4, (i / 128) % 8, i);
}

static void small_path(char *buf, size_t n, const char *root, int i)
{
	snprintf(buf, n, "%s/small/pkg%02d/mod%04d.py", root, i % 32, i);
}

static int parent_dir(char *path)
{
	char *slash = strrchr(path, '/');

	if (slash == NULL || slash == path)
		return -1;
	*slash = 0;
	if (mkdir_p(path) != 0)
		return -1;
	*slash = '/';
	return 0;
}

static int write_file(const char *path, const char *buf, size_t n)
{
	int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
	size_t off = 0;

	if (fd < 0)
		return -1;
	while (off < n) {
		ssize_t w = write(fd, buf + off, n - off);

		if (w <= 0) {
			close(fd);
			return -1;
		}
		off += (size_t)w;
	}
	if (close(fd) != 0)
		return -1;
	return 0;
}

static int prep(const char *root)
{
	char path[192];
	char *block;
	int i;

	snprintf(path, sizeof path, "%s/meta", root);
	if (mkdir_p(path) != 0)
		return -1;
	snprintf(path, sizeof path, "%s/small", root);
	if (mkdir_p(path) != 0)
		return -1;
	snprintf(path, sizeof path, "%s/large", root);
	if (mkdir_p(path) != 0)
		return -1;
	for (i = 0; i < NMETA; i++) {
		meta_path(path, sizeof path, root, i);
		if (parent_dir(path) != 0 || write_file(path, "", 0) != 0)
			return -1;
	}
	block = malloc(SMALL_B);
	if (block == NULL)
		return -1;
	memset(block, 'a', SMALL_B);
	for (i = 0; i < NSMALL; i++) {
		small_path(path, sizeof path, root, i);
		block[0] = (char)('a' + (i % 26));
		if (parent_dir(path) != 0 || write_file(path, block, SMALL_B) != 0) {
			free(block);
			return -1;
		}
	}
	free(block);
	block = malloc(SEQ_B);
	if (block == NULL)
		return -1;
	memset(block, 'b', SEQ_B);
	snprintf(path, sizeof path, "%s/large/blob", root);
	{
		int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
		size_t left = LARGE;

		if (fd < 0) {
			free(block);
			return -1;
		}
		while (left) {
			size_t chunk = left < SEQ_B ? left : SEQ_B;
			ssize_t w = write(fd, block, chunk);

			if (w <= 0) {
				close(fd);
				free(block);
				return -1;
			}
			left -= (size_t)w;
		}
		if (close(fd) != 0) {
			free(block);
			return -1;
		}
	}
	free(block);
	printf("{\"kind\":\"shape\",\"meta\":%d,\"small\":%d,\"small_b\":%d,"
	       "\"large\":%d,\"seq_b\":%d,\"rand4\":%d,\"rand128\":%d,"
	       "\"min_s\":2,\"max_s\":8,\"min_ops\":%d}\n",
	       NMETA, NSMALL, SMALL_B, LARGE, SEQ_B, RAND4, RAND128, MIN_OPS);
	return 0;
}

static int read_cpu(unsigned long long *total, unsigned long long *steal)
{
	FILE *fp = fopen("/proc/stat", "r");
	char line[256];
	unsigned long long user, nice, sys, idle, iowait, irq, soft, st;

	if (fp == NULL)
		return -1;
	if (fgets(line, sizeof line, fp) == NULL) {
		fclose(fp);
		return -1;
	}
	fclose(fp);
	if (sscanf(line, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
		   &user, &nice, &sys, &idle, &iowait, &irq, &soft, &st) != 8)
		return -1;
	*total = user + nice + sys + idle + iowait + irq + soft + st;
	*steal = st;
	return 0;
}

static int read_ticks(int pid, unsigned long long *ticks)
{
	char path[64], line[512], *p;
	FILE *fp;
	unsigned long long ut, st;

	snprintf(path, sizeof path, "/proc/%d/stat", pid);
	fp = fopen(path, "r");
	if (fp == NULL)
		return -1;
	if (fgets(line, sizeof line, fp) == NULL) {
		fclose(fp);
		return -1;
	}
	fclose(fp);
	p = strrchr(line, ')');
	if (p == NULL)
		return -1;
	/* utime and stime are fields 14 and 15, which are the 12th and 13th
	 * numbers after the command in parentheses. */
	if (sscanf(p + 2,
		   "%*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %llu %llu",
		   &ut, &st) != 2)
		return -1;
	*ticks = ut + st;
	return 0;
}

static int read_io(int pid, unsigned long long *syscr, unsigned long long *syscw,
		   unsigned long long *read_b, unsigned long long *write_b)
{
	char path[64], line[128];
	FILE *fp;

	*syscr = *syscw = *read_b = *write_b = 0;
	snprintf(path, sizeof path, "/proc/%d/io", pid);
	fp = fopen(path, "r");
	if (fp == NULL)
		return -1;
	while (fgets(line, sizeof line, fp) != NULL) {
		unsigned long long v;

		if (sscanf(line, "syscr: %llu", &v) == 1)
			*syscr = v;
		else if (sscanf(line, "syscw: %llu", &v) == 1)
			*syscw = v;
		else if (sscanf(line, "read_bytes: %llu", &v) == 1)
			*read_b = v;
		else if (sscanf(line, "write_bytes: %llu", &v) == 1)
			*write_b = v;
	}
	fclose(fp);
	return 0;
}

static int read_rss(int pid, int *kb)
{
	char path[64], line[128];
	FILE *fp;

	snprintf(path, sizeof path, "/proc/%d/status", pid);
	fp = fopen(path, "r");
	if (fp == NULL)
		return -1;
	*kb = -1;
	while (fgets(line, sizeof line, fp) != NULL) {
		int v;

		if (sscanf(line, "VmHWM: %d", &v) == 1) {
			*kb = v;
			break;
		}
	}
	fclose(fp);
	return *kb < 0 ? -1 : 0;
}

static int count_uring(int pid)
{
	char dir[64], link[320], buf[128];
	DIR *dp;
	struct dirent *de;
	int n = 0;

	snprintf(dir, sizeof dir, "/proc/%d/fd", pid);
	dp = opendir(dir);
	if (dp == NULL)
		return -1;
	while ((de = readdir(dp)) != NULL) {
		ssize_t got;

		if (de->d_name[0] == '.')
			continue;
		snprintf(link, sizeof link, "%s/%s", dir, de->d_name);
		got = readlink(link, buf, sizeof buf - 1);
		if (got < 0)
			continue;
		buf[got] = 0;
		if (strstr(buf, "io_uring") != NULL)
			n++;
	}
	closedir(dp);
	return n;
}

static int fuse_dir(char *dir, size_t n)
{
	DIR *dp = opendir("/sys/fs/fuse/connections");
	struct dirent *de;
	int rc = -1;

	if (dp == NULL)
		return -1;
	while ((de = readdir(dp)) != NULL) {
		if (de->d_name[0] < '0' || de->d_name[0] > '9')
			continue;
		snprintf(dir, n, "/sys/fs/fuse/connections/%s", de->d_name);
		rc = 0;
		break;
	}
	closedir(dp);
	return rc;
}

static int read_num(const char *path, long long *out)
{
	FILE *fp = fopen(path, "r");
	int rc;

	if (fp == NULL)
		return -1;
	rc = fscanf(fp, "%lld", out) == 1 ? 0 : -1;
	fclose(fp);
	return rc;
}

static void *wait_thread(void *arg)
{
	(void)arg;
	while (atomic_load(&sampling)) {
		char dir[288], path[320];
		long long v = 0;

		if (fuse_dir(dir, sizeof dir) == 0) {
			snprintf(path, sizeof path, "%s/waiting", dir);
			if (read_num(path, &v) == 0) {
				int cur = atomic_load(&waiting_peak);

				while (v > cur &&
				       !atomic_compare_exchange_weak(
					       &waiting_peak, &cur, (int)v))
					;
			}
		}
		usleep(2000);
	}
	return NULL;
}

static int cmp_u64(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a;
	uint64_t y = *(const uint64_t *)b;

	return (x > y) - (x < y);
}

static int op_meta(struct ctx *c)
{
	char path[192];
	struct stat st;

	meta_path(path, sizeof path, c->mnt, c->idx % NMETA);
	c->idx++;
	return lstat(path, &st) == 0 ? 0 : -1;
}

static int op_small(struct ctx *c)
{
	char path[192];
	ssize_t n;
	int fd;

	small_path(path, sizeof path, c->mnt, c->idx % NSMALL);
	c->idx++;
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	n = read(fd, c->buf, SMALL_B);
	close(fd);
	if (n < 0)
		return -1;
	c->bytes += (uint64_t)n;
	return 0;
}

static int op_seq(struct ctx *c)
{
	ssize_t n;

	if (c->off + SEQ_B > LARGE)
		c->off = 0;
	n = pread(c->fd, c->buf, SEQ_B, (off_t)c->off);
	if (n < 0)
		return -1;
	c->off += (uint64_t)n;
	c->bytes += (uint64_t)n;
	return 0;
}

static int op_rand(struct ctx *c, size_t len)
{
	uint64_t slots = LARGE / len;
	uint64_t slot = xorshift(&c->rng) % slots;
	ssize_t n = pread(c->fd, c->buf, len, (off_t)(slot * len));

	if (n < 0)
		return -1;
	c->bytes += (uint64_t)n;
	return 0;
}

static int op_r4(struct ctx *c)
{
	return op_rand(c, RAND4);
}

static int op_r128(struct ctx *c)
{
	return op_rand(c, RAND128);
}

static int warmup(struct ctx *c)
{
	char path[192];
	struct stat st;
	int fd;
	char tmp[64];

	meta_path(path, sizeof path, c->mnt, 0);
	if (lstat(path, &st) != 0)
		return -1;
	small_path(path, sizeof path, c->mnt, 0);
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	if (read(fd, tmp, sizeof tmp) < 0) {
		close(fd);
		return -1;
	}
	close(fd);
	if (pread(c->fd, tmp, sizeof tmp, 0) < 0)
		return -1;
	return 0;
}

static int one(struct ctx *c, int (*op)(struct ctx *), const char *work,
	       int round, const char *mode, int pid, int param, int uring_fds)
{
	uint64_t *lat = NULL;
	size_t n = 0, cap = 0;
	struct timespec t0, t1, a, b;
	unsigned long long cpu0 = 0, cpu1 = 0, steal0 = 0, steal1 = 0;
	unsigned long long tick0 = 0, tick1 = 0;
	unsigned long long scr0 = 0, scr1 = 0, scw0 = 0, scw1 = 0;
	unsigned long long rb0 = 0, rb1 = 0, wb0 = 0, wb1 = 0;
	long hz = sysconf(_SC_CLK_TCK);
	pthread_t thread;
	double sec, steal = 0, cpu_s = 0;
	double med_us, p99_us;
	int rss = -1, waiting, bg = -1, cong = -1;
	char dir[288], path[320];
	size_t i;

	c->bytes = 0;
	c->idx = 0;
	c->off = 0;
	atomic_store(&waiting_peak, 0);
	if (read_cpu(&cpu0, &steal0) != 0 || read_ticks(pid, &tick0) != 0 ||
	    read_io(pid, &scr0, &scw0, &rb0, &wb0) != 0)
		return -1;
	atomic_store(&sampling, 1);
	if (pthread_create(&thread, NULL, wait_thread, NULL) != 0)
		return -1;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (;;) {
		uint64_t dt;

		clock_gettime(CLOCK_MONOTONIC, &t1);
		sec = elapsed_s(&t0, &t1);
		if (sec >= MAX_SEC)
			break;
		if (sec >= MIN_SEC && n >= MIN_OPS)
			break;
		if (n >= MAX_SAMPLES)
			break;
		clock_gettime(CLOCK_MONOTONIC, &a);
		if (op(c) != 0) {
			atomic_store(&sampling, 0);
			pthread_join(thread, NULL);
			free(lat);
			return -1;
		}
		clock_gettime(CLOCK_MONOTONIC, &b);
		dt = elapsed_ns(&a, &b);
		if (n == cap) {
			size_t next = cap ? cap * 2 : 4096;
			uint64_t *grown = realloc(lat, next * sizeof *lat);

			if (grown == NULL) {
				atomic_store(&sampling, 0);
				pthread_join(thread, NULL);
				free(lat);
				return -1;
			}
			lat = grown;
			cap = next;
		}
		lat[n++] = dt;
	}
	clock_gettime(CLOCK_MONOTONIC, &t1);
	sec = elapsed_s(&t0, &t1);
	atomic_store(&sampling, 0);
	pthread_join(thread, NULL);
	if (n == 0 || sec <= 0) {
		free(lat);
		return -1;
	}
	if (read_cpu(&cpu1, &steal1) != 0 || read_ticks(pid, &tick1) != 0 ||
	    read_io(pid, &scr1, &scw1, &rb1, &wb1) != 0 || read_rss(pid, &rss) != 0) {
		free(lat);
		return -1;
	}
	if (cpu1 > cpu0)
		steal = (double)(steal1 - steal0) / (double)(cpu1 - cpu0);
	if (hz > 0)
		cpu_s = (double)(tick1 - tick0) / (double)hz;
	qsort(lat, n, sizeof *lat, cmp_u64);
	i = n / 2;
	if (n % 2)
		med_us = (double)lat[i] / 1000.0;
	else
		med_us = ((double)lat[i - 1] + (double)lat[i]) / 2000.0;
	i = (n * 99 + 99) / 100;
	if (i == 0)
		i = 1;
	p99_us = (double)lat[i - 1] / 1000.0;
	free(lat);
	waiting = atomic_load(&waiting_peak);
	if (fuse_dir(dir, sizeof dir) == 0) {
		long long v;

		snprintf(path, sizeof path, "%s/max_background", dir);
		if (read_num(path, &v) == 0)
			bg = (int)v;
		snprintf(path, sizeof path, "%s/congestion_threshold", dir);
		if (read_num(path, &v) == 0)
			cong = (int)v;
	}
	printf("{\"kind\":\"run\",\"round\":%d,\"mode\":\"%s\",\"work\":\"%s\","
	       "\"ops\":%zu,\"sec\":%.6f,\"bytes\":%llu,"
	       "\"median_us\":%.3f,\"p99_us\":%.3f,\"rss_kb\":%d,"
	       "\"steal\":%.6f,\"uring_fds\":%d,\"waiting\":%d,"
	       "\"max_background\":%d,\"congestion\":%d,"
	       "\"syscr\":%llu,\"syscw\":%llu,"
	       "\"read_bytes\":%llu,\"write_bytes\":%llu,"
	       "\"daemon_cpu_s\":%.6f,\"param\":%d}\n",
	       round, mode, work, n, sec, (unsigned long long)c->bytes, med_us,
	       p99_us, rss, steal, uring_fds, waiting, bg, cong,
	       (unsigned long long)(scr1 - scr0),
	       (unsigned long long)(scw1 - scw0),
	       (unsigned long long)(rb1 - rb0),
	       (unsigned long long)(wb1 - wb0), cpu_s, param);
	fflush(stdout);
	return 0;
}

static int read_param(int *param)
{
	FILE *fp = fopen("/sys/module/fuse/parameters/enable_uring", "r");
	char buf[8];

	if (fp == NULL)
		return -1;
	if (fgets(buf, sizeof buf, fp) == NULL) {
		fclose(fp);
		return -1;
	}
	fclose(fp);
	if (buf[0] == 'Y' || buf[0] == '1')
		*param = 1;
	else if (buf[0] == 'N' || buf[0] == '0')
		*param = 0;
	else
		return -1;
	return 0;
}

static int run(int round, const char *mode, const char *mnt, int pid)
{
	struct ctx c;
	char path[192];
	int param = 0, fds = -1, spins = 0, want;

	if (strcmp(mode, "std") != 0 && strcmp(mode, "uring") != 0)
		return -1;
	want = mode[0] == 'u';
	if (read_param(&param) != 0 || param != want) {
		fprintf(stderr, "enable_uring is not %d\n", want);
		return -1;
	}
	for (;;) {
		fds = count_uring(pid);
		if (fds < 0)
			return -1;
		if (want ? fds > 0 : fds == 0)
			break;
		if (++spins > 30) {
			fprintf(stderr, "io_uring fds %d for %s\n", fds, mode);
			return -1;
		}
		usleep(100000);
	}
	memset(&c, 0, sizeof c);
	c.mnt = mnt;
	c.buf_n = SEQ_B;
	c.buf = malloc(c.buf_n);
	c.rng = 0x123456789abcdefULL;
	if (c.buf == NULL)
		return -1;
	snprintf(path, sizeof path, "%s/large/blob", mnt);
	c.fd = open(path, O_RDONLY);
	if (c.fd < 0 || warmup(&c) != 0) {
		free(c.buf);
		return -1;
	}
	if (one(&c, op_meta, "meta", round, mode, pid, param, fds) != 0 ||
	    one(&c, op_small, "small", round, mode, pid, param, fds) != 0 ||
	    one(&c, op_seq, "seq", round, mode, pid, param, fds) != 0 ||
	    one(&c, op_r4, "rand4k", round, mode, pid, param, fds) != 0 ||
	    one(&c, op_r128, "rand128k", round, mode, pid, param, fds) != 0) {
		close(c.fd);
		free(c.buf);
		return -1;
	}
	close(c.fd);
	free(c.buf);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc == 3 && strcmp(argv[1], "prep") == 0)
		return prep(argv[2]) == 0 ? 0 : 1;
	if (argc == 6 && strcmp(argv[1], "run") == 0) {
		char *end = NULL;
		long round = strtol(argv[2], &end, 10);
		long pid;

		if (end == argv[2] || *end != 0 || round < 0)
			return 2;
		end = NULL;
		pid = strtol(argv[5], &end, 10);
		if (end == argv[5] || *end != 0 || pid <= 0)
			return 2;
		return run((int)round, argv[3], argv[4], (int)pid) == 0 ? 0 : 1;
	}
	fprintf(stderr, "usage: work prep ROOT | work run ROUND MODE MNT PID\n");
	return 2;
}
