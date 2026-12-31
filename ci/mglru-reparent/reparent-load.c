// SPDX-License-Identifier: GPL-2.0
/*
 * Remove memory cgroups while other tasks reclaim from their parent.
 *
 *   reparent-load ROUNDS LIMIT RECLAIMERS
 *
 *   /sys/fs/cgroup/rg/parent       holds the page cache of a file on a slow
 *                                  disk that a task keeps rewriting
 *   /sys/fs/cgroup/rg/parent/job   anonymous pages and written file pages,
 *                                  no task left
 *   /sys/fs/cgroup/rg/workers      the tasks that own the memory
 *   /sys/fs/cgroup/rg/side         no memory controller below it
 *
 * RECLAIMERS tasks write to memory.reclaim of the parent without a pause.
 * A dirty page cannot be evicted before it is on the disk, and the page is
 * dirty again by then. Each pass of the reclaim looks at such pages and
 * puts them back, so it takes the LRU lock of the parent all the time.
 * Each round fills a job, moves its task away, and removes the job with
 * rmdir. The kernel then takes the memory cgroup offline in a worker that
 * holds cgroup_mutex. A return probe on mem_cgroup_css_offline() tells when
 * that ends. A second task makes and removes a cgroup below side in a loop.
 * Both need cgroup_mutex, so the slowest call is how long the offlining
 * kept other cgroup operations waiting.
 *
 * When the offlining is not over after LIMIT seconds, the round counts as
 * stalled. The reclaimers are then killed, and the program measures how
 * long the offlining takes without them.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define TOP "/sys/fs/cgroup/rg"
#define PARENT TOP "/parent"
#define JOB PARENT "/job"
#define WORKERS TOP "/workers"
#define SIDE TOP "/side"
#define PROBE SIDE "/probe"
#define DISK "/dev/nullb0"
#define MIB (1024UL * 1024)
#define FILE_BYTES (16 * MIB)
#define REWRITE_US 100000
#define JOB_ANON (1 * MIB)
#define JOB_FILE (1 * MIB)
#define PAGE 4096UL
#define MAX_RECLAIMERS 64
#define WARM_US 2000000
#define SETTLE_MS 120000
#define DRAIN_MS 180000

struct shared {
	volatile unsigned long calls;
	volatile double busy_since;
	volatile double slowest;
};

static struct shared *shared;
static pid_t reclaimers[MAX_RECLAIMERS];
static pid_t writer_pid, side_pid;
static int nr_reclaimers;

static double now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000.0 + ts.tv_nsec / 1000000.0;
}

static void die(const char *what)
{
	printf("FAIL  %s: %s\n", what, strerror(errno));
	exit(1);
}

static int put(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	ssize_t ret;
	int saved;

	if (fd < 0)
		return -1;
	ret = write(fd, text, strlen(text));
	saved = errno;
	close(fd);
	errno = saved;
	return ret < 0 ? -1 : 0;
}

static void must_put(const char *path, const char *text)
{
	if (put(path, text))
		die(path);
}

static void must_mkdir(const char *path)
{
	if (mkdir(path, 0755))
		die(path);
}

static void move_to(const char *procs, pid_t pid)
{
	char text[32];

	snprintf(text, sizeof(text), "%d", (int)pid);
	must_put(procs, text);
}

/* The hits of a probe that init has set, or -1 when it is not there. */
static long hits(const char *event)
{
	char name[128];
	long count, missed, found = -1;
	FILE *f = fopen("/sys/kernel/tracing/kprobe_profile", "r");

	if (!f)
		die("kprobe_profile");
	while (fscanf(f, "%127s %ld %ld", name, &count, &missed) == 3)
		if (!strcmp(name, event))
			found = count;
	fclose(f);
	return found;
}

static long stat_value(const char *path, const char *key)
{
	char name[128];
	long value, found = -1;
	FILE *f = fopen(path, "r");

	if (!f)
		die(path);
	while (fscanf(f, "%127s %ld", name, &value) == 2)
		if (!strcmp(name, key))
			found = value;
	fclose(f);
	return found;
}

