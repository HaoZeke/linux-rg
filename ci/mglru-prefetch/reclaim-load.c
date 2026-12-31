// SPDX-License-Identifier: GPL-2.0
/*
 * Time multi-threaded reclaim, and time a pointer chase with prefetchw.
 *
 *   reclaim-load THREADS PASSES EACH_MB MAX_MB
 *
 * The chase runs before the caller joins a cgroup. Reclaim then creates
 * /sys/fs/cgroup/mglru-prefetch, sets memory.max to MAX_MB and
 * memory.swap.max to max, moves itself there, and has THREADS threads
 * touch EACH_MB at once for PASSES passes. lock_stat is cleared when
 * that window starts. The lines are:
 *
 *   mglru-prefetch: probe chase_ns=N prefetch_ns=N
 *   mglru-prefetch: reclaim threads=N passes=N reclaim_ms=N pgscan=N \
 *       hold_us=N.NN wait_us=N.NN contentions=N
 *
 * prefetch_ns, hold_us, wait_us, and contentions are the word absent when
 * that measurement did not run. prefetch_ns is absent when prefetchw
 * raises SIGILL. The lock fields are absent when /proc/lock_stat has no
 * lru_lock line.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define NODES 65536
#define CHASE 65536
#define REPS 4

struct node {
	struct node *next;
	unsigned char pad[64 - sizeof(void *)];
};

struct job {
	size_t bytes;
	int passes;
	pthread_barrier_t *bar;
	int rc;
};

static sigjmp_buf ill_buf;

static void on_ill(int sig)
{
	(void)sig;
	siglongjmp(ill_buf, 1);
}

static void die(const char *what)
{
	fprintf(stderr, "reclaim-load: %s: %s\n", what, strerror(errno));
	exit(1);
}

static void write_str(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY);
	size_t len = strlen(text);
	ssize_t n;

	if (fd < 0)
		die(path);
	n = write(fd, text, len);
	if (n < 0 || (size_t)n != len)
		die(path);
	if (close(fd) != 0)
		die(path);
}

static char *read_file(const char *path, size_t *len_out)
{
	int fd = open(path, O_RDONLY);
	char *buf;
	size_t cap = 4096, len = 0;

	if (fd < 0)
		return NULL;
	buf = malloc(cap);
	if (!buf)
		die("malloc");
	for (;;) {
		ssize_t n;

		if (len + 4096 > cap) {
			cap *= 2;
			buf = realloc(buf, cap);
			if (!buf)
				die("realloc");
		}
		n = read(fd, buf + len, cap - len - 1);
		if (n < 0)
			die(path);
		if (n == 0)
			break;
		len += (size_t)n;
	}
	buf[len] = 0;
	close(fd);
	if (len_out)
		*len_out = len;
	return buf;
}

static unsigned long long now_ns(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		die("clock_gettime");
	return (unsigned long long)ts.tv_sec * 1000000000ull +
		(unsigned long long)ts.tv_nsec;
}

static int prefetch_legal(void)
{
	struct sigaction sa, old;
	unsigned char buf[64];
	int ok;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_ill;
	sigemptyset(&sa.sa_mask);
	if (sigaction(SIGILL, &sa, &old) != 0)
		die("sigaction");
	if (sigsetjmp(ill_buf, 1) != 0) {
		sigaction(SIGILL, &old, NULL);
		return 0;
	}
	asm volatile("prefetchw (%0)" :: "r"(buf) : "memory");
	ok = 1;
	sigaction(SIGILL, &old, NULL);
	return ok;
}

static void prefetchw_at(const void *p)
{
	asm volatile("prefetchw (%0)" :: "r"(p) : "memory");
}

static unsigned long chase(struct node *start, int use_prefetch, int steps)
{
	struct node *n = start;
	int i;

	for (i = 0; i < steps; i++) {
		struct node *next = n->next;

		if (use_prefetch)
			prefetchw_at(next->next);
		n = next;
	}
	return (unsigned long)n;
}

static void link_nodes(struct node *nodes, int n)
{
	int *order = malloc((size_t)n * sizeof(*order));
	unsigned x = 1;
	int i;

	if (!order)
		die("malloc");
	for (i = 0; i < n; i++)
		order[i] = i;
	for (i = n - 1; i > 0; i--) {
		int j = (int)(x % (unsigned)(i + 1));
		int tmp = order[i];

		order[i] = order[j];
		order[j] = tmp;
		x = x * 1103515245u + 12345u;
	}
	for (i = 0; i < n; i++)
		nodes[order[i]].next = &nodes[order[(i + 1) % n]];
	free(order);
}

static void run_probe(void)
{
	struct node *nodes;
	unsigned long long best_plain = ~0ull, best_pref = ~0ull;
	unsigned long sink = 0;
	int legal, rep;

	nodes = mmap(NULL, sizeof(*nodes) * NODES, PROT_READ | PROT_WRITE,
		     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (nodes == MAP_FAILED)
		die("probe mmap");
	link_nodes(nodes, NODES);
	legal = prefetch_legal();
	/* One pass fills whatever the host keeps warm. The minimum of the
	 * later passes is the number this line reports.
	 */
	sink += chase(nodes, 0, CHASE);
	if (legal)
		sink += chase(nodes, 1, CHASE);
	for (rep = 0; rep < REPS; rep++) {
		unsigned long long t0, dt;

		t0 = now_ns();
		sink += chase(nodes, 0, CHASE);
		dt = now_ns() - t0;
		if (dt < best_plain)
			best_plain = dt;
		if (!legal)
			continue;
		t0 = now_ns();
		sink += chase(nodes, 1, CHASE);
		dt = now_ns() - t0;
		if (dt < best_pref)
			best_pref = dt;
	}
	if (munmap(nodes, sizeof(*nodes) * NODES) != 0)
		die("munmap");
	if (legal)
		printf("mglru-prefetch: probe chase_ns=%llu prefetch_ns=%llu sink=%lu\n",
		       best_plain, best_pref, sink);
	else
		printf("mglru-prefetch: probe chase_ns=%llu prefetch_ns=absent sink=%lu\n",
		       best_plain, sink);
	fflush(stdout);
}

