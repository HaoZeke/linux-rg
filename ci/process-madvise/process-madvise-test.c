// SPDX-License-Identifier: 0BSD
/*
 * Calls process_madvise() on another process and compares each result.
 *
 *   process-madvise-test child [-u] HINT=WANT...
 *       Forks a child with dirty anonymous memory and calls it on that child.
 *       -u makes the child undumpable.
 *   process-madvise-test target FILE
 *       Is such a process, writes "PID ADDRESS" to FILE and waits.
 *   process-madvise-test other [-p UID] FILE HINT=WANT...
 *       Calls it on the process that FILE names. -p first changes from root
 *       to UID and keeps CAP_PERFMON only.
 *
 * WANT is ok or the name of an error. For ok, all bytes have to be advised,
 * and MADV_COLD and MADV_PAGEOUT also have to show their effect in smaps.
 * After an error neither may show.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/capability.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef SYS_process_madvise
#define SYS_process_madvise 440
#endif
#ifndef MADV_COLD
#define MADV_COLD 20
#define MADV_PAGEOUT 21
#endif
#ifndef MADV_COLLAPSE
#define MADV_COLLAPSE 25
#endif
#ifndef CAP_PERFMON
#define CAP_PERFMON 38
#endif

#define SIZE (4UL << 20)

static const struct {
	const char *name;
	int value;
} hints[] = {
	{ "MADV_COLD", MADV_COLD },
	{ "MADV_PAGEOUT", MADV_PAGEOUT },
	{ "MADV_WILLNEED", MADV_WILLNEED },
	{ "MADV_COLLAPSE", MADV_COLLAPSE },
	{ "MADV_DONTNEED", MADV_DONTNEED },
	{ "MADV_FREE", MADV_FREE },
};

struct usage {
	long referenced;
	long swap;
};

static int failures;

static void die(const char *what)
{
	perror(what);
	exit(2);
}

static unsigned long pattern(size_t i)
{
	return i * 0x9e3779b97f4a7c15UL + 1;
}

/* Inaccessible pages on both sides keep the mapping apart in smaps. */
static unsigned long *map_memory(void)
{
	size_t page = sysconf(_SC_PAGESIZE), i;
	char *area = mmap(NULL, SIZE + 2 * page, PROT_NONE,
			  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	unsigned long *memory;

	if (area == MAP_FAILED)
		die("mmap");
	memory = (unsigned long *)(area + page);
	if (mprotect(memory, SIZE, PROT_READ | PROT_WRITE))
		die("mprotect");
	for (i = 0; i < SIZE / sizeof(*memory); i++)
		memory[i] = pattern(i);
	return memory;
}

static int memory_is_intact(const unsigned long *memory)
{
	size_t i;

	for (i = 0; i < SIZE / sizeof(*memory); i++)
		if (memory[i] != pattern(i))
			return 0;
	return 1;
}

/* False when the caller may not read the smaps of the process. */
static int read_usage(pid_t pid, unsigned long address, struct usage *usage)
{
	char path[64], line[512], start[32];
	int found = 0;
	FILE *file;

	snprintf(path, sizeof(path), "/proc/%d/smaps", pid);
	snprintf(start, sizeof(start), "%lx-", address);
	file = fopen(path, "r");
	if (!file)
		return 0;
	while (fgets(line, sizeof(line), file)) {
		if (!found) {
			found = !strncmp(line, start, strlen(start));
			continue;
		}
		sscanf(line, "Referenced: %ld", &usage->referenced);
		if (sscanf(line, "Swap: %ld", &usage->swap) == 1)
			break;
	}
	fclose(file);
	return found;
}

static const char *error_name(int error)
{
	return error ? strerrorname_np(error) : "ok";
}

static void advise(const char *who, pid_t pid, unsigned long address,
		   const char *argument)
{
	struct iovec range = { (void *)address, SIZE };
	struct usage before = { 0 }, after = { 0 };
	const char *want = strchr(argument, '=');
	int pidfd, error, visible, good;
	size_t i, length;
	ssize_t ret;

	if (!want++)
		die("HINT=WANT");
	length = want - argument - 1;
	for (i = 0; i < sizeof(hints) / sizeof(hints[0]); i++)
		if (strlen(hints[i].name) == length &&
		    !strncmp(hints[i].name, argument, length))
			break;
	if (i == sizeof(hints) / sizeof(hints[0]))
		die(argument);

	pidfd = syscall(SYS_pidfd_open, pid, 0);
	if (pidfd < 0)
		die("pidfd_open");
	read_usage(pid, address, &before);
	ret = syscall(SYS_process_madvise, pidfd, &range, 1UL, hints[i].value, 0U);
	error = ret < 0 ? errno : 0;
	visible = read_usage(pid, address, &after);
	close(pidfd);

	good = !strcmp(error_name(error), want) && (error || ret == (ssize_t)SIZE);
	if (visible && !error && hints[i].value == MADV_COLD)
		good &= before.referenced > 0 && after.referenced == 0;
	if (visible && !error && hints[i].value == MADV_PAGEOUT)
		good &= after.swap == (long)(SIZE >> 10);
	if (visible && error)
		good &= after.referenced == before.referenced &&
			after.swap == before.swap;
	failures += !good;

	printf("%s  uid %d -> %s, %-13s = %zd %s", good ? "ok  " : "FAIL",
	       getuid(), who, hints[i].name, ret, error ? error_name(error) : "bytes");
	if (visible)
		printf(", referenced %ld -> %ld kB, swap %ld -> %ld kB",
		       before.referenced, after.referenced, before.swap, after.swap);
	if (!good)
		printf(", wanted %s", want);
	putchar('\n');
}

static void advise_child(int undumpable, char **arguments)
{
	int ready[2], done[2], status;
	unsigned long address;
	pid_t pid;

	if (pipe(ready) || pipe(done))
		die("pipe");
	fflush(stdout);
	pid = fork();
	if (pid < 0)
		die("fork");
	if (!pid) {
		unsigned long *memory = map_memory();
		char byte;

		close(done[1]);
		if (prctl(PR_SET_DUMPABLE, !undumpable))
			die("PR_SET_DUMPABLE");
		address = (unsigned long)memory;
		if (write(ready[1], &address, sizeof(address)) != sizeof(address))
			die("write");
		if (read(done[0], &byte, 1))
			die("read");
		_exit(memory_is_intact(memory) ? 0 : 1);
	}
	if (read(ready[0], &address, sizeof(address)) != sizeof(address))
		die("read");
	for (; *arguments; arguments++)
		advise(undumpable ? "undumpable child" : "child", pid, address,
		       *arguments);
	close(done[1]);
	if (waitpid(pid, &status, 0) != pid)
		die("waitpid");
	if (status)
		failures++;
	printf("%s  the memory of the child %s\n", status ? "FAIL" : "ok  ",
	       status ? "changed" : "is intact");
}

static void be_target(const char *path)
{
	unsigned long *memory = map_memory();
	FILE *file = fopen(path, "w");

	if (!file)
		die(path);
	fprintf(file, "%d %lx\n", getpid(), (unsigned long)memory);
	if (fclose(file))
		die(path);
	for (;;)
		pause();
}

static void keep_perfmon_only(uid_t uid)
{
	struct __user_cap_header_struct header = {
		.version = _LINUX_CAPABILITY_VERSION_3,
	};
	struct __user_cap_data_struct data[2] = { { 0 } };

	data[CAP_TO_INDEX(CAP_PERFMON)].permitted = CAP_TO_MASK(CAP_PERFMON);
	data[CAP_TO_INDEX(CAP_PERFMON)].effective = CAP_TO_MASK(CAP_PERFMON);
	if (prctl(PR_SET_KEEPCAPS, 1) || setresgid(uid, uid, uid) ||
	    setresuid(uid, uid, uid) || syscall(SYS_capset, &header, data))
		die("CAP_PERFMON");
}

static void advise_other(const char *path, char **arguments)
{
	unsigned long address;
	FILE *file = fopen(path, "r");
	int pid;

	if (!file || fscanf(file, "%d %lx", &pid, &address) != 2)
		die(path);
	fclose(file);
	for (; *arguments; arguments++)
		advise("process that is no child", pid, address, *arguments);
}

/*
 * New pages wait in a batch of the CPU that faulted them until it has 31. The
 * hints skip pages in a batch, and only empty that of the calling CPU. So the
 * caller and the target share one CPU.
 */
static void use_one_cpu(void)
{
	cpu_set_t cpus;

	CPU_ZERO(&cpus);
	CPU_SET(0, &cpus);
	if (sched_setaffinity(0, sizeof(cpus), &cpus))
		die("sched_setaffinity");
}

int main(int argc, char **argv)
{
	use_one_cpu();
	if (argc > 2 && !strcmp(argv[1], "child")) {
		int undumpable = !strcmp(argv[2], "-u");

		advise_child(undumpable, argv + 2 + undumpable);
	} else if (argc == 3 && !strcmp(argv[1], "target")) {
		be_target(argv[2]);
	} else if (argc > 5 && !strcmp(argv[1], "other") && !strcmp(argv[2], "-p")) {
		keep_perfmon_only(atoi(argv[3]));
		advise_other(argv[4], argv + 5);
	} else if (argc > 3 && !strcmp(argv[1], "other")) {
		advise_other(argv[2], argv + 3);
	} else {
		fprintf(stderr, "see the top of process-madvise-test.c\n");
		return 2;
	}
	return failures != 0;
}
