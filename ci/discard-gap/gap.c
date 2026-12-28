#define _GNU_SOURCE
/*
 * Clone one merged discard, whose two ranges have a gap, across a
 * dm-multipath table reload onto virtio-blk.
 *
 * The first table points at nvme, which takes many discard ranges. The
 * queue is switched to the none scheduler and suspended. /proc/discard-gap
 * then submits both bios under one plug, so they merge before the elevator
 * sees them. BLKDISCARD cannot do that: it holds the inode lock until the
 * discard returns, and the second ioctl never starts. The second table
 * points at virtio-blk, which takes one range. Resume clones the queued
 * request onto virtio-blk.
 *
 * The bytes under test are written to virtio-blk before the discard. The
 * lines that begin with discard-gap: are the measurement.
 */
#include <errno.h>
#include <fcntl.h>
#include <linux/dm-ioctl.h>
#include <linux/fs.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

enum {
	RANGE = 65536,
	REGIONS = 3,
	TOTAL = RANGE * REGIONS,
	TABLE_SECTORS = 16384,
	PATTERN = 0x5a
};

_Static_assert(sizeof(struct dm_ioctl) == 312, "dm ioctl size");
_Static_assert(sizeof(struct dm_target_spec) == 40, "dm target spec size");

static int checks;

static void fail(const char *msg)
{
	printf("FAIL  %s\n", msg);
	fflush(stdout);
	checks++;
}

static int read_int(const char *path, int *out)
{
	FILE *f = fopen(path, "r");
	int n;

	if (!f)
		return -1;
	n = fscanf(f, "%d", out);
	fclose(f);
	return n == 1 ? 0 : -1;
}

static int read_dev(const char *disk, unsigned int *maj, unsigned int *min)
{
	char path[128];
	FILE *f;
	int n;

	snprintf(path, sizeof(path), "/sys/block/%s/dev", disk);
	f = fopen(path, "r");
	if (!f)
		return -1;
	n = fscanf(f, "%u:%u", maj, min);
	fclose(f);
	return n == 2 ? 0 : -1;
}

/*
 * stat's inflight field counts a request from the moment it is built.
 * The inflight attribute counts only a request the driver has started,
 * which stays 0 while the dm queue is quiesced.
 * Discard merges rise by one when the second bio joins the first request.
 */
static int stat_field(const char *disk, int index)
{
	char path[128];
	FILE *f;
	unsigned long field[17];
	int i;

	snprintf(path, sizeof(path), "/sys/block/%s/stat", disk);
	f = fopen(path, "r");
	if (!f)
		return -1;
	for (i = 0; i < 17; i++) {
		if (fscanf(f, "%lu", &field[i]) != 1) {
			fclose(f);
			return -1;
		}
	}
	fclose(f);
	return (int)field[index];
}

static int since(const struct timespec *start)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return (int)(now.tv_sec - start->tv_sec);
}

static int dm_open(void)
{
	FILE *misc;
	int minor = -1;
	int fd;

	misc = fopen("/proc/misc", "r");
	if (!misc) {
		fail("open /proc/misc");
		return -1;
	}
	for (;;) {
		char name[64];
		int got;

		got = fscanf(misc, "%d %63s", &minor, name);
		if (got != 2)
			break;
		if (strcmp(name, "device-mapper") == 0) {
			fclose(misc);
			if (mkdir("/dev/mapper", 0755) != 0 && errno != EEXIST) {
				fail("mkdir /dev/mapper");
				return -1;
			}
			if (mknod("/dev/mapper/control", S_IFCHR | 0600,
				  makedev(10, minor)) != 0 && errno != EEXIST) {
				fail("mknod control");
				return -1;
			}
			fd = open("/dev/mapper/control", O_RDWR);
			if (fd < 0)
				fail("open control");
			return fd;
		}
	}
	fclose(misc);
	fail("device-mapper misc node");
	return -1;
}

static void dm_reset(struct dm_ioctl *ctl, const char *name)
{
	memset(ctl, 0, sizeof(*ctl));
	ctl->version[0] = 4;
	ctl->version[1] = 48;
	ctl->version[2] = 0;
	ctl->data_size = sizeof(*ctl);
	if (name)
		snprintf(ctl->name, sizeof(ctl->name), "%s", name);
}

