// SPDX-License-Identifier: GPL-2.0
/*
 * Swap anonymous memory out to zswap and back in, and print what the kernel
 * did. ci/zswap-mthp/init calls it in a guest.
 *
 *   zswap-mthp-test refault MB [STRIDE]
 *   zswap-mthp-test mixed FOLIOS
 *   zswap-mthp-test cap MB seq|random
 *   zswap-mthp-test stress MB SECONDS THREADS
 *   zswap-mthp-test race SECONDS dontneed|fork|swapoff [writeback]
 *
 * Each result is one line "NAME VALUE". Data that is not what was written is
 * an error, and the exit status is 1.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE 4096UL
#define FOLIO (16 * PAGE)
#define WORDS (PAGE / sizeof(uint64_t))
#define MTHP "/sys/kernel/mm/transparent_hugepage/hugepages-64kB/stats/"
#define SHRINKERS "/sys/kernel/debug/shrinker"
#define STORED "/sys/kernel/debug/zswap/stored_pages"
#define DISK "/dev/vda"

/* Bits of /proc/kpageflags, from include/uapi/linux/kernel-page-flags.h. */
#define KPF_COMPOUND_HEAD 15
#define KPF_COMPOUND_TAIL 16
#define KPF_THP 22

static void die(const char *format, ...)
{
	int error = errno;
	va_list args;

	va_start(args, format);
	printf("FAIL  ");
	vprintf(format, args);
	va_end(args);
	printf(" (%s)\n", strerror(error));
	exit(1);
}

static uint64_t now_us(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000000ULL + t.tv_nsec / 1000;
}

static void result(const char *name, uint64_t value)
{
	printf("  %-24s %" PRIu64 "\n", name, value);
	fflush(stdout);
}

static uint64_t next_random(uint64_t *state)
{
	*state ^= *state << 13;
	*state ^= *state >> 7;
	*state ^= *state << 17;
	return *state;
}

/*
 * The content of a page follows from its number and its version. One word in
 * four is random, so that zstd stores a page in about 1100 bytes.
 */
static uint64_t word_of(uint64_t *state, uint64_t page, uint64_t version,
			unsigned int word)
{
	if (word % 4 == 0)
		return next_random(state);
	return page * 1000003 + version;
}

static uint64_t seed_of(uint64_t page, uint64_t version)
{
	return (page + 1) * 0x9e3779b97f4a7c15ULL ^ (version + 1) * 0xff51afd7ed558ccdULL;
}

static void fill(char *address, uint64_t page, uint64_t version)
{
	uint64_t *words = (uint64_t *)address, state = seed_of(page, version);

	for (unsigned int i = 0; i < WORDS; i++)
		words[i] = word_of(&state, page, version, i);
}

static bool intact(const char *address, uint64_t page, uint64_t version)
{
	const uint64_t *words = (const uint64_t *)address;
	uint64_t state = seed_of(page, version);

	for (unsigned int i = 0; i < WORDS; i++)
		if (words[i] != word_of(&state, page, version, i))
			return false;
	return true;
}

static uint64_t read_number(const char *path)
{
	unsigned long long value;
	FILE *file = fopen(path, "r");

	if (!file || fscanf(file, "%llu", &value) != 1)
		die("read %s", path);
	fclose(file);
	return value;
}

static uint64_t vmstat(const char *name)
{
	unsigned long long value;
	char key[64];
	FILE *file = fopen("/proc/vmstat", "r");

	if (!file)
		die("open /proc/vmstat");
	while (fscanf(file, "%63s %llu", key, &value) == 2) {
		if (!strcmp(key, name)) {
			fclose(file);
			return value;
		}
	}
	die("no %s in /proc/vmstat", name);
	return 0;
}

struct counters {
	uint64_t mthp_zswpout, mthp_swpin, mthp_fallback;
	uint64_t zswpout, zswpin, zswpwb, pswpin, pswpout, ra, ra_hit;
};

