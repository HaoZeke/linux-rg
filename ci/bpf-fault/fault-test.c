// SPDX-License-Identifier: GPL-2.0-only
/*
 * Checks patch 0096: BPF programs that handle the page faults of a range.
 *
 *   fault-test [DIRECTORY...]
 *
 * Each DIRECTORY is on a file system with regular files whose pages come from
 * the page cache. Each line is a check, and the last line counts those that
 * failed. Needs root, and swap for a part of it.
 */
#define _GNU_SOURCE
#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include <fcntl.h>
#include <linux/userfaultfd.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include "attach.h"
#include "fault.h"
#include "fault.skel.h"

#ifndef MADV_GUARD_INSTALL
#define MADV_GUARD_INSTALL 102
#endif

#define HUGE_BYTES (2UL << 20)
#define MISSING BPF_FAULT_FLAG_MISSING
#define WP BPF_FAULT_FLAG_WP

static int failed;
static bool quiet = true;

static void check(bool ok, const char *format, ...)
{
	va_list args;

	va_start(args, format);
	printf("%s  ", ok ? "ok  " : "FAIL");
	vprintf(format, args);
	printf("\n");
	va_end(args);
	failed += !ok;
}

static void die(const char *what)
{
	printf("FAIL  %s: %s\n", what, strerror(errno));
	exit(1);
}

static void title(const char *text)
{
	printf("\n=== %s\n", text);
	fflush(stdout);
}

static int print(enum libbpf_print_level level, const char *format, va_list args)
{
	(void)level;
	return quiet ? 0 : vfprintf(stdout, format, args);
}

/* The programs, their maps and what came out of the ring buffer. */
struct setup {
	struct fault_bpf *bpf;
	volatile struct fault_bpf__bss *state;	/* the programs change it */
	struct image_page *image;
	struct ring_buffer *ring;
	int ops;
	struct record *records;
	int count;
	int capacity;
	bool discard;
};

static int take(void *context, void *data, size_t size)
{
	struct setup *s = context;

	if (size < sizeof(struct record))
		die("short record");
	if (s->discard)
		return 0;
	if (s->count == s->capacity)
		die("more records than there is space for");
	memcpy(&s->records[s->count++], data, sizeof(struct record));
	return 0;
}

static void open_setup(struct setup *s, size_t ring_bytes, int capacity)
{
	memset(s, 0, sizeof(*s));
	s->bpf = fault_bpf__open();
	if (!s->bpf)
		die("open the programs");
	if (ring_bytes)
		bpf_map__set_max_entries(s->bpf->maps.records, ring_bytes);
	if (fault_bpf__load(s->bpf))
		die("load the programs");
	if (fault_prepare(s->bpf->maps.ops))
		die("prepare the programs");
	s->ops = bpf_map__fd(s->bpf->maps.ops);
	s->state = s->bpf->bss;
	s->image = mmap(NULL, IMAGE_PAGES * PAGE_BYTES, PROT_READ | PROT_WRITE,
			MAP_SHARED, bpf_map__fd(s->bpf->maps.image), 0);
	if (s->image == MAP_FAILED)
		die("map the image");
	for (size_t i = 0; i < IMAGE_PAGES * PAGE_BYTES / 8; i++)
		((unsigned long *)s->image)[i] = (i + 1) * 0x9e3779b97f4a7c15UL;
	s->ring = ring_buffer__new(bpf_map__fd(s->bpf->maps.records), take, s, NULL);
	s->records = malloc(capacity * sizeof(struct record));
	s->capacity = capacity;
	if (!s->ring || !s->records)
		die("ring buffer");
}

static void close_setup(struct setup *s)
{
	ring_buffer__free(s->ring);
	munmap(s->image, IMAGE_PAGES * PAGE_BYTES);
	fault_bpf__destroy(s->bpf);
	free(s->records);
}

static void reset(struct setup *s, const void *base)
{
	ring_buffer__consume(s->ring);
	s->count = 0;
	s->state->base = (unsigned long)base;
	s->state->missing_runs = 0;
	s->state->wp_runs = 0;
	s->state->full = 0;
	s->state->refuse = 0;
	s->state->relocate = 0;
	s->state->again = 0;
}

static int drain(struct setup *s)
{
	ring_buffer__consume(s->ring);
	return s->count;
}

static unsigned char *memory(size_t bytes)
{
	unsigned char *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE,
				MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	if (p == MAP_FAILED)
		die("mmap");
	return p;
}

/* Memory whose address is a multiple of the size of a huge page. */
static unsigned char *huge_memory(size_t bytes)
{
	unsigned char *p = memory(bytes + HUGE_BYTES);
	size_t head = -(unsigned long)p % HUGE_BYTES;

	if (head)
		munmap(p, head);
	munmap(p + head + bytes, HUGE_BYTES - head);
	if (madvise(p + head, bytes, MADV_HUGEPAGE))
		die("MADV_HUGEPAGE");
	return p + head;
}

/* Prints nothing and returns -1 if smaps does not know the address. */
static long smaps(const void *address, const char *field, char *flags, size_t size)
{
	FILE *f = fopen("/proc/self/smaps", "r");
	unsigned long start, end;
	bool here = false;
	char line[512];
	long value = -1;

	while (f && fgets(line, sizeof(line), f)) {
		if (sscanf(line, "%lx-%lx ", &start, &end) == 2)
			here = start <= (unsigned long)address &&
			       (unsigned long)address < end;
		else if (here && field && !strncmp(line, field, strlen(field)))
			value = atol(line + strlen(field) + 1);
		else if (here && flags && !strncmp(line, "VmFlags:", 8))
			(void)strncat(strcpy(flags, ""), line, size - 1);
	}
	if (f)
		fclose(f);
	return value;
}

static sigjmp_buf escape;

static void on_signal(int sig)
{
	siglongjmp(escape, sig);
}

