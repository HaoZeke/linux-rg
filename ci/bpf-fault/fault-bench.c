// SPDX-License-Identifier: GPL-2.0-only
/*
 * Compares userfaultfd with the programs of patch 0096.
 *
 *   fault-bench [RUNS [ROUNDS]]
 *
 * In one round, every thread first reads its 64 pages of new memory, which are
 * filled from an image, as when a virtual machine is restored. Then all of the
 * memory is protected, and every thread writes to its pages. Whoever handles
 * the write first copies the page to a log, as for a live snapshot. For
 * userfaultfd, handler threads do this, and for bpf_fault the program does. It
 * writes to a ring buffer, whose pages are read at the end of the round.
 *
 * A run has many rounds with one of the two, and the runs take turns. The time
 * of a fault is that of the one read or write that raises it. The time of a
 * phase is from the start of all threads to the end of the last one, and the
 * total has the time to read the ring buffer as well. The log of each round is
 * compared with the image, byte by byte.
 */
#define _GNU_SOURCE
#include <bpf/libbpf.h>
#include <fcntl.h>
#include <linux/userfaultfd.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <x86intrin.h>
#include "attach.h"
#include "fault.h"
#include "fault.skel.h"

#define THREAD_PAGES 64
#define MAX_THREADS 16
#define MAX_RUNS 99
#define MAX_HANDLERS 4

enum { MISSING, WRITE, PHASES };
enum { UFFD, BPF, KINDS };

static const char *const kind_name[KINDS] = { "userfaultfd", "bpf_fault" };

static struct image_page *image;
static struct fault_bpf *bpf;
static struct ring_buffer *ring;

static double ticks_per_us;
static int rounds = 50;

static unsigned char *memory;		/* of this round */
static struct record *records;		/* the log of this round */
static int logged;

/* What one run gives. */
struct result {
	double average[PHASES], p99[PHASES], phase_ms[PHASES], read_ms, total_ms;
};

static void die(const char *what)
{
	printf("FAIL: %s: %s\n", what, strerror(errno));
	exit(1);
}

static unsigned long long ticks(void)
{
	unsigned int cpu;
	unsigned long long t = __rdtscp(&cpu);

	_mm_lfence();
	return t;
}

