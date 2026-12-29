/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Fill a btrfs filesystem until its data chunks are full, shrink the single
 * device to 256 MiB, and write 32 MiB more.
 *
 * The shrink is expected to fail relocation with ENOSPC and to restore the
 * device size. The data chunks have no room for that write, and the device
 * still has room for another chunk, so the write shows whether the restored
 * space can be allocated.
 *
 *   shrink MOUNT FILL PROBE
 *
 * MOUNT is the mounted filesystem. FILL is grown with fallocate. PROBE
 * receives the following write.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/btrfs.h>
#include <linux/btrfs_tree.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#define SHRINK_TARGET (256ULL << 20)
#define PAGE 4096ULL
#define FILL_BYTES (16ULL << 20)
#define PROBE_BYTES (32ULL << 20)
#define SLOTS 16

static int failed;
static char io_buf[1 << 20];

static void die(const char *what)
{
	printf("DIE %s errno=%d\n", what, errno);
	exit(1);
}

static void check(int ok, const char *text)
{
	if (ok) {
		printf("ok    %s\n", text);
		return;
	}
	printf("FAIL  %s\n", text);
	failed++;
}

static void kernel_kind(char *buf, size_t len)
{
	FILE *fp;
	char line[4096];
	const char *p;
	size_t n = 0;

	fp = fopen("/proc/cmdline", "r");
	if (!fp)
		die("open cmdline");
	if (!fgets(line, sizeof(line), fp))
		die("read cmdline");
	fclose(fp);
	p = strstr(line, "shrink.kernel=");
	if (!p)
		die("cmdline has no shrink.kernel");
	p += strlen("shrink.kernel=");
	while (p[n] && p[n] != ' ' && p[n] != '\n' && n + 1 < len) {
		buf[n] = p[n];
		n++;
	}
	buf[n] = '\0';
	if (strcmp(buf, "old") != 0 && strcmp(buf, "new") != 0)
		die("shrink.kernel is neither old nor new");
}

static void dev_info(int fd, uint64_t *total, uint64_t *used)
{
	struct btrfs_ioctl_dev_info_args *args;

	args = calloc(1, sizeof(*args));
	if (!args)
		die("calloc dev info");
	args->devid = 1;
	if (ioctl(fd, BTRFS_IOC_DEV_INFO, args) < 0)
		die("BTRFS_IOC_DEV_INFO");
	*total = args->total_bytes;
	*used = args->bytes_used;
	free(args);
}

static void data_info(int fd, uint64_t *total, uint64_t *used)
{
	struct btrfs_ioctl_space_args probe;
	struct {
		__u64 space_slots;
		__u64 total_spaces;
		struct btrfs_ioctl_space_info spaces[SLOTS];
	} *args;
	__u64 i;

	memset(&probe, 0, sizeof(probe));
	if (ioctl(fd, BTRFS_IOC_SPACE_INFO, &probe) < 0)
		die("BTRFS_IOC_SPACE_INFO count");
	if (probe.total_spaces == 0 || probe.total_spaces > SLOTS)
		die("space info slot count");
	args = calloc(1, sizeof(*args));
	if (!args)
		die("calloc space info");
	args->space_slots = probe.total_spaces;
	if (ioctl(fd, BTRFS_IOC_SPACE_INFO, args) < 0)
		die("BTRFS_IOC_SPACE_INFO");
	*total = 0;
	*used = 0;
	for (i = 0; i < args->total_spaces && i < SLOTS; i++) {
		__u64 flags = args->spaces[i].flags;

		if ((flags & BTRFS_BLOCK_GROUP_TYPE_MASK) == BTRFS_BLOCK_GROUP_DATA) {
			*total += args->spaces[i].total_bytes;
			*used += args->spaces[i].used_bytes;
		}
	}
	free(args);
}

/* Grow the file by want bytes, halving the request when the filesystem
 * returns ENOSPC, until one page no longer fits.
 */
static int extend(int fd, uint64_t want)
{
	while (want >= PAGE) {
		off_t end = lseek(fd, 0, SEEK_END);

		if (end < 0)
			die("lseek");
		if (fallocate(fd, 0, end, (off_t)want) == 0)
			return 0;
		if (errno != ENOSPC)
			die("fallocate");
		want /= 2;
		want &= ~(PAGE - 1);
	}
	return -ENOSPC;
}

/* An empty metadata chunk gives relocation room to update trees, so the
 * failing allocation is the data chunk the test cares about.
 */