static int dm_do(int fd, unsigned long cmd, struct dm_ioctl *ctl, const char *what)
{
	if (ioctl(fd, cmd, ctl) == 0)
		return 0;
	printf("FAIL  %s errno %d (%s) kernel %u.%u.%u\n", what, errno,
	       strerror(errno), ctl->version[0], ctl->version[1], ctl->version[2]);
	fflush(stdout);
	checks++;
	return -1;
}

static int dm_simple(int fd, unsigned long cmd, uint32_t flags, const char *what)
{
	struct dm_ioctl ctl;

	dm_reset(&ctl, "gap");
	ctl.flags = flags;
	return dm_do(fd, cmd, &ctl, what);
}

static int dm_load(int fd, unsigned int maj, unsigned int min)
{
	unsigned char buf[1024];
	struct dm_ioctl *ctl = (struct dm_ioctl *)buf;
	struct dm_target_spec *spec;
	char *params;
	uint32_t start;

	memset(buf, 0, sizeof(buf));
	ctl->version[0] = 4;
	ctl->version[1] = 48;
	ctl->version[2] = 0;
	snprintf(ctl->name, sizeof(ctl->name), "gap");
	ctl->target_count = 1;
	start = (uint32_t)sizeof(*ctl);
	start = (start + 7u) & ~7u;
	ctl->data_start = start;
	spec = (struct dm_target_spec *)(buf + start);
	spec->sector_start = 0;
	spec->length = TABLE_SECTORS;
	spec->next = 0;
	snprintf(spec->target_type, sizeof(spec->target_type), "multipath");
	params = (char *)(spec + 1);
	snprintf(params, sizeof(buf) - (size_t)(params - (char *)buf),
		 "0 0 1 1 round-robin 0 1 0 %u:%u", maj, min);
	ctl->data_size = (uint32_t)((params + strlen(params) + 1) - (char *)buf);
	return dm_do(fd, DM_TABLE_LOAD, ctl, "DM_TABLE_LOAD");
}

static int find_gap(char *disk, size_t len)
{
	int i;

	for (i = 0; i < 8; i++) {
		char path[128];
		char name[64];
		FILE *f;

		snprintf(path, sizeof(path), "/sys/block/dm-%d/dm/name", i);
		f = fopen(path, "r");
		if (!f)
			continue;
		if (fgets(name, sizeof(name), f) && strcmp(name, "gap\n") == 0) {
			fclose(f);
			snprintf(disk, len, "dm-%d", i);
			return 0;
		}
		fclose(f);
	}
	return -1;
}

static int wait_disk(char *disk, size_t len)
{
	struct timespec start;

	clock_gettime(CLOCK_MONOTONIC, &start);
	for (;;) {
		char path[128];

		if (find_gap(disk, len) == 0) {
			snprintf(path, sizeof(path), "/dev/%s", disk);
			if (access(path, F_OK) == 0)
				return 0;
		}
		if (since(&start) > 10)
			return -1;
		nanosleep(&(struct timespec){.tv_nsec = 50000000}, NULL);
	}
}

static int io_all(int fd, void *buf, size_t len, off_t off, int writing)
{
	size_t done = 0;

	while (done < len) {
		ssize_t n;
		size_t chunk = len - done;

		if (chunk > RANGE)
			chunk = RANGE;
		if (writing)
			n = pwrite(fd, (unsigned char *)buf + done, chunk, off + (off_t)done);
		else
			n = pread(fd, (unsigned char *)buf + done, chunk, off + (off_t)done);
		if (n < 0)
			return -1;
		if (n == 0)
			return -1;
		done += (size_t)n;
	}
	return 0;
}

static void count_bytes(const unsigned char *p, size_t n, int *n5a, int *n00, int *nother)
{
	size_t i;

	*n5a = 0;
	*n00 = 0;
	*nother = 0;
	for (i = 0; i < n; i++) {
		if (p[i] == PATTERN)
			(*n5a)++;
		else if (p[i] == 0)
			(*n00)++;
		else
			(*nother)++;
	}
}

static int write_text(const char *path, const char *text)
{
	int fd;
	size_t len = strlen(text);
	ssize_t n;

	fd = open(path, O_WRONLY);
	if (fd < 0)
		return -1;
	n = write(fd, text, len);
	close(fd);
	return n == (ssize_t)len ? 0 : -1;
}

