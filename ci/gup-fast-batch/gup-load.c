/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The loads of ci/gup-fast-batch. Each maps a buffer, fills it with a pattern,
 * gives it to a system call that takes the pages with GUP-fast, and compares
 * what arrived. Kprobes count the calls that take references.
 *
 *   gup-load write DEVICE anon|shared|order0   O_DIRECT write, FOLL_PIN
 *   gup-load splice anon|shared|order0         vmsplice, FOLL_GET
 *   gup-load partial DEVICE                    folios that are half exclusive
 *   gup-load race DEVICE anon|shared SECONDS   the mapping changes meanwhile
 *   gup-load speed anon|order0 ROUNDS          the ioctls of gup_test
 *
 * The init script creates the kprobes and their histograms, and allows
 * folios of 64 KiB for memory with MADV_HUGEPAGE, which only the buffer has.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef MADV_COLLAPSE
#define MADV_COLLAPSE 25
#endif

#define PAGE 4096UL
#define FOLIO_PAGES 16UL
#define FOLIO (FOLIO_PAGES * PAGE)
#define HUGE (2UL << 20)
#define SIZE (16UL << 20)
#define PAGES (SIZE / PAGE)
#define FOLIOS (SIZE / FOLIO)
#define CHUNK (1UL << 20)
#define WORDS (PAGE / sizeof(uint64_t))

#define TRACING "/sys/kernel/tracing/events/gup"
#define CLEAR "hist:keys=refs:clear if comm == \"gup-load\""
#define MAX_REFS 513

/* include/uapi/linux/kernel-page-flags.h */
#define KPF_REFERENCED 2
#define KPF_ACTIVE 6
#define KPF_COMPOUND_HEAD 15
#define KPF_COMPOUND_TAIL 16

static void die(const char *format, ...)
{
	va_list args;

	va_start(args, format);
	printf("FAIL  ");
	vprintf(format, args);
	printf(": %s\n", strerror(errno));
	va_end(args);
	exit(1);
}

static uint64_t pattern(size_t word)
{
	return (word + 1) * 0x9e3779b97f4a7c15UL | 1;
}

static void fill(uint64_t *buffer, size_t bytes)
{
	for (size_t i = 0; i < bytes / sizeof(*buffer); i++)
		buffer[i] = pattern(i);
}

/*
 * The number of wrong words. With "zeros" a word can be 0 as well, which is
 * what MADV_DONTNEED leaves in anonymous memory.
 */
static size_t wrong(const uint64_t *data, size_t offset, size_t bytes, int zeros)
{
	size_t first = offset / sizeof(*data), count = 0;

	for (size_t i = 0; i < bytes / sizeof(*data); i++)
		if (data[i] != pattern(first + i) && !(zeros && !data[i]))
			count++;
	return count;
}