static double now_us(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

static void calibrate(void)
{
	double us = now_us();
	unsigned long long t = ticks();

	usleep(200000);
	t = ticks() - t;
	ticks_per_us = t / (now_us() - us);
}

/* --- the threads that fault --------------------------------------------- */

struct thread {
	pthread_t id;
	int number;
	unsigned long long end[PHASES];
	unsigned long long *samples[PHASES];
	int count;
};

static struct thread threads[MAX_THREADS];
static pthread_barrier_t barrier;

static void *fault(void *context)
{
	struct thread *t = context;

	for (int round = 0; round < rounds; round++) {
		for (int phase = 0; phase < PHASES; phase++) {
			volatile unsigned long *word;
			unsigned long long start;

			pthread_barrier_wait(&barrier);	/* memory is there */
			word = (void *)&memory[t->number * THREAD_PAGES * PAGE_BYTES];
			pthread_barrier_wait(&barrier);	/* go */
			for (int i = 0; i < THREAD_PAGES; i++, word += PAGE_BYTES / 8) {
				start = ticks();
				if (phase == MISSING)
					(void)*word;
				else
					*word = ~*word;
				t->samples[phase][round * THREAD_PAGES + i] = ticks() - start;
			}
			t->end[phase] = ticks();
			pthread_barrier_wait(&barrier);	/* done */
		}
	}
	return NULL;
}

/* --- userfaultfd ----------------------------------------------------------- */

static int uffd = -1;
static pthread_t handler_id[MAX_HANDLERS];
static int handlers = 1;
static volatile bool stopping;

static void interrupt(int signal)
{
	(void)signal;
}

static void *handle(void *context)
{
	struct uffd_msg message;

	(void)context;
	/* read() waits for a fault or for the signal of uffd_end(). */
	while (read(uffd, &message, sizeof(message)) == sizeof(message)) {
		unsigned long address = message.arg.pagefault.address & -PAGE_BYTES;
		unsigned long page = (address - (unsigned long)memory) / PAGE_BYTES;

		if (message.event != UFFD_EVENT_PAGEFAULT)
			die("event of the userfaultfd");
		if (message.arg.pagefault.flags & UFFD_PAGEFAULT_FLAG_WP) {
			struct uffdio_writeprotect protect = {
				.range = { address, PAGE_BYTES },
			};
			struct record *record =
				&records[__atomic_fetch_add(&logged, 1, __ATOMIC_RELAXED)];

			record->address = address;
			memcpy(record->page, (void *)address, PAGE_BYTES);
			if (ioctl(uffd, UFFDIO_WRITEPROTECT, &protect))
				die("UFFDIO_WRITEPROTECT");
		} else {
			struct uffdio_copy copy = {
				.dst = address,
				.src = (unsigned long)&image[page],
				.len = PAGE_BYTES,
			};

			if (ioctl(uffd, UFFDIO_COPY, &copy))
				die("UFFDIO_COPY");
		}
	}
	if (!stopping)
		die("read from the userfaultfd");
	return NULL;
}

static void uffd_start(size_t bytes)
{
	struct uffdio_api api = {
		.api = UFFD_API,
		.features = UFFD_FEATURE_PAGEFAULT_FLAG_WP,
	};
	struct uffdio_register reg = {
		.range = { (unsigned long)memory, bytes },
		.mode = UFFDIO_REGISTER_MODE_MISSING | UFFDIO_REGISTER_MODE_WP,
	};

	uffd = syscall(__NR_userfaultfd, O_CLOEXEC);
	if (uffd < 0 || ioctl(uffd, UFFDIO_API, &api) ||
	    ioctl(uffd, UFFDIO_REGISTER, &reg))
		die("userfaultfd");
	for (int i = 0; i < handlers; i++)
		if (pthread_create(&handler_id[i], NULL, handle, NULL))
			die("pthread_create");
}

static void uffd_protect(size_t bytes)
{
	struct uffdio_writeprotect protect = {
		.range = { (unsigned long)memory, bytes },
		.mode = UFFDIO_WRITEPROTECT_MODE_WP,
	};

	if (ioctl(uffd, UFFDIO_WRITEPROTECT, &protect))
		die("UFFDIO_WRITEPROTECT");
}

static void uffd_end(void)
{
	stopping = true;
	for (int i = 0; i < handlers; i++) {
		struct timespec soon;

		/* A signal that comes just before the read() does not end it. */
		do {
			pthread_kill(handler_id[i], SIGUSR1);
			clock_gettime(CLOCK_REALTIME, &soon);
			soon.tv_sec += (soon.tv_nsec + 10000000) / 1000000000;
			soon.tv_nsec = (soon.tv_nsec + 10000000) % 1000000000;
		} while (pthread_timedjoin_np(handler_id[i], NULL, &soon));
	}
	close(uffd);
	stopping = false;
}

/* --- bpf_fault --------------------------------------------------------------- */

static int link_fd = -1;

static int take(void *context, void *data, size_t size)
{
	(void)context;
	if (size < sizeof(struct record) || logged == MAX_THREADS * THREAD_PAGES)
		die("ring buffer");
	memcpy(&records[logged++], data, sizeof(struct record));
	return 0;
}

static void bpf_start(size_t bytes)
{
	bpf->bss->base = (unsigned long)memory;
	link_fd = fault_attach(bpf_map__fd(bpf->maps.ops), memory, bytes,
			       BPF_FAULT_FLAG_MISSING | BPF_FAULT_FLAG_WP);
	if (link_fd < 0) {
		errno = -link_fd;
		die("attach");
	}
}

static void bpf_protect(size_t bytes)
{
	int err = fault_command(link_fd, BPF_FAULT_WP_ENABLE, memory, bytes);

	if (err) {
		errno = -err;
		die("protect");
	}
}

/* The program does not wake anybody up, so look into the buffer after it. */
static double bpf_end(void)
{
	unsigned long long start = ticks();

	ring_buffer__consume(ring);
	start = ticks() - start;
	close(link_fd);
	return start / ticks_per_us / 1e3;
}

/* --- a round and a run ---------------------------------------------------- */

static unsigned long long checksum(unsigned long long sum, const struct image_page *page)
{
	const unsigned long *word = (const void *)page;

	for (size_t i = 0; i < PAGE_BYTES / 8; i++)
		sum = (sum ^ word[i]) * 0x100000001b3ULL;
	return sum;
}

/*
 * Compares the log with the image, in the order of the addresses. Returns how
 * many pages are not there exactly once with exactly the same bytes.
 */
static int compare(int pages, unsigned long long *sum)
{
	const struct record *of_page[MAX_THREADS * THREAD_PAGES] = { 0 };
	int wrong = 0;

	for (int i = 0; i < logged; i++) {
		unsigned long page = (records[i].address - (unsigned long)memory) / PAGE_BYTES;

		if (page >= (unsigned long)pages || of_page[page])
			wrong++;
		else
			of_page[page] = &records[i];
	}
	*sum = 0xcbf29ce484222325ULL;
	for (int i = 0; i < pages; i++) {
		if (!of_page[i] || memcmp(of_page[i]->page, &image[i], PAGE_BYTES))
			wrong++;
		if (of_page[i])
			*sum = checksum(*sum, (const void *)of_page[i]->page);
	}
	return wrong;
}

static int by_value(const void *a, const void *b)
{
	const unsigned long long x = *(const unsigned long long *)a;
	const unsigned long long y = *(const unsigned long long *)b;

	return (x > y) - (x < y);
}

static int wrong_pages, logged_pages;
static unsigned long long sums[KINDS];

static struct result run(int kind, int count)
{
	const int pages = count * THREAD_PAGES;
	const size_t bytes = pages * PAGE_BYTES;
	const int samples = pages * rounds;
	unsigned long long start, end, *all = malloc(samples * sizeof(*all));
	struct result r = { 0 };

	pthread_barrier_init(&barrier, NULL, count + 1);
	for (int i = 0; i < count; i++) {
		threads[i].number = i;
		for (int phase = 0; phase < PHASES; phase++)
			threads[i].samples[phase] =
				calloc(THREAD_PAGES * rounds, sizeof(unsigned long long));
		if (pthread_create(&threads[i].id, NULL, fault, &threads[i]))
			die("pthread_create");
	}
	for (int round = 0; round < rounds; round++) {
		memory = mmap(NULL, bytes, PROT_READ | PROT_WRITE,
			      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (memory == MAP_FAILED)
			die("mmap");
		logged = 0;
		kind == UFFD ? uffd_start(bytes) : bpf_start(bytes);
		for (int phase = 0; phase < PHASES; phase++) {
			if (phase == WRITE)
				kind == UFFD ? uffd_protect(bytes) : bpf_protect(bytes);
			pthread_barrier_wait(&barrier);
			start = ticks();
			pthread_barrier_wait(&barrier);
			pthread_barrier_wait(&barrier);
			end = 0;
			for (int i = 0; i < count; i++)
				if (threads[i].end[phase] > end)
					end = threads[i].end[phase];
			r.phase_ms[phase] += (end - start) / ticks_per_us / 1e3 / rounds;
			if (phase == MISSING && memcmp(memory, image, bytes))
				die("the memory is not the image");
		}
		if (kind == UFFD)
			uffd_end();
		else
			r.read_ms += bpf_end() / rounds;
		wrong_pages += compare(pages, &sums[kind]);
		logged_pages += logged;
		munmap(memory, bytes);
	}
	for (int i = 0; i < count; i++)
		pthread_join(threads[i].id, NULL);
	for (int phase = 0; phase < PHASES; phase++) {
		for (int i = 0; i < count; i++) {
			memcpy(&all[i * THREAD_PAGES * rounds], threads[i].samples[phase],
			       THREAD_PAGES * rounds * sizeof(*all));
			free(threads[i].samples[phase]);
		}
		qsort(all, samples, sizeof(*all), by_value);
		for (int i = 0; i < samples; i++)
			r.average[phase] += all[i] / ticks_per_us / samples;
		r.p99[phase] = all[(samples * 99 + 99) / 100 - 1] / ticks_per_us;
	}
	r.total_ms = r.phase_ms[MISSING] + r.phase_ms[WRITE] + r.read_ms;
	pthread_barrier_destroy(&barrier);
	free(all);
	return r;
}

/* --- the tables ------------------------------------------------------------- */

static int by_size(const void *a, const void *b)
{
	const double x = *(const double *)a, y = *(const double *)b;

	return (x > y) - (x < y);
}

static struct result results[KINDS][MAX_RUNS];

/* One line with the median and the range of both, and the ratio of medians. */
static void line(const char *name, size_t offset, int runs)
{
	double v[KINDS][MAX_RUNS], median[KINDS];

	for (int kind = 0; kind < KINDS; kind++) {
		for (int i = 0; i < runs; i++)
			v[kind][i] = *(double *)((char *)&results[kind][i] + offset);
		qsort(v[kind], runs, sizeof(double), by_size);
		median[kind] = (v[kind][(runs - 1) / 2] + v[kind][runs / 2]) / 2;
	}
	printf("  %-22s %9.2f (%9.2f - %9.2f) %9.2f (%9.2f - %9.2f) %6.1fx\n", name,
	       median[UFFD], v[UFFD][0], v[UFFD][runs - 1],
	       median[BPF], v[BPF][0], v[BPF][runs - 1], median[UFFD] / median[BPF]);
}

static void compare_threads(int count, int runs, int kinds)
{
	printf("\n%d thread%s, %d pages each, %d userfaultfd handler thread%s\n", count,
	       count == 1 ? "" : "s", THREAD_PAGES, handlers, handlers == 1 ? "" : "s");
	printf("  run %-12s %10s %10s %10s %10s %10s %10s %10s %10s\n", "", "missing", "", "write",
	       "", "missing", "write", "read log", "total");
	printf("  %3s %-12s %10s %10s %10s %10s %10s %10s %10s %10s\n", "", "", "avg us", "p99 us",
	       "avg us", "p99 us", "ms", "ms", "ms", "ms");
	for (int i = 0; i < runs; i++)
		for (int kind = 0; kind < kinds; kind++) {
			struct result *r = &results[kind][i];

			*r = run(kind, count);
			printf("  %3d %-12s %10.2f %10.2f %10.2f %10.2f %10.3f %10.3f %10.3f %10.3f\n",
			       i + 1, kind_name[kind], r->average[MISSING], r->p99[MISSING],
			       r->average[WRITE], r->p99[WRITE], r->phase_ms[MISSING],
			       r->phase_ms[WRITE], r->read_ms, r->total_ms);
		}
	if (kinds < KINDS)
		return;
	printf("  %-22s %-35s %-35s\n", "median (range)", "userfaultfd", "bpf_fault");
	line("missing avg us", offsetof(struct result, average[MISSING]), runs);
	line("missing p99 us", offsetof(struct result, p99[MISSING]), runs);
	line("write avg us", offsetof(struct result, average[WRITE]), runs);
	line("write p99 us", offsetof(struct result, p99[WRITE]), runs);
	line("missing completion ms", offsetof(struct result, phase_ms[MISSING]), runs);
	line("write completion ms", offsetof(struct result, phase_ms[WRITE]), runs);
	line("total completion ms", offsetof(struct result, total_ms), runs);
}

static int silent(enum libbpf_print_level level, const char *format, va_list args)
{
	(void)level;
	(void)format;
	(void)args;
	return 0;
}

int main(int argc, char **argv)
{
	static const int counts[] = { 1, 4, 16 };
	const size_t bytes = IMAGE_PAGES * PAGE_BYTES;
	int runs = argc > 1 ? atoi(argv[1]) : 5, kinds = KINDS;
	unsigned long long expected = 0xcbf29ce484222325ULL;

	if (argc > 2)
		rounds = atoi(argv[2]);
	if (runs < 1 || runs > MAX_RUNS || rounds < 1)
		die("usage: fault-bench [RUNS [ROUNDS]]");
	setvbuf(stdout, NULL, _IOLBF, 0);
	libbpf_set_print(silent);
	sigaction(SIGUSR1, &(struct sigaction){ .sa_handler = interrupt }, NULL);
	calibrate();
	image = mmap(NULL, bytes, PROT_READ | PROT_WRITE,
		     MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
	records = mmap(NULL, IMAGE_PAGES * sizeof(*records), PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
	if (image == MAP_FAILED || records == MAP_FAILED)
		die("mmap");
	srandom(96);
	for (size_t i = 0; i < bytes / 4; i++)
		((unsigned int *)image)[i] = random();
	for (int i = 0; i < IMAGE_PAGES; i++)
		expected = checksum(expected, &image[i]);

	bpf = fault_bpf__open_and_load();
	if (bpf) {
		void *map = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED,
				 bpf_map__fd(bpf->maps.image), 0);

		ring = ring_buffer__new(bpf_map__fd(bpf->maps.records), take, NULL, NULL);
		if (map == MAP_FAILED || !ring || fault_prepare(bpf->maps.ops))
			die("maps of the programs");
		memcpy(map, image, bytes);
		munmap(map, bytes);
	} else {
		printf("this kernel has no fault_ops (%s): userfaultfd alone\n", strerror(errno));
		kinds = 1;
	}
	printf("%ld CPUs, %d runs of each, %d rounds in a run, %.0f ticks per us\n",
	       sysconf(_SC_NPROCESSORS_ONLN), runs, rounds, ticks_per_us);

	for (size_t i = 0; i < sizeof(counts) / sizeof(counts[0]); i++)
		compare_threads(counts[i], runs, kinds);
	handlers = MAX_HANDLERS;
	compare_threads(MAX_THREADS, runs, kinds);

	printf("\npre-images: %d pages were logged, %d are missing, twice or not the same\n",
	       logged_pages, wrong_pages);
	printf("checksum of the image            %016llx\n", expected);
	for (int kind = 0; kind < kinds; kind++)
		printf("checksum of the %-16s %016llx  %s\n",
		       kind == UFFD ? "userfaultfd log" : "bpf_fault log", sums[kind],
		       sums[kind] == expected ? "same" : "FAIL");
	if (wrong_pages)
		die("the pre-images are wrong");
	for (int kind = 0; kind < kinds; kind++)
		if (sums[kind] != expected)
			die("the checksums differ");
	printf("fault-bench: done\n");
	return 0;
}