/* The signal that a read of the byte raises, SIGBUS or SIGSEGV, or 0. */
static int read_signal(const volatile unsigned char *p)
{
	struct sigaction action = { .sa_handler = on_signal }, bus, segv;
	int raised;

	sigaction(SIGBUS, &action, &bus);
	sigaction(SIGSEGV, &action, &segv);
	raised = sigsetjmp(escape, 1);
	if (!raised)
		(void)*p;
	sigaction(SIGBUS, &bus, NULL);
	sigaction(SIGSEGV, &segv, NULL);
	return raised;
}

/* Every page of the range has one record, with the bytes of the image. */
static bool exact(struct setup *s, const unsigned char *base, int first, int pages)
{
	unsigned char *seen = calloc(IMAGE_PAGES, 1);
	bool ok = drain(s) == pages;

	for (int i = 0; ok && i < s->count; i++) {
		unsigned long n = (s->records[i].address - (unsigned long)base) / PAGE_BYTES;

		ok = n >= (unsigned long)first && n < (unsigned long)(first + pages) &&
		     !seen[n]++ &&
		     !memcmp(s->records[i].page, &s->image[n], PAGE_BYTES);
	}
	free(seen);
	return ok;
}

static bool all_zero(const unsigned char *p)
{
	return !p[0] && !memcmp(p, p + 1, PAGE_BYTES - 1);
}

static void test_missing(struct setup *s)
{
	const int pages = 64;
	unsigned char *p = memory(pages * PAGE_BYTES), copy[PAGE_BYTES];
	char flags[256] = "";
	int link, fds[2];

	title("missing pages of anonymous memory");
	reset(s, p);
	link = fault_attach(s->ops, p, pages * PAGE_BYTES, 0);
	check(link >= 0, "attach for missing faults (%d)", link);
	smaps(p, NULL, flags, sizeof(flags));
	check(strstr(flags, " um") && strstr(flags, " bf") && !strstr(flags, " uw"),
	      "smaps has um and bf, not uw");
	for (int i = 0; i < 32; i++)
		if (p[i * PAGE_BYTES] != s->image[i].bytes[0])
			break;
	check(!memcmp(p, s->image, 32 * PAGE_BYTES), "a read finds the content of the image");
	check(s->state->missing_runs == 32, "one run for each page (%lu)",
	      s->state->missing_runs);
	p[32 * PAGE_BYTES + 123] = 7;
	check(s->state->last_address == (unsigned long)&p[32 * PAGE_BYTES + 123],
	      "the program gets the exact address");
	check(!memcmp(&p[32 * PAGE_BYTES], &s->image[32], 123) &&
	      p[32 * PAGE_BYTES + 123] == 7 &&
	      !memcmp(&p[32 * PAGE_BYTES + 124], &s->image[32].bytes[124], PAGE_BYTES - 124),
	      "a write changes only what it writes");
	if (pipe(fds))
		die("pipe");
	check(write(fds[1], &p[33 * PAGE_BYTES], PAGE_BYTES) == PAGE_BYTES &&
	      read(fds[0], copy, PAGE_BYTES) == PAGE_BYTES &&
	      !memcmp(copy, &s->image[33], PAGE_BYTES), "write() from a missing page");
	check(write(fds[1], copy, 100) == 100 && read(fds[0], &p[34 * PAGE_BYTES], 100) == 100 &&
	      !memcmp(&p[34 * PAGE_BYTES], copy, 100) &&
	      !memcmp(&p[34 * PAGE_BYTES + 100], &s->image[34].bytes[100], PAGE_BYTES - 100),
	      "read() into a missing page");
	check(!madvise(&p[35 * PAGE_BYTES], 8 * PAGE_BYTES, MADV_POPULATE_WRITE) &&
	      !memcmp(&p[35 * PAGE_BYTES], &s->image[35], 8 * PAGE_BYTES),
	      "MADV_POPULATE_WRITE");
	check(!madvise(p, PAGE_BYTES, MADV_DONTNEED) && !memcmp(p, s->image, PAGE_BYTES),
	      "a page is filled again after MADV_DONTNEED");

	s->state->again = 5;
	s->state->missing_runs = 0;
	check(!memcmp(&p[50 * PAGE_BYTES], &s->image[50], PAGE_BYTES) &&
	      s->state->missing_runs == 6, "-EAGAIN five times, then the page");
	s->state->refuse = (unsigned long)&p[51 * PAGE_BYTES];
	check(read_signal(&p[51 * PAGE_BYTES]) == SIGBUS, "SIGBUS if the program fails");
	check(write(fds[1], &p[51 * PAGE_BYTES], 8) == -1 && errno == EFAULT,
	      "EFAULT if it fails in a system call");
	s->state->refuse = 0;
	check(!memcmp(&p[51 * PAGE_BYTES], &s->image[51], PAGE_BYTES),
	      "the page can still be filled later");

	check(!fault_command(link, BPF_FAULT_UNREGISTER, &p[60 * PAGE_BYTES], 2 * PAGE_BYTES) &&
	      all_zero(&p[60 * PAGE_BYTES]) && all_zero(&p[61 * PAGE_BYTES]) &&
	      !memcmp(&p[62 * PAGE_BYTES], &s->image[62], PAGE_BYTES),
	      "a part of the range without the program");
	check(!fault_command(link, BPF_FAULT_REGISTER, &p[60 * PAGE_BYTES], 2 * PAGE_BYTES) &&
	      !madvise(&p[60 * PAGE_BYTES], PAGE_BYTES, MADV_DONTNEED) &&
	      !memcmp(&p[60 * PAGE_BYTES], &s->image[60], PAGE_BYTES),
	      "and with it again");
	close(link);
	check(all_zero(&p[63 * PAGE_BYTES]), "zeroes after the link is closed");
	smaps(p, NULL, flags, sizeof(flags));
	check(!strstr(flags, " um") && !strstr(flags, " bf"), "smaps has neither um nor bf");
	close(fds[0]);
	close(fds[1]);
	munmap(p, pages * PAGE_BYTES);
}

