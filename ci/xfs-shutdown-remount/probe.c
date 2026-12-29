#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <unistd.h>

/*
 * XFS_IOC_GOINGDOWN is _IOR('X', 125, uint32_t) in fs/xfs/libxfs/xfs_fs.h.
 * XFS_FSOP_GOING_FLAGS_LOGFLUSH shuts the filesystem down without freezing
 * the block device first. A buffered write checks that flag and returns
 * EIO. mount(2) with MS_REMOUNT is what mount -o remount,ro and
 * mount -o remount,rw call.
 */
#define XFS_IOC_GOINGDOWN _IOR('X', 125, uint32_t)
#define XFS_FSOP_GOING_FLAGS_LOGFLUSH 1u

_Static_assert(XFS_IOC_GOINGDOWN == 0x8004587du,
	       "XFS_IOC_GOINGDOWN is not the Linux 7.4 value");

static int failed;

static void fail(const char *text)
{
	printf("FAIL  %s\n", text);
	fflush(stdout);
	failed++;
}

static int wait_dev(void)
{
	int i;

	for (i = 0; i < 100; i++) {
		if (access("/dev/vda", F_OK) == 0)
			return 0;
		usleep(100000);
	}
	return -1;
}

static int mount_flag(const char **flag)
{
	FILE *fp;
	char line[1024];

	fp = fopen("/proc/mounts", "r");
	if (!fp)
		return -1;
	while (fgets(line, sizeof(line), fp)) {
		char dev[64];
		char mnt[64];
		char type[32];
		char opts[768];

		if (sscanf(line, "%63s %63s %31s %767s", dev, mnt, type, opts) != 4)
			continue;
		if (strcmp(mnt, "/mnt") != 0)
			continue;
		fclose(fp);
		if (strncmp(opts, "ro,", 3) == 0 || strcmp(opts, "ro") == 0) {
			*flag = "ro";
			return 0;
		}
		if (strncmp(opts, "rw,", 3) == 0 || strcmp(opts, "rw") == 0) {
			*flag = "rw";
			return 0;
		}
		return -1;
	}
	fclose(fp);
	return -1;
}

static void do_mount(unsigned long flags, int *ret, int *err)
{
	if (mount("none", "/mnt", NULL, flags, NULL) == 0) {
		*ret = 0;
		*err = 0;
		return;
	}
	*ret = -1;
	*err = errno;
}

int main(void)
{
	char buf[4096];
	uint32_t how = XFS_FSOP_GOING_FLAGS_LOGFLUSH;
	int fd;
	int n;
	int shutdown_ret;
	int shutdown_errno;
	int write_ret;
	int write_errno;
	int ro_ret;
	int ro_errno;
	int rw_ret;
	int rw_errno;
	const char *ro_flag = "missing";
	const char *rw_flag = "missing";

	memset(buf, 0x5a, sizeof(buf));
	if (wait_dev() != 0)
		fail("virtio disk is missing");
	else if (mount("/dev/vda", "/mnt", "xfs", MS_NOATIME, NULL) != 0)
		fail("xfs mount failed");
	else {
		fd = open("/mnt/file", O_CREAT | O_WRONLY | O_TRUNC, 0644);
		if (fd < 0) {
			fail("seed create failed");
		} else {
			n = write(fd, buf, sizeof(buf));
			if (n != (int)sizeof(buf))
				fail("seed write failed");
			if (close(fd) != 0)
				fail("seed close failed");
		}

		fd = open("/mnt", O_RDONLY | O_DIRECTORY);
		if (fd < 0) {
			shutdown_ret = -1;
			shutdown_errno = errno;
			fail("shutdown open failed");
		} else if (ioctl(fd, XFS_IOC_GOINGDOWN, &how) == 0) {
			shutdown_ret = 0;
			shutdown_errno = 0;
			close(fd);
		} else {
			shutdown_ret = -1;
			shutdown_errno = errno;
			close(fd);
			fail("shutdown ioctl failed");
		}

		fd = open("/mnt/file", O_WRONLY);
		if (fd < 0) {
			write_ret = -1;
			write_errno = errno;
		} else {
			n = write(fd, buf, sizeof(buf));
			if (n < 0) {
				write_ret = -1;
				write_errno = errno;
			} else {
				write_ret = n;
				write_errno = 0;
			}
			close(fd);
		}
		if (write_ret != -1 || write_errno != EIO)
			fail("write after shutdown was not EIO");

		do_mount(MS_REMOUNT | MS_RDONLY, &ro_ret, &ro_errno);
		if (mount_flag(&ro_flag) != 0)
			fail("remount,ro flag missing");
		do_mount(MS_REMOUNT, &rw_ret, &rw_errno);
		if (mount_flag(&rw_flag) != 0)
			fail("remount,rw flag missing");

		printf("xfs-shutdown-remount: result shutdown_ret=%d shutdown_errno=%d write_ret=%d write_errno=%d remount_ro_ret=%d remount_ro_errno=%d remount_ro_flag=%s remount_rw_ret=%d remount_rw_errno=%d remount_rw_flag=%s\n",
		       shutdown_ret, shutdown_errno, write_ret, write_errno,
		       ro_ret, ro_errno, ro_flag, rw_ret, rw_errno, rw_flag);
		fflush(stdout);
	}

	printf("xfs-shutdown-remount: probe %d checks failed\n", failed);
	fflush(stdout);
	return failed ? 1 : 0;
}
