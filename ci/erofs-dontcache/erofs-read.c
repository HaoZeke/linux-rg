// SPDX-License-Identifier: GPL-2.0-only
/*
 * Makes the file of the images, and reads it in the guest. HOW is cached for a
 * plain preadv2() and dontcache for one with RWF_DONTCACHE.
 *
 *   erofs-read gen FILE MIB            writes FILE, the same on every machine
 *   erofs-read mount IMAGE DIR         mounts an image file without a loop device
 *   erofs-read stream FILE HOW CGROUP  reads FILE once in CGROUP, and prints the
 *                                      speed and the memory of CGROUP
 *   erofs-read cat FILE HOW            writes FILE to the standard output
 *   erofs-read verify FILE HOW         compares every byte
 *   erofs-read mixed FILE SECONDS      compares random parts, with both ways and
 *                                      a mapping of FILE at the same time
 *   erofs-read others FILE             what a user without rights on FILE does
 *                                      to the pages of it that root has cached
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef RWF_DONTCACHE
#define RWF_DONTCACHE 0x00000080
#endif
#ifndef SYS_cachestat
#define SYS_cachestat 451
#endif

#define MIB (1024UL * 1024)
#define BLOCK 4096UL
#define CHUNK 64UL

static void die(const char *what)
{
	fprintf(stderr, "erofs-read: %s: %m\n", what);
	exit(1);
}

static double seconds(void)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return now.tv_sec + now.tv_nsec / 1e9;
}

static uint64_t mix(uint64_t x)
{
	x += 0x9e3779b97f4a7c15;
	x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9;
	x = (x ^ (x >> 27)) * 0x94d049bb133111eb;
	return x ^ (x >> 31);
}

/* 24 bytes of each 64 depend on the position, so LZ4 saves about a half. */
static void expect(char *to, unsigned long block)
{
	static const char text[] = "the same forty bytes in each of the ends";

	for (unsigned long at = 0; at < BLOCK; at += CHUNK) {
		uint64_t word[3];

		for (int i = 0; i < 3; i++)
			word[i] = mix(block * BLOCK + at + i);
		memcpy(to + at, word, sizeof(word));
		memcpy(to + at + sizeof(word), text, CHUNK - sizeof(word));
	}
}

static bool same(const char *data, unsigned long offset, unsigned long length)
{
	char block[BLOCK];

	while (length) {
		unsigned long skip = offset % BLOCK, part = BLOCK - skip;

		if (part > length)
			part = length;
		expect(block, offset / BLOCK);
		if (memcmp(data, block + skip, part)) {
			fprintf(stderr, "erofs-read: wrong data in %lu bytes at %lu\n",
				part, offset);
			return false;
		}
		data += part;
		offset += part;
		length -= part;
	}
	return true;
}

static int flags_of(const char *how)
{
	if (!strcmp(how, "cached"))
		return 0;
	if (!strcmp(how, "dontcache"))
		return RWF_DONTCACHE;
	errno = EINVAL;
	die(how);
	return 0;
}

static int open_file(const char *path)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);

	if (fd < 0)
		die(path);
	return fd;
}

static unsigned long size_of(int fd)
{
	struct stat info;

	if (fstat(fd, &info))
		die("fstat");
	return info.st_size;
}

static ssize_t read_at(int fd, char *to, unsigned long length, off_t offset, int flags)
{
	struct iovec part = { .iov_base = to, .iov_len = length };

	return preadv2(fd, &part, 1, offset, flags);
}

static char *buffer_of(unsigned long size)
{
	char *memory = mmap(NULL, size, PROT_READ | PROT_WRITE,
			    MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);

	if (memory == MAP_FAILED)
		die("mmap");
	return memory;
}

/* Pages of a part of the file in the page cache. */
static unsigned long resident(int fd, unsigned long offset, unsigned long length)
{
	struct { uint64_t offset, length; } range = { offset, length };
	struct { uint64_t cache, dirty, writeback, evicted, recently; } stat;

	if (syscall(SYS_cachestat, fd, &range, &stat, 0))
		die("cachestat");
	return stat.cache;
}

static void gen(const char *path, unsigned long size)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	static char data[MIB];

	if (fd < 0)
		die(path);
	for (unsigned long at = 0; at < size; at += sizeof(data)) {
		for (unsigned long i = 0; i < sizeof(data); i += BLOCK)
			expect(data + i, (at + i) / BLOCK);
		if (write(fd, data, sizeof(data)) != sizeof(data))
			die(path);
	}
	if (close(fd))
		die(path);
}

