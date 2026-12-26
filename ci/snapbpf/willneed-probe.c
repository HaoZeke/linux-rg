// SPDX-License-Identifier: GPL-2.0-only
/*
 * Prints what process_madvise(MADV_WILLNEED) returns for one caller.
 *
 *   willneed-probe same
 *   willneed-probe rlimit
 *   willneed-probe memcg
 *   willneed-probe span PATH
 *   willneed-probe target PATH
 *   willneed-probe other PATH
 *
 * same, rlimit and memcg fork a child of this user. rlimit lowers
 * RLIMIT_AS first. memcg advises more than a cgroup the caller was
 * already placed in. target waits; other advises it. The lines are the
 * proof. This program does not decide whether they are the right ones.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef __NR_pidfd_open
#define __NR_pidfd_open 434
#endif
#ifndef __NR_process_madvise
#define __NR_process_madvise 440
#endif

static const char *errname(int err)
{
	if (err == 0)
		return "0";
	if (err == EPERM)
		return "EPERM";
	if (err == EACCES)
		return "EACCES";
	if (err == EINVAL)
		return "EINVAL";
	if (err == ENOMEM)
		return "ENOMEM";
	return "ERR";
}

static void child_map(size_t len, int writefd)
{
	void *page = mmap(NULL, len, PROT_READ | PROT_WRITE,
			  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	if (page == MAP_FAILED)
		_exit(2);
	if (dprintf(writefd, "%d %lx %zu\n", getpid(), (unsigned long)page, len) < 0)
		_exit(2);
	close(writefd);
	for (;;)
		pause();
}

static long advise(pid_t pid, unsigned long addr, size_t len, int *err)
{
	struct iovec iov = {
		.iov_base = (void *)addr,
		.iov_len = len,
	};
	int pfd = (int)syscall(SYS_pidfd_open, pid, 0);
	long ret;

	if (pfd < 0) {
		*err = errno;
		return -1;
	}
	ret = syscall(SYS_process_madvise, pfd, &iov, 1, MADV_WILLNEED, 0);
	*err = ret < 0 ? errno : 0;
	close(pfd);
	return ret;
}

static void one(const char *tag, size_t len, int cap_as)
{
	int fds[2], err = 0, status;
	pid_t pid, got;
	unsigned long addr = 0;
	size_t got_len = 0;
	long ret;
	FILE *line;
	char buf[128];

	if (pipe(fds)) {
		perror("pipe");
		exit(1);
	}
	pid = fork();
	if (pid < 0) {
		perror("fork");
		exit(1);
	}
	if (pid == 0) {
		close(fds[0]);
		child_map(len, fds[1]);
	}
	close(fds[1]);
	line = fdopen(fds[0], "r");
	if (!line || !fgets(buf, sizeof(buf), line)) {
		fprintf(stderr, "willneed-probe: no child map\n");
		kill(pid, SIGKILL);
		exit(1);
	}
	fclose(line);
	if (sscanf(buf, "%d %lx %zu", &pid, &addr, &got_len) != 3) {
		kill(pid, SIGKILL);
		exit(1);
	}
	if (cap_as) {
		struct rlimit saved, limit = {
			.rlim_cur = 65536,
			.rlim_max = 65536,
		};

		if (getrlimit(RLIMIT_AS, &saved)) {
			perror("getrlimit");
			kill(pid, SIGKILL);
			exit(1);
		}
		/* Only the soft limit is the cap process_madvise reads.
		 * Lowering the hard limit is not required, and a hard limit
		 * below the one already set is what an unprivileged caller
		 * is refused for when it tries to raise it.
		 */
		limit.rlim_cur = 65536;
		limit.rlim_max = saved.rlim_max;
		if (limit.rlim_max < limit.rlim_cur)
			limit.rlim_max = limit.rlim_cur;
		if (setrlimit(RLIMIT_AS, &limit)) {
			fprintf(stderr, "setrlimit: %s (cur=%lu max=%lu)\n",
				strerror(errno),
				(unsigned long)saved.rlim_cur,
				(unsigned long)saved.rlim_max);
			kill(pid, SIGKILL);
			exit(1);
		}
		ret = advise(pid, addr, got_len, &err);
		if (setrlimit(RLIMIT_AS, &saved)) {
			perror("setrlimit");
			kill(pid, SIGKILL);
			exit(1);
		}
	} else {
		ret = advise(pid, addr, got_len, &err);
	}
	printf("proof %s_errno=%s\n", tag, errname(err));
	printf("proof %s_ret=%ld\n", tag, ret);
	fflush(stdout);
	kill(pid, SIGKILL);
	do {
		got = waitpid(pid, &status, 0);
	} while (got < 0 && errno == EINTR);
}

