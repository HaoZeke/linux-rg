/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Put the zone in the state c0b1c272333d describes, then fault 64 KiB
 * folios and report what direct compaction did for this process.
 *
 *   wmark-load DEFRAG_MODE PIPE_MIB FAULTS
 *
 * Pipe pages are unmovable. Every pipe is written full and read down to
 * its last page, so each unmovable pageblock keeps a pin and the free
 * space around it merges to orders 4 to 8. Anonymous 4 KiB pages then
 * take the movable free lists down until no block of order 4 is left
 * there and no whole pageblock is free. Every second one of a range is
 * dropped, which gives compaction movable pages and room to pack them.
 *
 * At that point the only free blocks of order 4 and up belong to another
 * migratetype. Nothing in the kernel is patched for this: the state is
 * read from /proc/pagetypeinfo, the outcome from the mTHP counters,
 * /proc/vmstat and the compaction trace events of this process.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>

#define PAGE 4096UL
#define FOLIO (64UL << 10)
#define PIPE_BYTES (1UL << 20)
#define ORDERS 11
#define BLOCK_ORDER 9
#define FOLIO_ORDER 4
/* movable pages in order-4 blocks that may be left when the fill stops */
#define FILL_STOP 64
/*
 * With defrag_mode off the fill may claim unmovable blocks. It stops with
 * this many pages left there, enough for the folios and short of OOM.
 */
#define FOREIGN_FLOOR 20480
/* folios that may be left in ZONE_DMA after the fill, with a margin */
#define PRIME 512L
#define HOLE_SPAN (96UL << 20)

#define TRACING "/sys/kernel/tracing/"
#define THP "/sys/kernel/mm/transparent_hugepage/"
#define MTHP THP "hugepages-64kB/"

struct zone_free {
	long movable;	/* pages in movable blocks of order 4 to 8 */
	long foreign;	/* same, unmovable and reclaimable */
	long whole;	/* pages in blocks of order 9 and up, any of the three */
};

struct counters {
	long alloc, fallback;
	long stall, fail, success, scanned;
	struct zone_free free;
};

struct events {
	long tries, begins, finished, no_page, success;
};

static void die(const char *fmt, ...)
{
	va_list ap;

	printf("FAIL  wmark-load: ");
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	printf(": %s\n", strerror(errno));
	exit(1);
}

static void put(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY | O_TRUNC);

	if (fd < 0 || write(fd, text, strlen(text)) != (ssize_t)strlen(text))
		die("write %s", path);
	close(fd);
}

static long get(const char *path)
{
	FILE *f = fopen(path, "r");
	long value;

	if (!f || fscanf(f, "%ld", &value) != 1)
		die("read %s", path);
	fclose(f);
	return value;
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
	die("vmstat has no %s", key);
	return 0;
}

/*
 * ZONE_DMA is left out. 4 KiB pages do not reach it while ZONE_DMA32 is
 * above its watermark. main() uses it up with 64 KiB folios instead, and
 * its lowmem reserve keeps the last blocks there.
 */
static struct zone_free zone_free(void)
{
	FILE *f = fopen("/proc/pagetypeinfo", "r");
	struct zone_free sum = { 0 };
	char line[512], zone[32], type[32];
	int rows = 0;

	if (!f)
		die("open pagetypeinfo");
	while (fgets(line, sizeof(line), f)) {
		long nr[ORDERS] = { 0 }, part = 0;
		int node, used, o;
		char *at;

		if (sscanf(line, "Node %d, zone %31[^,], type %31s%n",
			   &node, zone, type, &used) != 3)
			continue;
		if (!strcmp(zone, "DMA"))
			continue;
		if (strcmp(type, "Unmovable") && strcmp(type, "Movable") &&
		    strcmp(type, "Reclaimable"))
			continue;
		at = line + used;
		for (o = 0; o < ORDERS; o++)
			nr[o] = strtol(at, &at, 10);
		for (o = FOLIO_ORDER; o < BLOCK_ORDER; o++)
			part += nr[o] << o;
		for (; o < ORDERS; o++)
			sum.whole += nr[o] << o;
		if (!strcmp(type, "Movable"))
			sum.movable += part;
		else
			sum.foreign += part;
		rows++;
	}
	fclose(f);
	if (rows < 3)
		die("pagetypeinfo has %d rows", rows);
	return sum;
}

