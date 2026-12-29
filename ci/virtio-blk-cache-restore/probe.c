#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/*
 * cache_type is the virtio-blk attribute on the disk. It reads the device
 * wce field. queue/write_cache reads the queue limits. A write of
 * "write through" updates both. virtblk_restore_priv runs after a PCI
 * function reset and after resume from s2idle. Without the fix the device
 * wce returns to the default while the queue limits stay.
 */

static int failed;

static void fail(const char *text)
{
	printf("FAIL  %s\n", text);
	fflush(stdout);
	failed++;
}

static int read_text(const char *path, char *buf, size_t n)
{
	int fd;
	ssize_t got;
	size_t i;

	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	got = read(fd, buf, n - 1);
	close(fd);
	if (got < 0)
		return -1;
	buf[got] = '\0';
	i = (size_t)got;
	while (i > 0 && (buf[i - 1] == '\n' || buf[i - 1] == '\r' ||
			 buf[i - 1] == ' ')) {
		buf[i - 1] = '\0';
		i--;
	}
	return 0;
}

static int write_text(const char *path, const char *text)
{
	int fd;
	size_t len;
	ssize_t put;

	fd = open(path, O_WRONLY);
	if (fd < 0)
		return -1;
	len = strlen(text);
	put = write(fd, text, len);
	if (close(fd) != 0)
		return -1;
	if (put < 0 || (size_t)put != len)
		return -1;
	return 0;
}

static int cmdline_value(const char *key, char *out, size_t n)
{
	FILE *fp;
	char buf[4096];
	char *p;
	char *end;
	size_t klen;

	fp = fopen("/proc/cmdline", "r");
	if (!fp)
		return -1;
	if (!fgets(buf, sizeof(buf), fp)) {
		fclose(fp);
		return -1;
	}
	fclose(fp);
	klen = strlen(key);
	p = buf;
	while ((p = strstr(p, key)) != NULL) {
		if ((p == buf || p[-1] == ' ') && p[klen] == '=') {
			p += klen + 1;
			end = p;
			while (*end != '\0' && *end != ' ' && *end != '\n')
				end++;
			if ((size_t)(end - p) >= n)
				return -1;
			memcpy(out, p, (size_t)(end - p));
			out[end - p] = '\0';
			return 0;
		}
		p += klen;
	}
	return -1;
}

static int wait_disk(char *name, size_t n)
{
	int i;

	for (i = 0; i < 100; i++) {
		DIR *dir;
		struct dirent *ent;

		dir = opendir("/sys/block");
		if (dir) {
			while ((ent = readdir(dir)) != NULL) {
				char path[PATH_MAX];
				int nw;

				if (strncmp(ent->d_name, "vd", 2) != 0)
					continue;
				nw = snprintf(path, sizeof(path),
					      "/sys/block/%s/cache_type",
					      ent->d_name);
				if (nw < 0 || (size_t)nw >= sizeof(path))
					continue;
				if (access(path, R_OK) == 0) {
					size_t len = strlen(ent->d_name);

					if (len + 1 > n)
						continue;
					memcpy(name, ent->d_name, len + 1);
					closedir(dir);
					return 0;
				}
			}
			closedir(dir);
		}
		usleep(100000);
	}
	return -1;
}

static int read_retry(const char *path, char *buf, size_t n)
{
	int i;

	for (i = 0; i < 50; i++) {
		if (read_text(path, buf, n) == 0 && buf[0] != '\0')
			return 0;
		usleep(100000);
	}
	return -1;
}

static int find_reset(const char *disk, char *out, size_t n)
{
	char link[PATH_MAX];
	char *real;
	char *slash;
	int i;
	int nw;

	nw = snprintf(link, sizeof(link), "/sys/block/%s/device", disk);
	if (nw < 0 || (size_t)nw >= sizeof(link))
		return -1;
	real = realpath(link, NULL);
	if (!real) {
		printf("virtio-blk-cache: device_realpath_errno=%d\n", errno);
		return -1;
	}
	printf("virtio-blk-cache: device_real=%s\n", real);
	for (i = 0; i < 6; i++) {
		char candidate[PATH_MAX];

		nw = snprintf(candidate, sizeof(candidate), "%s/reset", real);
		if (nw > 0 && (size_t)nw < sizeof(candidate)) {
			int acc = access(candidate, W_OK);

			printf("virtio-blk-cache: reset_try=%s acc=%d errno=%d\n",
			       candidate, acc, acc == 0 ? 0 : errno);
			if (acc == 0) {
				if (strlen(candidate) + 1 > n) {
					free(real);
					return -1;
				}
				memcpy(out, candidate, strlen(candidate) + 1);
				free(real);
				return 0;
			}
		}
		slash = strrchr(real, '/');
		if (!slash || slash == real)
			break;
		*slash = '\0';
	}
	free(real);
	return -1;
}

static int do_flr(const char *disk)
{
	char reset[PATH_MAX];

	if (find_reset(disk, reset, sizeof(reset)) < 0)
		return -1;
	printf("virtio-blk-cache: reset_path=%s\n", reset);
	{
		char method_path[PATH_MAX];
		char method[64];
		int nw;

		nw = snprintf(method_path, sizeof(method_path), "%s_method",
			      reset);
		if (nw > 0 && (size_t)nw < sizeof(method_path) &&
		    read_text(method_path, method, sizeof(method)) == 0)
			printf("virtio-blk-cache: reset_method=%s\n", method);
	}
	fflush(stdout);
	return write_text(reset, "1\n");
}

