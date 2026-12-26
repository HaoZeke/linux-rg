// SPDX-License-Identifier: GPL-2.0-only
/*
 * A process that uses memory.
 *
 *   hog hold MIB FILE   writes MIB, makes FILE, and reads the memory for ever
 *   hog leak            writes 1 MiB more and more
 */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define MIB (1UL << 20)

static char *take(size_t size)
{
	char *memory = mmap(NULL, size, PROT_READ | PROT_WRITE,
			    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	if (memory == MAP_FAILED) {
		perror("mmap");
		exit(1);
	}
	memset(memory, 0x5a, size);
	return memory;
}

int main(int argc, char **argv)
{
	if (argc == 4 && !strcmp(argv[1], "hold")) {
		size_t size = strtoul(argv[2], NULL, 10) * MIB, at;
		volatile char *memory = take(size);
		int fd = open(argv[3], O_CREAT | O_WRONLY, 0600);

		if (fd < 0 || close(fd)) {
			perror(argv[3]);
			return 1;
		}
		for (;;) {
			for (at = 0; at < size; at += 4096)
				(void)memory[at];
			usleep(100000);
		}
	}
	if (argc == 2 && !strcmp(argv[1], "leak"))
		for (;;) {
			take(MIB);
			usleep(1000);
		}
	fprintf(stderr, "usage: hog hold MIB FILE | hog leak\n");
	return 2;
}