static struct counters counters(void)
{
	return (struct counters) {
		.alloc = get(MTHP "stats/anon_fault_alloc"),
		.fallback = get(MTHP "stats/anon_fault_fallback"),
		.stall = vmstat("compact_stall"),
		.fail = vmstat("compact_fail"),
		.success = vmstat("compact_success"),
		.scanned = vmstat("compact_migrate_scanned") -
			   vmstat("compact_daemon_migrate_scanned"),
		.free = zone_free(),
	};
}

static void trace_start(void)
{
	char pid[32];

	put(TRACING "tracing_on", "0");
	put(TRACING "buffer_size_kb", "8192");
	put(TRACING "trace", "\n");
	snprintf(pid, sizeof(pid), "%d", getpid());
	put(TRACING "set_event_pid", pid);
	put(TRACING "events/compaction/mm_compaction_try_to_compact_pages/enable", "1");
	put(TRACING "events/compaction/mm_compaction_begin/enable", "1");
	put(TRACING "events/compaction/mm_compaction_finished/enable", "1");
	put(TRACING "tracing_on", "1");
}

static struct events trace_stop(void)
{
	struct events ev = { 0 };
	char line[1024];
	FILE *f;

	put(TRACING "tracing_on", "0");
	put(TRACING "events/compaction/enable", "0");
	f = fopen(TRACING "trace", "r");
	if (!f)
		die("open trace");
	while (fgets(line, sizeof(line), f)) {
		if (strstr(line, "LOST"))
			die("the trace buffer overflowed");
		if (strstr(line, " mm_compaction_try_to_compact_pages: "))
			ev.tries++;
		if (strstr(line, " mm_compaction_begin: "))
			ev.begins++;
		if (strstr(line, " mm_compaction_finished: ")) {
			ev.finished++;
			if (strstr(line, "ret=no_suitable_page"))
				ev.no_page++;
			if (strstr(line, "ret=success"))
				ev.success++;
		}
	}
	fclose(f);
	return ev;
}

static void pin_unmovable(long mib)
{
	static char buf[PIPE_BYTES];
	int (*fds)[2] = calloc(mib, sizeof(*fds));
	struct rlimit lim = { 2 * mib + 64, 2 * mib + 64 };
	long i;

	if (!fds || setrlimit(RLIMIT_NOFILE, &lim))
		die("file limit");
	memset(buf, 0x5a, sizeof(buf));
	for (i = 0; i < mib; i++) {
		if (pipe(fds[i]) || fcntl(fds[i][1], F_SETPIPE_SZ, PIPE_BYTES) < 0)
			die("pipe %ld", i);
		if (write(fds[i][1], buf, sizeof(buf)) != (ssize_t)sizeof(buf))
			die("fill pipe %ld", i);
	}
	for (i = 0; i < mib; i++) {
		size_t left = PIPE_BYTES - PAGE;

		while (left) {
			ssize_t n = read(fds[i][0], buf, left);

			if (n <= 0)
				die("drain pipe %ld", i);
			left -= n;
		}
	}
	/* The pipes stay open until this process exits. */
}

static uint64_t stamp(size_t at)
{
	return 0x9e3779b97f4a7c15ULL * (at + 1);
}