static void test_wp(struct setup *s)
{
	const int pages = 64;
	const size_t bytes = pages * PAGE_BYTES;
	unsigned char *p = memory(bytes);
	char flags[256] = "";
	int link, fds[2];
	bool ok;

	title("first writes to protected pages");
	reset(s, p);
	memcpy(p, s->image, bytes);
	link = fault_attach(s->ops, p, bytes, WP);
	check(link >= 0, "attach for write faults (%d)", link);
	smaps(p, NULL, flags, sizeof(flags));
	check(strstr(flags, " uw") && strstr(flags, " bf") && !strstr(flags, " um"),
	      "smaps has uw and bf, not um");
	p[0]++;
	p[0]--;
	check(!s->state->wp_runs, "nothing happens before the pages are protected");
	check(!fault_command(link, BPF_FAULT_WP_ENABLE, p, bytes), "protect the range");
	check(!memcmp(p, s->image, bytes) && !s->state->wp_runs, "reads do not run the program");
	for (int round = 0; round < 3; round++)
		for (int i = 0; i < pages; i++)
			p[i * PAGE_BYTES + 5]++;
	check(s->state->wp_runs == (unsigned long)pages, "one run for each page (%lu)",
	      s->state->wp_runs);
	check(exact(s, p, 0, pages), "the records have the bytes before the write");
	ok = true;
	for (int i = 0; i < pages; i++)
		ok &= p[i * PAGE_BYTES + 5] == (unsigned char)(s->image[i].bytes[5] + 3);
	check(ok, "the writes are there");

	memcpy(p, s->image, bytes);
	reset(s, p);
	fault_command(link, BPF_FAULT_WP_ENABLE, p, bytes);
	if (pipe(fds) || write(fds[1], "abc", 3) != 3)
		die("pipe");
	check(read(fds[0], &p[PAGE_BYTES], 3) == 3 && exact(s, p, 1, 1), "read() into a page");
	s->state->again = 3;
	p[2 * PAGE_BYTES] = 1;
	check(s->state->wp_runs == 5 && drain(s) == 2, "-EAGAIN three times, one record");
	check(!fault_command(link, 0, p, bytes), "take the protection away");
	memset(p, 1, bytes);
	check(drain(s) == 2, "no record without protection");

	fault_command(link, BPF_FAULT_WP_ENABLE, p, bytes);
	close(link);
	memset(p, 2, bytes);
	check(drain(s) == 2, "no record after the link is closed");
	close(fds[0]);
	close(fds[1]);
	munmap(p, bytes);
}

static void test_both(struct setup *s)
{
	const int pages = 32;
	const size_t bytes = pages * PAGE_BYTES;
	unsigned char *p = memory(bytes);
	int link;

	title("both kinds in one range");
	reset(s, p);
	link = fault_attach(s->ops, p, bytes, MISSING | WP);
	check(link >= 0, "attach for both (%d)", link);
	for (int i = 0; i < 16; i++)
		(void)*(volatile unsigned char *)&p[i * PAGE_BYTES];
	check(!fault_command(link, BPF_FAULT_WP_ENABLE, p, bytes), "protect the range");
	for (int i = 0; i < pages; i++)
		p[i * PAGE_BYTES] = ~p[i * PAGE_BYTES];
	check(s->state->missing_runs == (unsigned long)pages, "each page was filled (%lu)",
	      s->state->missing_runs);
	check(exact(s, p, 0, pages), "the content of the image is recorded, also for new pages");
	s->count = 0;
	for (int i = 0; i < pages; i++)
		p[i * PAGE_BYTES] = ~p[i * PAGE_BYTES];
	fault_command(link, BPF_FAULT_WP_ENABLE, p, bytes);
	memset(p, 0, bytes);
	check(exact(s, p, 0, pages), "the same after the range is protected again");
	close(link);
	munmap(p, bytes);
}

static void test_zero(struct setup *s)
{
	const int pages = 4;
	unsigned char *p = memory(pages * PAGE_BYTES);
	int link;

	title("pages of zeroes");
	reset(s, p);
	link = fault_attach(s->ops, p, pages * PAGE_BYTES, WP);
	(void)*(volatile unsigned char *)p;
	fault_command(link, BPF_FAULT_WP_ENABLE, p, pages * PAGE_BYTES);
	(void)*(volatile unsigned char *)&p[PAGE_BYTES];
	for (int i = 0; i < 3; i++)
		p[i * PAGE_BYTES + 9] = 1;
	drain(s);
	check(s->count == 3 && all_zero(s->records[0].page) && all_zero(s->records[1].page) &&
	      all_zero(s->records[2].page), "read before, read after, and never read (%d)",
	      s->count);
	check(p[9] == 1 && p[PAGE_BYTES + 9] == 1 && p[2 * PAGE_BYTES + 9] == 1 &&
	      all_zero(&p[3 * PAGE_BYTES]), "the writes are there");
	close(link);
	munmap(p, pages * PAGE_BYTES);
}

