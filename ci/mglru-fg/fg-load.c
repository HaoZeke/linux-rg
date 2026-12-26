// SPDX-License-Identifier: GPL-2.0-only
/*
 * The loads of the guest that run.sh starts.
 *
 *   fg-load passes FILE COUNT
 *       reads FILE from start to end COUNT times
 *   fg-load zipf read|mmap FILE WARMUP OPS THREADS
 *       reads one byte of a random page of FILE, WARMUP times and then OPS
 *       times. The page follows a zipf distribution with an exponent of 0.9,
 *       and the hot pages lie all over the file. The sequence is the same in
 *       each run. Prints the time and the operations per second of OPS
 *   fg-load rotate FILE THREADS SECONDS
 *       writes "1024M swappiness=0" to FILE, a memory.reclaim, in THREADS
 *       threads. Prints the writes per second and the mean time of one
 *   fg-load stress DIR FILE SECONDS THREADS
 *       maps, reads, frees, migrates and splits memory below its limit, while
 *       cgroups come and go below DIR, and reads FILE
 *   fg-load lists
 *       compares nr_active and nr_inactive of anon and file with the pages
 *       that the multi-gen LRU has on its lists. Fails when they still differ
 *       after 50 tries
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE 4096UL
#define MIB (1024UL * 1024)
#define MAX_THREADS 64
#define ZIPF_EXPONENT 0.9

#ifndef MADV_COLLAPSE
#define MADV_COLLAPSE 25
#endif

static void die(const char *what)
{
	perror(what);
	exit(1);
}

static double seconds(void)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return now.tv_sec + now.tv_nsec / 1e9;
}

static uint64_t next_random(uint64_t *state)
{
	uint64_t x = *state;

	x ^= x << 13;
	x ^= x >> 7;
	x ^= x << 17;
	*state = x;
	return x * 0x2545f4914f6cdd1dULL;
}

static int open_file(const char *path, int flags)
{
	int fd = open(path, flags | O_CLOEXEC, 0600);

	if (fd < 0)
		die(path);
	return fd;
}

static unsigned long file_pages(int fd)
{
	struct stat status;

	if (fstat(fd, &status))
		die("fstat");
	return status.st_size / PAGE;
}

static unsigned long number(const char *text)
{
	char *end;
	unsigned long value = strtoul(text, &end, 10);

	if (*end || end == text) {
		fprintf(stderr, "not a number: %s\n", text);
		exit(2);
	}
	return value;
}

static void run_threads(void *(*work)(void *), unsigned long threads)
{
	pthread_t thread[MAX_THREADS];
	unsigned long i;

	if (!threads || threads > MAX_THREADS) {
		fprintf(stderr, "1 to %d threads\n", MAX_THREADS);
		exit(2);
	}
	for (i = 0; i < threads; i++)
		if (pthread_create(&thread[i], NULL, work, (void *)i))
			die("pthread_create");
	for (i = 0; i < threads; i++)
		pthread_join(thread[i], NULL);
}

/* passes */

static void read_pass(int fd)
{
	static char buffer[MIB];
	off_t offset = 0;
	ssize_t length;

	while ((length = pread(fd, buffer, sizeof(buffer), offset)) > 0)
		offset += length;
	if (length < 0)
		die("read");
}

/* zipf */

static double *zipf_sum;
static unsigned long zipf_pages;
static uint32_t *zipf_place;
static int zipf_fd;
static const volatile char *zipf_map;
static unsigned long zipf_quota;
static uint64_t zipf_state[MAX_THREADS];

static void zipf_init(unsigned long pages)
{
	uint64_t state = 0x9e3779b97f4a7c15ULL;
	unsigned long i;
	double sum = 0;

	zipf_pages = pages;
	zipf_sum = malloc(pages * sizeof(*zipf_sum));
	zipf_place = malloc(pages * sizeof(*zipf_place));
	if (!zipf_sum || !zipf_place)
		die("malloc");
	for (i = 0; i < pages; i++) {
		sum += pow(i + 1, -ZIPF_EXPONENT);
		zipf_sum[i] = sum;
		zipf_place[i] = i;
	}
	for (i = pages - 1; i > 0; i--) {
		unsigned long other = next_random(&state) % (i + 1);
		uint32_t place = zipf_place[i];

		zipf_place[i] = zipf_place[other];
		zipf_place[other] = place;
	}
	for (i = 0; i < MAX_THREADS; i++)
		zipf_state[i] = next_random(&state) | 1;
}

static unsigned long zipf_page(uint64_t *state)
{
	double want = (next_random(state) >> 11) * 0x1p-53 * zipf_sum[zipf_pages - 1];
	unsigned long low = 0, high = zipf_pages - 1;

	while (low < high) {
		unsigned long middle = (low + high) / 2;

		if (zipf_sum[middle] < want)
			low = middle + 1;
		else
			high = middle;
	}
	return zipf_place[low];
}