static long advise_vec(pid_t pid, struct iovec *iov, size_t n, int *err)
{
	int pfd = (int)syscall(SYS_pidfd_open, pid, 0);
	long ret;

	if (pfd < 0) {
		*err = errno;
		return -1;
	}
	ret = syscall(SYS_process_madvise, pfd, iov, n, MADV_WILLNEED, 0);
	*err = ret < 0 ? errno : 0;
	close(pfd);
	return ret;
}

static long mapping_rss_kb(pid_t pid, unsigned long start)
{
	char path[64], line[256];
	FILE *file;
	int inside = 0;
	unsigned long rss = 0;

	snprintf(path, sizeof(path), "/proc/%d/smaps", (int)pid);
	file = fopen(path, "r");
	if (!file)
		return -1;
	while (fgets(line, sizeof(line), file)) {
		unsigned long a, b, kb;

		if (sscanf(line, "%lx-%lx", &a, &b) == 2) {
			inside = a == start;
			continue;
		}
		if (inside && sscanf(line, "Rss: %lu", &kb) == 1)
			rss = kb;
	}
	fclose(file);
	return (long)rss;
}

static pid_t span_child(const char *path, unsigned long *addr)
{
	int fds[2];
	pid_t pid;
	FILE *line;
	char buf[128];
	size_t got_len = 0;
	if (pipe(fds)) {
		perror("pipe");
		exit(1);
	}
	pid = fork();
	if (pid < 0) {
		perror("fork");
		exit(1);
	}
	if (pid == 0) {
		int fd = open(path, O_RDONLY);
		void *page;

		close(fds[0]);
		if (fd < 0)
			_exit(2);
		page = mmap(NULL, 4UL * 1024 * 1024, PROT_READ, MAP_PRIVATE, fd, 0);
		if (page == MAP_FAILED)
			_exit(2);
		close(fd);
		if (dprintf(fds[1], "%d %lx %zu\n", getpid(), (unsigned long)page,
			    (size_t)(4UL * 1024 * 1024)) < 0)
			_exit(2);
		close(fds[1]);
		for (;;)
			pause();
	}
	close(fds[1]);
	line = fdopen(fds[0], "r");
	if (!line || !fgets(buf, sizeof(buf), line) ||
	    sscanf(buf, "%d %lx %zu", &pid, addr, &got_len) != 3) {
		kill(pid, SIGKILL);
		exit(1);
	}
	fclose(line);
	return pid;
}

/* One 4 MiB segment, then 1024 one-byte segments over the same pages of
 * a child. Both run under a 64 KiB RLIMIT_AS. The short segments are
 * 1024 bytes and cover 4 MiB of pages.
 */