static void *map(size_t bytes, int flags)
{
	char *area = mmap(NULL, bytes + HUGE, PROT_NONE,
			  MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	void *aligned;

	if (area == MAP_FAILED)
		die("mmap");
	aligned = (void *)(((uintptr_t)area + HUGE - 1) & ~(HUGE - 1));
	if (mmap(aligned, bytes, PROT_READ | PROT_WRITE,
		 flags | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
		die("mmap");
	return aligned;
}

static void *map_kind(const char *kind)
{
	int shared = !strcmp(kind, "shared");
	void *buffer = map(SIZE, shared ? MAP_SHARED : MAP_PRIVATE);

	if (strcmp(kind, "order0") && madvise(buffer, SIZE, MADV_HUGEPAGE))
		die("MADV_HUGEPAGE");
	fill(buffer, SIZE);
	return buffer;
}

static void read_at(const char *path, void *data, size_t bytes, off_t offset)
{
	int fd = open(path, O_RDONLY);

	if (fd < 0 || pread(fd, data, bytes, offset) != (ssize_t)bytes)
		die("%s", path);
	close(fd);
}

struct folios {
	size_t whole;		/* 64 KiB of the buffer that are one folio */
	size_t referenced, active;
};

/* What maps the buffer, from the page tables and the flags of the pages. */
static struct folios look(const void *buffer)
{
	struct folios found = { 0 };
	uint64_t entry[FOLIO_PAGES], flags[FOLIO_PAGES];

	for (size_t f = 0; f < FOLIOS; f++) {
		uintptr_t address = (uintptr_t)buffer + f * FOLIO;
		uint64_t pfn;
		int whole = 1;

		read_at("/proc/self/pagemap", entry, sizeof(entry),
			address / PAGE * sizeof(*entry));
		pfn = entry[0] & ((1UL << 55) - 1);
		if (!(entry[0] >> 63) || !pfn)
			continue;
		read_at("/proc/kpageflags", flags, sizeof(flags),
			pfn * sizeof(*flags));
		for (size_t i = 0; i < FOLIO_PAGES; i++) {
			int bit = i ? KPF_COMPOUND_TAIL : KPF_COMPOUND_HEAD;

			whole &= (entry[i] & ((1UL << 55) - 1)) == pfn + i &&
				 (flags[i] >> bit & 1);
		}
		found.whole += whole;
		found.referenced += flags[0] >> KPF_REFERENCED & 1;
		found.active += flags[0] >> KPF_ACTIVE & 1;
	}
	return found;
}

static void clear(const char *event)
{
	char path[128];
	int fd;

	snprintf(path, sizeof(path), TRACING "/%s/trigger", event);
	fd = open(path, O_WRONLY | O_APPEND);
	if (fd < 0 || write(fd, CLEAR, strlen(CLEAR)) < 0)
		die("%s", path);
	close(fd);
}

static void count_start(void)
{
	clear("fast");
	clear("more");
}

/* Reads how often an event had each number of references. */
static size_t histogram(const char *event, size_t *refs)
{
	char path[128], line[256];
	size_t calls = 0;
	FILE *file;

	memset(refs, 0, MAX_REFS * sizeof(*refs));
	snprintf(path, sizeof(path), TRACING "/%s/hist", event);
	file = fopen(path, "r");
	if (!file)
		die("%s", path);
	while (fgets(line, sizeof(line), file)) {
		size_t key, count;

		if (sscanf(line, "{ refs: %zu } hitcount: %zu", &key, &count) == 2) {
			if (key >= MAX_REFS)
				die("%zu references in one call", key);
			refs[key] += count;
			calls += count;
		} else if (sscanf(line, " Dropped: %zu", &count) == 1 && count) {
			die("%zu calls were not counted", count);
		}
	}
	fclose(file);
	return calls;
}

struct calls {
	size_t fast, fast_refs[MAX_REFS];
	size_t more, more_refs[MAX_REFS];
};

static struct calls count_stop(void)
{
	struct calls calls;

	calls.fast = histogram("fast", calls.fast_refs);
	calls.more = histogram("more", calls.more_refs);
	return calls;
}

static void print_calls(const struct calls *calls)
{
	printf("calls of try_grab_folio_fast(): %zu\n", calls->fast);
	for (size_t i = 0; i < MAX_REFS; i++)
		if (calls->fast_refs[i])
			printf("  %3zu references at once: %zu\n", i, calls->fast_refs[i]);
	printf("calls of try_grab_folio(): %zu\n", calls->more);
	for (size_t i = 0; i < MAX_REFS; i++)
		if (calls->more_refs[i])
			printf("  %3zu references at once: %zu\n", i, calls->more_refs[i]);
}

static int open_device(const char *device)
{
	int fd = open(device, O_RDWR | O_DIRECT);

	if (fd < 0)
		die("%s", device);
	return fd;
}

static void transfer(int fd, void *data, size_t bytes, off_t offset, int out)
{
	ssize_t done = out ? pwrite(fd, data, bytes, offset) :
			     pread(fd, data, bytes, offset);

	if (done != (ssize_t)bytes)
		die("%s of %zu bytes gave %zd", out ? "write" : "read", bytes, done);
}

static int report(const char *name, const char *kind, const struct calls *calls,
		  const struct folios *before, const struct folios *after,
		  size_t bad)
{
	print_calls(calls);
	printf("folios referenced: %zu before, %zu after; active: %zu before, %zu after\n",
	       before->referenced, after->referenced, before->active, after->active);
	printf("RESULT %s-%s pages=%lu folios=%zu fast=%zu more=%zu more15=%zu referenced=%zu active=%zu wrong_words=%zu\n",
	       name, kind, PAGES, before->whole, calls->fast, calls->more,
	       calls->more_refs[FOLIO_PAGES - 1], after->referenced,
	       after->active, bad);
	return bad != 0;
}

static int run_write(const char *device, const char *kind)
{
	int fd = open_device(device);
	char *buffer = map_kind(kind), *copy = map(SIZE, MAP_PRIVATE);
	struct folios before = look(buffer), after;
	struct calls calls;

	count_start();
	for (size_t offset = 0; offset < SIZE; offset += CHUNK)
		transfer(fd, buffer + offset, CHUNK, offset, 1);
	calls = count_stop();
	after = look(buffer);
	for (size_t offset = 0; offset < SIZE; offset += CHUNK)
		transfer(fd, copy + offset, CHUNK, offset, 0);
	return report("write", kind, &calls, &before, &after,
		      wrong((uint64_t *)copy, 0, SIZE, 0));
}

static int run_splice(const char *kind)
{
	char *buffer = map_kind(kind), *copy = map(SIZE, MAP_PRIVATE);
	struct folios before = look(buffer), after;
	struct calls calls;
	int ends[2];

	if (pipe(ends) || fcntl(ends[1], F_SETPIPE_SZ, FOLIO) < 0)
		die("pipe");
	count_start();
	for (size_t offset = 0; offset < SIZE; offset += FOLIO) {
		struct iovec part = { buffer + offset, FOLIO };

		if (vmsplice(ends[1], &part, 1, 0) != (ssize_t)FOLIO)
			die("vmsplice");
		for (size_t done = 0; done < FOLIO;) {
			ssize_t got = read(ends[0], copy + offset + done, FOLIO - done);

			if (got <= 0)
				die("read from the pipe");
			done += got;
		}
	}
	calls = count_stop();
	after = look(buffer);
	return report("splice", kind, &calls, &before, &after,
		      wrong((uint64_t *)copy, 0, SIZE, 0));
}

/*
 * After a fork no page of the folio is exclusive to this process. A write to
 * the first half, once the child is gone, makes that half exclusive again, and
 * mprotect() makes every entry read-only. Then only the page flags tell where a
 * run has to stop, and the second half has to go through the slow path.
 */
static int run_partial(const char *device)
{
	int fd = open_device(device), status;
	char *buffer = map_kind("anon"), *copy = map(SIZE, MAP_PRIVATE);
	struct folios before = look(buffer);
	struct calls calls;
	size_t bad;
	pid_t child = fork();

	if (!child)
		_exit(0);
	if (child < 0 || waitpid(child, &status, 0) != child)
		die("fork");
	for (size_t page = 0; page < PAGES; page++)
		if (page % FOLIO_PAGES < FOLIO_PAGES / 2)
			*(volatile uint64_t *)(buffer + page * PAGE) =
				pattern(page * WORDS);
	if (mprotect(buffer, SIZE, PROT_READ))
		die("mprotect");
	before = look(buffer);
	count_start();
	for (size_t offset = 0; offset < SIZE; offset += FOLIO)
		transfer(fd, buffer + offset, FOLIO, offset, 1);
	calls = count_stop();
	for (size_t offset = 0; offset < SIZE; offset += CHUNK)
		transfer(fd, copy + offset, CHUNK, offset, 0);
	bad = wrong((uint64_t *)copy, 0, SIZE, 0);
	print_calls(&calls);
	printf("RESULT partial folios=%zu fast=%zu more7=%zu more15=%zu wrong_words=%zu\n",
	       before.whole, calls.fast, calls.more_refs[FOLIO_PAGES / 2 - 1],
	       calls.more_refs[FOLIO_PAGES - 1], bad);
	return bad != 0;
}

static struct {
	char *buffer;
	const char *device;
	int anon;
	atomic_int stop;
	atomic_size_t writes, bytes, bad, zaps, forks, collapses;
} race;

static size_t below(unsigned int *seed, size_t limit)
{
	return (size_t)rand_r(seed) % limit;
}

/* Writes a part of the buffer to a place of its own, and reads it back. */
static void *writer(void *argument)
{
	size_t number = (size_t)argument;
	unsigned int seed = number + 1;
	int fd = open_device(race.device);
	char *copy = map(CHUNK, MAP_PRIVATE);

	while (!race.stop) {
		size_t first = below(&seed, PAGES);
		size_t pages = 1 + below(&seed, CHUNK / PAGE);
		off_t place = number * SIZE + first * PAGE;
		size_t bad;

		if (pages > PAGES - first)
			pages = PAGES - first;
		memset(copy, 0xff, pages * PAGE);
		transfer(fd, race.buffer + first * PAGE, pages * PAGE, place, 1);
		transfer(fd, copy, pages * PAGE, place, 0);
		bad = wrong((uint64_t *)copy, first * PAGE, pages * PAGE, race.anon);
		if (bad)
			printf("page %zu, %zu pages: %zu wrong words\n", first, pages, bad);
		race.bad += bad;
		race.writes++;
		race.bytes += pages * PAGE;
	}
	return NULL;
}

static void *zapper(void *argument)
{
	unsigned int seed = (size_t)argument + 100;

	while (!race.stop) {
		size_t first = below(&seed, PAGES);
		size_t pages = 1 + below(&seed, 4 * FOLIO_PAGES);

		if (pages > PAGES - first)
			pages = PAGES - first;
		if (madvise(race.buffer + first * PAGE, pages * PAGE, MADV_DONTNEED))
			die("MADV_DONTNEED");
		race.zaps++;
	}
	return NULL;
}

static void *filler(void *argument)
{
	(void)argument;
	while (!race.stop)
		for (size_t i = 0; i < SIZE / sizeof(uint64_t) && !race.stop; i++)
			((volatile uint64_t *)race.buffer)[i] = pattern(i);
	return NULL;
}

/* fork() takes the exclusive mark from the pages, MADV_COLLAPSE the folios. */
static void *changer(void *argument)
{
	unsigned int seed = (size_t)argument + 200;

	while (!race.stop) {
		pid_t child = fork();

		if (!child)
			_exit(0);
		if (child < 0 || waitpid(child, NULL, 0) != child)
			die("fork");
		race.forks++;
		if (!madvise(race.buffer + below(&seed, SIZE / HUGE) * HUGE, HUGE,
			     MADV_COLLAPSE))
			race.collapses++;
	}
	return NULL;
}

static int run_race(const char *device, const char *kind, int seconds)
{
	pthread_t threads[6];
	struct folios before;
	struct calls calls;
	size_t count = 0, runs = 0;

	race.device = device;
	race.anon = !strcmp(kind, "anon");
	race.buffer = map_kind(kind);
	/*
	 * khugepaged takes a process when MADV_HUGEPAGE changes the flags of
	 * memory that has pages. The buffer had none when it was mapped.
	 */
	if (madvise(race.buffer, SIZE, MADV_NOHUGEPAGE) ||
	    madvise(race.buffer, SIZE, MADV_HUGEPAGE))
		die("MADV_HUGEPAGE");
	before = look(race.buffer);
	count_start();
	for (size_t i = 0; i < 2; i++)
		if (pthread_create(&threads[count++], NULL, writer, (void *)i) ||
		    pthread_create(&threads[count++], NULL, zapper, (void *)i))
			die("pthread_create");
	if (race.anon &&
	    (pthread_create(&threads[count++], NULL, filler, NULL) ||
	     pthread_create(&threads[count++], NULL, changer, NULL)))
		die("pthread_create");
	sleep(seconds);
	race.stop = 1;
	while (count)
		pthread_join(threads[--count], NULL);
	calls = count_stop();
	print_calls(&calls);
	for (size_t i = 1; i < MAX_REFS; i++)
		runs += calls.more_refs[i] != 0;
	printf("RESULT race-%s folios=%zu writes=%zu mib=%zu dontneed=%zu forks=%zu collapses=%zu fast=%zu more=%zu run_lengths=%zu wrong_words=%zu\n",
	       kind, before.whole, race.writes, race.bytes >> 20, race.zaps,
	       race.forks, race.collapses, calls.fast, calls.more, runs, race.bad);
	return race.bad != 0;
}

/* From mm/gup_test.h */
struct gup_test {
	uint64_t get_delta_usec, put_delta_usec, addr, size;
	uint32_t nr_pages_per_call, gup_flags, test_flags, which_pages[8];
};
#define GUP_FAST_BENCHMARK _IOWR('g', 1, struct gup_test)
#define PIN_FAST_BENCHMARK _IOWR('g', 2, struct gup_test)
#define FOLL_WRITE 1

static int by_value(const void *a, const void *b)
{
	uint64_t left = *(const uint64_t *)a, right = *(const uint64_t *)b;

	return left < right ? -1 : left > right;
}

static int run_speed(const char *kind, int rounds)
{
	static const struct {
		const char *name;
		unsigned long request;
	} ways[] = {
		{ "get", GUP_FAST_BENCHMARK }, { "pin", PIN_FAST_BENCHMARK },
	};
	int fd = open("/sys/kernel/debug/gup_test", O_RDWR);
	void *buffer = map_kind(kind);
	uint64_t *times = calloc(rounds, sizeof(*times));

	if (fd < 0 || !times)
		die("gup_test");
	for (size_t way = 0; way < 2; way++) {
		for (int i = 0; i < rounds; i++) {
			struct gup_test test = {
				.addr = (uintptr_t)buffer, .size = SIZE,
				.nr_pages_per_call = PAGES, .gup_flags = FOLL_WRITE,
			};

			if (ioctl(fd, ways[way].request, &test) || test.size != SIZE)
				die("ioctl of gup_test");
			times[i] = test.get_delta_usec;
		}
		qsort(times, rounds, sizeof(*times), by_value);
		printf("RESULT speed-%s-%s pages=%lu folios=%zu median_us=%lu min_us=%lu max_us=%lu\n",
		       ways[way].name, kind, PAGES, look(buffer).whole,
		       times[rounds / 2], times[0], times[rounds - 1]);
	}
	return 0;
}

int main(int argc, char **argv)
{
	const char *load = argc > 1 ? argv[1] : "";

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (!strcmp(load, "write") && argc == 4)
		return run_write(argv[2], argv[3]);
	if (!strcmp(load, "splice") && argc == 3)
		return run_splice(argv[2]);
	if (!strcmp(load, "partial") && argc == 3)
		return run_partial(argv[2]);
	if (!strcmp(load, "race") && argc == 5)
		return run_race(argv[2], argv[3], atoi(argv[4]));
	if (!strcmp(load, "speed") && argc == 4)
		return run_speed(argv[2], atoi(argv[3]));
	fprintf(stderr, "gup-load: see the start of gup-load.c for the use\n");
	return 2;
}
