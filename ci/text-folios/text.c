// Page cache folios and instruction TLB misses of program text.
//
//   text walk LIBRARY PASSES       call each page of a library made from pages.S
//   text run COMMAND...            time a program and count its TLB misses
//   text inspect FOLDER COMMAND... folios behind the text of FOLDER at its exit
//   text cached FILE...            pages of the files in the page cache
//
// Each prints one line of JSON. inspect also prints a table to stderr and needs
// root, because only root sees page frame numbers. A counter that the machine
// does not have is null. Counters cover user mode only. With LIBRARIES in the
// environment, COMMAND gets it as LD_LIBRARY_PATH, and this program does not.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <err.h>
#include <fcntl.h>
#include <linux/kernel-page-flags.h>
#include <linux/perf_event.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE 4096UL
#define ITLB(result) (PERF_COUNT_HW_CACHE_ITLB | PERF_COUNT_HW_CACHE_OP_READ << 8 | \
		      PERF_COUNT_HW_CACHE_RESULT_##result << 16)

// On Zen, iTLB-loads are the L1 misses that hit L2, and iTLB-load-misses are
// those that miss L2 as well.
static struct {
	const char *name;
	uint32_t type;
	uint64_t config;
	int fd;
} counters[] = {
	{ "instructions", PERF_TYPE_HARDWARE, PERF_COUNT_HW_INSTRUCTIONS, -1 },
	{ "itlb_loads", PERF_TYPE_HW_CACHE, ITLB(ACCESS), -1 },
	{ "itlb_load_misses", PERF_TYPE_HW_CACHE, ITLB(MISS), -1 },
	// Zen has six counters, and the NMI watchdog can hold one of them.
	{ "cycles", PERF_TYPE_HARDWARE, PERF_COUNT_HW_CPU_CYCLES, -1 },
	{ "branch_misses", PERF_TYPE_HARDWARE, PERF_COUNT_HW_BRANCH_MISSES, -1 },
};
#define COUNTERS (sizeof(counters) / sizeof(counters[0]))

static void counters_open(int on_exec)
{
	for (size_t i = 0; i < COUNTERS; i++) {
		struct perf_event_attr attr = {
			.size = sizeof(attr),
			.type = counters[i].type,
			.config = counters[i].config,
			.disabled = 1,
			.inherit = 1,
			.enable_on_exec = on_exec,
			.exclude_kernel = 1,
			.exclude_hv = 1,
			.read_format = PERF_FORMAT_TOTAL_TIME_ENABLED |
				       PERF_FORMAT_TOTAL_TIME_RUNNING,
		};

		counters[i].fd = syscall(SYS_perf_event_open, &attr, 0, -1, -1,
					 PERF_FLAG_FD_CLOEXEC);
	}
}

static void counters_switch(unsigned long request)
{
	for (size_t i = 0; i < COUNTERS; i++)
		if (counters[i].fd >= 0)
			ioctl(counters[i].fd, request, 0);
}

// Ends the JSON object that the caller has begun.
static void counters_print(void)
{
	for (size_t i = 0; i < COUNTERS; i++) {
		uint64_t v[3] = { 0 };

		if (counters[i].fd < 0 ||
		    read(counters[i].fd, v, sizeof(v)) != sizeof(v) || !v[2])
			printf(", \"%s\": null", counters[i].name);
		else
			printf(", \"%s\": %.0f", counters[i].name,
			       (double)v[0] * v[1] / v[2]);
	}
	printf("}\n");
}

static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static int walk(const char *library, long passes)
{
	void *handle = dlopen(library, RTLD_NOW);
	const uint64_t *count;
	unsigned long sum = 0;
	uint32_t *order, seed = 1;
	double start, first = 0;
	char *base;

	if (!handle)
		errx(1, "%s", dlerror());
	base = dlsym(handle, "pages");
	count = dlsym(handle, "page_count");
	if (!base || !count || !*count || *count > UINT32_MAX)
		errx(1, "%s has no pages", library);
	order = malloc(*count * sizeof(*order));
	if (!order)
		err(1, "malloc");
	for (uint32_t i = 0; i < *count; i++)
		order[i] = i;
	for (uint32_t i = *count - 1; i; i--) {
		uint32_t j, t = order[i];

		seed ^= seed << 13;
		seed ^= seed >> 17;
		seed ^= seed << 5;
		j = seed % (i + 1);
		order[i] = order[j];
		order[j] = t;
	}

	start = now();
	for (long pass = 0; pass <= passes; pass++) {
		if (pass == 1) {
			first = now() - start;
			counters_open(0);
			counters_switch(PERF_EVENT_IOC_ENABLE);
			start = now();
		}
		for (uint64_t i = 0; i < *count; i++) {
			unsigned long page = order[i];
			unsigned long (*call)(unsigned long) = (void *)
				(base + page * PAGE + page % 61 * 64);

			sum = call(sum);
		}
	}
	start = now() - start;
	counters_switch(PERF_EVENT_IOC_DISABLE);
	if (sum != *count * (passes + 1))
		errx(1, "%s returned %lu", library, sum);
	printf("{\"calls\": %lu, \"first_pass_ms\": %.4f, \"ns_per_call\": %.4f",
	       *count * passes, first * 1e3, start * 1e9 / (*count * passes));
	counters_print();
	return 0;
}