static void read_text(const char *path, char *buf, size_t len)
{
	int fd;
	ssize_t n;

	buf[0] = '\0';
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return;
	n = read(fd, buf, len - 1);
	close(fd);
	if (n < 0)
		n = 0;
	buf[n] = '\0';
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == ' ')) {
		buf[n - 1] = '\0';
		n--;
	}
}

static int segments(const char *disk)
{
	char path[160];
	int value = -1;

	snprintf(path, sizeof(path), "/sys/block/%s/queue/max_discard_segments", disk);
	if (read_int(path, &value) != 0)
		return -1;
	return value;
}

static int submit_gap(unsigned int maj, unsigned int min)
{
	char cmd[128];
	int fd;
	int len;

	len = snprintf(cmd, sizeof(cmd), "%u:%u 0 %d %d %d\n", maj, min,
		       RANGE, 2 * RANGE, RANGE);
	fd = open("/proc/discard-gap", O_WRONLY);
	if (fd < 0) {
		fail("open /proc/discard-gap");
		return -1;
	}
	if (write(fd, cmd, (size_t)len) != len) {
		printf("FAIL  submit discard errno %d\n", errno);
		fflush(stdout);
		checks++;
		close(fd);
		return -1;
	}
	close(fd);
	return 0;
}

static int reap_gap(int *errno_a, int *errno_b)
{
	FILE *f;
	int n;

	f = fopen("/proc/discard-gap", "r");
	if (!f) {
		printf("FAIL  read /proc/discard-gap errno %d\n", errno);
		fflush(stdout);
		checks++;
		return -1;
	}
	n = fscanf(f, "errno_a=%d errno_b=%d", errno_a, errno_b);
	fclose(f);
	if (n != 2) {
		fail("discard result");
		return -1;
	}
	return 0;
}