static unsigned long number(const char *cgroup, const char *file, const char *key)
{
	char path[256], line[256];
	unsigned long value = 0;
	FILE *stream;

	snprintf(path, sizeof(path), "%s/%s", cgroup, file);
	stream = fopen(path, "re");
	if (!stream)
		die(path);
	while (fgets(line, sizeof(line), stream)) {
		if (!key)
			value = strtoul(line, NULL, 10);
		else if (!strncmp(line, key, strlen(key)) && line[strlen(key)] == ' ')
			value = strtoul(line + strlen(key), NULL, 10);
	}
	fclose(stream);
	return value;
}

static void join(const char *cgroup)
{
	char path[256];
	int fd;

	snprintf(path, sizeof(path), "%s/cgroup.procs", cgroup);
	fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0 || write(fd, "0", 1) != 1)
		die(path);
	close(fd);
}

/*
 * The child reads in the cgroup. The parent stays outside and looks at
 * memory.current every 2 ms, so its samples are weighted by time.
 */
static int stream(const char *path, const char *how, const char *cgroup)
{
	unsigned long now, samples = 0, peak = 0;
	int fd = open_file(path), flags = flags_of(how), ready[2], status;
	unsigned long size = size_of(fd);
	double sum = 0, took;
	pid_t child;

	if (pipe2(ready, O_CLOEXEC))
		die("pipe2");
	child = fork();
	if (!child) {
		unsigned long at = 0;
		double start;
		ssize_t got;
		char *data;

		join(cgroup);
		data = buffer_of(MIB);
		start = seconds();
		while ((got = read_at(fd, data, MIB, at, flags)) > 0)
			at += got;
		if (got < 0) {
			fprintf(stderr, "preadv2: %m\n");
			_exit(errno == EOPNOTSUPP ? 2 : 1);
		}
		took = seconds() - start;
		if (at != size || write(ready[1], &took, sizeof(took)) != sizeof(took))
			_exit(1);
		_exit(0);
	}
	close(ready[1]);
	while (!waitpid(child, &status, WNOHANG)) {
		now = number(cgroup, "memory.current", NULL);
		sum += now;
		peak = now > peak ? now : peak;
		samples++;
		usleep(2000);
	}
	if (!WIFEXITED(status) || WEXITSTATUS(status))
		return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
	if (read(ready[0], &took, sizeof(took)) != sizeof(took))
		die("read");
	printf("speed %.1f mean %.1f peak %.1f resident %.1f scanned %lu\n",
	       size / took / MIB, sum / samples / MIB, (double)peak / MIB,
	       (double)resident(fd, 0, size) * BLOCK / MIB,
	       number(cgroup, "memory.stat", "pgscan"));
	return 0;
}

static int cat(const char *path, const char *how, bool verify)
{
	int fd = open_file(path), flags = flags_of(how);
	char *data = buffer_of(MIB);
	unsigned long at = 0;
	ssize_t got;

	while ((got = read_at(fd, data, MIB, at, flags)) > 0) {
		if (verify ? !same(data, at, got) : write(1, data, got) != got)
			return 1;
		at += got;
	}
	if (got < 0)
		die("preadv2");
	return at == size_of(fd) ? 0 : 1;
}

enum { CACHED, DONTCACHE, FORWARD, MAPPED, KINDS };

static const char *mixed_path;
static double mixed_end;
static unsigned long mixed_reads[KINDS];
static bool mixed_failed;