static void test_huge(struct setup *s)
{
	unsigned char *p = huge_memory(HUGE_BYTES);
	long before, after;
	int link;

	title("huge pages");
	reset(s, p);
	memcpy(p, s->image, HUGE_BYTES);
	before = smaps(p, "AnonHugePages:", NULL, 0);
	check(before == 2048, "the memory is one huge page (%ld kB)", before);
	link = fault_attach(s->ops, p, HUGE_BYTES, WP);
	check(!fault_command(link, BPF_FAULT_WP_ENABLE, p, HUGE_BYTES), "protect it");
	check(smaps(p, "AnonHugePages:", NULL, 0) == before, "it is still one huge page");
	p[100 * PAGE_BYTES] ^= 1;
	p[101 * PAGE_BYTES] ^= 1;
	p[511 * PAGE_BYTES] ^= 1;
	after = smaps(p, "AnonHugePages:", NULL, 0);
	check(!after && drain(s) == 3 &&
	      s->records[0].address == (unsigned long)&p[100 * PAGE_BYTES] &&
	      s->records[2].address == (unsigned long)&p[511 * PAGE_BYTES] &&
	      !memcmp(s->records[0].page, &s->image[100], PAGE_BYTES) &&
	      !memcmp(s->records[1].page, &s->image[101], PAGE_BYTES) &&
	      !memcmp(s->records[2].page, &s->image[511], PAGE_BYTES),
	      "three writes split it and give three records");
	s->count = 0;
	for (int i = 0; i < 512; i++)
		p[i * PAGE_BYTES + 1] ^= 1;
	drain(s);
	check(s->count == 509, "the other pages stayed protected (%d)", s->count);
	close(link);
	munmap(p, HUGE_BYTES);

	p = huge_memory(HUGE_BYTES);
	reset(s, p);
	(void)*(volatile unsigned char *)p;
	link = fault_attach(s->ops, p, HUGE_BYTES, WP);
	fault_command(link, BPF_FAULT_WP_ENABLE, p, HUGE_BYTES);
	p[7 * PAGE_BYTES] = 1;
	p[8 * PAGE_BYTES] = 1;
	check(drain(s) == 2 && all_zero(s->records[0].page), "a huge page of zeroes");
	close(link);
	munmap(p, HUGE_BYTES);

	p = huge_memory(HUGE_BYTES);
	reset(s, p);
	link = fault_attach(s->ops, p, HUGE_BYTES, MISSING);
	check(!memcmp(p, s->image, HUGE_BYTES) && s->state->missing_runs == 512 &&
	      !smaps(p, "AnonHugePages:", NULL, 0), "missing memory is filled in small pages");
	close(link);
	munmap(p, HUGE_BYTES);
}

/* Threads that all write to the pages of one range. */
struct writers {
	unsigned char *p;
	int threads;
	int pages;
	int slot;
	pthread_barrier_t *barrier;
};

static void *write_slot(void *context)
{
	struct writers *w = context;

	pthread_barrier_wait(w->barrier);
	for (int i = 0; i < w->pages; i++)
		((atomic_ulong *)&w->p[i * PAGE_BYTES])[w->slot] = ~0UL;
	return NULL;
}

static void write_all(unsigned char *p, int pages, int threads)
{
	struct writers w[16];
	pthread_t id[16];
	pthread_barrier_t barrier;

	pthread_barrier_init(&barrier, NULL, threads);
	for (int i = 0; i < threads; i++) {
		w[i] = (struct writers){ p, threads, pages, i, &barrier };
		if (pthread_create(&id[i], NULL, write_slot, &w[i]))
			die("pthread_create");
	}
	for (int i = 0; i < threads; i++)
		pthread_join(id[i], NULL);
}

static void test_race(struct setup *s)
{
	const int pages = 16, threads = 8, rounds = 200;
	const size_t bytes = pages * PAGE_BYTES;
	unsigned char *p = memory(bytes);
	int link, late = 0, lost = 0, slots = 0;

	title("eight threads write to the same pages");
	reset(s, p);
	link = fault_attach(s->ops, p, bytes, WP);
	for (int round = 0; round < rounds; round++) {
		memcpy(p, s->image, bytes);
		drain(s);
		s->count = 0;
		fault_command(link, BPF_FAULT_WP_ENABLE, p, bytes);
		write_all(p, pages, threads);
		if (!exact(s, p, 0, pages))
			late++;
		for (int i = 0; i < pages; i++)
			for (int slot = 0; slot < threads; slot++)
				lost += ((unsigned long *)&p[i * PAGE_BYTES])[slot] != ~0UL;
		slots += pages * threads;
	}
	check(!late, "%d rounds: one record for each page, without any of the writes", rounds);
	check(!lost, "none of the %d writes is lost", slots);
	close(link);

	reset(s, p);
	link = fault_attach(s->ops, p, bytes, MISSING);
	late = 0;
	for (int round = 0; round < rounds; round++) {
		madvise(p, bytes, MADV_DONTNEED);
		write_all(p, pages, threads);
		for (int i = 0; i < pages; i++) {
			unsigned long *word = (unsigned long *)&p[i * PAGE_BYTES];

			for (int slot = 0; slot < threads; slot++)
				late += word[slot] != ~0UL;
			late += !!memcmp(&word[threads], &((unsigned long *)&s->image[i])[threads],
					 PAGE_BYTES - threads * 8);
		}
	}
	check(!late, "%d rounds: each missing page is filled once, and has all writes", rounds);
	close(link);
	munmap(p, bytes);
}

static atomic_bool stop;

static void *consume(void *context)
{
	struct setup *s = context;

	while (!stop) {
		ring_buffer__consume(s->ring);
		usleep(500);
	}
	return NULL;
}

static void test_full(void)
{
	const int pages = IMAGE_PAGES;
	const size_t bytes = pages * PAGE_BYTES;
	unsigned char *p = memory(bytes);
	struct setup s;
	pthread_t reader;
	int link;

	title("a ring buffer for 15 pages, and 1024 writes");
	open_setup(&s, 64 << 10, 2 * pages);
	reset(&s, p);
	memcpy(p, s.image, bytes);
	link = fault_attach(s.ops, p, bytes, WP);
	fault_command(link, BPF_FAULT_WP_ENABLE, p, bytes);
	stop = false;
	pthread_create(&reader, NULL, consume, &s);
	write_all(p, pages, 4);
	stop = true;
	pthread_join(reader, NULL);
	check(s.state->full > 0, "the ring buffer was full (%lu times)", s.state->full);
	check(exact(&s, p, 0, pages), "no record is lost, and none is there twice");
	close(link);
	close_setup(&s);
	munmap(p, bytes);
}

/* Runs the function in a child, and returns whether that returned true. */
static bool in_child(bool (*function)(struct setup *, unsigned char *), struct setup *s,
		     unsigned char *p)
{
	int status;
	pid_t pid = fork();

	if (!pid)
		_exit(!function(s, p));
	return pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
	       !WEXITSTATUS(status);
}

static bool child_writes(struct setup *s, unsigned char *p)
{
	const unsigned long before = s->state->wp_runs + s->state->missing_runs;
	bool ok = !memcmp(p, s->image, 4 * PAGE_BYTES);

	memset(p, 3, 4 * PAGE_BYTES);
	return ok && all_zero(&p[5 * PAGE_BYTES]) &&
	       s->state->wp_runs + s->state->missing_runs == before;
}

