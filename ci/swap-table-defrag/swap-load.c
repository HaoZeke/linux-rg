/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Page anonymous memory out while the free pages are all in movable
 * pageblocks, and count how the swap tables were allocated.
 *
 *   swap-load DEFRAG_MODE SWAP_DEVICE
 *
 * A swap table is one unmovable page. Anonymous pages fill the memory,
 * every eighth one is dropped, and pipe pages, which are unmovable, use up
 * the free unmovable pages and the whole free pageblocks. About 70 MiB is
 * then free, in movable pageblocks that are partly in use. MADV_PAGEOUT
 * writes a quarter of the range to swap, one page of every four. Each 512
 * pages need a swap table.
 *
 * try_to_claim_block() turns a movable pageblock unmovable when at least
 * half of it is free or holds unmovable pages. Other callers may do that
 * with defrag_mode 1, and the swap tables of the old kernel would then be
 * served from that pageblock. So the pages are written out in an order that
 * takes one from each 2 MiB before it takes a second one. The pageblocks
 * then fill up with free pages evenly and end at three eighths. run.sh
 * turns off the indirect descriptors of the disk, because virtio_blk
 * allocates those as unmovable pages for every write.
 *
 * Nothing in the kernel is patched for this. mm_page_alloc fires for an
 * allocation that failed too, with pfn -1. Two histograms over its
 * gfp_flags, one of all order-0 allocations and one of the failed ones,
 * count in the kernel, so no event is lost. No other order-0 caller uses
 * the flags of swap_cluster_populate(). gfp-masks.h has the bits of the
 * kernel that is booted. run.sh writes it.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <time.h>
#include <unistd.h>

#include "gfp-masks.h"

#define PAGE 4096UL
#define ORDERS 11
#define BLOCK_ORDER 9
/*
 * The fill stops with this many pages left in whole free pageblocks. That
 * is 32 MiB, above the watermarks of MIN_FREE_KB.
 */
#define FILL_STOP 8192
#define MIN_FREE_KB "8192"
#define PIPES 128
#define PIPE_BYTES (1UL << 20)
#define PIPE_STEP (8 * PAGE)
/* steps without a free unmovable page, more pages than a per-CPU list has */
#define PIPE_SETTLE 32
/* free unmovable pages that may be left. About 75 swap tables are needed. */
#define UNMOVABLE_LEFT 16
#define PIN_TRIES 20
#define INSTANCES "/sys/kernel/tracing/instances/"
#define TABLE "/events/kmem/mm_page_alloc/"
#define MEMCG "/events/kmem/kmalloc/"
/* struct swap_memcg_table, 512 ids of two bytes */
#define MEMCG_BYTES "1024"

/* folio_alloc() adds COMP. A cpuset can add HARDWALL. */
#define ATOMIC (MASK_HIGH | MASK_NOMEMALLOC | MASK_NOWARN | MASK_ZERO)
#define RETRY (MASK_HIGH | MASK_NOMEMALLOC | MASK_ZERO | MASK_DIRECT_RECLAIM | \
	       MASK_KSWAPD_RECLAIM)
/* memalloc_noio and memalloc_nofs clear these in the retry */
#define SCOPED (MASK_IO | MASK_FS)

struct kinds {
	long atomic, wakes, retry;
};

struct zone_free {
	long all;	/* free pages */
	long unmovable;	/* those on the unmovable free lists */
	long whole;	/* pages in free blocks of order 9 and up */
};

struct counters {
	struct kinds table, table_fail, memcg, memcg_fail;
	long out, in;	/* pages, from vmstat */
};

static void die(const char *fmt, ...)
{
	int err = errno;
	va_list ap;

	printf("FAIL  swap-load: ");
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	printf(": %s\n", strerror(err));
	exit(1);
}

/* Nothing was measured. init does not count it, and run.sh boots again. */
static void no_state(struct zone_free now)
{
	printf("swap-load: no state unmovable=%ld whole=%ld\n",
	       now.unmovable, now.whole);
	exit(3);
}

static void put(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY | O_TRUNC);

	if (fd < 0 || write(fd, text, strlen(text)) != (ssize_t)strlen(text))
		die("write %s", path);
	close(fd);
}

static long vmstat(const char *key)
{
	FILE *f = fopen("/proc/vmstat", "r");
	char name[64];
	long value;

	if (!f)
		die("open vmstat");
	while (fscanf(f, "%63s %ld", name, &value) == 2) {
		if (!strcmp(name, key)) {
			fclose(f);
			return value;
		}
	}
	errno = ENOENT;
	die("vmstat has no %s", key);
	return 0;
}

static void hist_start(const char *name, const char *event, const char *filter)
{
	char path[256], text[256];

	snprintf(path, sizeof(path), INSTANCES "%s", name);
	if (mkdir(path, 0755) && errno != EEXIST)
		die("mkdir %s", path);
	snprintf(path, sizeof(path), INSTANCES "%s%strigger", name, event);
	snprintf(text, sizeof(text), "hist:keys=gfp_flags.hex if %s", filter);
	put(path, text);
}