static pid_t start(void)
{
	pid_t parent = getpid(), pid;

	fflush(stdout);
	pid = fork();
	if (pid < 0)
		die("fork");
	if (!pid) {
		prctl(PR_SET_PDEATHSIG, SIGKILL);
		if (getppid() != parent)
			_exit(1);
	}
	return pid;
}

static void stop(pid_t *pid)
{
	if (*pid <= 0)
		return;
	kill(*pid, SIGKILL);
	while (waitpid(*pid, NULL, 0) < 0 && errno == EINTR)
		;
	*pid = 0;
}

static int write_pages(int fd, off_t offset, size_t bytes)
{
	static char data[64 * 1024];

	for (size_t i = 0; i < bytes; i += sizeof(data))
		if (pwrite(fd, data, sizeof(data), offset + i) != sizeof(data))
			return -1;
	return 0;
}

/*
 * Start a task that enters the cgroup PROCS, touches ANON bytes of anonymous
 * memory, writes FILE_BYTES to the disk at OFFSET, and is then moved to the
 * workers. The pages stay charged to the first cgroup. With KEEP the task
 * goes on writing the same bytes.
 */
static pid_t fill(const char *procs, size_t anon, size_t file_bytes,
		  off_t offset, int keep)
{
	int ready[2];
	char ch;
	pid_t pid;

	if (pipe(ready))
		die("pipe");
	pid = start();
	if (!pid) {
		volatile unsigned char *map;
		int fd;

		if (put(procs, "0"))
			_exit(2);
		if (anon) {
			map = mmap(NULL, anon, PROT_READ | PROT_WRITE,
				   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
			if (map == MAP_FAILED)
				_exit(3);
			for (size_t i = 0; i < anon; i += PAGE)
				map[i] = 1;
		}
		fd = open(DISK, O_WRONLY | O_CLOEXEC);
		if (fd < 0 || write_pages(fd, offset, file_bytes))
			_exit(4);
		if (write(ready[1], "r", 1) != 1)
			_exit(5);
		while (keep) {
			usleep(REWRITE_US);
			if (write_pages(fd, offset, file_bytes))
				_exit(6);
		}
		for (;;)
			pause();
	}
	close(ready[1]);
	if (read(ready[0], &ch, 1) != 1)
		die("the task did not fill its cgroup");
	close(ready[0]);
	move_to(WORKERS "/cgroup.procs", pid);
	return pid;
}

static void start_reclaim(void)
{
	for (int i = 0; i < nr_reclaimers; i++) {
		reclaimers[i] = start();
		if (reclaimers[i])
			continue;
		while (!put(PARENT "/memory.reclaim", "1M") ||
		       errno == EAGAIN || errno == EINTR)
			;
		_exit(1);
	}
}

static void stop_reclaim(void)
{
	for (int i = 0; i < nr_reclaimers; i++) {
		if (waitpid(reclaimers[i], NULL, WNOHANG)) {
			printf("FAIL  a reclaimer stopped early\n");
			exit(1);
		}
		kill(reclaimers[i], SIGKILL);
	}
	for (int i = 0; i < nr_reclaimers; i++)
		stop(&reclaimers[i]);
}

static void side_call(int make)
{
	double begin = now_ms(), took;

	shared->busy_since = begin;
	if (make ? mkdir(PROBE, 0755) : rmdir(PROBE))
		_exit(1);
	took = now_ms() - begin;
	if (took > shared->slowest)
		shared->slowest = took;
	shared->busy_since = 0;
	shared->calls++;
}

static void start_side(void)
{
	side_pid = start();
	if (side_pid)
		return;
	for (;;) {
		side_call(1);
		side_call(0);
		usleep(1000);
	}
}

static int offline_within(long before, double begin, double limit_ms)
{
	while (hits("offline_ret") <= before) {
		if (now_ms() - begin > limit_ms)
			return 0;
		usleep(500);
	}
	return 1;
}

int main(int argc, char **argv)
{
	int rounds, stalled = 0;
	long has_age, max_ages = 0, total_ages = 0, scanned, left;
	double limit_ms, max_offline = 0, max_side = 0, max_settle = 0;

	if (argc != 4)
		return 2;
	rounds = atoi(argv[1]);
	limit_ms = atof(argv[2]) * 1000;
	nr_reclaimers = atoi(argv[3]);
	if (rounds < 1 || limit_ms <= 0 || nr_reclaimers < 1 ||
	    nr_reclaimers > MAX_RECLAIMERS)
		return 2;
	setvbuf(stdout, NULL, _IOLBF, 0);
	shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE,
		      MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (shared == MAP_FAILED)
		die("mmap");
	if (hits("offline_ret") < 0)
		die("no probe on mem_cgroup_css_offline");
	has_age = hits("age_parent") >= 0;

	must_put("/sys/fs/cgroup/cgroup.subtree_control", "+memory");
	must_mkdir(TOP);
	must_put(TOP "/cgroup.subtree_control", "+memory");
	must_mkdir(PARENT);
	must_mkdir(WORKERS);
	must_mkdir(SIDE);
	writer_pid = fill(PARENT "/cgroup.procs", 0, FILE_BYTES, 0, 1);
	must_put(PARENT "/cgroup.subtree_control", "+memory");
	start_reclaim();
	start_side();
	usleep(WARM_US);

	for (int round = 1; round <= rounds; round++) {
		long done, ages = 0, age_before = 0;
		double begin, offline, settle = 0, side, busy;
		pid_t owner;
		int over;

		must_mkdir(JOB);
		owner = fill(JOB "/cgroup.procs", JOB_ANON, JOB_FILE,
			     FILE_BYTES + (off_t)round * JOB_FILE, 0);
		done = hits("offline_ret");
		if (has_age)
			age_before = hits("age_parent");
		shared->slowest = 0;
		begin = now_ms();
		if (rmdir(JOB))
			die("rmdir of the job");
		over = offline_within(done, begin, limit_ms);
		offline = now_ms() - begin;
		if (has_age)
			ages = hits("age_parent") - age_before;
		busy = shared->busy_since;
		side = shared->slowest;
		if (busy && now_ms() - busy > side)
			side = now_ms() - busy;
		if (!over) {
			double from = now_ms();

			stalled++;
			stop_reclaim();
			if (!offline_within(done, from, SETTLE_MS)) {
				printf("FAIL  the offlining did not end without reclaim\n");
				return 1;
			}
			settle = now_ms() - from;
			start_reclaim();
		}
		stop(&owner);
		printf("mglru-reparent: round=%d stalled=%d offline_ms=%.0f age_calls=%ld other_cgroup_ms=%.0f after_reclaim_stopped_ms=%.0f\n",
		       round, !over, offline, ages, side, settle);
		if (offline > max_offline)
			max_offline = offline;
		if (side > max_side)
			max_side = side;
		if (settle > max_settle)
			max_settle = settle;
		if (ages > max_ages)
			max_ages = ages;
		total_ages += ages;
	}

	/* Once it is on the disk, reclaim has to reach what the jobs left. */
	stop_reclaim();
	scanned = stat_value(PARENT "/memory.stat", "pgscan");
	stop(&side_pid);
	stop(&writer_pid);
	for (double from = now_ms(); now_ms() - from < DRAIN_MS;) {
		put(PARENT "/memory.reclaim", "64M");
		if (!stat_value(PARENT "/memory.stat", "file"))
			break;
		usleep(500000);
	}
	left = stat_value(PARENT "/memory.stat", "file");

	printf("mglru-reparent: result rounds=%d stalled=%d limit_ms=%.0f max_offline_ms=%.0f max_age_calls=%ld age_calls=%ld max_other_cgroup_ms=%.0f max_after_reclaim_stopped_ms=%.0f scanned_pages=%ld other_cgroup_calls=%lu file_left=%ld\n",
	       rounds, stalled, limit_ms, max_offline, max_ages, total_ages,
	       max_side, max_settle, scanned, shared->calls, left);
	return 0;
}
