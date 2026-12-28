#define _GNU_SOURCE
/*
 * Clone one merged discard, whose two ranges have a gap, across a
 * dm-multipath table reload onto virtio-blk.
 *
 * The first table points at nvme, which takes many discard ranges, so the
 * two bios merge. Suspend leaves that request on the dm queue. The second
 * table points at virtio-blk, which takes one range. Resume clones the
 * request onto virtio-blk.
 *
 * The bytes under test are written to virtio-blk before the discard. The
 * lines that begin with discard-gap: are the measurement.
 */
#include <errno.h>
#include <fcntl.h>
#include <linux/dm-ioctl.h>
#include <linux/fs.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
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

static int task_state(pid_t pid, char *state)
{
	char path[64];
	char buf[512];
	char *paren;
	FILE *f;

	snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
	f = fopen(path, "r");
	if (!f)
		return -1;
	if (!fgets(buf, sizeof(buf), f)) {
		fclose(f);
		return -1;
	}
	fclose(f);
	paren = strrchr(buf, ')');
	if (!paren || paren[1] != ' ' || paren[2] == '\0')
		return -1;
	*state = paren[2];
	return 0;
}

static void task_wchan(pid_t pid, char *buf, size_t len)
{
	char path[64];
	FILE *f;

	snprintf(path, sizeof(path), "/proc/%d/wchan", (int)pid);
	f = fopen(path, "r");
	if (!f) {
		snprintf(buf, len, "missing");
		return;
	}
	if (!fgets(buf, len, f))
		snprintf(buf, len, "empty");
	fclose(f);
	buf[strcspn(buf, "\n")] = '\0';
}

static int inflight_of(const char *disk)
{
	char path[128];
	FILE *f;
	int reads = 0;
	int writes = 0;

	snprintf(path, sizeof(path), "/sys/block/%s/inflight", disk);
	f = fopen(path, "r");
	if (!f)
		return -1;
	if (fscanf(f, "%d %d", &reads, &writes) != 2) {
		fclose(f);
		return -1;
	}
	fclose(f);
	return reads + writes;
}

static int since(const struct timespec *start)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return (int)(now.tv_sec - start->tv_sec);
}

static int wait_state(pid_t pid, char want, int seconds)
{
	struct timespec start;

	clock_gettime(CLOCK_MONOTONIC, &start);
	for (;;) {
		char state = '?';

		if (task_state(pid, &state) == 0 && state == want)
			return 0;
		if (since(&start) > seconds)
			return -1;
		nanosleep(&(struct timespec){.tv_nsec = 20000000}, NULL);
	}
}

static int wait_flag(volatile int *flag, int seconds)
{
	struct timespec start;

	clock_gettime(CLOCK_MONOTONIC, &start);
	while (!__atomic_load_n(flag, __ATOMIC_ACQUIRE)) {
		if (since(&start) > seconds)
			return -1;
		nanosleep(&(struct timespec){.tv_nsec = 20000000}, NULL);
	}
	return 0;
}

struct shared {
	int go[2];
	int ready[2];
	int done[2];
	int err[2];
};

static struct shared *mmap_shared(void)
{
	void *p = mmap(NULL, sizeof(struct shared), PROT_READ | PROT_WRITE,
		       MAP_SHARED | MAP_ANONYMOUS, -1, 0);

	if (p == MAP_FAILED)
		return NULL;
	memset(p, 0, sizeof(struct shared));
	return p;
}

static void pin(int cpu)
{
	cpu_set_t set;

	CPU_ZERO(&set);
	CPU_SET(cpu, &set);
	if (sched_setaffinity(0, sizeof(set), &set) != 0)
		fail("sched_setaffinity");
}