static pid_t spawn(char **command, int traced)
{
	const char *libraries = getenv("LIBRARIES");
	pid_t pid = fork();

	if (pid < 0)
		err(1, "fork");
	if (!pid) {
		if (libraries && setenv("LD_LIBRARY_PATH", libraries, 1))
			err(127, "setenv");
		if (traced && ptrace(PTRACE_TRACEME, 0, 0, 0))
			err(127, "ptrace");
		execvp(command[0], command);
		err(127, "%s", command[0]);
	}
	return pid;
}

static int run(char **command)
{
	struct rusage usage;
	double start, wall;
	int status;
	pid_t pid;

	counters_open(1);
	start = now();
	pid = spawn(command, 0);
	if (wait4(pid, &status, 0, &usage) != pid)
		err(1, "wait4");
	wall = now() - start;
	if (!WIFEXITED(status) || WEXITSTATUS(status))
		errx(1, "%s failed with wait status %d", command[0], status);
	printf("{\"wall_ms\": %.4f, \"user_ms\": %.3f, \"system_ms\": %.3f, \"minor_faults\": %ld, \"major_faults\": %ld",
	       wall * 1e3,
	       usage.ru_utime.tv_sec * 1e3 + usage.ru_utime.tv_usec / 1e3,
	       usage.ru_stime.tv_sec * 1e3 + usage.ru_stime.tv_usec / 1e3,
	       usage.ru_minflt, usage.ru_majflt);
	counters_print();
	return 0;
}

// 0 when the file ends before the entry.
static uint64_t entry(int fd, uint64_t index)
{
	uint64_t value;
	ssize_t got = pread(fd, &value, sizeof(value), index * sizeof(value));

	if (!got)
		return 0;
	if (got != sizeof(value))
		err(1, "cannot read entry %lu", index);
	return value;
}

// log2 of the pages in the folio that has this page frame.
static int folio_order(int flags, uint64_t frame)
{
	uint64_t value = entry(flags, frame), pages = 1;
	int order = 0;

	if (!(value & (1ULL << KPF_COMPOUND_HEAD | 1ULL << KPF_COMPOUND_TAIL)))
		return 0;
	while (!(value & 1ULL << KPF_COMPOUND_HEAD)) {
		if (!frame)
			errx(1, "a folio has no head");
		value = entry(flags, --frame);
	}
	while (entry(flags, frame + pages) & 1ULL << KPF_COMPOUND_TAIL)
		pages++;
	while (pages >>= 1)
		order++;
	return order;
}

