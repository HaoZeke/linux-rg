// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
/*
 * A sparse 128 MiB file and the reads a cold start would do.
 *
 *   snap-load prepare PATH
 *   snap-load cold PATH
 *   snap-load serve PATH FIFO
 *   snap-load share PATH
 *
 * prepare writes 1024 pages, 65 pages apart, so each one is its own fault.
 * cold and serve time those reads and print ru_majflt. serve waits on FIFO
 * until the prefetcher has run. share runs four readers and prints how much
 * of the file they share in the page cache.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>

#define PAGE 4096UL
#define FILE_BYTES (128UL * 1024 * 1024)
#define NTOUCH 1024
#define STRIDE 65

static off_t spot(int i)
{
	return (off_t)(((unsigned long)i * STRIDE) % (FILE_BYTES / PAGE)) * PAGE;
}

static void die(const char *what)
{
	fprintf(stderr, "snap-load: %s: %s\n", what, strerror(errno));
	exit(1);
}

static void prepare(const char *path)
{
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	char page[PAGE];
	int i;

	if (fd < 0)
		die(path);
	memset(page, 'A', sizeof(page));
	if (ftruncate(fd, FILE_BYTES))
		die("ftruncate");
	for (i = 0; i < NTOUCH; i++) {
		if (pwrite(fd, page, PAGE, spot(i)) != (ssize_t)PAGE)
			die("pwrite");
	}
	if (fsync(fd))
		die("fsync");
	close(fd);
}

static void *map_file(const char *path)
{
	int fd = open(path, O_RDONLY);
	void *p;

	if (fd < 0)
		die(path);
	p = mmap(NULL, FILE_BYTES, PROT_READ, MAP_PRIVATE, fd, 0);
	if (p == MAP_FAILED)
		die("mmap");
	if (madvise(p, FILE_BYTES, MADV_RANDOM))
		die("madvise");
	close(fd);
	return p;
}

static unsigned touch(void *p, long *ms, long *maj)
{
	struct timespec a, b;
	struct rusage before, after;
	unsigned sum = 0;
	int i;

	if (getrusage(RUSAGE_SELF, &before))
		die("getrusage");
	if (clock_gettime(CLOCK_MONOTONIC, &a))
		die("clock");
	for (i = 0; i < NTOUCH; i++) {
		unsigned char *byte = (unsigned char *)p + spot(i);

		sum += byte[0];
	}
	if (clock_gettime(CLOCK_MONOTONIC, &b))
		die("clock");
	if (getrusage(RUSAGE_SELF, &after))
		die("getrusage");
	*ms = (long)(b.tv_sec - a.tv_sec) * 1000 +
	      (long)(b.tv_nsec - a.tv_nsec) / 1000000;
	if (*ms < 0)
		*ms = 0;
	*maj = after.ru_majflt - before.ru_majflt;
	return sum;
}

static void cold(const char *path)
{
	void *p = map_file(path);
	long ms = 0, maj = 0;
	unsigned sum = touch(p, &ms, &maj);

	printf("proof cold_ms=%ld\n", ms);
	printf("proof cold_majflt=%ld\n", maj);
	printf("proof checksum=%u\n", sum);
}

static void serve(const char *path, const char *fifo)
{
	void *p = map_file(path);
	int fd;
	char go;
	long ms = 0, maj = 0;
	unsigned sum;

	printf("proof ready pid=%d\n", getpid());
	fflush(stdout);
	fd = open(fifo, O_RDONLY);
	if (fd < 0)
		die(fifo);
	if (read(fd, &go, 1) != 1)
		die("fifo");
	close(fd);
	sum = touch(p, &ms, &maj);
	printf("proof prefetch_ms=%ld\n", ms);
	printf("proof prefetch_majflt=%ld\n", maj);
	printf("proof prefetch_checksum=%u\n", sum);
}

static void read_smaps(pid_t pid, unsigned long start, unsigned long *shared,
		       unsigned long *priv, unsigned long *pss, unsigned long *rss)
{
	char path[64];
	char line[256];
	FILE *file;
	int inside = 0;

	snprintf(path, sizeof(path), "/proc/%d/smaps", (int)pid);
	file = fopen(path, "r");

	*shared = *priv = *pss = *rss = 0;
	if (!file)
		die("smaps");
	while (fgets(line, sizeof(line), file)) {
		unsigned long a, b, kb;

		if (sscanf(line, "%lx-%lx", &a, &b) == 2) {
			inside = a == start;
			continue;
		}
		if (!inside)
			continue;
		if (sscanf(line, "Shared_Clean: %lu", &kb) == 1)
			*shared = kb;
		else if (sscanf(line, "Private_Clean: %lu", &kb) == 1)
			*priv = kb;
		else if (sscanf(line, "Pss: %lu", &kb) == 1)
			*pss = kb;
		else if (sscanf(line, "Rss: %lu", &kb) == 1)
			*rss = kb;
	}
	fclose(file);
}

static void share(const char *path)
{
	int ready[2], release[2], i, got = 0;
	unsigned long shared = 0, priv = 0, pss = 0, rss = 0;
	FILE *lines;
	pid_t pids[4];
	unsigned long starts[4];

	/* All four touch, then this process reads smaps while they are
	 * still mapped. A page counted in only one address space looks
	 * private, so the reads have to overlap.
	 */
	if (pipe(ready) || pipe(release))
		die("pipe");
	for (i = 0; i < 4; i++) {
		pid_t pid = fork();

		if (pid < 0)
			die("fork");
		if (pid == 0) {
			void *p = map_file(path);
			long ms = 0, maj = 0;
			char go;

			close(ready[0]);
			close(release[1]);
			touch(p, &ms, &maj);
			dprintf(ready[1], "%d %lu\n", getpid(), (unsigned long)p);
			if (read(release[0], &go, 1) != 1)
				_exit(1);
			_exit(0);
		}
		pids[i] = pid;
	}
	close(ready[1]);
	close(release[0]);
	lines = fdopen(ready[0], "r");
	if (!lines)
		die("pipe");
	for (i = 0; i < 4; i++) {
		if (fscanf(lines, "%d %lu", &pids[i], &starts[i]) != 2)
			break;
		got++;
	}
	for (i = 0; i < got; i++) {
		unsigned long s, c, ps, rs;

		read_smaps(pids[i], starts[i], &s, &c, &ps, &rs);
		shared += s;
		priv += c;
		pss += ps;
		rss += rs;
	}
	for (i = 0; i < 4; i++) {
		char go = 'x';

		if (write(release[1], &go, 1) != 1)
			die("release");
	}
	close(release[1]);
	while (wait(NULL) > 0)
		;
	printf("proof shared_clean_kb=%lu\n", shared);
	printf("proof private_clean_kb=%lu\n", priv);
	printf("proof pss_sum_kb=%lu\n", pss);
	printf("proof rss_sum_kb=%lu\n", rss);
	printf("proof instances=%d\n", got);
}