static int do_s2idle(int alarm_s)
{
	char state[128];
	char rel[32];
	const char *alarm = "/sys/class/rtc/rtc0/wakealarm";
	const char *wake = "/sys/class/rtc/rtc0/device/power/wakeup";

	if (read_text("/sys/power/state", state, sizeof(state)) < 0)
		return -1;
	printf("virtio-blk-cache: power_state=%s\n", state);
	fflush(stdout);
	if (!strstr(state, "freeze"))
		return -1;
	if (write_text(alarm, "0\n") < 0)
		return -1;
	snprintf(rel, sizeof(rel), "+%d\n", alarm_s);
	if (write_text(alarm, rel) < 0)
		return -1;
	if (write_text(wake, "enabled\n") < 0)
		printf("virtio-blk-cache: rtc wakeup was not enabled\n");
	return write_text("/sys/power/state", "freeze\n");
}

static int arm_through(const char *cache, char *armed, size_t n)
{
	if (write_text(cache, "write through\n") < 0)
		return -1;
	if (read_retry(cache, armed, n) < 0)
		return -1;
	return strcmp(armed, "write through") == 0 ? 0 : -1;
}

static void one(const char *which, const char *cache, const char *queue,
		const char *initial, int (*trigger)(void))
{
	char armed[64];
	char after[64];
	char qbefore[64];
	char qafter[64];
	int reset_ret;

	if (arm_through(cache, armed, sizeof(armed)) < 0) {
		fail("could not arm write through");
		return;
	}
	if (read_text(queue, qbefore, sizeof(qbefore)) < 0)
		snprintf(qbefore, sizeof(qbefore), "missing");
	reset_ret = trigger();
	if (reset_ret != 0) {
		fail(which);
		reset_ret = -1;
	}
	if (read_retry(cache, after, sizeof(after)) < 0) {
		fail("could not read cache_type after the trigger");
		snprintf(after, sizeof(after), "missing");
	}
	if (read_retry(queue, qafter, sizeof(qafter)) < 0)
		snprintf(qafter, sizeof(qafter), "missing");
	printf("virtio-blk-cache: result trigger=%s initial=\"%s\" armed=\"%s\" after=\"%s\" queue_before=\"%s\" queue_after=\"%s\" reset_ret=%d\n",
	       which, initial, armed, after, qbefore, qafter, reset_ret);
	fflush(stdout);
}

static int alarm_seconds = 30;
static char disk_name[32];

static int trigger_flr(void)
{
	return do_flr(disk_name);
}

static int trigger_s2idle(void)
{
	return do_s2idle(alarm_seconds);
}

int main(void)
{
	char trigger[32];
	char alarm[32];
	char cache[PATH_MAX];
	char queue[PATH_MAX];
	char initial[64];
	int nw;
	int do_flr_now;
	int do_s2;

	if (wait_disk(disk_name, sizeof(disk_name)) < 0) {
		fail("virtio-blk did not appear");
		goto out;
	}
	nw = snprintf(cache, sizeof(cache), "/sys/block/%s/cache_type",
		      disk_name);
	if (nw < 0 || (size_t)nw >= sizeof(cache)) {
		fail("cache_type path does not fit");
		goto out;
	}
	nw = snprintf(queue, sizeof(queue), "/sys/block/%s/queue/write_cache",
		      disk_name);
	if (nw < 0 || (size_t)nw >= sizeof(queue)) {
		fail("write_cache path does not fit");
		goto out;
	}
	printf("virtio-blk-cache: disk=%s\n", disk_name);
	fflush(stdout);
	if (access(cache, W_OK) != 0) {
		fail("cache_type is not writable, write cache was not advertised");
		goto out;
	}
	if (cmdline_value("virtio_blk_cache.trigger", trigger, sizeof(trigger)) < 0)
		snprintf(trigger, sizeof(trigger), "flr");
	do_flr_now = strcmp(trigger, "flr") == 0 || strcmp(trigger, "both") == 0;
	do_s2 = strcmp(trigger, "s2idle") == 0 || strcmp(trigger, "both") == 0;
	if (!do_flr_now && !do_s2) {
		fail("trigger is flr, s2idle, or both");
		goto out;
	}
	if (cmdline_value("virtio_blk_cache.alarm", alarm, sizeof(alarm)) == 0) {
		alarm_seconds = atoi(alarm);
		if (alarm_seconds < 1 || alarm_seconds > 600)
			alarm_seconds = 30;
	}
	if (read_text(cache, initial, sizeof(initial)) < 0) {
		fail("could not read the initial cache_type");
		goto out;
	}
	if (strcmp(initial, "write back") != 0) {
		fail("cache_type did not start as write back");
		goto out;
	}
	if (do_s2)
		one("s2idle", cache, queue, initial, trigger_s2idle);
	if (do_flr_now)
		one("flr", cache, queue, initial, trigger_flr);
out:
	printf("virtio-blk-cache: probe %d checks failed\n", failed);
	fflush(stdout);
	return failed ? 1 : 0;
}