static struct counters count(void)
{
	return (struct counters){
		.mthp_zswpout = read_number(MTHP "zswpout"),
		.mthp_swpin = read_number(MTHP "swpin"),
		.mthp_fallback = read_number(MTHP "swpin_fallback"),
		.zswpout = vmstat("zswpout"),
		.zswpin = vmstat("zswpin"),
		.zswpwb = vmstat("zswpwb"),
		.pswpin = vmstat("pswpin"),
		.pswpout = vmstat("pswpout"),
		.ra = vmstat("swap_ra"),
		.ra_hit = vmstat("swap_ra_hit"),
	};
}

static char *map(size_t size)
{
	size_t align = 2UL << 20;
	char *raw = mmap(NULL, size + align, PROT_READ | PROT_WRITE,
			 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);

	if (raw == MAP_FAILED)
		die("mmap");
	return (char *)(((uintptr_t)raw + align - 1) & ~(align - 1));
}

static uint64_t entry_at(int fd, uint64_t index)
{
	uint64_t value;

	if (pread(fd, &value, sizeof(value), index * sizeof(value)) != sizeof(value))
		die("pread");
	return value;
}

/* Pages of [base, base + size) that are in memory, and 64 KiB folios. */
static void survey(const char *base, size_t size, uint64_t *present,
		   uint64_t *folios)
{
	int maps = open("/proc/self/pagemap", O_RDONLY);
	int flags = open("/proc/kpageflags", O_RDONLY);

	if (maps < 0 || flags < 0)
		die("open pagemap and kpageflags");
	*present = *folios = 0;
	for (size_t at = 0; at < size; at += FOLIO) {
		uint64_t first = 0;
		bool whole = true;

		for (unsigned int i = 0; i < 16; i++) {
			uint64_t map = entry_at(maps, (uintptr_t)(base + at) / PAGE + i);
			uint64_t pfn = map & ((1ULL << 55) - 1), bits;

			if (!(map >> 63)) {
				whole = false;
				continue;
			}
			(*present)++;
			if (!i)
				first = pfn;
			bits = entry_at(flags, pfn);
			if (pfn != first + i || !(bits >> KPF_THP & 1) ||
			    !(bits >> (i ? KPF_COMPOUND_TAIL : KPF_COMPOUND_HEAD) & 1))
				whole = false;
		}
		/* A larger folio has a tail where the next folio would start. */
		if (whole && first % 16 == 0 &&
		    !(entry_at(flags, first + 16) >> KPF_COMPOUND_TAIL & 1))
			(*folios)++;
	}
	close(maps);
	close(flags);
}

static char *populate(size_t size)
{
	char *base = map(size);

	if (madvise(base, size, MADV_HUGEPAGE))
		die("MADV_HUGEPAGE");
	for (size_t at = 0; at < size; at += PAGE)
		fill(base + at, at / PAGE, 0);
	return base;
}

static void verify(const char *base, size_t size)
{
	uint64_t bad = 0;

	for (size_t at = 0; at < size; at += PAGE)
		if (!intact(base + at, at / PAGE, 0))
			bad++;
	result("corrupt_pages", bad);
	if (bad)
		exit(1);
}

static void touch(const char *address)
{
	(void)*(const volatile char *)address;
}

/*
 * Page out the whole range, read one byte of each STRIDE-th page, and look at
 * the folios that hold the range then.
 */
static void refault(size_t size, size_t stride)
{
	uint64_t present, folios, start, out_us, in_us;
	struct counters before, middle, after;
	char *base = populate(size);

	survey(base, size, &present, &folios);
	result("folios_64k_before", folios);

	before = count();
	start = now_us();
	if (madvise(base, size, MADV_PAGEOUT))
		die("MADV_PAGEOUT");
	out_us = now_us() - start;
	middle = count();
	survey(base, size, &present, &folios);
	result("pages_left_in_memory", present);

	start = now_us();
	for (size_t at = 0; at < size; at += stride * PAGE)
		touch(base + at);
	in_us = now_us() - start;
	after = count();
	survey(base, size, &present, &folios);

	result("mthp64_zswpout", middle.mthp_zswpout - before.mthp_zswpout);
	result("zswpout", middle.zswpout - before.zswpout);
	result("pages_touched", size / PAGE / stride);
	result("mthp64_swpin", after.mthp_swpin - middle.mthp_swpin);
	result("mthp64_swpin_fallback", after.mthp_fallback - middle.mthp_fallback);
	result("zswpin", after.zswpin - middle.zswpin);
	result("pswpin", after.pswpin - middle.pswpin);
	result("swap_ra", after.ra - middle.ra);
	result("folios_64k_after", folios);
	result("pages_in_memory_after", present);
	result("swapout_us", out_us);
	result("swapin_us", in_us);
	result("zswap_entries_left", read_number(STORED));
	verify(base, size);
}