static void test_layout(struct setup *s)
{
	const size_t bytes = 8 * PAGE_BYTES;
	unsigned char *p = memory(bytes), *q;
	int link;

	title("fork, mremap and munmap");
	reset(s, p);
	link = fault_attach(s->ops, p, bytes, MISSING | WP);
	check(!memcmp(p, s->image, 4 * PAGE_BYTES), "fill four pages");
	fault_command(link, BPF_FAULT_WP_ENABLE, p, bytes);
	check(in_child(child_writes, s, p), "a child has the pages, and no program");
	memset(p, 4, 4 * PAGE_BYTES);
	check(exact(s, p, 0, 4), "the parent still records its writes");

	reset(s, p);
	fault_command(link, BPF_FAULT_WP_ENABLE, p, bytes);
	q = memory(2 * PAGE_BYTES);
	check(mremap(p, 2 * PAGE_BYTES, 2 * PAGE_BYTES, MREMAP_MAYMOVE | MREMAP_FIXED, q) == q,
	      "move two pages");
	memset(q, 5, 2 * PAGE_BYTES);
	check(!drain(s), "the pages at the new address have no program");
	check(!munmap(&p[2 * PAGE_BYTES], PAGE_BYTES), "unmap one page");
	check(fault_command(link, BPF_FAULT_WP_ENABLE, p, bytes) == -ENOMEM,
	      "ENOMEM for a range with a hole");
	p[3 * PAGE_BYTES] = 6;
	check(drain(s) == 1, "the next page still has it");
	close(link);
	munmap(q, 2 * PAGE_BYTES);
	munmap(p, bytes);
}

static bool has_flag(const void *address, const char *flag)
{
	char flags[256] = "";

	smaps(address, NULL, flags, sizeof(flags));
	return strstr(flags, flag);
}

/* Both pages are in one VMA, which can be larger. */
static bool one_vma(const unsigned char *p)
{
	const unsigned long first = (unsigned long)p;
	FILE *f = fopen("/proc/self/maps", "r");
	unsigned long start, end;
	bool found = false;
	char line[512];

	while (f && fgets(line, sizeof(line), f))
		if (sscanf(line, "%lx-%lx ", &start, &end) == 2)
			found |= start <= first && first + 2 * PAGE_BYTES <= end;
	if (f)
		fclose(f);
	return found;
}

static bool child_hits_guard(struct setup *s, unsigned char *guard)
{
	(void)s;
	return read_signal(guard) == SIGSEGV;
}

/*
 * The kernel merges VMAs that differ only in the flags for guard pages and soft
 * dirty memory, and the result has to keep them. A private mapping of a file
 * has no other sign that fork() must copy its page tables, so without the flag
 * a child reads the file where the guard page was.
 */
static void test_guard(struct setup *s, const char *directory)
{
	const size_t bytes = 2 * PAGE_BYTES;
	unsigned char *p, *guard, *other;
	char name[4096], text[256];
	int fd, link;

	snprintf(text, sizeof(text), "guard pages in a private mapping of a file in %s", directory);
	title(text);
	snprintf(name, sizeof(name), "%s/fault-test", directory);
	fd = open(name, O_CREAT | O_TRUNC | O_RDWR, 0600);
	if (fd < 0 || write(fd, s->image, bytes) != (ssize_t)bytes || fsync(fd))
		die(name);

	for (int n = 0; n < 2; n++) {
		p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
		if (p == MAP_FAILED)
			die("mmap");
		guard = &p[n * PAGE_BYTES];
		other = &p[!n * PAGE_BYTES];
		reset(s, p);
		link = fault_attach(s->ops, guard, PAGE_BYTES, MISSING);
		check(link >= 0 && !madvise(guard, PAGE_BYTES, MADV_GUARD_INSTALL) &&
		      has_flag(guard, " gu") && !has_flag(other, " gu") &&
		      read_signal(guard) == SIGSEGV, "page %d of 2 has a program and is a guard", n);
		check(!fault_command(link, BPF_FAULT_REGISTER, other, PAGE_BYTES) && one_vma(p),
		      "attach the other page, which merges the two");
		check(has_flag(p, " gu") && has_flag(p, " bf"), "smaps still has gu");
		check(in_child(child_hits_guard, s, guard), "SIGSEGV in a child");
		check(read_signal(guard) == SIGSEGV && !read_signal(other) &&
		      s->state->missing_runs == 1, "SIGSEGV in the parent, and no run for it");
		close(link);
		check(has_flag(p, " gu") && !has_flag(p, " bf") &&
		      in_child(child_hits_guard, s, guard), "the same after the link is closed");
		munmap(p, bytes);

		p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
		if (p == MAP_FAILED)
			die("mmap");
		guard = &p[n * PAGE_BYTES];
		other = &p[!n * PAGE_BYTES];
		link = fault_attach(s->ops, other, PAGE_BYTES, MISSING);
		check(link >= 0 && !madvise(guard, PAGE_BYTES, MADV_GUARD_INSTALL) &&
		      has_flag(guard, " gu") && !has_flag(other, " gu"),
		      "page %d of 2 is a guard without a program", n);
		check(!fault_command(link, BPF_FAULT_UNREGISTER, other, PAGE_BYTES) && one_vma(p),
		      "take the program off the other page, which merges the two");
		check(has_flag(p, " gu") && !has_flag(p, " bf") &&
		      in_child(child_hits_guard, s, guard), "smaps still has gu, and SIGSEGV in a child");
		close(link);
		munmap(p, bytes);
	}
	close(fd);
	unlink(name);
}

static void clear_soft_dirty(void)
{
	int fd = open("/proc/self/clear_refs", O_WRONLY);

	if (fd < 0 || write(fd, "4", 1) != 1)
		die("clear_refs");
	close(fd);
}