int main(int argc, char **argv)
{
	unsigned long total = sysconf(_SC_PHYS_PAGES) * PAGE;
	struct counters before, after;
	size_t filled = 0, at, bad = 0;
	struct events ev;
	char *fill, *map, *folios;
	struct sched_param rt = { .sched_priority = 1 };
	cpu_set_t cpu;
	long i, faults, prime, primed;

	if (argc != 4) {
		fprintf(stderr, "usage: wmark-load DEFRAG_MODE PIPE_MIB FAULTS\n");
		return 2;
	}
	faults = atol(argv[3]);
	setvbuf(stdout, NULL, _IOLBF, 0);
	CPU_ZERO(&cpu);
	CPU_SET(0, &cpu);
	if (sched_setaffinity(0, sizeof(cpu), &cpu))
		die("affinity");
	put("/proc/sys/vm/defrag_mode", argv[1]);

	/* kswapd and kcompactd are pinned here and wait for this to finish. */
	if (sched_setscheduler(0, SCHED_FIFO, &rt))
		die("SCHED_FIFO");
	pin_unmovable(atol(argv[2]));

	fill = mmap(NULL, total, PROT_READ | PROT_WRITE,
		    MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	map = mmap(NULL, (faults + PRIME) * FOLIO + FOLIO, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (fill == MAP_FAILED || map == MAP_FAILED)
		die("mmap");
	folios = (char *)(((uintptr_t)map + FOLIO - 1) & ~(FOLIO - 1));
	if (madvise(fill, total, MADV_NOHUGEPAGE) ||
	    madvise(folios, (faults + PRIME) * FOLIO, MADV_HUGEPAGE))
		die("madvise");

	for (;;) {
		struct zone_free now = zone_free();
		long usable = now.movable + now.whole;
		long step = usable / 8 > 32 ? usable / 8 : 32;

		if (usable <= FILL_STOP || now.foreign < FOREIGN_FLOOR)
			break;
		while (step-- && filled + PAGE <= total) {
			*(uint64_t *)(fill + filled) = stamp(filled);
			filled += PAGE;
		}
		if (filled + PAGE > total)
			die("the fill did not converge");
	}
	if (filled < HOLE_SPAN)
		die("only %zu bytes were filled", filled);
	/*
	 * No direct compaction here. A pass that fails would set skip hints
	 * and defer the ones that are measured.
	 */
	put(THP "defrag", "never");
	prime = get(MTHP "stats/anon_fault_fallback");
	for (i = 0; i < PRIME; i++) {
		folios[(faults + i) * FOLIO] = 1;
		if (get(MTHP "stats/anon_fault_fallback") != prime)
			break;
	}
	primed = i;
	put(THP "defrag", "madvise");
	for (at = PAGE; at < HOLE_SPAN; at += 2 * PAGE) {
		if (madvise(fill + at, PAGE, MADV_DONTNEED))
			die("drop a page");
	}

	trace_start();
	before = counters();
	for (i = 0; i < faults; i++)
		folios[i * FOLIO] = 1;
	after = counters();
	ev = trace_stop();

	for (at = 0; at < filled; at += PAGE) {
		uint64_t want = at < HOLE_SPAN && (at / PAGE) % 2 ? 0 : stamp(at);

		if (*(uint64_t *)(fill + at) != want)
			bad++;
	}
	printf("wmark-load: free_before movable=%ld foreign=%ld whole=%ld free_after movable=%ld foreign=%ld whole=%ld filled_mib=%zu primed=%ld\n",
	       before.free.movable, before.free.foreign, before.free.whole,
	       after.free.movable, after.free.foreign, after.free.whole,
	       filled >> 20, primed);
	printf("wmark-load: result mode=%s faults=%ld alloc=%ld fallback=%ld stall=%ld fail=%ld success=%ld scanned=%ld tries=%ld begins=%ld finished=%ld no_suitable=%ld fin_success=%ld foreign=%ld whole=%ld bad=%zu\n",
	       argv[1], faults, after.alloc - before.alloc,
	       after.fallback - before.fallback, after.stall - before.stall,
	       after.fail - before.fail, after.success - before.success,
	       after.scanned - before.scanned, ev.tries, ev.begins,
	       ev.finished, ev.no_page, ev.success,
	       after.free.foreign, before.free.whole, bad);
	return bad ? 1 : 0;
}
