#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/btrfs.h>
#include <linux/reboot.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define FILE_BYTES (64 * 1024)

static int failed;

static void poweroff(void)
{
	fflush(stdout);
	syscall(SYS_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
		LINUX_REBOOT_CMD_POWER_OFF, NULL);
	exit(1);
}

static void reset_guest(void)
{
	fflush(stdout);
	syscall(SYS_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
		LINUX_REBOOT_CMD_RESTART, NULL);
	exit(1);
}

static void die(const char *what)
{
	printf("DIE %s errno=%d\n", what, errno);
	poweroff();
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

static void opt(const char *key, char *out, size_t outlen)
{
	static char buf[4096];
	static int loaded;
	char needle[64];
	char *hit;
	char *end;
	size_t nlen;

	out[0] = 0;
	if (!loaded) {
		int fd = open("/proc/cmdline", O_RDONLY);
		int n = 0;

		if (fd >= 0) {
			n = (int)read(fd, buf, sizeof(buf) - 1);
			close(fd);
		}
		if (n < 0)
			n = 0;
		buf[n] = 0;
		loaded = 1;
	}
	snprintf(needle, sizeof(needle), "evict.%s=", key);
	hit = strstr(buf, needle);
	if (!hit)
		return;
	hit += strlen(needle);
	end = strchr(hit, ' ');
	nlen = end ? (size_t)(end - hit) : strlen(hit);
	if (nlen >= outlen)
		nlen = outlen - 1;
	memcpy(out, hit, nlen);
	out[nlen] = 0;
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

static uint64_t subvol_id(const char *path)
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

static uint64_t peek(int rootfd, __u32 mode)
{
	struct btrfs_ioctl_subvol_wait args;

	memset(&args, 0, sizeof(args));
	args.mode = mode;
	if (ioctl(rootfd, BTRFS_IOC_SUBVOL_SYNC_WAIT, &args) < 0)
		die("subvol sync peek");
	return args.subvolid;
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

static int prepare_space(void)
{
	int fd;

	/* A later 64 KiB write must not allocate a chunk. A new chunk
	 * commits the transaction, which would hide a missing log.
	 * The fd stays open so drop_caches cannot evict this inode.
	 */
	fd = open("/mnt/filler", O_RDWR | O_CREAT, 0644);
	if (fd < 0)
		die("filler");
	if (fallocate(fd, 0, 0, 32L * 1024 * 1024) < 0)
		die("fallocate");
	if (fsync(fd) < 0)
		die("filler fsync");
	sync();
	if (ftruncate(fd, 1024 * 1024) < 0)
		die("ftruncate");
	sync();
	return fd;
}

static void phase_cut(int fixed)
{
	int rootfd;
	int hold;
	int child;
	int dirfd;
	int file;
	int drop;
	int filler;
	int fsync_dir;
	int fsync_file;
	uint64_t older;
	uint64_t newer;
	uint64_t first;
	uint64_t last;
	void *buf;
	ssize_t wrote;

	filler = prepare_space();

	rootfd = open("/mnt", O_RDONLY | O_DIRECTORY);
	if (rootfd < 0)
		die("open mount");
	subvol_create(rootfd, "hold");
	if (mkdir("/mnt/hold", 0755) < 0 && errno != EEXIST)
		die("mkdir hold");
	file = open("/mnt/hold/name", O_RDWR | O_CREAT, 0644);
	if (file < 0 || write(file, "x", 1) != 1)
		die("hold file");
	close(file);
	hold = open("/mnt/hold", O_RDONLY | O_DIRECTORY);
	if (hold < 0)
		die("hold dir");
	subvol_destroy(rootfd, "hold");
	child = openat(hold, "name", O_RDONLY);
	printf("LOOKUP openat=%d errno=%d\n", child, child < 0 ? errno : 0);
	/* A deleted subvolume can already fail the lookup for another
	 * reason. Only the fixed kernel has to return ENOENT.
	 */
	if (fixed)
		check("lookup in a deleted subvolume returns ENOENT",
		      child < 0 && errno == ENOENT);
	if (child >= 0)
		close(child);

	subvol_create(rootfd, "older");
	older = subvol_id("/mnt/older");
	subvol_create(rootfd, "newer");
	newer = subvol_id("/mnt/newer");
	subvol_destroy(rootfd, "older");
	subvol_destroy(rootfd, "newer");
	first = peek(rootfd, BTRFS_SUBVOL_SYNC_PEEK_FIRST);
	last = peek(rootfd, BTRFS_SUBVOL_SYNC_PEEK_LAST);
	{
		struct btrfs_ioctl_subvol_wait count;

		memset(&count, 0, sizeof(count));
		count.mode = BTRFS_SUBVOL_SYNC_COUNT;
		if (ioctl(rootfd, BTRFS_IOC_SUBVOL_SYNC_WAIT, &count) < 0)
			die("subvol sync count");
		printf("PEEK older=%llu newer=%llu first=%llu last=%llu count=%u\n",
		       (unsigned long long)older, (unsigned long long)newer,
		       (unsigned long long)first, (unsigned long long)last,
		       count.count);
		check("two deleted subvolumes stay queued", count.count == 2);
	}
	if (fixed)
		check("PEEK_LAST is the newer deleted subvolume",
		      older != newer && last == newer && first == older);
	else
		check("PEEK_LAST is the older deleted subvolume",
		      older != newer && last == older && first == newer);

	close(hold);
	/* The two deletes are back to back. Both stay queued while the
	 * cleaner has not yet run.
	 */

	if (mkdir("/mnt/dir", 0755) < 0)
		die("mkdir dir");
	sync();
	if (posix_memalign(&buf, 4096, FILE_BYTES) != 0)
		die("mem");
	memset(buf, 'E', FILE_BYTES);
	file = open("/mnt/dir/foo", O_RDWR | O_CREAT | O_DIRECT, 0644);
	if (file < 0)
		die("open direct");
	wrote = pwrite(file, buf, FILE_BYTES, 0);
	printf("PWRITE direct=%zd errno=%d\n", wrote, wrote < 0 ? errno : 0);
	if (wrote != FILE_BYTES)
		die("pwrite");
	close(file);
	dirfd = open("/mnt/dir", O_RDONLY | O_DIRECTORY);
	if (dirfd < 0)
		die("dir fd");
	/* Give delayed iput a moment, then evict every inode except the
	 * directory that is held open.
	 */
	usleep(200000);
	drop = open("/proc/sys/vm/drop_caches", O_WRONLY);
	if (drop < 0 || write(drop, "2\n", 2) != 2)
		die("drop_caches");
	close(drop);
	fsync_dir = fsync(dirfd);
	file = open("/mnt/dir/foo", O_RDWR);
	fsync_file = file < 0 ? -1 : fsync(file);
	printf("FSYNC dir=%d file=%d\n", fsync_dir, fsync_file);
	(void)filler;
	check("directory fsync returns 0", fsync_dir == 0);
	check("file fsync returns 0", fsync_file == 0);
	printf("btrfs-evict-fsync test: %d checks failed\n", failed);
	/* Power cut: the log is what fsync wrote. No unmount and no sync. */
	reset_guest();
}

static void phase_check(int fixed)
{
	struct stat st;
	unsigned char *buf;
	int fd;
	ssize_t got = 0;
	int bad = 0;
	off_t off;

	if (stat("/mnt/dir/foo", &st) < 0) {
		printf("REPLAY size=missing errno=%d\n", errno);
		check("replay stat", 0);
	} else {
		printf("REPLAY size=%lld\n", (long long)st.st_size);
		if (st.st_size == FILE_BYTES) {
			buf = malloc(4096);
			fd = open("/mnt/dir/foo", O_RDONLY);
			if (!buf || fd < 0)
				die("replay read");
			for (off = 0; off < st.st_size; off += got) {
				ssize_t i;

				got = pread(fd, buf, 4096, off);
				if (got <= 0) {
					bad++;
					break;
				}
				for (i = 0; i < got; i++) {
					if (buf[i] != 'E')
						bad++;
				}
			}
			close(fd);
			free(buf);
			printf("REPLAY bad=%d\n", bad);
		}
		if (fixed)
			check("replay keeps 64 KiB",
			      st.st_size == FILE_BYTES && bad == 0);
		else
			check("replay leaves size 0", st.st_size == 0);
	}
	printf("btrfs-evict-fsync test: %d checks failed\n", failed);
	poweroff();
}

int main(void)
{
	char phase[32];
	char expect[32];
	int fixed;

	mkdir("/mnt", 0755);
	wait_dev();
	if (mount("/dev/vda", "/mnt", "btrfs", 0, NULL) < 0)
		die("mount");
	opt("phase", phase, sizeof(phase));
	opt("expect", expect, sizeof(expect));
	fixed = strcmp(expect, "fixed") == 0;
	printf("phase=%s expect=%s\n", phase, expect);
	if (strcmp(phase, "check") == 0)
		phase_check(fixed);
	else if (strcmp(phase, "cut") == 0)
		phase_cut(fixed);
	else {
		printf("FAIL  unknown phase\n");
		poweroff();
	}
	return 0;
}