/* A new mapping is soft dirty, and it stays that when it is merged. */
static void test_soft_dirty(struct setup *s)
{
	const size_t bytes = 2 * PAGE_BYTES;
	unsigned char *p, *fresh, *old;
	int link;

	title("soft dirty memory");
	for (int n = 0; n < 2; n++) {
		p = memory(bytes);
		fresh = &p[n * PAGE_BYTES];
		old = &p[!n * PAGE_BYTES];
		munmap(fresh, PAGE_BYTES);
		clear_soft_dirty();
		/* Without access at first, or it would merge with the old page. */
		if (mmap(fresh, PAGE_BYTES, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED,
			 -1, 0) != fresh)
			die("mmap");
		link = fault_attach(s->ops, fresh, PAGE_BYTES, MISSING);
		mprotect(fresh, PAGE_BYTES, PROT_READ | PROT_WRITE);
		check(link >= 0 && has_flag(fresh, " sd") && !has_flag(old, " sd"),
		      "page %d of 2 is new and has a program", n);
		check(!fault_command(link, BPF_FAULT_REGISTER, old, PAGE_BYTES) && one_vma(p) &&
		      has_flag(p, " sd"), "sd is there when the other page is attached");
		close(link);
		check(has_flag(p, " sd") && !has_flag(p, " bf"),
		      "and after the link is closed");
		munmap(p, bytes);

		p = memory(bytes);
		fresh = &p[n * PAGE_BYTES];
		old = &p[!n * PAGE_BYTES];
		link = fault_attach(s->ops, old, PAGE_BYTES, MISSING);
		munmap(fresh, PAGE_BYTES);
		clear_soft_dirty();
		if (mmap(fresh, PAGE_BYTES, PROT_READ | PROT_WRITE,
			 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != fresh)
			die("mmap");
		check(link >= 0 && has_flag(fresh, " sd") && !has_flag(old, " sd") &&
		      !fault_command(link, BPF_FAULT_UNREGISTER, old, PAGE_BYTES) &&
		      one_vma(p) && has_flag(p, " sd"),
		      "sd is there when the program is taken off the old page");
		close(link);
		munmap(p, bytes);
	}
}

static void test_file(struct setup *s, const char *directory)
{
	const int pages = 16;
	const size_t bytes = pages * PAGE_BYTES;
	char name[4096], text[256];
	unsigned char *p, *content = malloc(bytes), *plain;
	bool ok = true;
	int fd, link;

	snprintf(text, sizeof(text), "relocations in a private mapping of a file in %s", directory);
	title(text);
	snprintf(name, sizeof(name), "%s/fault-test", directory);
	fd = open(name, O_CREAT | O_TRUNC | O_RDWR, 0600);
	memcpy(content, s->image, bytes);
	if (fd < 0 || write(fd, content, bytes) != (ssize_t)bytes || fsync(fd))
		die(name);
	posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
	p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
	plain = mmap(NULL, bytes, PROT_READ, MAP_PRIVATE, fd, 0);
	reset(s, p);
	s->state->relocate = 0x1000;
	link = fault_attach(s->ops, p, bytes, MISSING);
	check(link >= 0, "attach for missing faults (%d)", link);
	check(fault_attach(s->ops, plain, bytes, WP) == -EINVAL, "EINVAL for write faults");
	for (int i = 0; i < pages; i++) {
		unsigned long *word = (unsigned long *)&p[i * PAGE_BYTES];
		unsigned long *old = (unsigned long *)&content[i * PAGE_BYTES];

		if (i % 2)
			word[1] = 42;
		ok &= word[0] == old[0] + 0x1000 && word[1] == (i % 2 ? 42 : old[1]) &&
		      !memcmp(&word[2], &old[2], PAGE_BYTES - 16);
	}
	check(ok, "reads and writes find relocated pages");
	check(s->state->missing_runs == (unsigned long)pages, "one run for each page (%lu)",
	      s->state->missing_runs);
	check(pread(fd, content, bytes, 0) == (ssize_t)bytes &&
	      !memcmp(content, s->image, bytes) && !memcmp(plain, content, bytes),
	      "the file and other mappings of it are as before");
	mprotect(p, bytes, PROT_READ);
	check(!madvise(p, bytes, MADV_DONTNEED) &&
	      *(unsigned long *)p == *(unsigned long *)content + 0x1000,
	      "the same for memory that is only readable");
	close(link);
	munmap(p, bytes);
	munmap(plain, bytes);
	close(fd);
	unlink(name);
	free(content);
}

static void test_swap(struct setup *s)
{
	const int pages = 256;
	const size_t bytes = pages * PAGE_BYTES;
	unsigned char *p = memory(bytes);
	long swapped;
	int link;

	title("swap");
	reset(s, p);
	link = fault_attach(s->ops, p, bytes, MISSING | WP);
	check(!memcmp(p, s->image, bytes), "fill %d pages", pages);
	fault_command(link, BPF_FAULT_WP_ENABLE, p, bytes);
	madvise(p, bytes, MADV_PAGEOUT);
	swapped = smaps(p, "Swap:", NULL, 0);
	check(swapped > 0, "pages are in swap (%ld kB)", swapped);
	check(!memcmp(p, s->image, bytes / 2) &&
	      s->state->missing_runs == (unsigned long)pages && !s->state->wp_runs,
	      "a read brings them back without a program");
	for (int i = 0; i < pages; i++)
		p[i * PAGE_BYTES] ^= 1;
	check(exact(s, p, 0, pages), "a write records the page as it was");
	close(link);
	munmap(p, bytes);
}

static int new_userfaultfd(__u64 mode, void *p, size_t bytes)
{
	struct uffdio_api api = { .api = UFFD_API };
	struct uffdio_register reg = {
		.range = { (unsigned long)p, bytes },
		.mode = mode,
	};
	int fd = syscall(__NR_userfaultfd, O_CLOEXEC | O_NONBLOCK);

	if (fd < 0 || ioctl(fd, UFFDIO_API, &api))
		die("userfaultfd");
	if (p && ioctl(fd, UFFDIO_REGISTER, &reg)) {
		close(fd);
		return -errno;
	}
	return fd;
}

/* Each byte after the last field in use has to be 0, so that a later kernel can use it. */
static bool every_unused_byte(int map_fd, const void *start, size_t len)
{
	const size_t first = offsetof(union bpf_attr, link_create.fault.flags) + sizeof(__u32);
	union bpf_attr attr;
	int link;

	for (size_t i = first; i < sizeof(attr); i++) {
		fault_attr(&attr, map_fd, start, len, MISSING);
		((unsigned char *)&attr)[i] = 1;
		link = syscall(__NR_bpf, BPF_LINK_CREATE, &attr, sizeof(attr));
		if (link >= 0)
			close(link);
		if (link >= 0 || errno != EINVAL) {
			printf("byte %zu does not give EINVAL\n", i);
			return false;
		}
	}
	return true;
}

static void test_refused(struct setup *s)
{
	const size_t bytes = 4 * PAGE_BYTES;
	const __u64 both = UFFDIO_REGISTER_MODE_MISSING | UFFDIO_REGISTER_MODE_WP;
	unsigned char *p = memory(bytes), *shared, *hole = memory(3 * PAGE_BYTES);
	int link, second, fd, memfd;
	struct uffdio_copy copy;
	struct uffdio_writeprotect protect;

	title("what is refused");
	reset(s, p);
	shared = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	check(fault_attach(s->ops, shared, bytes, MISSING) == -EINVAL, "shared memory");
	memfd = memfd_create("fault-test", 0);
	if (memfd < 0 || ftruncate(memfd, bytes))
		die("memfd");
	munmap(shared, bytes);
	shared = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE, memfd, 0);
	check(fault_attach(s->ops, shared, bytes, MISSING) == -EINVAL, "a private mapping of tmpfs");
	munmap(shared, bytes);
	close(memfd);
	munmap(&hole[PAGE_BYTES], PAGE_BYTES);
	check(fault_attach(s->ops, hole, 3 * PAGE_BYTES, MISSING) == -ENOMEM, "a hole");
	hole[0] = 1;
	check(hole[0] == 1 && !hole[1] && !s->state->missing_runs, "which changes nothing");
	check(fault_attach(s->ops, p + 1, bytes, MISSING) == -EINVAL, "an address inside a page");
	check(fault_attach(s->ops, p, 0, MISSING) == -EINVAL, "no length");
	check(fault_attach(s->ops, p, -PAGE_BYTES, MISSING) == -EINVAL, "a length that wraps");
	check(fault_attach(s->ops, p, bytes, 1U << 1) == -EINVAL, "an unknown flag");
	check(every_unused_byte(s->ops, p, bytes), "any other byte of link_create that is not 0");
	check(fault_attach(bpf_map__fd(s->bpf->maps.image), p, bytes, MISSING) == -EINVAL,
	      "a map that is no struct_ops");
	check(bpf_link_create(s->ops, 0, BPF_STRUCT_OPS, NULL) == -EOPNOTSUPP,
	      "a link without a range");

	link = fault_attach(s->ops, p, bytes, MISSING | WP);
	second = fault_attach(s->ops, p, bytes, MISSING);
	check(second == -EBUSY, "memory of another link (%d)", second);
	check(new_userfaultfd(both, p, bytes) == -EBUSY, "UFFDIO_REGISTER for it");
	fault_command(link, BPF_FAULT_WP_ENABLE, p, bytes);
	fd = new_userfaultfd(0, NULL, 0);
	copy = (struct uffdio_copy){ (unsigned long)p, (unsigned long)s->image, PAGE_BYTES, 0, 0 };
	check(ioctl(fd, UFFDIO_COPY, &copy) == -1 && errno == ENOENT, "UFFDIO_COPY for it");
	protect = (struct uffdio_writeprotect){ { (unsigned long)p, bytes }, 0 };
	check(ioctl(fd, UFFDIO_WRITEPROTECT, &protect) == -1 && errno == ENOENT,
	      "UFFDIO_WRITEPROTECT for it");
	close(fd);
	p[0] = 1;
	check(exact(s, p, 0, 1), "after that the program still works");
	check(fault_command(link, BPF_FAULT_WP_ENABLE | BPF_FAULT_REGISTER, p, bytes) == -EINVAL,
	      "two commands at once");
	check(fault_command(s->ops, BPF_FAULT_WP_ENABLE, p, bytes) == -EINVAL ||
	      fault_command(s->ops, BPF_FAULT_WP_ENABLE, p, bytes) == -EBADF,
	      "a command for what is no link");
	close(link);

	fd = new_userfaultfd(both, p, bytes);
	check(fd >= 0 && fault_attach(s->ops, p, bytes, MISSING) == -EBUSY,
	      "memory of a userfaultfd");
	close(fd);
	link = fault_attach(s->ops, p, bytes, MISSING);
	check(link >= 0, "it works when that is closed");
	check(fault_command(link, BPF_FAULT_WP_ENABLE, p, bytes) == -EINVAL,
	      "protection from a link for missing faults");
	close(link);
	munmap(p, bytes);
	munmap(hole, PAGE_BYTES);
	munmap(&hole[2 * PAGE_BYTES], PAGE_BYTES);
}

