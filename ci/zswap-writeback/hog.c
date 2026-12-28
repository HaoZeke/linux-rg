// SPDX-License-Identifier: GPL-2.0
/*
 * Allocate anonymous memory, dirty every page, and sleep.
 * ci/zswap-writeback/init starts it inside a memory cgroup.
 *
 *   hog MB
 */
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	unsigned long mb, pages, i;
	unsigned char *mem;
	volatile unsigned char *page;
	char *end = NULL;

	if (argc != 2)
		return 2;
	mb = strtoul(argv[1], &end, 10);
	if (!end || *end || mb == 0 || mb > 4096)
		return 2;
	pages = mb << (20 - 12);
	mem = mmap(NULL, pages << 12, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (mem == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	page = mem;
	for (i = 0; i < pages; i++)
		page[i << 12] = (unsigned char)i;
	printf("hog ready %d %lu\n", getpid(), pages);
	fflush(stdout);
	for (;;)
		pause();
	return 0;
}
