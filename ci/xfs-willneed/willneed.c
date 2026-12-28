/* Time 40 POSIX_FADV_WILLNEED calls while a buffered writer loops.
 *
 * The writer drops its buffer before each pwrite, so the copy faults
 * those pages while XFS holds the IOLOCK exclusive. The advisor covers
 * the whole file. willneed PATH BYTES prints one result line.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CALLS 40
#define XFS_SUPER_MAGIC 0x58465342

struct share {
	volatile unsigned writes;
	volatile unsigned stop;
};

static long long nsec_of(const struct timespec *ts)
{
	return (long long)ts->tv_sec * 1000000000LL + ts->tv_nsec;
}

static void die(const char *what)
{
	fprintf(stderr, "FAIL %s: %s\n", what, strerror(errno));
	exit(1);
}

int main(int argc, char **argv)
{
	const char *path;
	size_t bytes;
	int fd, wfd, status, failed = 0;
	void *buf;
	struct share *shared;
	pid_t child, got;
	unsigned i, spins, before;
	long long sum = 0, dt, min_ns = 0, max_ns = 0;
	struct statfs st;
	struct timespec a, b;

	if (argc != 3) {
		fprintf(stderr, "usage: willneed PATH BYTES\n");
		return 2;
	}
	path = argv[1];
	bytes = (size_t)strtoull(argv[2], NULL, 10);
	if (bytes < 4096 || bytes > (256U << 20)) {
		fprintf(stderr, "FAIL bytes out of range\n");
		return 2;
	}

	shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE,
		      MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (shared == MAP_FAILED)
		die("mmap shared");
	shared->writes = 0;
	shared->stop = 0;

	buf = mmap(NULL, bytes, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (buf == MAP_FAILED)
		die("mmap buffer");
	memset(buf, 0x5a, bytes);

	fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	if (fd < 0)
		die("open");
	if (pwrite(fd, buf, bytes, 0) != (ssize_t)bytes)
		die("seed write");
	if (fstatfs(fd, &st) != 0)
		die("fstatfs");
	if (st.f_type != XFS_SUPER_MAGIC) {
		fprintf(stderr, "FAIL filesystem is not xfs\n");
		return 1;
	}

	wfd = open(path, O_WRONLY);
	if (wfd < 0)
		die("open writer");

	child = fork();
	if (child < 0)
		die("fork");
	if (child == 0) {
		for (;;) {
			if (shared->stop)
				_exit(0);
			if (madvise(buf, bytes, MADV_DONTNEED) != 0)
				_exit(2);
			if (pwrite(wfd, buf, bytes, 0) != (ssize_t)bytes)
				_exit(3);
			shared->writes++;
		}
	}

	for (spins = 0; shared->writes < 1; spins++) {
		got = waitpid(child, &status, WNOHANG);
		if (got == child) {
			fprintf(stderr, "FAIL writer exited before a write\n");
			return 1;
		}
		if (spins > 300000) {
			fprintf(stderr, "FAIL writer made no progress\n");
			shared->stop = 1;
			kill(child, SIGKILL);
			waitpid(child, &status, 0);
			return 1;
		}
		usleep(1000);
	}

	before = shared->writes;
	for (i = 0; i < CALLS; i++) {
		if (clock_gettime(CLOCK_MONOTONIC, &a) != 0)
			die("clock");
		status = posix_fadvise(fd, 0, (off_t)bytes, POSIX_FADV_WILLNEED);
		if (clock_gettime(CLOCK_MONOTONIC, &b) != 0)
			die("clock");
		if (status != 0)
			failed++;
		dt = nsec_of(&b) - nsec_of(&a);
		sum += dt;
		if (i == 0 || dt < min_ns)
			min_ns = dt;
		if (dt > max_ns)
			max_ns = dt;
		printf("xfs-willneed: call %u ns %lld rc %d\n", i, dt, status);
		fflush(stdout);
	}

	shared->stop = 1;
	if (waitpid(child, &status, 0) < 0)
		die("waitpid");
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		fprintf(stderr, "FAIL writer status %d\n",
			WIFEXITED(status) ? WEXITSTATUS(status) : status);
		failed = 1;
	}
	if (shared->writes <= before) {
		fprintf(stderr, "FAIL writer made no progress during the calls\n");
		failed = 1;
	}

	printf("xfs-willneed: result sum_ns=%lld sum_us=%lld calls=%u min_ns=%lld max_ns=%lld advise_fail=%d writes=%u bytes=%zu\n",
	       sum, sum / 1000, CALLS, min_ns, max_ns, failed, shared->writes,
	       bytes);
	fflush(stdout);
	return failed ? 1 : 0;
}