static void *worker(void *arg)
{
	struct job *job = arg;
	unsigned char *p;
	int pass;
	size_t i;

	p = mmap(NULL, job->bytes, PROT_READ | PROT_WRITE,
		 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED) {
		__atomic_store_n(&job->rc, 1, __ATOMIC_RELAXED);
		pthread_barrier_wait(job->bar);
		pthread_barrier_wait(job->bar);
		return NULL;
	}
	if (madvise(p, job->bytes, MADV_NOHUGEPAGE) != 0 && errno != EINVAL) {
		__atomic_store_n(&job->rc, 2, __ATOMIC_RELAXED);
		pthread_barrier_wait(job->bar);
		pthread_barrier_wait(job->bar);
		return NULL;
	}
	pthread_barrier_wait(job->bar);
	for (pass = 0; pass < job->passes; pass++) {
		for (i = 0; i < job->bytes; i += 4096)
			p[i] ^= (unsigned char)(pass + 1);
	}
	pthread_barrier_wait(job->bar);
	return NULL;
}

static int parse_centi(const char *s, long long *out)
{
	long long whole = 0, frac = 0, digits = 0;
	int sign = 1;

	if (*s == '-') {
		sign = -1;
		s++;
	}
	if (*s < '0' || *s > '9')
		return -1;
	while (*s >= '0' && *s <= '9') {
		whole = whole * 10 + (*s - '0');
		s++;
	}
	if (*s == '.') {
		s++;
		while (*s >= '0' && *s <= '9' && digits < 2) {
			frac = frac * 10 + (*s - '0');
			digits++;
			s++;
		}
	}
	while (digits < 2) {
		frac *= 10;
		digits++;
	}
	*out = sign * (whole * 100 + frac);
	return 0;
}

static void format_centi(long long v, char *buf, size_t cap)
{
	long long a = v < 0 ? -v : v;

	snprintf(buf, cap, "%s%lld.%02lld", v < 0 ? "-" : "", a / 100, a % 100);
}

static void read_lock(char *hold, char *wait, char *cont, size_t cap)
{
	char *text = read_file("/proc/lock_stat", NULL);
	long long hold_c = 0, wait_c = 0, contentions = 0;
	int found = 0;
	char *line, *save = NULL;

	snprintf(hold, cap, "absent");
	snprintf(wait, cap, "absent");
	snprintf(cont, cap, "absent");
	if (!text)
		return;
	for (line = strtok_r(text, "\n", &save); line;
	     line = strtok_r(NULL, "\n", &save)) {
		char *tok[16];
		int n = 0;
		char *p, *ts = NULL;

		if (!strstr(line, "lru_lock"))
			continue;
		for (p = strtok_r(line, " \t", &ts); p && n < 16;
		     p = strtok_r(NULL, " \t", &ts))
			tok[n++] = p;
		if (n < 13 || !strstr(tok[0], "lru_lock"))
			continue;
		{
			long long c, w, h;

			if (parse_centi(tok[2], &c) || parse_centi(tok[5], &w) ||
			    parse_centi(tok[11], &h))
				continue;
			/* contentions is a count. A decimal is still accepted. */
			contentions += c / 100;
			wait_c += w;
			hold_c += h;
			found = 1;
		}
	}
	free(text);
	if (!found)
		return;
	format_centi(hold_c, hold, cap);
	format_centi(wait_c, wait, cap);
	snprintf(cont, cap, "%lld", contentions);
}

