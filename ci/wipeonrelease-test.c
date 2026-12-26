// SPDX-License-Identifier: 0BSD
/*
 * What is left in physical memory after a process gives up a page that has
 * MADV_WIPEONRELEASE.
 *
 *   wipeonrelease-test
 *
 * Runs as root and needs /proc/kcore and /proc/PID/pagemap. Each part writes a
 * secret to private anonymous pages, notes their page frame numbers, gives the
 * pages up in one way, and then reads the same frames through /proc/kcore. A
 * frame that another allocation has taken since is neither the secret nor
 * proof of a wipe, so the parts count both.
 *
 * The part "unadvised" does the same without the advice, and the secret has to
 * stay there. If it does not, the kernel clears every page that it frees and
 * the other parts say nothing.
 *
 * The parts "pipe", "swap" and "migrate" are about data that is still needed
 * after the last mapping is gone. It has to arrive whole. "swap" needs an
 * active swap device. "migrate" moves pages to the other NUMA node, or lets
 * the kernel compact memory when there is one node only.
 *
 * It prints a line for each part and exits 1 when one of them was wrong. On a
 * kernel without the advice every part still runs and shows what is left.
 */
#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/userfaultfd.h>
#include <sched.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#define MADV_WIPEONRELEASE_NR 26
#define MADV_KEEPONRELEASE_NR 27
#ifndef MADV_COLLAPSE
#define MADV_COLLAPSE 25
#endif
#ifndef MADV_PAGEOUT
#define MADV_PAGEOUT 21
#endif

/* Newer than the header files of some build hosts. */
#ifndef _UFFDIO_MOVE
#define UFFD_FEATURE_MOVE (1 << 16)
struct uffdio_move {
	__u64 dst, src, len, mode;
	__s64 move;
};
#define UFFDIO_MOVE _IOWR(UFFDIO, 0x05, struct uffdio_move)
#endif

#define PAGE 4096UL
#define WORDS (PAGE / sizeof(uint64_t))
#define HUGE_PAGES 512
#define HUGE (HUGE_PAGES * PAGE)
#define SMALL 64

static const uint64_t secret = 0x5ec2e7c0ffee4b1dULL;

static struct segment {
	uint64_t phys, size, offset;
} segments[256];
static int nr_segments, kcore, pagemap;
static bool advice, failed;
/* Shared, because a child notes the frames of its own pages here. */
static uint64_t *frames;

static void die(const char *what)
{
	fprintf(stderr, "reason: %s: %s\n", what, strerror(errno));
	exit(1);
}

static void open_kcore(void)
{
	Elf64_Ehdr header;
	Elf64_Phdr program;

	kcore = open("/proc/kcore", O_RDONLY);
	if (kcore < 0 || pread(kcore, &header, sizeof(header), 0) != sizeof(header))
		die("/proc/kcore");
	for (int i = 0; i < header.e_phnum; i++) {
		off_t at = header.e_phoff + i * sizeof(program);

		if (pread(kcore, &program, sizeof(program), at) != sizeof(program))
			die("a program header of /proc/kcore");
		if (program.p_type != PT_LOAD || program.p_paddr == (Elf64_Addr)-1)
			continue;
		if (nr_segments == sizeof(segments) / sizeof(segments[0]))
			break;
		segments[nr_segments++] = (struct segment){
			program.p_paddr, program.p_memsz, program.p_offset };
	}
}

static void read_frame(uint64_t frame, uint64_t *into)
{
	uint64_t phys = frame * PAGE;

	for (int i = 0; i < nr_segments; i++) {
		if (phys < segments[i].phys ||
		    phys - segments[i].phys >= segments[i].size)
			continue;
		if (pread(kcore, into, PAGE,
			  segments[i].offset + phys - segments[i].phys) != (ssize_t)PAGE)
			die("reading a frame from /proc/kcore");
		return;
	}
	errno = ENOENT;
	die("a frame that /proc/kcore does not have");
}

static uint64_t frame_of(int map, const void *address)
{
	uint64_t entry;

	if (pread(map, &entry, sizeof(entry),
		  (uintptr_t)address / PAGE * sizeof(entry)) != sizeof(entry))
		die("pagemap");
	/* Bit 63 is set for a page in memory. */
	return entry >> 63 ? entry & ((1ULL << 55) - 1) : 0;
}