static void *zipf_work(void *arg)
{
	uint64_t *state = &zipf_state[(unsigned long)arg];
	unsigned long i;
	char byte;

	for (i = 0; i < zipf_quota; i++) {
		unsigned long offset = zipf_page(state) * PAGE;

		if (zipf_map)
			(void)zipf_map[offset];
		else if (pread(zipf_fd, &byte, 1, offset) != 1)
			die("pread");
	}
	return NULL;
}

static void zipf(const char *how, const char *path, unsigned long warmup,
		 unsigned long ops, unsigned long threads)
{
	const char *mark = getenv("FG_MARK");
	double start;

	zipf_fd = open_file(path, O_RDONLY);
	zipf_init(file_pages(zipf_fd));
	if (!strcmp(how, "mmap")) {
		zipf_map = mmap(NULL, zipf_pages * PAGE, PROT_READ, MAP_SHARED, zipf_fd, 0);
		if (zipf_map == MAP_FAILED)
			die("mmap");
	}
	zipf_quota = warmup / threads;
	run_threads(zipf_work, threads);

	/* The guest takes its counters here, and starts the rest. */
	if (mark) {
		char byte;
		int fd = open_file(mark, O_WRONLY);

		close(fd);
		fd = open_file(mark, O_RDONLY);
		if (read(fd, &byte, 1) < 0)
			die("mark");
		close(fd);
	}

	zipf_quota = ops / threads;
	start = seconds();
	run_threads(zipf_work, threads);
	start = seconds() - start;
	printf("%.1f %.0f\n", start, zipf_quota * threads / start);
}

/* rotate */

static const char *rotate_path;
static double rotate_end;
static unsigned long rotate_writes;

static void *rotate_work(void *arg)
{
	static const char request[] = "1024M swappiness=0";
	int fd = open_file(rotate_path, O_WRONLY);
	unsigned long writes = 0;

	(void)arg;
	while (seconds() < rotate_end) {
		if (pwrite(fd, request, sizeof(request) - 1, 0) < 0 && errno != EAGAIN)
			die("memory.reclaim");
		writes++;
	}
	__atomic_fetch_add(&rotate_writes, writes, __ATOMIC_RELAXED);
	return NULL;
}

static void rotate(const char *path, unsigned long threads, unsigned long time)
{
	double start = seconds();

	rotate_path = path;
	rotate_end = start + time;
	run_threads(rotate_work, threads);
	start = seconds() - start;
	printf("%.1f %.0f\n", rotate_writes / start, start * threads / rotate_writes * 1e6);
}

/* stress */

static const char *stress_dir;
static const char *stress_file;
static double stress_end;

static void write_text(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);

	/* Any of these may fail: the cgroup is gone, or nothing was reclaimed. */
	if (fd < 0)
		return;
	if (write(fd, text, strlen(text)) < 0)
		errno = 0;
	close(fd);
}

static void touch(char *map, size_t size, int value)
{
	size_t offset;

	for (offset = 0; offset < size; offset += PAGE)
		map[offset] = value;
}

/* One life of a process in a cgroup of its own. */
static void stress_child(uint64_t *state)
{
	static const int advice[] = {
		MADV_COLD, MADV_PAGEOUT, MADV_FREE, MADV_COLLAPSE, MADV_HUGEPAGE,
		MADV_NOHUGEPAGE, MADV_DONTNEED, MADV_WILLNEED,
	};
	size_t size = (4 + next_random(state) % 24) * MIB, length = 0;
	int file = open_file(stress_file, O_RDONLY);
	int shared = memfd_create("stress", MFD_CLOEXEC);
	char *map[3];
	int i;

	if (shared < 0 || ftruncate(shared, size))
		die("memfd");
	map[0] = mmap(NULL, size, PROT_READ | PROT_WRITE,
		      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	map[1] = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE, file, 0);
	map[2] = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, shared, 0);
	for (i = 0; i < 3; i++)
		if (map[i] == MAP_FAILED)
			die("mmap");

	for (i = 0; i < 40 && seconds() < stress_end; i++) {
		uint64_t dice = next_random(state);
		char *area = map[dice % 3];
		size_t from = (dice >> 8) % (size / MIB) * MIB;
		char buffer[64 * 1024];

		length = size - from;
		switch ((dice >> 32) % 7) {
		case 0:
		case 1:
			touch(area + from, length, i);
			break;
		case 2:
			while (length > sizeof(buffer) &&
			       pread(file, buffer, sizeof(buffer), from + length) > 0)
				length -= sizeof(buffer);
			break;
		case 3:
		case 4:
			madvise(area + from, length,
				advice[(dice >> 40) % (sizeof(advice) / sizeof(*advice))]);
			break;
		case 5:
			mlock(area + from, 64 * 1024);
			munlock(area + from, 64 * 1024);
			break;
		case 6:
			write_text("/proc/self/clear_refs", "1");
			break;
		}
	}
}