static void meta_info(int fd, uint64_t *total, uint64_t *used)
{
	struct btrfs_ioctl_space_args probe;
	struct {
		__u64 space_slots;
		__u64 total_spaces;
		struct btrfs_ioctl_space_info spaces[SLOTS];
	} *args;
	__u64 i;

	memset(&probe, 0, sizeof(probe));
	if (ioctl(fd, BTRFS_IOC_SPACE_INFO, &probe) < 0)
		die("BTRFS_IOC_SPACE_INFO count");
	if (probe.total_spaces == 0 || probe.total_spaces > SLOTS)
		die("space info slot count");
	args = calloc(1, sizeof(*args));
	if (!args)
		die("calloc space info");
	args->space_slots = probe.total_spaces;
	if (ioctl(fd, BTRFS_IOC_SPACE_INFO, args) < 0)
		die("BTRFS_IOC_SPACE_INFO");
	*total = 0;
	*used = 0;
	for (i = 0; i < args->total_spaces && i < SLOTS; i++) {
		__u64 flags = args->spaces[i].flags;

		if ((flags & BTRFS_BLOCK_GROUP_TYPE_MASK) ==
		    BTRFS_BLOCK_GROUP_METADATA) {
			*total += args->spaces[i].total_bytes;
			*used += args->spaces[i].used_bytes;
		}
	}
	free(args);
}

static void reserve_metadata(int dirfd, const char *mount)
{
	char dir[64], file[80];
	uint64_t before, used, now;
	int i, fd;

	meta_info(dirfd, &before, &used);
	snprintf(dir, sizeof(dir), "%s/inodes", mount);
	if (mkdir(dir, 0755) < 0 && errno != EEXIST)
		die("mkdir inodes");
	for (i = 0; i < 80000; i++) {
		snprintf(file, sizeof(file), "%s/inodes/%d", mount, i);
		fd = open(file, O_CREAT | O_WRONLY, 0644);
		if (fd < 0)
			die("create inode");
		close(fd);
		if ((i % 1000) != 999)
			continue;
		sync();
		meta_info(dirfd, &now, &used);
		printf("btrfs-shrink: metadata files=%d meta_total=%" PRIu64
		       " meta_used=%" PRIu64 "\n",
		       i + 1, now, used);
		if (now > before)
			return;
	}
	die("metadata chunk was not allocated");
}

