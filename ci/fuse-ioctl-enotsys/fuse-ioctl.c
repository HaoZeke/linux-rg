/* FUSE daemon that answers FUSE_IOCTL with -ENOSYS.
 *
 * The client issues two different ioctls on one file. The daemon counts
 * FUSE_IOCTL requests and prints each command. A header error of ENOSYS
 * is what the kernel caches. A fuse_ioctl_out.result of -ENOSYS is not
 * sent: that value is per command and does not set the connection flag.
 *
 * The client prints one result line:
 *   fuse-ioctl-enotsys: result kernel=<old|new> first_cmd=<n> first_ret=<n>
 *   first_errno=<n> second_cmd=<n> second_ret=<n> second_errno=<n>
 * The daemon prints one line per request and then ioctls=<count>.
 */
#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "linux/fuse.h"

#ifndef MS_NOSUID
#define MS_NOSUID 2
#endif
#ifndef MS_NODEV
#define MS_NODEV 4
#endif
int mount(const char *source, const char *target, const char *fstype,
	  unsigned long flags, const void *data);
int umount(const char *target);

#define IOCTL_A _IO(0xF5, 1)
#define IOCTL_B _IO(0xF5, 2)

_Static_assert(IOCTL_A == 62721, "ioctl a encoding");
_Static_assert(IOCTL_B == 62722, "ioctl b encoding");
_Static_assert(IOCTL_A != IOCTL_B, "ioctls differ");
_Static_assert(sizeof(struct fuse_in_header) == 40, "fuse_in_header");
_Static_assert(sizeof(struct fuse_out_header) == 16, "fuse_out_header");
_Static_assert(sizeof(struct fuse_init_in) == 64, "fuse_init_in");
_Static_assert(sizeof(struct fuse_init_out) == 64, "fuse_init_out");
_Static_assert(sizeof(struct fuse_ioctl_in) == 32, "fuse_ioctl_in");
_Static_assert(sizeof(struct fuse_ioctl_out) == 16, "fuse_ioctl_out");
_Static_assert(sizeof(struct fuse_attr) == 88, "fuse_attr");
_Static_assert(sizeof(struct fuse_entry_out) == 128, "fuse_entry_out");
_Static_assert(sizeof(struct fuse_attr_out) == 104, "fuse_attr_out");
_Static_assert(sizeof(struct fuse_open_out) == 24, "fuse_open_out");
_Static_assert(offsetof(struct fuse_ioctl_in, cmd) == 12, "ioctl cmd");

enum {
	FILE_NODE = 2,
	PAGE = 4096,
};

static int checks;

static void note(const char *text, int ok)
{
	if (ok)
		printf("ok    %s\n", text);
	else {
		printf("FAIL  %s\n", text);
		checks++;
	}
	fflush(stdout);
}

static long long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int write_full(int fd, const void *buf, size_t len)
{
	const unsigned char *p = buf;

	while (len) {
		ssize_t n = write(fd, p, len);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (n == 0)
			return -1;
		p += n;
		len -= (size_t)n;
	}
	return 0;
}

static int reply_err(int fd, uint64_t unique, int err)
{
	struct fuse_out_header hdr;

	memset(&hdr, 0, sizeof(hdr));
	hdr.len = sizeof(hdr);
	hdr.error = -err;
	hdr.unique = unique;
	return write_full(fd, &hdr, sizeof(hdr));
}

static int reply_payload(int fd, uint64_t unique, const void *payload,
			 uint32_t size)
{
	uint32_t total = (uint32_t)sizeof(struct fuse_out_header) + size;
	unsigned char *buf;
	struct fuse_out_header *hdr;
	int rc;

	buf = calloc(1, total);
	if (!buf)
		return -1;
	hdr = (struct fuse_out_header *)buf;
	hdr->len = total;
	hdr->error = 0;
	hdr->unique = unique;
	if (size && payload)
		memcpy(buf + sizeof(*hdr), payload, size);
	rc = write_full(fd, buf, total);
	free(buf);
	return rc;
}

static void fill_attr(struct fuse_attr *attr, uint64_t ino, uint64_t size,
		      uint32_t mode)
{
	memset(attr, 0, sizeof(*attr));
	attr->ino = ino;
	attr->size = size;
	attr->blocks = (size + 511) / 512;
	attr->mode = mode;
	attr->nlink = S_ISDIR(mode) ? 2 : 1;
	attr->blksize = PAGE;
	attr->atime = 1700000000;
	attr->mtime = 1700000000;
	attr->ctime = 1700000000;
}

static int reply_attr(int fd, uint64_t unique, uint64_t node)
{
	struct fuse_attr_out out;

	memset(&out, 0, sizeof(out));
	out.attr_valid = 3600;
	if (node == FUSE_ROOT_ID)
		fill_attr(&out.attr, node, 0, S_IFDIR | 0755);
	else if (node == FILE_NODE)
		fill_attr(&out.attr, node, PAGE, S_IFREG | 0644);
	else
		return reply_err(fd, unique, ENOENT);
	return reply_payload(fd, unique, &out, sizeof(out));
}