/* The debugfs directory of the zswap shrinker. */
static int open_scan(void)
{
	char path[512];
	struct dirent *entry;
	DIR *directory = opendir(SHRINKERS);
	int fd;

	if (!directory)
		die("open " SHRINKERS);
	while ((entry = readdir(directory)))
		if (!strncmp(entry->d_name, "mm-zswap", 8))
			break;
	if (!entry)
		die("no mm-zswap in " SHRINKERS);
	snprintf(path, sizeof(path), SHRINKERS "/%s/scan", entry->d_name);
	fd = open(path, O_WRONLY);
	if (fd < 0)
		die("open %s", path);
	closedir(directory);
	return fd;
}

static void scan(int fd, unsigned long long cgroup, unsigned int entries)
{
	char line[64];
	int length = snprintf(line, sizeof(line), "%llu 0 %u", cgroup, entries);

	if (write(fd, line, length) != length)
		die("scan %s", line);
}

static unsigned long long own_cgroup(void)
{
	char path[512] = "/sys/fs/cgroup", *newline;
	struct stat info;
	FILE *file = fopen("/proc/self/cgroup", "r");

	if (!file || fscanf(file, "0::%480s", path + strlen(path)) != 1)
		die("read /proc/self/cgroup");
	fclose(file);
	newline = strchr(path, '\n');
	if (newline)
		*newline = 0;
	if (stat(path, &info))
		die("stat %s", path);
	return info.st_ino;
}

/*
 * Write one page of each 64 KiB folio back to the swap device and leave the
 * other 15 in zswap. Then read the last page of each folio. The kernel cannot
 * read such a range as one folio.
 *
 * The first scan takes away the second chance that a new entry has. The second
 * one writes back the oldest entry, which is the first page of the folio. The
 * folios are paged out one by one, so that this holds for each of them.
 */
static void mixed(unsigned int number)
{
	uint64_t present, folios, single = 0, on_disk = 0;
	unsigned long long cgroup = own_cgroup();
	struct counters before, middle, after;
	size_t size = number * FOLIO;
	char *base = populate(size);
	int fd = open_scan();

	survey(base, size, &present, &folios);
	result("folios_64k_before", folios);
	before = count();
	for (size_t at = 0; at < size; at += FOLIO) {
		uint64_t written = vmstat("zswpwb");

		if (madvise(base + at, FOLIO, MADV_PAGEOUT))
			die("MADV_PAGEOUT");
		scan(fd, cgroup, 16);
		scan(fd, cgroup, 1);
		if (vmstat("zswpwb") - written == 1)
			on_disk++;
		/* Bring the folio back before the next one gets to the list. */
		middle = count();
		touch(base + at + 15 * PAGE);
		after = count();
		survey(base + at, FOLIO, &present, &folios);
		if (present && !folios && after.mthp_swpin == middle.mthp_swpin)
			single++;
		for (unsigned int i = 0; i < 16; i++)
			touch(base + at + i * PAGE);
	}
	after = count();
	survey(base, size, &present, &folios);
	result("folios_with_1_page_on_disk", on_disk);
	result("read_page_by_page", single);
	result("mthp64_swpin", after.mthp_swpin - before.mthp_swpin);
	result("mthp64_swpin_fallback", after.mthp_fallback - before.mthp_fallback);
	result("zswpwb", after.zswpwb - before.zswpwb);
	result("zswpin", after.zswpin - before.zswpin);
	result("pswpin", after.pswpin - before.pswpin);
	result("folios_64k_after", folios);
	result("pages_in_memory_after", present);
	verify(base, size);
}