static void *mixed_thread(void *argument)
{
	unsigned long id = (unsigned long)argument, seed = mix(id), reads = 0, at = 0;
	int fd = open_file(mixed_path), kind = id % KINDS;
	unsigned long size = size_of(fd), length;
	char *data = buffer_of(MIB), *map;
	ssize_t got;

	map = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0);
	if (map == MAP_FAILED)
		die("mmap");
	while (seconds() < mixed_end && !__atomic_load_n(&mixed_failed, __ATOMIC_RELAXED)) {
		seed = mix(seed);
		/* The first quarter only, so that the ways meet on the same pages. */
		if (kind != FORWARD)
			at = seed % (size / 4);
		length = 1 + (seed >> 32) % (kind == FORWARD ? MIB : MIB / 4);
		if (at + length > size)
			length = size - at;
		if (kind == MAPPED) {
			memcpy(data, map + at, length);
			got = length;
		} else {
			got = read_at(fd, data, length, at, kind == CACHED ? 0 : RWF_DONTCACHE);
		}
		if (got <= 0 || !same(data, at, got)) {
			fprintf(stderr, "erofs-read: way %d, %zd of %lu bytes at %lu\n",
				kind, got, length, at);
			__atomic_store_n(&mixed_failed, true, __ATOMIC_RELAXED);
		}
		if (kind == FORWARD)
			at = at + got >= size ? 0 : at + got;
		reads++;
	}
	__atomic_add_fetch(&mixed_reads[kind], reads, __ATOMIC_RELAXED);
	return NULL;
}

static int mixed(const char *path, double length)
{
	pthread_t threads[2 * KINDS];

	mixed_path = path;
	mixed_end = seconds() + length;
	for (unsigned long i = 0; i < 2 * KINDS; i++)
		if ((errno = pthread_create(&threads[i], NULL, mixed_thread, (void *)i)))
			die("pthread_create");
	for (unsigned long i = 0; i < 2 * KINDS; i++)
		pthread_join(threads[i], NULL);
	printf("reads: %lu cached, %lu and %lu in order with RWF_DONTCACHE, %lu mapped\n",
	       mixed_reads[CACHED], mixed_reads[DONTCACHE], mixed_reads[FORWARD],
	       mixed_reads[MAPPED]);
	return mixed_failed;
}

/*
 * RWF_DONTCACHE must not become a way to evict what others have cached. 0060
 * closes the ways of a user who could not write the file.
 */
static int others(const char *path)
{
	unsigned long kept = 16 * MIB, all = 64 * MIB, before, after, behind;
	int fd = open_file(path), status;
	char *data = buffer_of(MIB);
	pid_t child;

	posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
	for (unsigned long at = 0; at < kept; at += MIB)
		if (read_at(fd, data, MIB, at, 0) != MIB)
			die("preadv2");
	/* From the start of the file, with the readahead behind what was read. */
	before = resident(fd, 0, size_of(fd));
	if (before >= all / BLOCK) {
		fprintf(stderr, "erofs-read: %lu pages were cached before\n", before);
		return 1;
	}

	child = fork();
	if (!child) {
		int own;

		if (setgid(65534) || setuid(65534))
			die("setuid");
		own = open_file(path);
		for (unsigned long at = 0; at < all; at += MIB) {
			if (read_at(own, data, MIB, at, RWF_DONTCACHE) != MIB)
				die("preadv2 with RWF_DONTCACHE");
			if (!same(data, at, MIB))
				_exit(1);
		}
		_exit(0);
	}
	if (waitpid(child, &status, 0) < 0 || status)
		return 1;
	after = resident(fd, 0, before * BLOCK);
	behind = resident(fd, before * BLOCK, all - before * BLOCK);
	printf("%lu of the %lu pages that root cached are left, and %lu of the %lu behind them\n",
	       after, before, behind, all / BLOCK - before);
	return !(before >= kept / BLOCK && after == before && !behind);
}

int main(int argc, char **argv)
{
	const char *what = argc > 2 ? argv[1] : "";

	if (!strcmp(what, "gen") && argc == 4) {
		gen(argv[2], strtoul(argv[3], NULL, 10) * MIB);
		return 0;
	}
	if (!strcmp(what, "mount") && argc == 4) {
		if (mount(argv[2], argv[3], "erofs", MS_RDONLY, NULL))
			die(argv[2]);
		return 0;
	}
	if (!strcmp(what, "stream") && argc == 5)
		return stream(argv[2], argv[3], argv[4]);
	if (!strcmp(what, "cat") && argc == 4)
		return cat(argv[2], argv[3], false);
	if (!strcmp(what, "verify") && argc == 4)
		return cat(argv[2], argv[3], true);
	if (!strcmp(what, "mixed") && argc == 4)
		return mixed(argv[2], strtod(argv[3], NULL));
	if (!strcmp(what, "others") && argc == 3)
		return others(argv[2]);
	fprintf(stderr, "usage: see the start of erofs-read.c\n");
	return 1;
}