static void *stress_work(void *arg)
{
	unsigned long id = (unsigned long)arg, round;
	uint64_t state = (id + 1) * 0x9e3779b97f4a7c15ULL;
	char dir[256], path[320];

	for (round = 0; seconds() < stress_end; round++) {
		pid_t child;

		snprintf(dir, sizeof(dir), "%s/%lu-%lu", stress_dir, id, round);
		if (mkdir(dir, 0700))
			die(dir);
		child = fork();
		if (child < 0)
			die("fork");
		if (!child) {
			snprintf(path, sizeof(path), "%s/cgroup.procs", dir);
			write_text(path, "0");
			stress_child(&state);
			_exit(0);
		}
		next_random(&state);
		if (round % 3 == 0) {
			snprintf(path, sizeof(path), "%s/memory.reclaim", dir);
			write_text(path, "8M");
		}
		if (waitpid(child, NULL, 0) < 0)
			die("waitpid");
		/* The page cache is still charged to it, and moves to the parent. */
		while (rmdir(dir) && errno == EBUSY)
			usleep(1000);
	}
	return NULL;
}

/* What an administrator does to the machine meanwhile. */
static void stress_machine(void)
{
	char command[64];
	unsigned long round;

	for (round = 0; seconds() < stress_end; round++) {
		write_text("/proc/sys/vm/compact_memory", "1");
		/* Reclaim that walks the lists of cgroups. */
		write_text("/sys/fs/cgroup/memory.reclaim", "32M");
		snprintf(command, sizeof(command), "%lu", round % 4 == 3 ? 0UL : 7UL);
		write_text("/sys/kernel/mm/lru_gen/enabled", command);
		if (round % 5 == 4)
			write_text("/proc/sys/vm/drop_caches", "1");
		write_text("/sys/kernel/debug/split_huge_pages", "1");
		usleep(300000);
	}
	write_text("/sys/kernel/mm/lru_gen/enabled", "7");
}

static void stress(const char *dir, const char *file, unsigned long time,
		   unsigned long threads)
{
	pid_t machine;

	stress_dir = dir;
	stress_file = file;
	stress_end = seconds() + time;
	machine = fork();
	if (machine < 0)
		die("fork");
	if (!machine) {
		stress_machine();
		_exit(0);
	}
	run_threads(stress_work, threads);
	if (waitpid(machine, NULL, 0) < 0)
		die("waitpid");
}

/* lists */

/* /proc/vmstat has active and inactive pages, lru_gen has the lists. */
static void read_lists(long *counted, long *listed)
{
	char line[512], name[128];
	long value, anon, file;
	unsigned long seq, age;
	FILE *input;

	memset(counted, 0, 2 * sizeof(*counted));
	memset(listed, 0, 2 * sizeof(*listed));
	/* Also adds up what each CPU still has for itself. */
	write_text("/proc/sys/vm/stat_refresh", "1");
	input = fopen("/sys/kernel/debug/lru_gen", "re");
	if (!input)
		die("lru_gen");
	while (fgets(line, sizeof(line), input))
		if (sscanf(line, " %lu %lu %ld %ld", &seq, &age, &anon, &file) == 4) {
			listed[0] += anon;
			listed[1] += file;
		}
	fclose(input);
	input = fopen("/proc/vmstat", "re");
	if (!input)
		die("vmstat");
	while (fgets(line, sizeof(line), input)) {
		if (sscanf(line, "%127s %ld", name, &value) != 2)
			continue;
		if (!strcmp(name, "nr_active_anon") || !strcmp(name, "nr_inactive_anon"))
			counted[0] += value;
		if (!strcmp(name, "nr_active_file") || !strcmp(name, "nr_inactive_file"))
			counted[1] += value;
	}
	fclose(input);
}

static int lists(void)
{
	static const char *const type[] = { "anon", "file" };
	long counted[2], listed[2];
	int i, tries = 0, differ;

	do {
		usleep(100000);
		read_lists(counted, listed);
		differ = counted[0] != listed[0] || counted[1] != listed[1];
	} while (differ && ++tries < 50);
	for (i = 0; i < 2; i++)
		printf("%s: %ld pages are active or inactive, %ld are on the lists\n",
		       type[i], counted[i], listed[i]);
	return differ;
}

int main(int argc, char **argv)
{
	const char *what = argc > 1 ? argv[1] : "";

	if (!strcmp(what, "passes") && argc == 4) {
		int fd = open_file(argv[2], O_RDONLY);
		unsigned long count = number(argv[3]);

		while (count--)
			read_pass(fd);
	} else if (!strcmp(what, "zipf") && argc == 7) {
		zipf(argv[2], argv[3], number(argv[4]), number(argv[5]), number(argv[6]));
	} else if (!strcmp(what, "rotate") && argc == 5) {
		rotate(argv[2], number(argv[3]), number(argv[4]));
	} else if (!strcmp(what, "stress") && argc == 6) {
		stress(argv[2], argv[3], number(argv[4]), number(argv[5]));
	} else if (!strcmp(what, "lists") && argc == 2) {
		return lists();
	} else {
		fprintf(stderr, "usage: see the top of fg-load.c\n");
		return 2;
	}
	return 0;
}