static int reply_lookup(int fd, uint64_t unique, const char *name)
{
	struct fuse_entry_out out;

	if (strcmp(name, "ioctl-file") != 0)
		return reply_err(fd, unique, ENOENT);
	memset(&out, 0, sizeof(out));
	out.nodeid = FILE_NODE;
	out.generation = 1;
	out.entry_valid = 3600;
	out.attr_valid = 3600;
	fill_attr(&out.attr, FILE_NODE, PAGE, S_IFREG | 0644);
	return reply_payload(fd, unique, &out, sizeof(out));
}

static int reply_open(int fd, uint64_t unique)
{
	struct fuse_open_out out;

	memset(&out, 0, sizeof(out));
	out.fh = 1;
	return reply_payload(fd, unique, &out, sizeof(out));
}

static int reply_init(int fd, uint64_t unique, const struct fuse_init_in *in)
{
	struct fuse_init_out out;

	memset(&out, 0, sizeof(out));
	out.major = in->major;
	out.minor = in->minor;
	out.max_readahead = PAGE;
	out.flags = FUSE_ASYNC_READ | FUSE_BIG_WRITES | FUSE_MAX_PAGES;
	out.max_background = 12;
	out.congestion_threshold = 9;
	out.max_write = PAGE;
	out.time_gran = 1;
	out.max_pages = 32;
	printf("fuse-ioctl-enotsys: INIT minor=%u\n", in->minor);
	fflush(stdout);
	return reply_payload(fd, unique, &out, sizeof(out));
}

static void kernel_arg(char *out, size_t n)
{
	FILE *fp;
	char buf[4096];
	char *p;
	size_t i = 0;

	out[0] = 0;
	fp = fopen("/proc/cmdline", "r");
	if (!fp)
		return;
	if (!fgets(buf, sizeof(buf), fp)) {
		fclose(fp);
		return;
	}
	fclose(fp);
	p = strstr(buf, "fuse_ioctl.kernel=");
	if (!p)
		return;
	p += strlen("fuse_ioctl.kernel=");
	while (p[i] && p[i] != ' ' && p[i] != '\n' && i + 1 < n) {
		out[i] = p[i];
		i++;
	}
	out[i] = 0;
}

static int one_ioctl(int fd, unsigned long cmd, int *ret, int *err)
{
	int rc = ioctl(fd, cmd, 0);

	*ret = rc;
	*err = rc < 0 ? errno : 0;
	return 0;
}

static int child_main(int dev)
{
	char opts[128];
	char mode[16];
	int mounted = 0;
	int file;
	int first_ret, first_errno, second_ret, second_errno;
	int rc = 1;

	kernel_arg(mode, sizeof(mode));
	if (mkdir("/mnt", 0755) < 0 && errno != EEXIST) {
		printf("FAIL  mkdir /mnt: %s\n", strerror(errno));
		return 1;
	}
	snprintf(opts, sizeof(opts),
		 "fd=%d,rootmode=%o,user_id=0,group_id=0",
		 dev, S_IFDIR | 0755);
	if (mount("fuse-ioctl", "/mnt", "fuse", MS_NOSUID | MS_NODEV, opts) < 0) {
		printf("FAIL  mount: %s\n", strerror(errno));
		fflush(stdout);
		return 1;
	}
	mounted = 1;
	close(dev);
	file = open("/mnt/ioctl-file", O_RDONLY);
	if (file < 0) {
		printf("FAIL  open: %s\n", strerror(errno));
		goto out;
	}
	one_ioctl(file, IOCTL_A, &first_ret, &first_errno);
	one_ioctl(file, IOCTL_B, &second_ret, &second_errno);
	close(file);
	printf("fuse-ioctl-enotsys: result kernel=%s first_cmd=%u first_ret=%d first_errno=%d second_cmd=%u second_ret=%d second_errno=%d\n",
	       mode[0] ? mode : "missing",
	       (unsigned)IOCTL_A, first_ret, first_errno,
	       (unsigned)IOCTL_B, second_ret, second_errno);
	fflush(stdout);
	rc = 0;
out:
	fflush(stdout);
	if (mounted && umount("/mnt") < 0)
		printf("FAIL  umount: %s\n", strerror(errno));
	fflush(stdout);
	return rc;
}