static void discard_child(struct shared *sh, int which, int fd)
{
	uint64_t range[2];
	int rc;

	pin(0);
	__atomic_store_n(&sh->ready[which], 1, __ATOMIC_RELEASE);
	while (!__atomic_load_n(&sh->go[which], __ATOMIC_ACQUIRE))
		;
	range[0] = which == 0 ? 0 : (uint64_t)2 * RANGE;
	range[1] = RANGE;
	rc = ioctl(fd, BLKDISCARD, range);
	sh->err[which] = rc == 0 ? 0 : errno;
	__atomic_store_n(&sh->done[which], 1, __ATOMIC_RELEASE);
	_exit(0);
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

static int segments(const char *disk)
{
	char path[160];
	int value = -1;

	snprintf(path, sizeof(path), "/sys/block/%s/queue/max_discard_segments", disk);
	if (read_int(path, &value) != 0)
		return -1;
	return value;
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
	char disk[32] = "";
	char devnode[64];
	unsigned char *buf = NULL;
	unsigned char *pattern = NULL;
	struct shared *sh;
	pid_t pids[2];
	int i;
	int live = -1;
	int merged = 0;
	int vda_seg;
	int nvme_seg;
	int dm_before = -1;
	int dm_after = -1;
	int pre_5a = 0;
	int pre_00 = 0;
	int pre_other = 0;
	int count5a[3];
	int count00[3];
	int count_other[3];
	char prefix[17];

	setvbuf(stdout, NULL, _IOLBF, 0);
	pin(1);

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
	snprintf(devnode, sizeof(devnode), "/dev/%s", disk);

	dmfd = open(devnode, O_RDWR);
	if (dmfd < 0) {
		fail("open dm");
		goto out;
	}
	if (dm_simple(control, DM_DEV_SUSPEND, DM_SUSPEND_FLAG, "DM_DEV_SUSPEND") != 0)
		goto out;

	sh = mmap_shared();
	if (!sh) {
		fail("shared map");
		dm_simple(control, DM_DEV_SUSPEND, 0, "DM_DEV_RESUME after map");
		goto out;
	}
	pids[0] = fork();
	if (pids[0] == 0)
		discard_child(sh, 0, dmfd);
	pids[1] = fork();
	if (pids[1] == 0)
		discard_child(sh, 1, dmfd);
	if (pids[0] < 0 || pids[1] < 0) {
		fail("fork");
		__atomic_store_n(&sh->go[0], 1, __ATOMIC_RELEASE);
		__atomic_store_n(&sh->go[1], 1, __ATOMIC_RELEASE);
		dm_simple(control, DM_DEV_SUSPEND, 0, "DM_DEV_RESUME after fork");
		if (pids[0] > 0)
			waitpid(pids[0], NULL, 0);
		if (pids[1] > 0)
			waitpid(pids[1], NULL, 0);
		goto out;
	}
	if (wait_flag(&sh->ready[0], 5) != 0 || wait_flag(&sh->ready[1], 5) != 0)
		fail("discard task did not get ready");

	__atomic_store_n(&sh->go[0], 1, __ATOMIC_RELEASE);
	if (wait_state(pids[0], 'D', 20) != 0) {
		char state = '?';
		char wchan[128];

		task_state(pids[0], &state);
		task_wchan(pids[0], wchan, sizeof(wchan));
		printf("FAIL  first discard state %c wchan %s done %d\n", state, wchan,
		       __atomic_load_n(&sh->done[0], __ATOMIC_ACQUIRE));
		fflush(stdout);
		checks++;
	}
	live = inflight_of(disk);
	printf("discard-gap: after_first inflight=%d\n", live);

	__atomic_store_n(&sh->go[1], 1, __ATOMIC_RELEASE);
	if (wait_state(pids[1], 'D', 20) != 0) {
		char state = '?';
		char wchan[128];

		task_state(pids[1], &state);
		task_wchan(pids[1], wchan, sizeof(wchan));
		printf("FAIL  second discard state %c wchan %s done %d\n", state, wchan,
		       __atomic_load_n(&sh->done[1], __ATOMIC_ACQUIRE));
		fflush(stdout);
		checks++;
	}
	nanosleep(&(struct timespec){.tv_nsec = 200000000}, NULL);
	live = inflight_of(disk);
	merged = live == 1 &&
		 !__atomic_load_n(&sh->done[0], __ATOMIC_ACQUIRE) &&
		 !__atomic_load_n(&sh->done[1], __ATOMIC_ACQUIRE);
	printf("discard-gap: merged=%d inflight=%d done_a=%d done_b=%d\n", merged, live,
	       __atomic_load_n(&sh->done[0], __ATOMIC_ACQUIRE),
	       __atomic_load_n(&sh->done[1], __ATOMIC_ACQUIRE));
	if (!merged)
		fail("the two discards did not stay queued as one request");

	dm_load(control, vda_maj, vda_min);
	if (dm_simple(control, DM_DEV_SUSPEND, 0, "DM_DEV_RESUME second") != 0)
		fail("resume after reload");
	dm_after = segments(disk);
	printf("discard-gap: dm_segments_after=%d\n", dm_after);

	if (wait_flag(&sh->done[0], 30) != 0 || wait_flag(&sh->done[1], 30) != 0)
		fail("discard did not finish after resume");
	waitpid(pids[0], NULL, 0);
	waitpid(pids[1], NULL, 0);
	printf("discard-gap: discard_errno_a=%d discard_errno_b=%d\n", sh->err[0], sh->err[1]);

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