/* Loads the programs with one more struct_ops map. */
static struct fault_bpf *load_with(const char *name)
{
	struct fault_bpf *bpf = fault_bpf__open();

	if (!bpf)
		die("open the programs");
	if (bpf_map__set_autocreate(bpf_object__find_map_by_name(bpf->obj, name), true))
		die(name);
	if (fault_bpf__load(bpf)) {
		fault_bpf__destroy(bpf);
		return NULL;
	}
	return bpf;
}

static void test_verifier(void)
{
	static const struct {
		const char *name;
		const char *text;
	} bad[] = {
		{ "bad_past_end", "a write behind the page" },
		{ "bad_any_index", "an index of up to two pages" },
		{ "bad_helper_past_end", "a helper that writes 8 bytes too many" },
		{ "bad_wp_write", "a write to the page in a write fault" },
		{ "bad_wp_helper_write", "the same by a helper" },
		{ "bad_ctx_write", "a write to the context" },
		{ "bad_sleeper", "a program that sleeps" },
	};
	unsigned char *p = memory(PAGE_BYTES);
	struct fault_bpf *bpf;
	__u32 zero = 0;
	int fd, err;

	title("what the verifier refuses");
	bpf = load_with("good_bounds");
	check(bpf, "it accepts reads of the first, the last and any other byte");
	if (bpf) {
		fd = bpf_map__fd(bpf->maps.good_bounds);
		check(fault_attach(fd, p, PAGE_BYTES, WP) == -EINVAL,
		      "EINVAL to attach a map that is not prepared");
		err = fault_prepare(bpf->maps.good_bounds);
		check(!err, "prepare it (%d)", err);
		check(fault_attach(fd, p, PAGE_BYTES, MISSING) == -EINVAL,
		      "EINVAL to attach a map without a program for the fault");
		fault_bpf__destroy(bpf);
	}
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		bpf = load_with(bad[i].name);
		check(!bpf, "%s", bad[i].text);
		fault_bpf__destroy(bpf);
	}
	bpf = load_with("jumper");
	check(bpf, "a program for write faults can have a tail call");
	if (bpf) {
		fd = bpf_program__fd(bpf->progs.fill);
		err = bpf_map_update_elem(bpf_map__fd(bpf->maps.jumps), &zero, &fd, 0);
		check(err == -EINVAL, "but not to a program that writes to the page (%d)", err);
		fault_bpf__destroy(bpf);
	}
	bpf = load_with("other_type");
	check(bpf, "a struct_ops map of another type can be loaded");
	if (bpf) {
		fault_prepare(bpf->maps.other_type);
		fd = bpf_map__fd(bpf->maps.other_type);
		check(fault_attach(fd, p, PAGE_BYTES, MISSING) == -EINVAL,
		      "but not attached to memory");
		fault_bpf__destroy(bpf);
	}
	munmap(p, PAGE_BYTES);
}