static void note_frames(const char *area, int pages)
{
	int map = open("/proc/self/pagemap", O_RDONLY);

	if (map < 0)
		die("/proc/self/pagemap");
	for (int i = 0; i < pages; i++) {
		frames[i] = frame_of(map, area + i * PAGE);
		if (!frames[i]) {
			errno = ENOENT;
			die("a page has no frame, is this root?");
		}
	}
	close(map);
}

static void fill(char *area, int pages)
{
	uint64_t *word = (uint64_t *)area;

	for (size_t i = 0; i < pages * WORDS; i++)
		word[i] = secret;
}

static bool intact(const char *area, int pages)
{
	const uint64_t *word = (const uint64_t *)area;

	for (size_t i = 0; i < pages * WORDS; i++)
		if (word[i] != secret)
			return false;
	return true;
}

static void *map_area(size_t size)
{
	void *area = mmap(NULL, size, PROT_READ | PROT_WRITE,
			  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	if (area == MAP_FAILED)
		die("mmap");
	return area;
}

/* A failure of the advice is reported once, by the part "advice". */
static void advise(void *area, size_t size)
{
	if (madvise(area, size, MADV_WIPEONRELEASE_NR) && advice)
		die("MADV_WIPEONRELEASE");
}

/* Pages with the secret in them, their frames noted. */
static char *secret_area(int pages, bool advised)
{
	char *area = map_area(pages * PAGE);

	madvise(area, pages * PAGE, MADV_NOHUGEPAGE);
	if (advised)
		advise(area, pages * PAGE);
	fill(area, pages);
	note_frames(area, pages);
	return area;
}

static void verdict(const char *part, bool good, const char *text)
{
	printf("wipe: %s: %s%s\n", part, text, good ? "" : " (wrong)");
	if (!good)
		failed = true;
}

static void count_frames(int pages, int *with_secret, int *zero)
{
	static uint64_t buffer[WORDS];

	*with_secret = *zero = 0;
	for (int i = 0; i < pages; i++) {
		bool found = false, clear = true;

		if (!frames[i])
			continue;
		read_frame(frames[i], buffer);
		for (size_t w = 0; w < WORDS; w++) {
			found |= buffer[w] == secret;
			clear &= buffer[w] == 0;
		}
		*with_secret += found;
		*zero += clear;
	}
}

/*
 * The frames have been given up. Those that hold the secret have to be all
 * or none. A few may belong to someone else by now.
 */
static void judge(const char *part, int pages, bool expect_wiped)
{
	char text[160];
	int with_secret, zero;
	bool good;

	count_frames(pages, &with_secret, &zero);
	if (expect_wiped)
		good = !with_secret && zero >= pages / 2;
	else
		good = with_secret >= pages / 2;
	snprintf(text, sizeof(text),
		 "%d pages freed, %d still hold the secret, %d are zero",
		 pages, with_secret, zero);
	verdict(part, good, text);
}

static bool vm_flag(const void *area, const char *flag)
{
	FILE *smaps = fopen("/proc/self/smaps", "r");
	char line[512], pattern[8];
	unsigned long start, end;
	bool here = false, found = false;

	if (!smaps)
		die("/proc/self/smaps");
	snprintf(pattern, sizeof(pattern), " %s ", flag);
	while (fgets(line, sizeof(line), smaps)) {
		if (sscanf(line, "%lx-%lx ", &start, &end) == 2)
			here = (uintptr_t)area >= start && (uintptr_t)area < end;
		if (here && !strncmp(line, "VmFlags:", 8)) {
			printf("wipe: %s", line);
			found = strstr(line, pattern);
			break;
		}
	}
	fclose(smaps);
	return found;
}

static unsigned long wiped_pages(void)
{
	FILE *vmstat = fopen("/proc/vmstat", "r");
	char name[64];
	unsigned long value, found = 0;

	if (!vmstat)
		die("/proc/vmstat");
	while (fscanf(vmstat, "%63s %lu", name, &value) == 2)
		if (!strcmp(name, "pgwipeonrelease"))
			found = value;
	fclose(vmstat);
	return found;
}

static void part_advice(void)
{
	char *area = map_area(PAGE);
	char *shared = mmap(NULL, PAGE, PROT_READ | PROT_WRITE,
			    MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	int file = open("/proc/self/exe", O_RDONLY);
	char *mapped = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE, file, 0);
	char text[160];

	if (shared == MAP_FAILED || mapped == MAP_FAILED)
		die("mmap");
	advice = !madvise(area, PAGE, MADV_WIPEONRELEASE_NR);
	snprintf(text, sizeof(text), "madvise(MADV_WIPEONRELEASE) gives %s",
		 advice ? "0" : strerror(errno));
	verdict("advice", advice, text);
	*area = 1;
	verdict("advice", vm_flag(area, "wl"), "wl in VmFlags");
	if (advice) {
		verdict("advice", madvise(shared, PAGE, MADV_WIPEONRELEASE_NR) &&
			errno == EINVAL, "EINVAL for shared memory");
		verdict("advice", madvise(mapped, PAGE, MADV_WIPEONRELEASE_NR) &&
			errno == EINVAL, "EINVAL for a file");
		verdict("advice", !madvise(area, PAGE, MADV_KEEPONRELEASE_NR) &&
			!vm_flag(area, "wl"),
			"no wl after MADV_KEEPONRELEASE");
	}
	munmap(area, PAGE);
	munmap(shared, PAGE);
	munmap(mapped, PAGE);
	close(file);
}

static void part_unadvised(void)
{
	char *area = secret_area(SMALL, false);

	munmap(area, SMALL * PAGE);
	judge("unadvised", SMALL, false);
}

static void part_munmap(void)
{
	char *area = secret_area(SMALL, true);
	unsigned long before = wiped_pages(), after;
	char text[80];

	munmap(area, SMALL * PAGE);
	judge("munmap", SMALL, true);
	after = wiped_pages();
	snprintf(text, sizeof(text), "pgwipeonrelease went up by %lu", after - before);
	verdict("munmap", after - before >= SMALL, text);
}

/* The advice comes after the pages, and is taken back in the second case. */
static void part_late(void)
{
	char *area = secret_area(SMALL, false);

	advise(area, SMALL * PAGE);
	munmap(area, SMALL * PAGE);
	judge("late advice", SMALL, true);

	area = secret_area(SMALL, true);
	madvise(area, SMALL * PAGE, MADV_KEEPONRELEASE_NR);
	munmap(area, SMALL * PAGE);
	judge("advice undone", SMALL, false);
}

static void part_exit(void)
{
	int status;
	pid_t child = fork();

	if (child < 0)
		die("fork");
	if (!child) {
		secret_area(SMALL, true);
		_exit(0);
	}
	if (waitpid(child, &status, 0) != child || status)
		die("the child that exits");
	judge("exit", SMALL, true);

	child = fork();
	if (child < 0)
		die("fork");
	if (!child) {
		secret_area(SMALL, true);
		kill(getpid(), SIGKILL);
	}
	if (waitpid(child, &status, 0) != child || !WIFSIGNALED(status))
		die("the child that is killed");
	judge("kill", SMALL, true);
}

static void run_on(int cpu)
{
	cpu_set_t set;

	CPU_ZERO(&set);
	CPU_SET(cpu, &set);
	if (sched_setaffinity(0, sizeof(set), &set))
		die("sched_setaffinity");
}

/*
 * The kernel keeps references to new pages and to locked pages in a list of
 * each CPU. A page that is given up on another CPU has to leave that list too.
 */
static void part_other_cpu(void)
{
	cpu_set_t all;
	char *area;

	if (sched_getaffinity(0, sizeof(all), &all))
		die("sched_getaffinity");
	if (!CPU_ISSET(0, &all) || !CPU_ISSET(1, &all)) {
		printf("wipe: other CPU: skipped, needs CPU 0 and 1\n");
		return;
	}
	run_on(0);
	area = secret_area(SMALL, true);
	run_on(1);
	munmap(area, SMALL * PAGE);
	judge("other CPU", SMALL, true);

	run_on(0);
	area = secret_area(SMALL, false);
	run_on(1);
	advise(area, SMALL * PAGE);
	munmap(area, SMALL * PAGE);
	judge("other CPU, late advice", SMALL, true);

	run_on(0);
	area = map_area(SMALL * PAGE);
	madvise(area, SMALL * PAGE, MADV_NOHUGEPAGE);
	advise(area, SMALL * PAGE);
	if (mlock(area, SMALL * PAGE))
		die("mlock");
	fill(area, SMALL);
	note_frames(area, SMALL);
	run_on(1);
	munmap(area, SMALL * PAGE);
	judge("other CPU, mlock", SMALL, true);

	if (sched_setaffinity(0, sizeof(all), &all))
		die("sched_setaffinity");
}

static void part_dontneed(void)
{
	char *area = secret_area(SMALL, true);

	madvise(area, SMALL * PAGE, MADV_DONTNEED);
	judge("MADV_DONTNEED", SMALL, true);
	munmap(area, SMALL * PAGE);
}

static bool contiguous(void)
{
	for (int i = 1; i < HUGE_PAGES; i++)
		if (frames[i] != frames[0] + i)
			return false;
	return !(frames[0] % HUGE_PAGES);
}

static char *huge_area(char **whole)
{
	char *area;

	*whole = map_area(2 * HUGE);
	area = (char *)(((uintptr_t)*whole + HUGE - 1) & ~(HUGE - 1));
	advise(area, HUGE);
	return area;
}

static void part_huge(void)
{
	char *whole, *area = huge_area(&whole);

	madvise(area, HUGE, MADV_HUGEPAGE);
	fill(area, HUGE_PAGES);
	note_frames(area, HUGE_PAGES);
	verdict("huge page", contiguous(), "2 MiB in one piece");
	munmap(whole, 2 * HUGE);
	judge("huge page", HUGE_PAGES, true);

	/* The first half goes first. The rest must not change. */
	area = huge_area(&whole);
	madvise(area, HUGE, MADV_HUGEPAGE);
	fill(area, HUGE_PAGES);
	note_frames(area, HUGE_PAGES);
	munmap(area, HUGE / 2);
	verdict("half a huge page", intact(area + HUGE / 2, HUGE_PAGES / 2),
		"the mapped half is whole");
	munmap(area + HUGE / 2, HUGE / 2);
	judge("half a huge page", HUGE_PAGES, true);
	munmap(whole, 2 * HUGE);

	/* The kernel copies small pages to a huge one, and frees them. */
	area = huge_area(&whole);
	madvise(area, HUGE, MADV_NOHUGEPAGE);
	fill(area, HUGE_PAGES);
	note_frames(area, HUGE_PAGES);
	madvise(area, HUGE, MADV_HUGEPAGE);
	if (madvise(area, HUGE, MADV_COLLAPSE))
		die("MADV_COLLAPSE");
	verdict("collapse", intact(area, HUGE_PAGES), "the huge page is whole");
	judge("collapse", HUGE_PAGES, true);
	munmap(whole, 2 * HUGE);
}

/* The last process that maps the pages frees them, whoever it is. */
static void part_fork(void)
{
	char *area = secret_area(SMALL, true);
	int go[2], status;
	char byte;
	pid_t child;

	if (pipe(go))
		die("pipe");
	child = fork();
	if (child < 0)
		die("fork");
	if (!child) {
		/* Not advised here, so the mark is what the parent left. */
		madvise(area, SMALL * PAGE, MADV_KEEPONRELEASE_NR);
		close(go[1]);
		if (read(go[0], &byte, 1) != 0)
			_exit(2);
		_exit(!intact(area, SMALL));
	}
	close(go[0]);
	usleep(100000);
	munmap(area, SMALL * PAGE);
	close(go[1]);
	if (waitpid(child, &status, 0) != child)
		die("waitpid");
	verdict("fork", !status, "the child reads the pages after munmap in the parent");
	judge("fork", SMALL, true);
}

/* A pipe holds references to the pages, not copies. */
static void part_pipe(void)
{
	enum { PIPE_PAGES = 16 };
	static char data[PIPE_PAGES * PAGE] __attribute__((aligned(4096)));
	char *area = secret_area(PIPE_PAGES, true);
	struct iovec vector = { area, PIPE_PAGES * PAGE };
	int ends[2];
	size_t done = 0;

	/* Or else the copy takes the very frames that the pipe frees. */
	memset(data, 1, sizeof(data));
	if (pipe(ends) || vmsplice(ends[1], &vector, 1, 0) != (ssize_t)vector.iov_len)
		die("vmsplice");
	munmap(area, PIPE_PAGES * PAGE);
	while (done < sizeof(data)) {
		ssize_t n = read(ends[0], data + done, sizeof(data) - done);

		if (n <= 0)
			die("reading the pipe");
		done += n;
	}
	verdict("pipe", intact(data, PIPE_PAGES), "the pipe delivers the data after munmap");
	close(ends[0]);
	close(ends[1]);
	judge("pipe", PIPE_PAGES, true);
}

static bool swap_is_on(void)
{
	FILE *swaps = fopen("/proc/swaps", "r");
	char line[256];
	int lines = 0;

	if (!swaps)
		return false;
	while (fgets(line, sizeof(line), swaps))
		lines++;
	fclose(swaps);
	return lines > 1;
}

static void part_swap(void)
{
	char *area;
	int left = SMALL;

	if (!swap_is_on()) {
		printf("wipe: swap: skipped, no swap device\n");
		return;
	}
	area = secret_area(SMALL, true);
	for (int try = 0; try < 100 && left; try++) {
		madvise(area, SMALL * PAGE, MADV_PAGEOUT);
		usleep(20000);
		left = 0;
		for (int i = 0; i < SMALL; i++)
			left += !!frame_of(pagemap, area + i * PAGE);
	}
	verdict("swap", !left, "every page is swapped out");
	judge("swap", SMALL, true);
	verdict("swap", intact(area, SMALL), "the pages come back whole");
	note_frames(area, SMALL);
	munmap(area, SMALL * PAGE);
	judge("swap, read back", SMALL, true);
}

static void part_migrate(void)
{
	void *pages[SMALL];
	int nodes[SMALL], status[SMALL], moved = 0, file;
	char *area = secret_area(SMALL, true);
	char text[80];

	for (int i = 0; i < SMALL; i++)
		pages[i] = area + i * PAGE;
	/* Without nodes the call reports where each page is. */
	if (syscall(SYS_move_pages, 0, SMALL, pages, NULL, nodes, 0))
		die("move_pages");
	for (int i = 0; i < SMALL; i++)
		nodes[i] = !nodes[i];
	if (syscall(SYS_move_pages, 0, SMALL, pages, nodes, status, 1 << 1)) {
		file = open("/proc/sys/vm/compact_memory", O_WRONLY);
		if (file < 0 || write(file, "1", 1) != 1)
			die("/proc/sys/vm/compact_memory");
		close(file);
	}
	/* Look only at the frames that a page has left. */
	for (int i = 0; i < SMALL; i++) {
		if (frame_of(pagemap, pages[i]) == frames[i])
			frames[i] = 0;
		else
			frames[moved++] = frames[i];
	}
	snprintf(text, sizeof(text), "%d pages moved, and all are whole", moved);
	verdict("migrate", intact(area, SMALL), text);
	if (moved)
		judge("migrate", moved, true);
	note_frames(area, SMALL);
	munmap(area, SMALL * PAGE);
	judge("migrate, new pages", SMALL, true);
}

/* UFFDIO_MOVE takes a page out of the range without a copy. */
static void part_move(void)
{
	struct uffdio_api api = { .api = UFFD_API, .features = UFFD_FEATURE_MOVE };
	struct uffdio_register range = { .mode = UFFDIO_REGISTER_MODE_MISSING };
	struct uffdio_move move = { .len = SMALL * PAGE };
	int fd = syscall(SYS_userfaultfd, O_CLOEXEC);
	char *from, *to;

	if (fd < 0 || ioctl(fd, UFFDIO_API, &api)) {
		printf("wipe: userfaultfd: skipped, no UFFDIO_MOVE\n");
		return;
	}
	to = map_area(SMALL * PAGE);
	range.range.start = (uintptr_t)to;
	range.range.len = SMALL * PAGE;
	from = secret_area(SMALL, true);
	move.dst = (uintptr_t)to;
	move.src = (uintptr_t)from;
	if (ioctl(fd, UFFDIO_REGISTER, &range) || ioctl(fd, UFFDIO_MOVE, &move))
		die("UFFDIO_MOVE");
	verdict("userfaultfd", intact(to, SMALL), "the moved pages are whole");
	munmap(to, SMALL * PAGE);
	judge("userfaultfd", SMALL, true);
	munmap(from, SMALL * PAGE);
	close(fd);
}

int main(void)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	frames = mmap(NULL, HUGE_PAGES * sizeof(*frames), PROT_READ | PROT_WRITE,
		      MAP_SHARED | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
	if (frames == MAP_FAILED)
		die("mmap");
	pagemap = open("/proc/self/pagemap", O_RDONLY);
	if (pagemap < 0)
		die("/proc/self/pagemap");
	open_kcore();

	part_advice();
	part_unadvised();
	part_munmap();
	part_late();
	part_exit();
	part_other_cpu();
	part_dontneed();
	part_huge();
	part_fork();
	part_pipe();
	part_swap();
	part_migrate();
	part_move();
	return failed;
}
