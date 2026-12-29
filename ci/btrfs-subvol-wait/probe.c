#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/btrfs.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/*
 * Label stored by FS_IOC_SETFSLABEL. The host checks the same bytes.
 * A buffer of FSLABEL_MAX is filled with 'X' before FS_IOC_GETFSLABEL.
 * Byte 5 is the terminator. Byte 6 is the first byte the ioctl must
 * leave alone.
 */
#define LABEL "rg121"
#define LABEL_LEN 5
#define MISSING_ID 999999ULL
/* One jiffy of schedule_timeout(HZ) is one second. 100 ms is below that. */
#define WAIT_MIN_USEC 100000LL

static int failed;

static void die(const char *what)
{
	printf("DIE %s errno=%d\n", what, errno);
	fflush(stdout);
	exit(1);
}

static void check(const char *text, int ok)
{
	if (ok)
		printf("ok    %s\n", text);
	else {
		printf("FAIL  %s\n", text);
		failed++;
	}
}

static void wait_dev(void)
{
	int i;

	for (i = 0; i < 100; i++) {
		if (access("/dev/vda", F_OK) == 0)
			return;
		usleep(100000);
	}
	die("no /dev/vda");
}

static void subvol_create(int rootfd, const char *name)
{
	struct btrfs_ioctl_vol_args args;

	memset(&args, 0, sizeof(args));
	snprintf(args.name, sizeof(args.name), "%s", name);
	if (ioctl(rootfd, BTRFS_IOC_SUBVOL_CREATE, &args) < 0)
		die("subvol create");
}

static void subvol_destroy(int rootfd, const char *name)
{
	struct btrfs_ioctl_vol_args args;

	memset(&args, 0, sizeof(args));
	snprintf(args.name, sizeof(args.name), "%s", name);
	if (ioctl(rootfd, BTRFS_IOC_SNAP_DESTROY, &args) < 0)
		die("subvol destroy");
}

static unsigned long long subvol_id(const char *path)
{
	struct btrfs_ioctl_get_subvol_info_args info;
	int fd;

	fd = open(path, O_RDONLY | O_DIRECTORY);
	if (fd < 0)
		die("open subvol");
	memset(&info, 0, sizeof(info));
	if (ioctl(fd, BTRFS_IOC_GET_SUBVOL_INFO, &info) < 0)
		die("subvol info");
	close(fd);
	return info.treeid;
}

static unsigned int dead_count(int rootfd)
{
	struct btrfs_ioctl_subvol_wait args;

	memset(&args, 0, sizeof(args));
	args.mode = BTRFS_SUBVOL_SYNC_COUNT;
	if (ioctl(rootfd, BTRFS_IOC_SUBVOL_SYNC_WAIT, &args) < 0)
		die("subvol sync count");
	return args.count;
}

static long long usec_since(const struct timespec *start)
{
	struct timespec now;
	long long sec;
	long long nsec;

	if (clock_gettime(CLOCK_MONOTONIC, &now) < 0)
		die("clock");
	sec = (long long)now.tv_sec - (long long)start->tv_sec;
	nsec = (long long)now.tv_nsec - (long long)start->tv_nsec;
	if (nsec < 0) {
		sec--;
		nsec += 1000000000LL;
	}
	return sec * 1000000LL + nsec / 1000;
}

static void hex_bytes(const unsigned char *in, size_t n, char *out)
{
	static const char *digits = "0123456789abcdef";
	size_t i;

	for (i = 0; i < n; i++) {
		out[i * 2] = digits[in[i] >> 4];
		out[i * 2 + 1] = digits[in[i] & 0xf];
	}
	out[n * 2] = 0;
}

static void label_check(int rootfd)
{
	char setlab[FSLABEL_MAX];
	unsigned char got[FSLABEL_MAX];
	char hex[17];
	int ret;
	int err;

	memset(setlab, 0, sizeof(setlab));
	memcpy(setlab, LABEL, LABEL_LEN);
	ret = ioctl(rootfd, FS_IOC_SETFSLABEL, setlab);
	err = ret < 0 ? errno : 0;
	printf("btrfs-subvol-wait: label-set ret=%d errno=%d\n", ret, err);
	check("SETFSLABEL returns 0", ret == 0);

	memset(got, 'X', sizeof(got));
	ret = ioctl(rootfd, FS_IOC_GETFSLABEL, got);
	err = ret < 0 ? errno : 0;
	hex_bytes(got, 8, hex);
	printf("btrfs-subvol-wait: label ret=%d errno=%d term=%u next=%u hex=%s\n",
	       ret, err, got[LABEL_LEN], got[LABEL_LEN + 1], hex);
	check("GETFSLABEL returns 0", ret == 0);
	check("label text is rg121", memcmp(got, LABEL, LABEL_LEN) == 0);
}