static void fill_file(const char *path, size_t bytes)
{
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	char page[PAGE];
	size_t done = 0;

	if (fd < 0)
		die(path);
	memset(page, 'B', sizeof(page));
	while (done < bytes) {
		size_t chunk = bytes - done;

		if (chunk > sizeof(page))
			chunk = sizeof(page);
		if (pwrite(fd, page, chunk, (off_t)done) != (ssize_t)chunk)
			die("pwrite");
		done += chunk;
	}
	if (fsync(fd))
		die("fsync");
	close(fd);
}

static void write_ws_header(FILE *file)
{
	if (fprintf(file, "SNAPBPF1\n") < 0)
		die("ws");
}

static void ws_line(FILE *file, const struct stat *st, unsigned long long offset,
		    unsigned int len, const char *path)
{
	if (fprintf(file, "%llu %llu %llu %u %s\n",
		    (unsigned long long)st->st_dev,
		    (unsigned long long)st->st_ino, offset, len, path) < 0)
		die("ws");
}

/* COUNT ranges of one page, with a one-page gap so they do not merge. */
static void gaps(const char *path, const char *ws, int count)
{
	struct stat st;
	FILE *file;
	int i;

	fill_file(path, (size_t)count * 2 * PAGE);
	if (stat(path, &st))
		die(path);
	file = fopen(ws, "w");
	if (!file)
		die(ws);
	write_ws_header(file);
	for (i = 0; i < count; i++)
		ws_line(file, &st, (unsigned long long)i * 2 * PAGE, PAGE, path);
	if (fclose(file))
		die(ws);
}