/*
 * Read all pages three times. The caller put this process into a cgroup with
 * less memory than that, so most of the pages are in zswap at any time.
 */
static void cap(size_t size, bool shuffle)
{
	uint64_t pages = size / PAGE, state = 88172645463325252ULL, start, us;
	uint32_t *order = malloc(pages * sizeof(*order));
	struct counters before, after;
	uint64_t bad = 0;
	char *base = map(size);

	if (!order)
		die("malloc");
	if (madvise(base, size, MADV_NOHUGEPAGE))
		die("MADV_NOHUGEPAGE");
	for (uint64_t i = 0; i < pages; i++) {
		fill(base + i * PAGE, i, 0);
		order[i] = i;
	}
	for (uint64_t i = pages - 1; shuffle && i; i--) {
		uint64_t j = next_random(&state) % (i + 1);
		uint32_t swap = order[i];

		order[i] = order[j];
		order[j] = swap;
	}

	before = count();
	start = now_us();
	for (int pass = 0; pass < 3; pass++)
		for (uint64_t i = 0; i < pages; i++)
			if (!intact(base + order[i] * PAGE, order[i], 0))
				bad++;
	us = now_us() - start;
	after = count();
	result("pages_read", 3 * pages);
	result("swap_ra", after.ra - before.ra);
	result("swap_ra_hit", after.ra_hit - before.ra_hit);
	result("zswpin", after.zswpin - before.zswpin);
	result("zswpout", after.zswpout - before.zswpout);
	result("pswpin", after.pswpin - before.pswpin);
	result("wall_us", us);
	result("corrupt_pages", bad);
	if (bad)
		exit(1);
}

static struct {
	char *base;
	uint64_t pages, end_us;
	unsigned int threads;
	atomic_ullong checks, bad;
} job;

/*
 * Each thread owns the pages whose number has its remainder. A folio of 16
 * pages then has several writers, and no page has two.
 */
static void *stress_thread(void *argument)
{
	unsigned int thread = (uintptr_t)argument;
	uint64_t own = job.pages / job.threads, state = thread + 1;
	uint32_t *version = calloc(own, sizeof(*version));

	if (!version)
		die("calloc");
	for (uint64_t i = 0; i < own; i++)
		fill(job.base + (i * job.threads + thread) * PAGE,
		     i * job.threads + thread, 0);
	for (uint64_t round = 0; now_us() < job.end_us; round++) {
		uint64_t run = next_random(&state) % own;

		/* Runs of adjacent pages give reclaim whole folios to work on. */
		for (uint64_t i = run; i < own && i < run + 64; i++) {
			uint64_t page = i * job.threads + thread;

			if (!intact(job.base + page * PAGE, page, version[i]))
				atomic_fetch_add(&job.bad, 1);
			if (next_random(&state) % 3 == 0)
				fill(job.base + page * PAGE, page, ++version[i]);
			atomic_fetch_add(&job.checks, 1);
		}
		if (round % 16 == 0) {
			uint64_t at = next_random(&state) % (job.pages / 512);

			madvise(job.base + at * 512 * PAGE, 512 * PAGE, MADV_PAGEOUT);
		}
		/* A child shares the swap entries, and then drops them. */
		if (thread == 0 && round % 64 == 0) {
			pid_t child = fork();
			int status;

			if (!child) {
				for (uint64_t i = 0; i < own; i += 97)
					if (!intact(job.base + i * job.threads * PAGE,
						    i * job.threads, version[i]))
						_exit(1);
				_exit(0);
			}
			if (child < 0 || waitpid(child, &status, 0) < 0)
				die("fork");
			if (status)
				atomic_fetch_add(&job.bad, 1);
		}
	}
	for (uint64_t i = 0; i < own; i++)
		if (!intact(job.base + (i * job.threads + thread) * PAGE,
			    i * job.threads + thread, version[i]))
			atomic_fetch_add(&job.bad, 1);
	return NULL;
}

