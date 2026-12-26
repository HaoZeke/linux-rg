// SPDX-License-Identifier: GPL-2.0-only
/*
 * The memory load of the guest.
 *
 *   memcg-load stream FILE SECONDS   reads FILE twice, then again and again for
 *                                    SECONDS, and prints the MiB/s of those
 *   memcg-load hold FILE             reads FILE twice, then sleeps
 *   memcg-load store FILE MIB        writes through a shared mapping of FILE
 *   memcg-load write FILE MIB        writes with write()
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define MIB (1024UL * 1024)

static char buffer[128 * 1024];

static void die(const char *what)
{
	perror(what);
	exit(1);
}

static double seconds(void)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return now.tv_sec + now.tv_nsec / 1e9;
}

static int open_file(const char *path, int flags)
{
	int fd = open(path, flags | O_CLOEXEC, 0600);

	if (fd < 0)
		die(path);
	return fd;
}

/* Reads the file once, or until the time is over. Returns the bytes. */
static unsigned long read_file(int fd, double end)
{
	unsigned long total = 0;
	ssize_t length;

	while ((length = pread(fd, buffer, sizeof(buffer), total)) > 0) {
		total += length;
		if (end && seconds() >= end)
			break;
	}
	if (length < 0)
		die("read");
	return total;
}

static void stream(const char *path, double duration)
{
	int fd = open_file(path, O_RDONLY);
	unsigned long total = 0;
	double start, end;

	read_file(fd, 0);
	read_file(fd, 0);
	start = seconds();
	end = start + duration;
	while (seconds() < end)
		total += read_file(fd, end);
	printf("%.0f\n", total / (seconds() - start) / MIB);
}

static void hold(const char *path)
{
	int fd = open_file(path, O_RDONLY);

	read_file(fd, 0);
	read_file(fd, 0);
	puts("held");
	fflush(stdout);
	for (;;)
		pause();
}

static void store(const char *path, unsigned long size, int mapped)
{
	int fd = open_file(path, O_RDWR | O_CREAT | O_TRUNC);
	double start = seconds();
	unsigned long done;
	char *memory;

	if (mapped) {
		if (ftruncate(fd, size))
			die("ftruncate");
		memory = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
		if (memory == MAP_FAILED)
			die("mmap");
		for (done = 0; done < size; done += 4096)
			memset(memory + done, 'A', 4096);
	} else {
		memset(buffer, 'A', sizeof(buffer));
		for (done = 0; done < size; done += sizeof(buffer))
			if (write(fd, buffer, sizeof(buffer)) != sizeof(buffer))
				die("write");
	}
	printf("%.2f\n", seconds() - start);
}

int main(int argc, char **argv)
{
	if (argc == 4 && !strcmp(argv[1], "stream"))
		stream(argv[2], atof(argv[3]));
	else if (argc == 3 && !strcmp(argv[1], "hold"))
		hold(argv[2]);
	else if (argc == 4 && !strcmp(argv[1], "store"))
		store(argv[2], strtoul(argv[3], NULL, 10) * MIB, 1);
	else if (argc == 4 && !strcmp(argv[1], "write"))
		store(argv[2], strtoul(argv[3], NULL, 10) * MIB, 0);
	else {
		fputs("usage: memcg-load stream|hold|store|write FILE [NUMBER]\n", stderr);
		return 2;
	}
	return 0;
}