static struct kinds hist_read(const char *name, const char *event, int comp)
{
	unsigned int want = comp ? MASK_COMP : 0;
	struct kinds sum = { 0 };
	char path[256], line[512];
	int totals = 0;
	FILE *f;

	snprintf(path, sizeof(path), INSTANCES "%s%shist", name, event);
	f = fopen(path, "r");
	if (!f)
		die("open %s", path);
	while (fgets(line, sizeof(line), f)) {
		unsigned int gfp;
		long hits;

		if (sscanf(line, " Dropped: %ld", &hits) == 1) {
			totals++;
			if (hits) {
				errno = ENOSPC;
				die("%s dropped %ld", name, hits);
			}
		}
		if (sscanf(line, "{ gfp_flags: %x } hitcount: %ld", &gfp, &hits) != 2)
			continue;
		gfp &= ~MASK_HARDWALL;
		if (gfp == (ATOMIC | want)) {
			sum.atomic += hits;
		} else if (gfp == (ATOMIC | want | MASK_KSWAPD_RECLAIM)) {
			sum.atomic += hits;
			sum.wakes += hits;
		} else if ((gfp & ~SCOPED) == (RETRY | want)) {
			sum.retry += hits;
		}
	}
	fclose(f);
	if (totals != 1) {
		errno = EPROTO;
		die("%s has %d totals", path, totals);
	}
	return sum;
}

static struct counters counters(void)
{
	return (struct counters) {
		.table = hist_read("table", TABLE, 1),
		.table_fail = hist_read("table_fail", TABLE, 1),
		.memcg = hist_read("memcg", MEMCG, 0),
		.memcg_fail = hist_read("memcg_fail", MEMCG, 0),
		.out = vmstat("pswpout"),
		.in = vmstat("pswpin"),
	};
}

static uint64_t stamp(size_t page)
{
	return 0x9e3779b97f4a7c15ULL * (page + 1);
}

/* ZONE_DMA is left out. main() keeps these allocations out of it. */
static struct zone_free zone_free(void)
{
	FILE *f = fopen("/proc/pagetypeinfo", "r");
	struct zone_free sum = { 0 };
	char line[512], zone[32], type[32];
	int rows = 0;

	if (!f)
		die("open pagetypeinfo");
	while (fgets(line, sizeof(line), f)) {
		int node, used, o;
		char *at;

		if (sscanf(line, "Node %d, zone %31[^,], type %31s%n",
			   &node, zone, type, &used) != 3)
			continue;
		if (!strcmp(zone, "DMA"))
			continue;
		at = line + used;
		for (o = 0; o < ORDERS; o++) {
			long nr;

			/* a count over the limit of the file is ">100000" */
			at += strspn(at, " >");
			nr = strtol(at, &at, 10) << o;
			sum.all += nr;
			if (!strcmp(type, "Unmovable"))
				sum.unmovable += nr;
			if (o >= BLOCK_ORDER)
				sum.whole += nr;
		}
		rows++;
	}
	fclose(f);
	if (rows < 3)
		die("pagetypeinfo has %d rows", rows);
	return sum;
}

static void run_on(int cpu)
{
	cpu_set_t set;

	CPU_ZERO(&set);
	CPU_SET(cpu, &set);
	if (sched_setaffinity(0, sizeof(set), &set))
		die("run on CPU %d", cpu);
}

static void realtime(int priority)
{
	struct sched_param rt = { .sched_priority = priority };

	if (sched_setscheduler(0, priority ? SCHED_FIFO : SCHED_OTHER, &rt))
		die("real-time priority %d", priority);
}

/*
 * init pins kswapd and kcompactd to CPU 0. This child keeps them off it,
 * so they do not free pageblocks during the setup or the measurement.
 */
static pid_t hold_cpu0(void)
{
	pid_t pid = fork();

	if (pid < 0)
		die("fork");
	if (!pid) {
		prctl(PR_SET_PDEATHSIG, SIGKILL);
		run_on(0);
		realtime(1);
		for (;;)
			__builtin_ia32_pause();
	}
	return pid;
}

static void pin_unmovable(void)
{
	struct rlimit lim = { 2 * PIPES + 64, 2 * PIPES + 64 };
	static char buf[PIPE_STEP];
	static size_t left;
	static int fds[2], pipes;
	int settled = 0;

	if (setrlimit(RLIMIT_NOFILE, &lim))
		die("file limit");
	for (;;) {
		struct zone_free now = zone_free();

		settled = now.unmovable || now.whole ? 0 : settled + 1;
		if (settled == PIPE_SETTLE)
			return;
		if (!left) {
			if (pipes++ == PIPES)
				no_state(now);
			/* The pipes stay open until this process exits. */
			if (pipe(fds) || fcntl(fds[1], F_SETPIPE_SZ, PIPE_BYTES) < 0)
				die("pipe %d", pipes);
			left = PIPE_BYTES;
		}
		if (write(fds[1], buf, sizeof(buf)) != (ssize_t)sizeof(buf))
			die("fill pipe %d", pipes);
		left -= sizeof(buf);
	}
}