static unsigned long read_pgscan(void)
{
	char *text = read_file("/sys/fs/cgroup/mglru-prefetch/memory.stat", NULL);
	unsigned long anon = 0, file = 0, saw_a = 0, saw_f = 0;
	char *line, *save = NULL;

	if (!text)
		die("memory.stat");
	for (line = strtok_r(text, "\n", &save); line;
	     line = strtok_r(NULL, "\n", &save)) {
		unsigned long v;

		if (sscanf(line, "pgscan_anon %lu", &v) == 1) {
			anon = v;
			saw_a = 1;
		} else if (sscanf(line, "pgscan_file %lu", &v) == 1) {
			file = v;
			saw_f = 1;
		}
	}
	free(text);
	if (!saw_a || !saw_f)
		die("pgscan");
	return anon + file;
}

static void setup_cgroup(long max_mb)
{
	char buf[64];

	if (mkdir("/sys/fs/cgroup/mglru-prefetch", 0755) != 0 &&
	    errno != EEXIST)
		die("mkdir cgroup");
	write_str("/sys/fs/cgroup/cgroup.subtree_control", "+memory");
	snprintf(buf, sizeof(buf), "%ldM", max_mb);
	write_str("/sys/fs/cgroup/mglru-prefetch/memory.max", buf);
	write_str("/sys/fs/cgroup/mglru-prefetch/memory.swap.max", "max");
	snprintf(buf, sizeof(buf), "%d", getpid());
	write_str("/sys/fs/cgroup/mglru-prefetch/cgroup.procs", buf);
}

int main(int argc, char **argv)
{
	int threads, passes, i, rc = 0;
	long each_mb, max_mb;
	struct job job;
	pthread_t *ids;
	pthread_barrier_t bar;
	unsigned long long t0, ms;
	unsigned long pgscan;
	char hold[64], wait[64], cont[64];

	if (argc != 5) {
		fprintf(stderr, "usage: reclaim-load THREADS PASSES EACH_MB MAX_MB\n");
		return 2;
	}
	threads = atoi(argv[1]);
	passes = atoi(argv[2]);
	each_mb = atol(argv[3]);
	max_mb = atol(argv[4]);
	if (threads < 2 || passes < 1 || each_mb < 1 || max_mb < 1) {
		fprintf(stderr, "reclaim-load: bad arguments\n");
		return 2;
	}
	run_probe();
	setup_cgroup(max_mb);
	{
		int fd = open("/proc/sys/kernel/lock_stat", O_WRONLY);

		if (fd >= 0) {
			if (write(fd, "1", 1) != 1)
				die("enable lock_stat");
			close(fd);
		}
	}
	write_str("/proc/lock_stat", "0");
	job.bytes = (size_t)each_mb << 20;
	job.passes = passes;
	job.bar = &bar;
	job.rc = 0;
	if (pthread_barrier_init(&bar, NULL, (unsigned)threads + 1) != 0)
		die("barrier");
	ids = calloc((size_t)threads, sizeof(*ids));
	if (!ids)
		die("calloc");
	for (i = 0; i < threads; i++) {
		if (pthread_create(&ids[i], NULL, worker, &job) != 0)
			die("pthread_create");
	}
	pthread_barrier_wait(&bar);
	t0 = now_ns();
	pthread_barrier_wait(&bar);
	ms = (now_ns() - t0) / 1000000ull;
	for (i = 0; i < threads; i++)
		pthread_join(ids[i], NULL);
	if (job.rc != 0) {
		fprintf(stderr, "reclaim-load: worker failed %d\n", job.rc);
		return 1;
	}
	pgscan = read_pgscan();
	read_lock(hold, wait, cont, sizeof(hold));
	printf("mglru-prefetch: reclaim threads=%d passes=%d reclaim_ms=%llu pgscan=%lu hold_us=%s wait_us=%s contentions=%s\n",
	       threads, passes, ms, pgscan, hold, wait, cont);
	fflush(stdout);
	return rc;
}