/* Threads fault while others change everything about the memory below them. */
struct churn {
	unsigned char *p;
	size_t bytes;
	atomic_int link;
};

static void *churn_touch(void *context)
{
	struct churn *c = context;
	unsigned int seed = (unsigned long)&seed >> 12;

	while (!stop) {
		unsigned char *q = &c->p[rand_r(&seed) % c->bytes];

		if (rand_r(&seed) % 2)
			*(volatile unsigned char *)q = 1;
		else
			(void)*(volatile unsigned char *)q;
	}
	return NULL;
}

static void *churn_commands(void *context)
{
	static const unsigned int commands[] = {
		0, BPF_FAULT_WP_ENABLE, BPF_FAULT_WP_ENABLE, BPF_FAULT_UNREGISTER,
		BPF_FAULT_REGISTER, BPF_FAULT_REGISTER,
	};
	struct churn *c = context;
	unsigned int seed = 1;

	while (!stop) {
		size_t start = rand_r(&seed) % (c->bytes / PAGE_BYTES);
		size_t pages = 1 + rand_r(&seed) % (c->bytes / PAGE_BYTES - start);
		unsigned char *q = &c->p[start * PAGE_BYTES];

		fault_command(c->link, commands[rand_r(&seed) % 6], q, pages * PAGE_BYTES);
		switch (rand_r(&seed) % 4) {
		case 0:
			madvise(q, pages * PAGE_BYTES, MADV_DONTNEED);
			break;
		case 1:
			madvise(q, pages * PAGE_BYTES, MADV_PAGEOUT);
			break;
		case 2:
			madvise(q, pages * PAGE_BYTES, MADV_COLLAPSE);
			break;
		}
	}
	return NULL;
}

static void test_churn(struct setup *s)
{
	struct churn c = { huge_memory(HUGE_BYTES), HUGE_BYTES, -1 };
	int links = 0, status = 0;
	pthread_t id[6];
	time_t end;

	title("eight seconds of everything at once");
	reset(s, c.p);
	s->discard = true;
	stop = false;
	c.link = fault_attach(s->ops, c.p, c.bytes, MISSING | WP);
	for (int i = 0; i < 5; i++)
		pthread_create(&id[i], NULL, churn_touch, &c);
	pthread_create(&id[5], NULL, churn_commands, &c);
	end = time(NULL) + 8;
	while (time(NULL) < end) {
		pid_t pid = fork();
		int old = c.link;

		if (!pid) {
			memset(c.p, 9, c.bytes);
			_exit(0);
		}
		waitpid(pid, &status, 0);
		ring_buffer__consume(s->ring);
		if (++links % 4 == 0) {
			fault_command(c.link, BPF_FAULT_UNREGISTER, c.p, c.bytes);
			c.link = fault_attach(s->ops, c.p, c.bytes, MISSING | WP);
			if (c.link < 0)
				c.link = old;
			else
				close(old);
		}
	}
	stop = true;
	for (int i = 0; i < 6; i++)
		pthread_join(id[i], NULL);
	check(s->state->missing_runs && s->state->wp_runs,
	      "%lu missing and %lu write faults, and the kernel is still there",
	      s->state->missing_runs, s->state->wp_runs);
	close(c.link);
	munmap(c.p, c.bytes);
	s->discard = false;
}

int main(int argc, char **argv)
{
	struct setup s;

	setvbuf(stdout, NULL, _IOLBF, 0);
	libbpf_set_print(print);
	quiet = !getenv("VERBOSE");
	open_setup(&s, 0, 2 * IMAGE_PAGES);
	test_missing(&s);
	test_wp(&s);
	test_both(&s);
	test_zero(&s);
	test_huge(&s);
	test_race(&s);
	test_full();
	test_layout(&s);
	for (int i = 1; i < argc; i++) {
		test_file(&s, argv[i]);
		test_guard(&s, argv[i]);
	}
	test_soft_dirty(&s);
	test_swap(&s);
	test_refused(&s);
	test_verifier();
	test_churn(&s);
	close_setup(&s);
	printf("\nbpf-fault test: %d checks failed\n", failed);
	return !!failed;
}