static void hold(const char *path)
{
	struct stat st;
	int fd = open(path, O_RDONLY);
	void *p;

	if (fd < 0)
		die(path);
	if (fstat(fd, &st))
		die("fstat");
	p = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
	if (p == MAP_FAILED)
		die("mmap");
	close(fd);
	printf("proof hold_pid=%d\n", getpid());
	fflush(stdout);
	for (;;)
		pause();
}

static void seq_read(const char *path)
{
	int fd = open(path, O_RDONLY);
	char buf[1 << 20];
	ssize_t n;

	if (fd < 0)
		die(path);
	if (posix_fadvise(fd, 0, 0, POSIX_FADV_SEQUENTIAL))
		die("fadvise");
	do {
		n = read(fd, buf, sizeof(buf));
		if (n < 0)
			die("read");
	} while (n > 0);
	close(fd);
	printf("proof seq_read=1\n");
}

static void many(const char *dir, int count)
{
	char path[512], ws[512];
	FILE *file;
	int i;

	if (mkdir(dir, 0755) && errno != EEXIST)
		die(dir);
	snprintf(ws, sizeof(ws), "%s/ws", dir);
	file = fopen(ws, "w");
	if (!file)
		die(ws);
	write_ws_header(file);
	for (i = 0; i < count; i++) {
		struct stat st;
		int fd;

		snprintf(path, sizeof(path), "%s/%d", dir, i);
		fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
		if (fd < 0)
			die(path);
		if (write(fd, "x", 1) != 1)
			die("write");
		if (fstat(fd, &st))
			die("fstat");
		close(fd);
		ws_line(file, &st, 0, PAGE, path);
	}
	if (fclose(file))
		die(ws);
	printf("proof many_files=%d\n", count);
}

static void ws_pages(const char *path)
{
	FILE *file = fopen(path, "r");
	char line[1024];
	unsigned long long pages = 0, entries = 0, max = 0;

	if (!file)
		die(path);
	if (!fgets(line, sizeof(line), file))
		die("header");
	while (fgets(line, sizeof(line), file)) {
		unsigned long long dev, ino, offset, len;

		if (sscanf(line, "%llu %llu %llu %llu", &dev, &ino, &offset, &len) < 4)
			continue;
		pages += len / PAGE;
		entries++;
		if (len > max)
			max = len;
	}
	fclose(file);
	printf("proof seq_pages=%llu\n", pages);
	printf("proof seq_entries=%llu\n", entries);
	printf("proof seq_max_len=%llu\n", max);
}

int main(int argc, char **argv)
{
	if (argc == 3 && strcmp(argv[1], "prepare") == 0)
		prepare(argv[2]);
	else if (argc == 3 && strcmp(argv[1], "cold") == 0)
		cold(argv[2]);
	else if (argc == 4 && strcmp(argv[1], "serve") == 0)
		serve(argv[2], argv[3]);
	else if (argc == 3 && strcmp(argv[1], "share") == 0)
		share(argv[2]);
	else if (argc == 3 && strcmp(argv[1], "seq-prepare") == 0)
		fill_file(argv[2], 4UL * 1024 * 1024);
	else if (argc == 3 && strcmp(argv[1], "seq") == 0)
		seq_read(argv[2]);
	else if (argc == 3 && strcmp(argv[1], "ws-pages") == 0)
		ws_pages(argv[2]);
	else if (argc == 5 && strcmp(argv[1], "gaps") == 0)
		gaps(argv[2], argv[3], atoi(argv[4]));
	else if (argc == 3 && strcmp(argv[1], "hold") == 0)
		hold(argv[2]);
	else if (argc == 4 && strcmp(argv[1], "many") == 0)
		many(argv[2], atoi(argv[3]));
	else {
		fprintf(stderr, "see the top of snap-load.c\n");
		return 2;
	}
	return 0;
}