int main(int argc, char **argv)
{
	char kind[16];
	int dir, fill, probe;
	int step;
	uint64_t prev_total = 0, chunk = 0;
	uint64_t data_total = 0, data_used = 0, dev_total = 0, dev_used = 0;
	uint64_t unallocated, free_bytes, size_before, size_after;
	uint64_t data_total_after, data_used_after, write_bytes = 0, request = PROBE_BYTES;
	int shrink_errno = 0, write_errno = 0, fsync_errno = 0;
	struct btrfs_ioctl_vol_args *vol;
	ssize_t wrote;
	int ready = 0;

	if (argc != 4) {
		printf("DIE usage: shrink MOUNT FILL PROBE\n");
		return 1;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	kernel_kind(kind, sizeof(kind));
	printf("btrfs-shrink: kernel=%s\n", kind);

	dir = open(argv[1], O_RDONLY | O_DIRECTORY);
	if (dir < 0)
		die("open mount");
	fill = open(argv[2], O_CREAT | O_RDWR, 0644);
	if (fill < 0)
		die("open fill");
	/* Create the probe file before the shrink. Afterwards a new inode can
	 * fail with ENOSPC even though the write itself is what the test checks.
	 */
	probe = open(argv[3], O_CREAT | O_RDWR | O_TRUNC, 0644);
	if (probe < 0)
		die("open probe");

	for (step = 0; step < 400; step++) {
		uint64_t want;

		/* used_bytes lags the fallocate until the transaction commits. */
		sync();
		data_info(dir, &data_total, &data_used);
		dev_info(dir, &dev_total, &dev_used);
		if (prev_total && data_total > prev_total &&
		    data_total - prev_total > chunk)
			chunk = data_total - prev_total;
		prev_total = data_total;
		unallocated = dev_total > dev_used ? dev_total - dev_used : 0;
		free_bytes = data_total > data_used ? data_total - data_used : 0;
		printf("btrfs-shrink: step=%d data_total=%" PRIu64
		       " data_used=%" PRIu64 " dev_total=%" PRIu64
		       " dev_used=%" PRIu64 " unallocated=%" PRIu64
		       " chunk=%" PRIu64 " data_free=%" PRIu64 "\n",
		       step, data_total, data_used, dev_total, dev_used,
		       unallocated, chunk, free_bytes);
		/* Every fallocate is larger than 8 MiB, so a new data chunk stays
		 * in the large size class and later fallocates can fill it.
		 * Stop once those chunks are full while the device can still
		 * hold another one: the next fallocate would allocate it.
		 */
		if (data_total > SHRINK_TARGET && chunk > 0 &&
		    unallocated > chunk && free_bytes < PROBE_BYTES) {
			ready = 1;
			break;
		}
		want = FILL_BYTES;
		if (want < PAGE || extend(fill, want) != 0) {
			printf("btrfs-shrink: fallocate stopped at step %d\n", step);
			break;
		}
	}
	if (!ready) {
		printf("DIE preconditions data_total=%" PRIu64 " data_used=%" PRIu64
		       " unallocated=%" PRIu64 " chunk=%" PRIu64 "\n",
		       data_total, data_used, unallocated, chunk);
		return 1;
	}

	reserve_metadata(dir, argv[1]);
	sync();
	dev_info(dir, &size_before, &dev_used);
	data_info(dir, &data_total, &data_used);
	unallocated = size_before > dev_used ? size_before - dev_used : 0;
	free_bytes = data_total > data_used ? data_total - data_used : 0;
	printf("btrfs-shrink: before resize data_total=%" PRIu64
	       " data_free=%" PRIu64 " unallocated=%" PRIu64 "\n",
	       data_total, free_bytes, unallocated);
	printf("btrfs-shrink: resizing to %" PRIu64 "\n",
	       (uint64_t)SHRINK_TARGET);
	fflush(stdout);
	vol = calloc(1, sizeof(*vol));
	if (!vol)
		die("calloc resize");
	snprintf(vol->name, sizeof(vol->name), "%" PRIu64,
		 (uint64_t)SHRINK_TARGET);
	if (ioctl(dir, BTRFS_IOC_RESIZE, vol) < 0)
		shrink_errno = errno;
	free(vol);
	printf("btrfs-shrink: shrink returned errno=%d\n", shrink_errno);

	dev_info(dir, &size_after, &dev_used);
	data_info(dir, &data_total, &data_used);
	unallocated = size_after > dev_used ? size_after - dev_used : 0;
	free_bytes = data_total > data_used ? data_total - data_used : 0;
	printf("btrfs-shrink: after undo unallocated=%" PRIu64
	       " data_total=%" PRIu64 " data_used=%" PRIu64
	       " size_before=%" PRIu64 " size_after=%" PRIu64 "\n",
	       unallocated, data_total, data_used, size_before, size_after);

	close(fill);

	memset(io_buf, 'A', sizeof(io_buf));
	printf("btrfs-shrink: writing %" PRIu64 " data_free=%" PRIu64 "\n",
	       request, free_bytes);
	while (write_bytes < request) {
		size_t chunkn = request - write_bytes;

		if (chunkn > sizeof(io_buf))
			chunkn = sizeof(io_buf);
		wrote = write(probe, io_buf, chunkn);
		if (wrote < 0) {
			write_errno = errno;
			break;
		}
		if (wrote == 0)
			break;
		write_bytes += (uint64_t)wrote;
	}
	if (write_bytes > 0 && fsync(probe) < 0)
		fsync_errno = errno;
	close(probe);
	data_info(dir, &data_total_after, &data_used_after);
	close(dir);

	printf("RESULT kernel=%s shrink_errno=%d size_before=%" PRIu64
	       " size_after=%" PRIu64 " unallocated=%" PRIu64
	       " data_total=%" PRIu64 " data_used=%" PRIu64
	       " data_free=%" PRIu64 " chunk=%" PRIu64
	       " request=%" PRIu64 " write_errno=%d write_bytes=%" PRIu64
	       " data_total_after=%" PRIu64 " fsync_errno=%d\n",
	       kind, shrink_errno, size_before, size_after, unallocated,
	       data_total, data_used, free_bytes, chunk, request, write_errno,
	       write_bytes, data_total_after, fsync_errno);

	check(shrink_errno == ENOSPC, "shrink failed with ENOSPC");
	check(size_before == size_after && size_before > SHRINK_TARGET,
	      "device size was restored above 256 MiB");
	check(data_total > SHRINK_TARGET, "data chunks pass 256 MiB");
	check(chunk > 0 && unallocated > chunk,
	      "unallocated space covers one more data chunk");
	check(request > free_bytes, "the write is larger than the free data");
	if (strcmp(kind, "old") == 0) {
		check(write_errno == ENOSPC && write_bytes < request &&
		      fsync_errno == 0 && data_total_after == data_total,
		      "the following write fails with ENOSPC");
	} else {
		check(write_errno == 0 && write_bytes == request &&
		      fsync_errno == 0 && data_total_after > data_total,
		      "the following write allocates a data chunk");
	}
	return failed ? 1 : 0;
}