static int serve(int dev, int *ioctl_count)
{
	unsigned char buf[65536];
	long long start = now_ms();
	int count = 0;

	for (;;) {
		struct pollfd pfd;
		int pr;
		ssize_t n;
		struct fuse_in_header in;
		const unsigned char *arg;

		if (now_ms() - start > 60000) {
			note("the ioctls arrived", 0);
			break;
		}
		pfd.fd = dev;
		pfd.events = POLLIN;
		pr = poll(&pfd, 1, 1000);
		if (pr < 0) {
			if (errno == EINTR)
				continue;
			note("poll on /dev/fuse", 0);
			break;
		}
		if (pr == 0)
			continue;
		n = read(dev, buf, sizeof(buf));
		if (n < 0) {
			if (errno == EINTR)
				continue;
			if (errno == ENODEV || errno == ENOENT)
				break;
			printf("FAIL  read on /dev/fuse: %s\n", strerror(errno));
			checks++;
			fflush(stdout);
			break;
		}
		if (n == 0)
			break;
		if ((size_t)n < sizeof(in)) {
			note("short fuse header", 0);
			break;
		}
		memcpy(&in, buf, sizeof(in));
		if (in.len < sizeof(in) || in.len > (uint32_t)n) {
			note("fuse request length", 0);
			break;
		}
		arg = buf + sizeof(in);

		if (in.opcode == FUSE_FORGET || in.opcode == FUSE_BATCH_FORGET)
			continue;
		if (in.opcode == FUSE_INIT) {
			struct fuse_init_in init_in;

			if (in.len < sizeof(in) + sizeof(init_in)) {
				note("short INIT", 0);
				break;
			}
			memcpy(&init_in, arg, sizeof(init_in));
			if (reply_init(dev, in.unique, &init_in) < 0) {
				note("INIT reply", 0);
				break;
			}
			continue;
		}
		if (in.opcode == FUSE_IOCTL) {
			struct fuse_ioctl_in ioc;

			if (in.len < sizeof(in) + sizeof(ioc)) {
				note("short IOCTL", 0);
				break;
			}
			memcpy(&ioc, arg, sizeof(ioc));
			count++;
			printf("fuse-ioctl-enotsys: IOCTL n=%d cmd=%u\n",
			       count, ioc.cmd);
			fflush(stdout);
			if (reply_err(dev, in.unique, ENOSYS) < 0) {
				note("IOCTL reply", 0);
				break;
			}
			continue;
		}
		if (in.opcode == FUSE_DESTROY) {
			if (reply_err(dev, in.unique, 0) < 0)
				note("DESTROY reply", 0);
			break;
		}
		if (in.opcode == FUSE_LOOKUP) {
			char name[256];
			uint32_t namelen = in.len - (uint32_t)sizeof(in);

			if (namelen == 0 || namelen >= sizeof(name)) {
				if (reply_err(dev, in.unique, ENOENT) < 0)
					break;
				continue;
			}
			memcpy(name, arg, namelen);
			name[namelen] = 0;
			if (reply_lookup(dev, in.unique, name) < 0)
				break;
			continue;
		}
		if (in.opcode == FUSE_GETATTR) {
			if (reply_attr(dev, in.unique, in.nodeid) < 0)
				break;
			continue;
		}
		if (in.opcode == FUSE_OPEN) {
			if (reply_open(dev, in.unique) < 0)
				break;
			continue;
		}
		if (in.opcode == FUSE_FLUSH || in.opcode == FUSE_RELEASE ||
		    in.opcode == FUSE_FSYNC || in.opcode == FUSE_ACCESS ||
		    in.opcode == FUSE_INTERRUPT || in.opcode == FUSE_READDIR ||
		    in.opcode == FUSE_STATFS) {
			if (reply_payload(dev, in.unique, NULL, 0) < 0)
				break;
			continue;
		}
		printf("fuse-ioctl-enotsys: opcode=%u\n", in.opcode);
		fflush(stdout);
		if (reply_err(dev, in.unique, EIO) < 0)
			break;
	}
	*ioctl_count = count;
	printf("fuse-ioctl-enotsys: ioctls=%d\n", count);
	fflush(stdout);
	return 0;
}

int main(void)
{
	int dev;
	pid_t pid;
	int status = 1;
	int ioctl_count = 0;
	int child_ok = 0;

	setvbuf(stdout, NULL, _IOLBF, 0);
	dev = open("/dev/fuse", O_RDWR);
	if (dev < 0) {
		printf("FAIL  open /dev/fuse: %s\n", strerror(errno));
		return 1;
	}
	if (ioctl(dev, FUSE_DEV_IOC_SYNC_INIT) < 0) {
		printf("FAIL  FUSE_DEV_IOC_SYNC_INIT: %s\n", strerror(errno));
		return 1;
	}
	pid = fork();
	if (pid < 0) {
		printf("FAIL  fork: %s\n", strerror(errno));
		return 1;
	}
	if (pid == 0) {
		int rc = child_main(dev);

		_exit(rc == 0 ? 0 : 1);
	}
	serve(dev, &ioctl_count);
	if (waitpid(pid, &status, 0) < 0)
		note("wait for the client", 0);
	else if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
		child_ok = 1;
	note("the client exited 0", child_ok);
	note("the daemon saw a request", ioctl_count > 0);
	return checks == 0 ? 0 : 1;
}