// "mergeable" pages lie in four neighbours at an aligned virtual address whose
// page frames are aligned and contiguous. Those can share one TLB entry.
static void inspect_text(pid_t pid, const char *folder)
{
	char path[64], line[4600], name[4097], perms[5];
	unsigned long start, end;
	size_t length = strlen(folder);
	int flags, pagemap, fields, first = 1;
	FILE *maps;

	while (length && folder[length - 1] == '/')
		length--;

	snprintf(path, sizeof(path), "/proc/%d/maps", pid);
	maps = fopen(path, "r");
	snprintf(path, sizeof(path), "/proc/%d/pagemap", pid);
	pagemap = open(path, O_RDONLY);
	flags = open("/proc/kpageflags", O_RDONLY);
	if (!maps || pagemap < 0 || flags < 0)
		err(1, "cannot inspect process %d", pid);

	fprintf(stderr, "%-24s %10s %10s %10s %10s %10s\n", "text of", "pages",
		"in 4K", "in 8K", "in 16K+", "mergeable");
	printf("[");
	while (fgets(line, sizeof(line), maps)) {
		unsigned long pages = 0, orders[32] = { 0 }, mergeable = 0, large = 0;
		const char *file;
		uint64_t group = 0;
		int run = 0, first_order = 1;

		fields = sscanf(line, "%lx-%lx %4s %*s %*s %*s %4096[^\n]", &start, &end,
			   perms, name);
		if (fields != 4 || perms[2] != 'x' || strncmp(name, folder, length) ||
		    name[length] != '/')
			continue;
		file = strrchr(name, '/') + 1;
		for (unsigned long va = start; va < end; va += PAGE) {
			uint64_t map = entry(pagemap, va / PAGE);
			uint64_t frame = map & ((1ULL << 55) - 1);
			unsigned long slot = va / PAGE % 4;

			if (!slot)
				run = 0;
			if (!(map >> 63))
				continue;
			if (!frame)
				errx(1, "page frame numbers need root");
			pages++;
			orders[folio_order(flags, frame)]++;
			if (!slot)
				group = frame;
			if (group % 4 == 0 && frame == group + slot && run == (int)slot)
				run++;
			if (run == 4)
				mergeable += 4;
		}
		for (int i = 2; i < 32; i++)
			large += orders[i];
		fprintf(stderr, "%-24s %10lu %10lu %10lu %10lu %10lu\n",
			file, pages, orders[0], orders[1], large, mergeable);
		printf("%s{\"file\": \"%s\", \"pages\": %lu, \"mergeable\": %lu, \"orders\": {",
		       first ? "" : ", ", file, pages, mergeable);
		for (int i = 0; i < 32; i++) {
			if (!orders[i])
				continue;
			printf("%s\"%d\": %lu", first_order ? "" : ", ", i, orders[i]);
			first_order = 0;
		}
		printf("}}");
		first = 0;
	}
	printf("]\n");
	fclose(maps);
	close(pagemap);
	close(flags);
}

static int inspect(const char *folder, char **command)
{
	pid_t pid = spawn(command, 1);
	int status, seen = 0;

	// The first stop is the SIGTRAP after execve().
	if (waitpid(pid, &status, 0) != pid || !WIFSTOPPED(status))
		errx(1, "%s did not start", command[0]);
	if (ptrace(PTRACE_SETOPTIONS, pid, 0,
		   PTRACE_O_TRACEEXIT | PTRACE_O_EXITKILL))
		err(1, "ptrace");
	ptrace(PTRACE_CONT, pid, 0, 0);
	while (waitpid(pid, &status, 0) == pid && WIFSTOPPED(status)) {
		int signal = WSTOPSIG(status);

		if (status >> 8 == (SIGTRAP | PTRACE_EVENT_EXIT << 8)) {
			inspect_text(pid, folder);
			seen = 1;
			signal = 0;
		}
		ptrace(PTRACE_CONT, pid, 0, signal);
	}
	if (!seen || !WIFEXITED(status) || WEXITSTATUS(status))
		errx(1, "%s failed with wait status %d", command[0], status);
	return 0;
}

static int cached(char **files)
{
	unsigned long total = 0;

	for (; *files; files++) {
		int fd = open(*files, O_RDONLY);
		unsigned char *resident;
		struct stat st;
		size_t pages;
		void *map;

		if (fd < 0 || fstat(fd, &st))
			err(1, "%s", *files);
		pages = (st.st_size + PAGE - 1) / PAGE;
		map = mmap(NULL, st.st_size, PROT_READ, MAP_SHARED, fd, 0);
		resident = malloc(pages);
		if (map == MAP_FAILED || !resident || mincore(map, st.st_size, resident))
			err(1, "%s", *files);
		for (size_t i = 0; i < pages; i++)
			total += resident[i] & 1;
		munmap(map, st.st_size);
		free(resident);
		close(fd);
	}
	printf("{\"pages\": %lu}\n", total);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc == 4 && !strcmp(argv[1], "walk") && atol(argv[3]) > 0)
		return walk(argv[2], atol(argv[3]));
	if (argc >= 3 && !strcmp(argv[1], "run"))
		return run(argv + 2);
	if (argc >= 4 && !strcmp(argv[1], "inspect"))
		return inspect(argv[2], argv + 3);
	if (argc >= 3 && !strcmp(argv[1], "cached"))
		return cached(argv + 2);
	errx(2, "usage: text walk LIBRARY PASSES | run COMMAND... | inspect FOLDER COMMAND... | cached FILE...");
}