static void stress(size_t size, unsigned int seconds, unsigned int threads)
{
	struct counters before = count(), after;
	pthread_t id[64];

	if (!threads || threads > 64)
		die("1 to 64 threads");
	job.base = map(size);
	job.pages = size / PAGE;
	job.threads = threads;
	job.end_us = now_us() + seconds * 1000000ULL;
	if (madvise(job.base, size, MADV_HUGEPAGE))
		die("MADV_HUGEPAGE");
	for (uintptr_t i = 0; i < threads; i++)
		if (pthread_create(&id[i], NULL, stress_thread, (void *)i))
			die("pthread_create");
	for (unsigned int i = 0; i < threads; i++)
		pthread_join(id[i], NULL);
	after = count();
	result("page_checks", job.checks);
	result("mthp64_zswpout", after.mthp_zswpout - before.mthp_zswpout);
	result("mthp64_swpin", after.mthp_swpin - before.mthp_swpin);
	result("mthp64_swpin_fallback", after.mthp_fallback - before.mthp_fallback);
	result("zswpwb", after.zswpwb - before.zswpwb);
	result("pswpin", after.pswpin - before.pswpin);
	result("corrupt_pages", job.bad);
	if (job.bad)
		exit(1);
}

/*
 * A fault that reads a large folio puts it into the swap cache, decompresses
 * it, and only then takes the page table lock and maps it. If the range has
 * changed by then, or if somebody else got to the folio first who cannot map
 * all of it, the folio is dropped from the swap cache and its pages are read
 * one by one. The races below aim at that window, and large_folios_dropped
 * counts how often they hit it. No page may be lost there.
 */
#define RACE_FOLIOS 128
#define RACE_SIZE (RACE_FOLIOS * FOLIO)

static struct race {
	atomic_uint turn[2];
	atomic_bool stop;
	atomic_ullong zeroed, corrupt;
	/* About how long the fault takes, for the delay of the other side. */
	atomic_ullong fault_ns;
} *race;

static char *race_base;

static uint64_t now_ns(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000000000ULL + t.tv_nsec;
}

/* Both sides of a race call this for each folio, and leave it together. */
static void meet(unsigned int side, unsigned int turn)
{
	atomic_store(&race->turn[side], turn);
	while (atomic_load(&race->turn[!side]) < turn)
		sched_yield();
}

/* Wait for a random part of the time that the fault takes, and a bit more. */
static void aim(uint64_t *state)
{
	uint64_t span = atomic_load(&race->fault_ns) * 5 / 4 + 1;
	uint64_t end = now_ns() + next_random(state) % span;

	while (now_ns() < end)
		;
}

/* Reads page 0 of the folio, or writes it for every other folio. */
static void race_fault(unsigned int folio)
{
	volatile uint64_t *word = (uint64_t *)(race_base + folio * FOLIO);
	uint64_t start = now_ns(), spent, value;

	if (folio & 1) {
		uint64_t state = seed_of(folio * 16UL, 0);

		*word = word_of(&state, folio * 16UL, 0, 0);
	} else {
		value = *word;
		(void)value;
	}
	spent = now_ns() - start;
	atomic_store(&race->fault_ns,
		     (atomic_load(&race->fault_ns) * 7 + spent) / 8);
}

static void race_check(unsigned int folio, unsigned int from, unsigned int to)
{
	static const char zero[PAGE];

	for (unsigned int i = from; i < to; i++) {
		const char *page = race_base + folio * FOLIO + i * PAGE;

		if (intact(page, folio * 16UL + i, 0))
			continue;
		if (!memcmp(page, zero, PAGE))
			atomic_fetch_add(&race->zeroed, 1);
		else
			atomic_fetch_add(&race->corrupt, 1);
	}
}

/* Folios whose page 1 is a part of a large folio. Page 0 can be a copy. */
static uint64_t large_folios(void)
{
	int maps = open("/proc/self/pagemap", O_RDONLY);
	int flags = open("/proc/kpageflags", O_RDONLY);
	uint64_t large = 0;

	if (maps < 0 || flags < 0)
		die("open pagemap and kpageflags");
	for (unsigned int folio = 0; folio < RACE_FOLIOS; folio++) {
		uint64_t map = entry_at(maps, (uintptr_t)race_base / PAGE + folio * 16UL + 1);

		if (map >> 63 && entry_at(flags, map & ((1ULL << 55) - 1)) >> KPF_THP & 1)
			large++;
	}
	close(maps);
	close(flags);
	return large;
}

