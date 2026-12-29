// SPDX-License-Identifier: GPL-2.0
/*
 * Write one zram page and ask for writeback of that page_index twice.
 *
 *   zram-wb DEV SYSFS LOOP BACKING INDEX
 *
 * DEV is /dev/zram0. SYSFS is /sys/block/zram0. LOOP is the backing
 * block device. BACKING is the file behind that device. The program
 * prints one zram-writeback: result line.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define PAGE 4096
#define DISK_MIB 4

static void fail(const char *msg)
{
	printf("FAIL  %s\n", msg);
	exit(1);
}

static void fail_errno(const char *what, const char *path)
{
	printf("FAIL  %s %s: %s\n", what, path, strerror(errno));
	exit(1);
}

static void write_sysfs(const char *path, const char *text)
{
	int fd;
	size_t len;
	ssize_t wrote;

	fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		fail_errno("open", path);
	len = strlen(text);
	wrote = write(fd, text, len);
	if (wrote < 0 || (size_t)wrote != len) {
		printf("FAIL  write %s: %s (wrote %zd of %zu)\n",
		       path, strerror(errno), wrote, len);
		exit(1);
	}
	if (close(fd) != 0)
		fail_errno("close", path);
}

static void sysfs_path(char *buf, size_t buf_len, const char *dir, const char *name)
{
	int n;

	n = snprintf(buf, buf_len, "%s/%s", dir, name);
	if (n < 0 || (size_t)n >= buf_len)
		fail("sysfs path does not fit");
}

static int same_page(const unsigned char *a, const unsigned char *b)
{
	return memcmp(a, b, PAGE) == 0;
}

static int zero_page(const unsigned char *p)
{
	size_t i;

	for (i = 0; i < PAGE; i++) {
		if (p[i] != 0)
			return 0;
	}
	return 1;
}

static void fill_page(unsigned char *page, unsigned long index)
{
	size_t i;

	for (i = 0; i < PAGE; i++)
		page[i] = (unsigned char)((i * 17U + 3U + index) & 0xffU);
	page[0] = 0xa5;
	page[1] = 0x5a;
	page[PAGE - 1] = 0x3c;
}

int main(int argc, char **argv)
{
	const char *dev, *sysfs, *loop, *backing;
	char path[256], line[128];
	unsigned char *page, *got, *block;
	unsigned long index, pages;
	char *end = NULL;
	int fd, direct, lfd;
	int nprint, readback;
	ssize_t nread = 0;
	off_t off;
	struct stat st;
	unsigned copies = 0, nonzero = 0;
	unsigned long long bd_count = 0, bd_reads = 0, bd_writes = 0;
	FILE *statf;

	if (argc != 6)
		fail("usage: zram-wb DEV SYSFS LOOP BACKING INDEX");
	dev = argv[1];
	sysfs = argv[2];
	loop = argv[3];
	backing = argv[4];
	errno = 0;
	index = strtoul(argv[5], &end, 10);
	if (errno != 0 || end == argv[5] || *end != '\0')
		fail("index is not a number");
	pages = (unsigned long)DISK_MIB * (1024U * 1024U / PAGE);
	if (index >= pages)
		fail("index is outside the zram disk");

	if (posix_memalign((void **)&page, PAGE, PAGE) != 0)
		fail("no memory for the page");
	if (posix_memalign((void **)&got, PAGE, PAGE) != 0)
		fail("no memory for the readback");
	if (posix_memalign((void **)&block, PAGE, PAGE) != 0)
		fail("no memory for a backing block");
	fill_page(page, index);

	sysfs_path(path, sizeof(path), sysfs, "backing_dev");
	nprint = snprintf(line, sizeof(line), "%s\n", loop);
	if (nprint < 0 || (size_t)nprint >= sizeof(line))
		fail("loop path does not fit");
	write_sysfs(path, line);

	sysfs_path(path, sizeof(path), sysfs, "disksize");
	nprint = snprintf(line, sizeof(line), "%dM\n", DISK_MIB);
	if (nprint < 0 || (size_t)nprint >= sizeof(line))
		fail("disksize does not fit");
	write_sysfs(path, line);

	direct = 1;
	fd = open(dev, O_RDWR | O_DIRECT | O_CLOEXEC);
	if (fd < 0) {
		direct = 0;
		fd = open(dev, O_RDWR | O_CLOEXEC);
	}
	if (fd < 0)
		fail_errno("open", dev);
	off = (off_t)index * PAGE;
	nread = pwrite(fd, page, PAGE, off);
	if (nread != PAGE && direct) {
		if (close(fd) != 0)
			fail_errno("close", dev);
		direct = 0;
		fd = open(dev, O_RDWR | O_CLOEXEC);
		if (fd < 0)
			fail_errno("open", dev);
		nread = pwrite(fd, page, PAGE, off);
	}
	if (nread != PAGE)
		fail_errno("pwrite", dev);
	if (fsync(fd) != 0)
		fail_errno("fsync", dev);

	sysfs_path(path, sizeof(path), sysfs, "idle");
	write_sysfs(path, "all\n");

	sysfs_path(path, sizeof(path), sysfs, "writeback");
	nprint = snprintf(line, sizeof(line),
			  "page_index=%lu page_index=%lu\n", index, index);
	if (nprint < 0 || (size_t)nprint >= sizeof(line))
		fail("writeback request does not fit");
	write_sysfs(path, line);

	memset(got, 0, PAGE);
	nread = pread(fd, got, PAGE, off);
	if (nread != PAGE)
		fail_errno("pread", dev);
	readback = same_page(page, got) ? 0 : 1;
	if (close(fd) != 0)
		fail_errno("close", dev);

	if (stat(backing, &st) != 0)
		fail_errno("stat", backing);
	lfd = open(loop, O_RDONLY | O_CLOEXEC);
	if (lfd < 0)
		fail_errno("open", loop);
	if (fsync(lfd) != 0)
		fail_errno("fsync", loop);
	sync();
	off = 0;
	while (off < st.st_size) {
		nread = pread(lfd, block, PAGE, off);
		if (nread != PAGE)
			break;
		if (same_page(page, block))
			copies++;
		if (!zero_page(block))
			nonzero++;
		off += PAGE;
	}
	if (nread < 0)
		fail_errno("pread", loop);
	if (close(lfd) != 0)
		fail_errno("close", loop);

	sysfs_path(path, sizeof(path), sysfs, "bd_stat");
	statf = fopen(path, "r");
	if (statf == NULL)
		fail_errno("open", path);
	if (fscanf(statf, "%llu %llu %llu", &bd_count, &bd_reads, &bd_writes) != 3)
		fail("bd_stat is short");
	if (fclose(statf) != 0)
		fail_errno("close", path);

	printf("zram-writeback: result index=%lu copies=%u nonzero=%u "
	       "bd_count=%llu bd_reads=%llu bd_writes=%llu store=0 readback=%d "
	       "sectors=%llu\n",
	       index, copies, nonzero, bd_count, bd_reads, bd_writes, readback,
	       (unsigned long long)st.st_blocks);
	if (readback != 0)
		fail("readback does not match the written page");
	return 0;
}