int main(void)
{
	int control;
	int dmfd = -1;
	int vda = -1;
	unsigned int nvme_maj = 0;
	unsigned int nvme_min = 0;
	unsigned int vda_maj = 0;
	unsigned int vda_min = 0;
	unsigned int dm_maj = 0;
	unsigned int dm_min = 0;
	char disk[32] = "";
	char devnode[64];
	unsigned char *buf = NULL;
	unsigned char *pattern = NULL;
	int i;
	int live = -1;
	int merges = -1;
	int merged = 0;
	int submitted = 0;
	int vda_seg;
	int nvme_seg;
	int dm_before = -1;
	int dm_after = -1;
	int pre_5a = 0;
	int pre_00 = 0;
	int pre_other = 0;
	int errno_a = -1;
	int errno_b = -1;
	int count5a[3];
	int count00[3];
	int count_other[3];
	char prefix[17];

	setvbuf(stdout, NULL, _IOLBF, 0);

	if (access("/proc/discard-gap", F_OK) != 0)
		fail("discard-gap submitter is missing");
	if (read_dev("nvme0n1", &nvme_maj, &nvme_min) != 0)
		fail("nvme0n1 dev");
	if (read_dev("vda", &vda_maj, &vda_min) != 0)
		fail("vda dev");
	vda_seg = segments("vda");
	nvme_seg = segments("nvme0n1");
	printf("discard-gap: vda_segments=%d nvme_segments=%d\n", vda_seg, nvme_seg);
	if (vda_seg != 1)
		fail("vda is not a single-range discard queue");
	if (nvme_seg <= 1)
		fail("nvme does not merge a gapped discard");

	if (posix_memalign((void **)&buf, 4096, TOTAL) != 0)
		fail("buffer");
	if (posix_memalign((void **)&pattern, 4096, RANGE) != 0)
		fail("pattern");
	if (checks)
		goto out;
	memset(pattern, PATTERN, RANGE);

	vda = open("/dev/vda", O_RDWR | O_DIRECT);
	if (vda < 0) {
		fail("open vda");
		goto out;
	}
	for (i = 0; i < REGIONS; i++) {
		if (io_all(vda, pattern, RANGE, (off_t)i * RANGE, 1) != 0) {
			fail("write pattern");
			goto out;
		}
	}
	if (ioctl(vda, BLKFLSBUF) != 0)
		fail("flush vda");
	if (io_all(vda, buf, TOTAL, 0, 0) != 0) {
		fail("read pattern back");
		goto out;
	}
	count_bytes(buf, TOTAL, &pre_5a, &pre_00, &pre_other);
	printf("discard-gap: pre_5a=%d pre_00=%d pre_other=%d\n", pre_5a, pre_00, pre_other);
	if (pre_5a != TOTAL)
		fail("pattern did not stick");

	control = dm_open();
	if (control < 0)
		goto out;
	if (dm_simple(control, DM_DEV_CREATE, 0, "DM_DEV_CREATE") != 0)
		goto out;
	if (dm_load(control, nvme_maj, nvme_min) != 0)
		goto out;
	if (dm_simple(control, DM_DEV_SUSPEND, 0, "DM_DEV_RESUME first") != 0)
		goto out;
	if (wait_disk(disk, sizeof(disk)) != 0) {
		fail("dm device node");
		goto out;
	}
	dm_before = segments(disk);
	printf("discard-gap: dm=%s dm_segments_before=%d\n", disk, dm_before);
	if (dm_before <= 1)
		fail("dm queue cannot merge a gapped discard");
	snprintf(devnode, sizeof(devnode), "/sys/block/%s/mq", disk);
	if (access(devnode, F_OK) != 0)
		fail("dm queue is not request based");
	snprintf(devnode, sizeof(devnode), "/sys/block/%s/queue/scheduler", disk);
	if (write_text(devnode, "none") != 0)
		fail("set scheduler none");
	{
		char sched[128];

		read_text(devnode, sched, sizeof(sched));
		printf("discard-gap: scheduler=%s\n", sched);
		if (!strstr(sched, "[none]"))
			fail("scheduler is not none");
	}
	if (read_dev(disk, &dm_maj, &dm_min) != 0)
		fail("dm dev");
	snprintf(devnode, sizeof(devnode), "/dev/%s", disk);
	dmfd = open(devnode, O_RDWR);
	if (dmfd < 0)
		fail("open dm");
	if (checks)
		goto out;

	if (dm_simple(control, DM_DEV_SUSPEND, DM_SUSPEND_FLAG, "DM_DEV_SUSPEND") != 0)
		goto out;
	if (submit_gap(dm_maj, dm_min) == 0)
		submitted = 1;
	live = stat_field(disk, 8);
	merges = stat_field(disk, 12);
	merged = submitted && live == 1 && merges >= 1;
	printf("discard-gap: merged=%d inflight=%d discard_merges=%d\n",
	       merged, live, merges);
	if (!merged)
		fail("the two discards did not stay queued as one request");

	dm_load(control, vda_maj, vda_min);
	if (dm_simple(control, DM_DEV_SUSPEND, 0, "DM_DEV_RESUME second") != 0)
		fail("resume after reload");
	dm_after = segments(disk);
	printf("discard-gap: dm_segments_after=%d\n", dm_after);

	if (submitted && reap_gap(&errno_a, &errno_b) != 0)
		fail("discard did not finish after resume");
	printf("discard-gap: discard_errno_a=%d discard_errno_b=%d\n", errno_a, errno_b);

	if (ioctl(vda, BLKFLSBUF) != 0)
		fail("flush vda after discard");
	memset(buf, 0, TOTAL);
	if (io_all(vda, buf, TOTAL, 0, 0) != 0)
		fail("read vda after discard");
	for (i = 0; i < REGIONS; i++)
		count_bytes(buf + (size_t)i * RANGE, RANGE, &count5a[i], &count00[i], &count_other[i]);
	for (i = 0; i < 8; i++)
		snprintf(prefix + (size_t)i * 2, 3, "%02x", buf[RANGE + i]);
	printf("discard-gap: range_a_5a=%d range_a_00=%d gap_5a=%d gap_00=%d range_b_5a=%d range_b_00=%d\n",
	       count5a[0], count00[0], count5a[1], count00[1], count5a[2], count00[2]);
	printf("discard-gap: range_a_other=%d gap_other=%d range_b_other=%d\n",
	       count_other[0], count_other[1], count_other[2]);
	printf("discard-gap: gap_prefix=%s\n", prefix);

out:
	printf("discard-gap: %d checks failed\n", checks);
	return checks ? 1 : 0;
}