/* Takes the last page out of the folio while the main thread faults page 0. */
static void *dontneed_thread(void *argument)
{
	uint64_t state = (uintptr_t)argument;

	for (unsigned int folio = 0; folio < RACE_FOLIOS; folio++) {
		meet(1, folio + 1);
		aim(&state);
		if (madvise(race_base + folio * FOLIO + 15 * PAGE, PAGE, MADV_DONTNEED))
			die("MADV_DONTNEED");
	}
	return NULL;
}

static void dontneed_round(uint64_t round)
{
	static const char zero[PAGE];
	pthread_t id;

	if (pthread_create(&id, NULL, dontneed_thread, (void *)(uintptr_t)(round + 1)))
		die("pthread_create");
	for (unsigned int folio = 0; folio < RACE_FOLIOS; folio++) {
		meet(0, folio + 1);
		race_fault(folio);
	}
	pthread_join(id, NULL);
	for (unsigned int folio = 0; folio < RACE_FOLIOS; folio++) {
		race_check(folio, 0, 15);
		if (memcmp(race_base + folio * FOLIO + 15 * PAGE, zero, PAGE))
			atomic_fetch_add(&race->corrupt, 1);
	}
}

/*
 * The child has the same swap entries as the parent. It splits its mapping in
 * the middle of each folio, so it can only map single pages, and faults page 0
 * together with the parent.
 */
static void fork_child(uint64_t round)
{
	uint64_t state = round + 1;

	for (unsigned int folio = 0; folio < RACE_FOLIOS; folio++) {
		char *base = race_base + folio * FOLIO;

		if (folio & 2 ? munmap(base + 12 * PAGE, 4 * PAGE) :
				mprotect(base + 8 * PAGE, 8 * PAGE, PROT_READ))
			die("split the mapping");
		meet(1, folio + 1);
		aim(&state);
		touch(base);
	}
	for (unsigned int folio = 0; folio < RACE_FOLIOS; folio++)
		race_check(folio, 0, folio & 2 ? 12 : 16);
	_exit(0);
}

static void fork_round(uint64_t round)
{
	pid_t child = fork();
	int status;

	if (!child)
		fork_child(round);
	if (child < 0)
		die("fork");
	for (unsigned int folio = 0; folio < RACE_FOLIOS; folio++) {
		meet(0, folio + 1);
		race_fault(folio);
	}
	if (waitpid(child, &status, 0) < 0 || status)
		die("child status %d", status);
	for (unsigned int folio = 0; folio < RACE_FOLIOS; folio++)
		race_check(folio, 0, 16);
}

/*
 * swapoff walks the page table and reads the pages back one by one. Each
 * thread faults a folio when swapoff is about to get to it.
 */
static void *swapoff_thread(void *argument)
{
	uint64_t state = (uintptr_t)argument;
	int maps = open("/proc/self/pagemap", O_RDONLY);

	if (maps < 0)
		die("open pagemap");
	for (unsigned int folio = 1; folio < RACE_FOLIOS; folio++) {
		uint64_t before = folio * 16UL - 1 - next_random(&state) % 3;

		while (!atomic_load(&race->stop) &&
		       !(entry_at(maps, (uintptr_t)race_base / PAGE + before) >> 63))
			sched_yield();
		race_fault(folio);
	}
	close(maps);
	return NULL;
}

static void swapoff_round(uint64_t round)
{
	pthread_t id[3];

	atomic_store(&race->stop, false);
	for (uintptr_t i = 0; i < 3; i++)
		if (pthread_create(&id[i], NULL, swapoff_thread,
				   (void *)(uintptr_t)(3 * round + i + 1)))
			die("pthread_create");
	if (swapoff(DISK))
		die("swapoff " DISK);
	atomic_store(&race->stop, true);
	for (unsigned int i = 0; i < 3; i++)
		pthread_join(id[i], NULL);
	for (unsigned int folio = 0; folio < RACE_FOLIOS; folio++)
		race_check(folio, 0, 16);
}