static int wait_one(int rootfd, unsigned long long id, int *ret, int *err,
		    long long *usec, unsigned long long *copied)
{
	struct btrfs_ioctl_subvol_wait args;
	struct timespec start;

	memset(&args, 0, sizeof(args));
	args.mode = BTRFS_SUBVOL_SYNC_WAIT_FOR_ONE;
	args.subvolid = id;
	if (clock_gettime(CLOCK_MONOTONIC, &start) < 0)
		die("clock");
	*ret = ioctl(rootfd, BTRFS_IOC_SUBVOL_SYNC_WAIT, &args);
	*err = *ret < 0 ? errno : 0;
	*usec = usec_since(&start);
	*copied = args.subvolid;
	return 0;
}

static void wait_check(int rootfd)
{
	unsigned int before = 0;
	unsigned int after = 0;
	unsigned long long id = 0;
	unsigned long long copied = 0;
	long long usec = 0;
	int ret = -1;
	int err = 0;
	int attempt = 0;
	int saw = 0;
	char name[16];
	char path[64];

	for (attempt = 1; attempt <= 8; attempt++) {
		snprintf(name, sizeof(name), "s%d", attempt);
		snprintf(path, sizeof(path), "/mnt/%s", name);
		before = dead_count(rootfd);
		subvol_create(rootfd, name);
		id = subvol_id(path);
		subvol_destroy(rootfd, name);
		after = dead_count(rootfd);
		wait_one(rootfd, id, &ret, &err, &usec, &copied);
		/* The cleaner has to have been queued, and the ioctl has to
		 * have slept in schedule_timeout. A missing root on the first
		 * look returns at once on both kernels and is not this test.
		 */
		if (after > before && usec >= WAIT_MIN_USEC &&
		    (ret == 0 || (ret < 0 && err == ENOENT))) {
			saw = 1;
			break;
		}
	}
	printf("btrfs-subvol-wait: wait id=%llu queued_before=%u queued_after=%u attempts=%d ret=%d errno=%d copied=%llu usec=%lld\n",
	       id, before, after, attempt, ret, err, copied, usec);
	check("wait saw a queued subvolume", saw);
	check("wait returns 0 or ENOENT", ret == 0 || (ret < 0 && err == ENOENT));
	if (saw && ret == 0)
		check("wait copied the id back", copied == id);
}

static void missing_check(int rootfd)
{
	struct btrfs_ioctl_subvol_wait args;
	struct timespec start;
	long long usec;
	int ret;
	int err;

	memset(&args, 0, sizeof(args));
	args.mode = BTRFS_SUBVOL_SYNC_WAIT_FOR_ONE;
	args.subvolid = MISSING_ID;
	if (clock_gettime(CLOCK_MONOTONIC, &start) < 0)
		die("clock");
	ret = ioctl(rootfd, BTRFS_IOC_SUBVOL_SYNC_WAIT, &args);
	err = ret < 0 ? errno : 0;
	usec = usec_since(&start);
	printf("btrfs-subvol-wait: missing id=%llu ret=%d errno=%d usec=%lld\n",
	       (unsigned long long)MISSING_ID, ret, err, usec);
	check("an id that never existed returns ENOENT",
	      ret < 0 && err == ENOENT);
}

int main(void)
{
	int rootfd;

	mkdir("/mnt", 0755);
	wait_dev();
	if (mount("/dev/vda", "/mnt", "btrfs", 0, NULL) < 0)
		die("mount");
	rootfd = open("/mnt", O_RDONLY | O_DIRECTORY);
	if (rootfd < 0)
		die("open mount");
	label_check(rootfd);
	wait_check(rootfd);
	missing_check(rootfd);
	close(rootfd);
	printf("btrfs-subvol-wait: probe %d checks failed\n", failed);
	fflush(stdout);
	return 0;
}
