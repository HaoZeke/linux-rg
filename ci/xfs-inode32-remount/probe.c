#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <unistd.h>

/*
 * mount(2) is what mount -o inode32 /dev/vda /mnt and
 * mount -o remount,noatime /dev/vda /mnt call. On MS_REMOUNT the kernel
 * ignores the source, so the device path is the path mount(8) uses when
 * it decides not to send the current options again. The filesystem data
 * of that remount names neither inode32 nor inode64. A later remount
 * whose data is "inode32" is the mount-point case and is not the gate.
 */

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

static int has_token(const char *opts, const char *name)
{
	size_t n = strlen(name);
	const char *p = opts;

	while (*p) {
		const char *comma = strchr(p, ',');
		size_t len = comma ? (size_t)(comma - p) : strlen(p);

		if (len == n && memcmp(p, name, n) == 0)
			return 1;
		if (!comma)
			break;
		p = comma + 1;
	}
	return 0;
}

static const char *inum_token(const char *opts)
{
	if (has_token(opts, "inode32"))
		return "inode32";
	if (has_token(opts, "inode64"))
		return "inode64";
	return "missing";
}

static int mount_line(char *line, size_t n, char *opts, size_t opts_n)
{
	FILE *fp;

	fp = fopen("/proc/mounts", "r");
	if (!fp)
		return -1;
	while (fgets(line, n, fp)) {
		char dev[64];
		char mnt[64];
		char type[32];
		char parsed[768];
		size_t len;

		len = strlen(line);
		if (len > 0 && line[len - 1] == '\n')
			line[len - 1] = '\0';
		if (sscanf(line, "%63s %63s %31s %767s", dev, mnt, type, parsed) != 4)
			continue;
		if (strcmp(mnt, "/mnt") != 0)
			continue;
		snprintf(opts, opts_n, "%s", parsed);
		fclose(fp);
		return 0;
	}
	fclose(fp);
	return -1;
}

static void do_mount(const char *source, const char *type, unsigned long flags,
		     const char *data, int *ret, int *err)
{
	if (mount(source, "/mnt", type, flags, data) == 0) {
		*ret = 0;
		*err = 0;
		return;
	}
	*ret = -1;
	*err = errno;
}

int main(void)
{
	char before_line[1024];
	char after_line[1024];
	char named_line[1024];
	char before_opts[768];
	char after_opts[768];
	char named_opts[768];
	const char *before = "missing";
	const char *after = "missing";
	const char *named = "missing";
	int mount_ret = -1;
	int mount_errno = 0;
	int remount_ret = -1;
	int remount_errno = 0;
	int named_ret = -1;
	int named_errno = 0;
	int noatime = 0;

	snprintf(before_line, sizeof(before_line), "missing");
	snprintf(after_line, sizeof(after_line), "missing");
	snprintf(named_line, sizeof(named_line), "missing");

	if (wait_dev() != 0) {
		fail("virtio disk is missing");
	} else {
		do_mount("/dev/vda", "xfs", 0, "inode32", &mount_ret, &mount_errno);
		if (mount_ret != 0)
			fail("inode32 mount failed");
		else if (mount_line(before_line, sizeof(before_line), before_opts,
				    sizeof(before_opts)) != 0)
			fail("initial mount line missing");
		else {
			before = inum_token(before_opts);
			if (strcmp(before, "inode32") != 0)
				fail("initial mount is not inode32");
		}

		do_mount("/dev/vda", NULL, MS_REMOUNT | MS_NOATIME, NULL,
			 &remount_ret, &remount_errno);
		if (remount_ret != 0)
			fail("device-path remount failed");
		if (mount_line(after_line, sizeof(after_line), after_opts,
			       sizeof(after_opts)) != 0)
			fail("remount line missing");
		else {
			after = inum_token(after_opts);
			noatime = has_token(after_opts, "noatime");
			if (!noatime)
				fail("remount did not set noatime");
		}

		if (umount("/mnt") != 0)
			fail("umount failed");
		else {
			do_mount("/dev/vda", "xfs", 0, "inode32", &named_ret, &named_errno);
			if (named_ret != 0)
				fail("second inode32 mount failed");
			else {
				do_mount("/dev/vda", NULL, MS_REMOUNT | MS_NOATIME, "inode32",
					 &named_ret, &named_errno);
				if (named_ret != 0)
					fail("named inode32 remount failed");
				if (mount_line(named_line, sizeof(named_line), named_opts,
					       sizeof(named_opts)) != 0)
					fail("named remount line missing");
				else
					named = inum_token(named_opts);
			}
		}

		printf("xfs-inode32-remount: line-before %s\n", before_line);
		printf("xfs-inode32-remount: line-after %s\n", after_line);
		printf("xfs-inode32-remount: line-named %s\n", named_line);
		printf("xfs-inode32-remount: result mount_ret=%d mount_errno=%d before=%s remount_ret=%d remount_errno=%d after=%s noatime=%d named_ret=%d named_errno=%d named=%s\n",
		       mount_ret, mount_errno, before, remount_ret, remount_errno,
		       after, noatime, named_ret, named_errno, named);
		fflush(stdout);
	}

	printf("xfs-inode32-remount: probe %d checks failed\n", failed);
	fflush(stdout);
	return failed ? 1 : 0;
}