int main(int argc, char **argv)
{
	size_t total = sysconf(_SC_PHYS_PAGES), filled = 0, first, at, bad = 0;
	struct timespec begin, end;
	struct counters a, b;
	struct zone_free free;
	long asked = 0;
	pid_t holder;
	int tries;
	char *map;

	if (argc != 3) {
		fprintf(stderr, "usage: swap-load DEFRAG_MODE SWAP_DEVICE\n");
		return 2;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);

	/*
	 * The reserve of ZONE_DMA becomes larger than the zone, so its free
	 * pageblocks do not serve as a fallback for ZONE_DMA32.
	 */
	put("/proc/sys/vm/lowmem_reserve_ratio", "1 1 1");
	/*
	 * Short per-CPU lists. Otherwise the one of CPU 1 takes thousands of
	 * unmovable pages in the setup and gives them back later.
	 */
	put("/proc/sys/vm/percpu_pagelist_high_fraction", "10000");
	/* khugepaged raises this to 35 MiB, which the free pages would not pass. */
	put("/proc/sys/vm/min_free_kbytes", MIN_FREE_KB);
	put("/proc/sys/vm/defrag_mode", "0");
	hist_start("table", TABLE, "order == 0");
	hist_start("table_fail", TABLE, "order == 0 && pfn == 0xffffffffffffffff");
	hist_start("memcg", MEMCG, "bytes_req == " MEMCG_BYTES);
	hist_start("memcg_fail", MEMCG, "bytes_req == " MEMCG_BYTES " && ptr == 0");

	/* swapon waits for a worker on each CPU, so it comes before the hold. */
	if (swapon(argv[2], 0))
		die("swapon %s", argv[2]);
	holder = hold_cpu0();

	/*
	 * The setup runs on CPU 1. The unmovable pages that it leaves on the
	 * per-CPU list do not serve the swap tables, which CPU 0 allocates.
	 */
	run_on(1);
	map = mmap(NULL, total * PAGE, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (map == MAP_FAILED || madvise(map, total * PAGE, MADV_NOHUGEPAGE))
		die("map %zu pages", total);
	while (zone_free().whole > FILL_STOP) {
		for (at = 0; at < 512; at++, filled++)
			*(uint64_t *)(map + filled * PAGE) = stamp(filled);
		if (filled + 512 > total)
			die("the fill did not converge");
	}
	for (at = 7; at < filled; at += 8)
		if (madvise(map + at * PAGE, PAGE, MADV_DONTNEED))
			die("drop page %zu", at);
	/*
	 * Reading a histogram allocates unmovable pages and can claim a
	 * pageblock for them, so it comes before the pages are pinned. Nothing
	 * is swapped between here and the measurement.
	 */
	a = counters();
	/*
	 * Per-CPU lists and RCU give unmovable pages back a moment later, and
	 * those can make up a whole pageblock. Wait for them. The check comes
	 * last, on CPU 0 with defrag_mode set. Pin again when it fails, with
	 * defrag_mode 0, because the pipe pages need the fallback.
	 */
	for (tries = 0;; tries++) {
		pin_unmovable();
		sleep(3);
		realtime(2);
		run_on(0);
		put("/proc/sys/vm/defrag_mode", argv[1]);
		free = zone_free();
		if (!free.whole && free.unmovable <= UNMOVABLE_LEFT)
			break;
		put("/proc/sys/vm/defrag_mode", "0");
		run_on(1);
		realtime(0);
		if (tries == PIN_TRIES)
			no_state(free);
	}

	clock_gettime(CLOCK_MONOTONIC, &begin);
	for (first = 0; first < 512; first += 4)
		for (at = first; at < filled; at += 512, asked++)
			if (madvise(map + at * PAGE, PAGE, MADV_PAGEOUT))
				die("page out %zu", at);
	clock_gettime(CLOCK_MONOTONIC, &end);
	b = counters();
	put("/proc/sys/vm/defrag_mode", "0");
	realtime(0);
	kill(holder, SIGKILL);

	for (at = 0; at < filled; at++)
		if (*(uint64_t *)(map + at * PAGE) != (at % 8 == 7 ? 0 : stamp(at)))
			bad++;

	printf("swap-load: result mode=%s free=%ld unmovable=%ld whole=%ld asked=%ld pswpout=%ld atomic=%ld atomic_fail=%ld wakes=%ld retry=%ld retry_fail=%ld memcg=%ld memcg_fail=%ld memcg_retry=%ld ms=%ld pswpin=%ld bad=%zu\n",
	       argv[1], free.all, free.unmovable, free.whole, asked, b.out - a.out,
	       b.table.atomic - a.table.atomic,
	       b.table_fail.atomic - a.table_fail.atomic,
	       b.table.wakes - a.table.wakes,
	       b.table.retry - a.table.retry,
	       b.table_fail.retry - a.table_fail.retry,
	       b.memcg.atomic - a.memcg.atomic,
	       b.memcg_fail.atomic - a.memcg_fail.atomic,
	       b.memcg.retry - a.memcg.retry,
	       (end.tv_sec - begin.tv_sec) * 1000 +
	       (end.tv_nsec - begin.tv_nsec) / 1000000,
	       vmstat("pswpin") - a.in, bad);
	return bad ? 1 : 0;
}