static int scan_fd;
static unsigned long long scan_cgroup;

/*
 * Has zswap write back its oldest entry all the time. That one belongs to the
 * folio that is read right now, or to one of the next.
 */
static void *writeback_thread(void *argument)
{
	(void)argument;
	for (;;) {
		scan(scan_fd, scan_cgroup, 1);
		usleep(1000);
	}
	return NULL;
}

/*
 * Runs for the given time. If no large folio was dropped by then, goes on up to
 * ten times as long.
 */
static void race_for(unsigned int seconds, const char *kind, bool writeback)
{
	void (*round)(uint64_t) = !strcmp(kind, "dontneed") ? dontneed_round :
				  !strcmp(kind, "fork") ? fork_round :
				  !strcmp(kind, "swapoff") ? swapoff_round : NULL;
	uint64_t rounds = 0, large = 0, loaded = 0, start = now_us(), spent = 0;
	struct counters before = count(), after;
	pthread_t id;

	if (!round) {
		errno = EINVAL;
		die("race %s", kind);
	}
	race = mmap(NULL, sizeof(*race), PROT_READ | PROT_WRITE,
		    MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (race == MAP_FAILED)
		die("mmap");
	race_base = map(RACE_SIZE);
	if (madvise(race_base, RACE_SIZE, MADV_HUGEPAGE))
		die("MADV_HUGEPAGE");
	if (writeback) {
		scan_fd = open_scan();
		scan_cgroup = own_cgroup();
		if (pthread_create(&id, NULL, writeback_thread, NULL))
			die("pthread_create");
	}

	for (; spent < seconds || (loaded <= large && spent < 10 * seconds); rounds++) {
		if (madvise(race_base, RACE_SIZE, MADV_DONTNEED))
			die("MADV_DONTNEED");
		for (size_t page = 0; page < RACE_SIZE / PAGE; page++)
			fill(race_base + page * PAGE, page, 0);
		if (round == swapoff_round && swapon(DISK, 0))
			die("swapon " DISK);
		if (madvise(race_base, RACE_SIZE, MADV_PAGEOUT))
			die("MADV_PAGEOUT");
		/* Take away the second chance that a new entry has. */
		if (writeback)
			scan(scan_fd, scan_cgroup, RACE_SIZE / PAGE);
		atomic_store(&race->turn[0], 0);
		atomic_store(&race->turn[1], 0);
		round(rounds);
		large += large_folios();
		loaded = read_number(MTHP "swpin") - before.mthp_swpin;
		spent = (now_us() - start) / 1000000;
	}

	after = count();
	result("rounds", rounds);
	result("mthp64_swpin", loaded);
	result("large_folios_dropped", loaded > large ? loaded - large : 0);
	result("zswpwb", after.zswpwb - before.zswpwb);
	result("pswpin", after.pswpin - before.pswpin);
	result("zswap_entries_left", read_number(STORED));
	result("zeroed_pages", race->zeroed);
	result("corrupt_pages", race->corrupt);
	if (race->zeroed || race->corrupt)
		exit(1);
}

int main(int argc, char **argv)
{
	size_t number = argc > 2 ? strtoul(argv[2], NULL, 10) : 0;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (number && !strcmp(argv[1], "refault"))
		refault(number << 20, argc > 3 ? strtoul(argv[3], NULL, 10) : 1);
	else if (number && !strcmp(argv[1], "mixed"))
		mixed(number);
	else if (argc == 4 && number && !strcmp(argv[1], "cap"))
		cap(number << 20, !strcmp(argv[3], "random"));
	else if (argc == 5 && number && !strcmp(argv[1], "stress"))
		stress(number << 20, strtoul(argv[3], NULL, 10),
		       strtoul(argv[4], NULL, 10));
	else if (argc >= 4 && number && !strcmp(argv[1], "race"))
		race_for(number, argv[3], argc > 4 && !strcmp(argv[4], "writeback"));
	else {
		fprintf(stderr, "usage: zswap-mthp-test refault|mixed|cap|stress|race NUMBER ...\n");
		return 2;
	}
	return 0;
}