static void span(const char *path)
{
	struct stat st;
	int fd = open(path, O_RDONLY);
	struct rlimit saved, limit;
	struct iovec one, *many;
	unsigned long addr = 0;
	pid_t pid;
	int err = 0, i;
	long ret, rss;

	if (fd < 0) {
		perror(path);
		exit(1);
	}
	if (fstat(fd, &st) || st.st_size < (off_t)(4UL * 1024 * 1024)) {
		fprintf(stderr, "span: file is shorter than 4 MiB\n");
		exit(1);
	}
	close(fd);
	many = calloc(1024, sizeof(*many));
	if (!many) {
		perror("calloc");
		exit(1);
	}
	if (getrlimit(RLIMIT_AS, &saved)) {
		perror("getrlimit");
		exit(1);
	}
	limit = saved;
	limit.rlim_cur = 65536;
	if (limit.rlim_max < limit.rlim_cur)
		limit.rlim_max = limit.rlim_cur;

	pid = span_child(path, &addr);
	if (setrlimit(RLIMIT_AS, &limit)) {
		perror("setrlimit");
		kill(pid, SIGKILL);
		exit(1);
	}
	one.iov_base = (void *)addr;
	one.iov_len = 4UL * 1024 * 1024;
	ret = advise_vec(pid, &one, 1, &err);
	if (setrlimit(RLIMIT_AS, &saved)) {
		perror("setrlimit");
		kill(pid, SIGKILL);
		exit(1);
	}
	rss = mapping_rss_kb(pid, addr);
	printf("proof span_one_errno=%s\n", errname(err));
	printf("proof span_one_ret=%ld\n", ret);
	printf("proof span_one_rss_kb=%ld\n", rss);
	kill(pid, SIGKILL);
	waitpid(pid, NULL, 0);

	pid = span_child(path, &addr);
	for (i = 0; i < 1024; i++) {
		many[i].iov_base = (void *)(addr + (unsigned long)i * 4096);
		many[i].iov_len = 1;
	}
	if (setrlimit(RLIMIT_AS, &limit)) {
		perror("setrlimit");
		kill(pid, SIGKILL);
		exit(1);
	}
	ret = advise_vec(pid, many, 1024, &err);
	if (setrlimit(RLIMIT_AS, &saved)) {
		perror("setrlimit");
		kill(pid, SIGKILL);
		exit(1);
	}
	rss = mapping_rss_kb(pid, addr);
	printf("proof span_many_errno=%s\n", errname(err));
	printf("proof span_many_ret=%ld\n", ret);
	printf("proof span_many_rss_kb=%ld\n", rss);
	fflush(stdout);
	kill(pid, SIGKILL);
	waitpid(pid, NULL, 0);
	free(many);
}

static void be_target(const char *path)
{
	void *page = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
			  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	FILE *file;

	if (page == MAP_FAILED)
		exit(2);
	file = fopen(path, "w");
	if (!file)
		exit(2);
	fprintf(file, "%d %lx\n", getpid(), (unsigned long)page);
	fclose(file);
	for (;;)
		pause();
}

static void be_other(const char *path)
{
	FILE *file = fopen(path, "r");
	int pid = 0, err = 0;
	unsigned long addr = 0;
	long ret;

	if (!file || fscanf(file, "%d %lx", &pid, &addr) != 2) {
		fprintf(stderr, "willneed-probe: cannot read %s\n", path);
		exit(1);
	}
	fclose(file);
	ret = advise(pid, addr, 4096, &err);
	printf("proof cross_errno=%s\n", errname(err));
	printf("proof cross_ret=%ld\n", ret);
}

int main(int argc, char **argv)
{
	if (argc == 2 && strcmp(argv[1], "same") == 0)
		one("willneed", 64 * 1024, 0);
	else if (argc == 2 && strcmp(argv[1], "rlimit") == 0)
		one("rlimit", 1024 * 1024, 1);
	else if (argc == 2 && strcmp(argv[1], "memcg") == 0)
		one("memcg", 32UL * 1024 * 1024, 0);
	else if (argc == 3 && strcmp(argv[1], "span") == 0)
		span(argv[2]);
	else if (argc == 3 && strcmp(argv[1], "target") == 0)
		be_target(argv[2]);
	else if (argc == 3 && strcmp(argv[1], "other") == 0)
		be_other(argv[2]);
	else {
		fprintf(stderr, "see the top of willneed-probe.c\n");
		return 2;
	}
	return 0;
}
