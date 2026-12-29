/* Buffered loop write whose FUSE backing file returns a short count.
 *
 * The daemon is the backing file. OPEN answers FOPEN_DIRECT_IO, so the
 * short count is what write_iter returns and a later read comes from
 * this buffer. INIT does not set FUSE_WRITEBACK_CACHE. The file is not
 * opened O_DIRECT, and the guest clears the loop direct-io flag, so
 * the driver takes the buffered completion path.
 *
 * The first WRITE larger than 4096 is answered with 4096 bytes. Every
 * later WRITE is stored in full. The tester binds that file to a loop
 * device, submits one 8192-byte O_DIRECT write, and reads it back the
 * same way. O_DIRECT is on the loop device so the block layer sends one
 * request and does not satisfy the read from its own cache.
 *
 * The daemon prints one line per WRITE:
 *   loop-short-write: WRITE offset=<bytes> length=<bytes> reply=<bytes> cache=<0|1>
 * The tester prints:
 *   loop-short-write: result kernel=<old|new> pwrite=<n> pread=<n> match=<n> tail0=<n> dio=<0|1> lbs=<n>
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
#include "linux/loop.h"

#ifndef MS_NOSUID
#define MS_NOSUID 2
#endif
#ifndef MS_NODEV
#define MS_NODEV 4
#endif
int mount(const char *source, const char *target, const char *fstype,
	  unsigned long flags, const void *data);
int umount(const char *target);

_Static_assert(sizeof(struct fuse_in_header) == 40, "fuse_in_header");
_Static_assert(sizeof(struct fuse_out_header) == 16, "fuse_out_header");
_Static_assert(sizeof(struct fuse_init_in) == 64, "fuse_init_in");
_Static_assert(sizeof(struct fuse_init_out) == 64, "fuse_init_out");
_Static_assert(sizeof(struct fuse_write_in) == 40, "fuse_write_in");
_Static_assert(sizeof(struct fuse_write_out) == 8, "fuse_write_out");
_Static_assert(sizeof(struct fuse_attr) == 88, "fuse_attr");
_Static_assert(sizeof(struct fuse_entry_out) == 128, "fuse_entry_out");
_Static_assert(sizeof(struct fuse_attr_out) == 104, "fuse_attr_out");
_Static_assert(sizeof(struct fuse_open_out) == 24, "fuse_open_out");
_Static_assert(offsetof(struct fuse_write_in, size) == 16, "write size");
_Static_assert(offsetof(struct fuse_write_out, size) == 0, "write out size");

enum {
	PAGE = 4096,
	WRITE_LEN = 8192,
	SHORT_REPLY = 4096,
	FILE_SIZE = 65536,
	BACKING_NODE = 2,
	SERVE_MS = 120000,
	BUF_BYTES = 1024 * 1024,
};

static unsigned char file_data[FILE_SIZE];
static int checks;
static int write_count;
static int short_done;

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
	uint32_t mode;
	uint64_t size;

	if (node == FUSE_ROOT_ID) {
		mode = S_IFDIR | 0755;
		size = 0;
	} else if (node == BACKING_NODE) {
		mode = S_IFREG | 0644;
		size = FILE_SIZE;
	} else {
		return reply_err(fd, unique, ENOENT);
	}
	memset(&out, 0, sizeof(out));
	out.attr_valid = 3600;
	fill_attr(&out.attr, node, size, mode);
	return reply_payload(fd, unique, &out, sizeof(out));
}

static int reply_statx(int fd, uint64_t unique, uint64_t node)
{
	struct fuse_statx_out out;
	uint32_t mode;
	uint64_t size;

	if (node == FUSE_ROOT_ID) {
		mode = S_IFDIR | 0755;
		size = 0;
	} else if (node == BACKING_NODE) {
		mode = S_IFREG | 0644;
		size = FILE_SIZE;
	} else {
		return reply_err(fd, unique, ENOENT);
	}
	memset(&out, 0, sizeof(out));
	out.attr_valid = 3600;
	out.stat.mask = STATX_TYPE | STATX_MODE | STATX_SIZE | STATX_INO |
			STATX_NLINK;
	out.stat.blksize = PAGE;
	out.stat.nlink = S_ISDIR(mode) ? 2 : 1;
	out.stat.mode = (uint16_t)mode;
	out.stat.ino = node;
	out.stat.size = size;
	return reply_payload(fd, unique, &out, sizeof(out));
}

static int reply_lookup(int fd, uint64_t unique, const char *name)
{
	struct fuse_entry_out out;

	if (strcmp(name, "backing") != 0)
		return reply_err(fd, unique, ENOENT);
	memset(&out, 0, sizeof(out));
	out.nodeid = BACKING_NODE;
	out.generation = 1;
	out.entry_valid = 3600;
	out.attr_valid = 3600;
	fill_attr(&out.attr, BACKING_NODE, FILE_SIZE, S_IFREG | 0644);
	return reply_payload(fd, unique, &out, sizeof(out));
}

static int reply_open(int fd, uint64_t unique)
{
	struct fuse_open_out out;

	memset(&out, 0, sizeof(out));
	out.fh = 1;
	out.open_flags = FOPEN_DIRECT_IO;
	printf("loop-short-write: OPEN direct=1\n");
	fflush(stdout);
	return reply_payload(fd, unique, &out, sizeof(out));
}

static int reply_init(int fd, uint64_t unique, const struct fuse_init_in *in)
{
	struct fuse_init_out out;

	memset(&out, 0, sizeof(out));
	out.major = in->major;
	out.minor = in->minor;
	out.max_readahead = 65536;
	out.flags = FUSE_ASYNC_READ | FUSE_BIG_WRITES | FUSE_MAX_PAGES |
		    FUSE_ATOMIC_O_TRUNC;
	out.max_background = 12;
	out.congestion_threshold = 9;
	out.max_write = 65536;
	out.max_pages = 32;
	out.time_gran = 1;
	printf("loop-short-write: INIT writeback=0 max_write=%u max_pages=%u\n",
	       out.max_write, out.max_pages);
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
	p = strstr(buf, "loopsw.kernel=");
	if (!p)
		return;
	p += strlen("loopsw.kernel=");
	while (p[i] && p[i] != ' ' && p[i] != '\n' && i + 1 < n) {
		out[i] = p[i];
		i++;
	}
	out[i] = 0;
}

static int handle_write(int fd, uint64_t unique, const unsigned char *arg,
			uint32_t arglen)
{
	struct fuse_write_in wr;
	struct fuse_write_out out;
	const unsigned char *data;
	uint32_t have;
	uint32_t reply;
	uint32_t take;
	unsigned int cache;

	if (arglen < sizeof(wr))
		return reply_err(fd, unique, EIO);
	memcpy(&wr, arg, sizeof(wr));
	data = arg + sizeof(wr);
	have = arglen - (uint32_t)sizeof(wr);
	cache = (wr.write_flags & FUSE_WRITE_CACHE) ? 1u : 0u;
	if (wr.size > SHORT_REPLY && !short_done) {
		reply = SHORT_REPLY;
		short_done = 1;
	} else {
		reply = wr.size;
	}
	if (reply > have)
		reply = have;
	if ((uint64_t)wr.offset + reply > FILE_SIZE)
		return reply_err(fd, unique, EIO);
	take = reply;
	if (take)
		memcpy(file_data + wr.offset, data, take);
	memset(&out, 0, sizeof(out));
	out.size = reply;
	write_count++;
	printf("loop-short-write: WRITE offset=%llu length=%u reply=%u cache=%u\n",
	       (unsigned long long)wr.offset, wr.size, reply, cache);
	fflush(stdout);
	return reply_payload(fd, unique, &out, sizeof(out));
}

static int handle_read(int fd, uint64_t unique, const unsigned char *arg,
		       uint32_t arglen)
{
	struct fuse_read_in rd;
	uint32_t size;
	unsigned char *tmp;
	int rc;

	if (arglen < sizeof(rd))
		return reply_err(fd, unique, EIO);
	memcpy(&rd, arg, sizeof(rd));
	if (rd.offset > FILE_SIZE)
		return reply_err(fd, unique, EINVAL);
	size = rd.size;
	if ((uint64_t)size > FILE_SIZE - rd.offset)
		size = (uint32_t)(FILE_SIZE - rd.offset);
	if (size > 65536)
		size = 65536;
	tmp = calloc(1, size ? size : 1);
	if (!tmp)
		return reply_err(fd, unique, ENOMEM);
	if (size)
		memcpy(tmp, file_data + rd.offset, size);
	printf("loop-short-write: READ offset=%llu length=%u\n",
	       (unsigned long long)rd.offset, size);
	fflush(stdout);
	rc = reply_payload(fd, unique, tmp, size);
	free(tmp);
	return rc;
}

static int serve(int dev)
{
	unsigned char *buf;
	long long start = now_ms();
	char mode[16];

	buf = malloc(BUF_BYTES);
	if (!buf)
		return -1;
	kernel_arg(mode, sizeof(mode));
	printf("loop-short-write: daemon kernel=%s\n", mode[0] ? mode : "missing");
	fflush(stdout);

	for (;;) {
		struct pollfd pfd;
		int pr;
		ssize_t n;
		struct fuse_in_header in;
		const unsigned char *arg;
		uint32_t arglen;

		if (now_ms() - start > SERVE_MS) {
			note("the guest finished before the serve deadline", 0);
			break;
		}
		pfd.fd = dev;
		pfd.events = POLLIN;
		pr = poll(&pfd, 1, 1000);
		if (pr < 0) {
			if (errno == EINTR)
				continue;
			note("poll", 0);
			break;
		}
		if (pr == 0)
			continue;
		n = read(dev, buf, BUF_BYTES);
		if (n < 0) {
			if (errno == EINTR || errno == EAGAIN)
				continue;
			/*
			 * Unmount aborts the connection. That is a normal end
			 * after the tester has finished, not a short write.
			 */
			if (errno == ENODEV || errno == EBADF ||
			    errno == ECONNABORTED || errno == ESHUTDOWN) {
				printf("loop-short-write: fuse closed errno=%d\n",
				       errno);
				fflush(stdout);
				break;
			}
			printf("FAIL  read /dev/fuse: %s\n", strerror(errno));
			checks++;
			break;
		}
		if (n == 0)
			break;
		if ((size_t)n < sizeof(in)) {
			note("short fuse header", 0);
			break;
		}
		memcpy(&in, buf, sizeof(in));
		if (in.len < sizeof(in) || (size_t)in.len > (size_t)n) {
			note("fuse request length", 0);
			break;
		}
		arg = buf + sizeof(in);
		arglen = in.len - (uint32_t)sizeof(in);

		if (in.opcode == FUSE_FORGET || in.opcode == FUSE_BATCH_FORGET)
			continue;
		if (in.opcode == FUSE_INIT) {
			struct fuse_init_in init_in;

			if (arglen < sizeof(init_in)) {
				note("short INIT", 0);
				break;
			}
			memcpy(&init_in, arg, sizeof(init_in));
			if (reply_init(dev, in.unique, &init_in) < 0)
				break;
			continue;
		}
		if (in.opcode == FUSE_DESTROY) {
			if (reply_payload(dev, in.unique, NULL, 0) < 0)
				note("DESTROY reply", 0);
			break;
		}
		if (in.opcode == FUSE_LOOKUP) {
			char name[256];

			if (arglen == 0 || arglen >= sizeof(name)) {
				if (reply_err(dev, in.unique, ENOENT) < 0)
					break;
				continue;
			}
			memcpy(name, arg, arglen);
			name[arglen] = 0;
			if (reply_lookup(dev, in.unique, name) < 0)
				break;
			continue;
		}
		if (in.opcode == FUSE_GETATTR) {
			if (reply_attr(dev, in.unique, in.nodeid) < 0)
				break;
			continue;
		}
		if (in.opcode == FUSE_STATX) {
			if (reply_statx(dev, in.unique, in.nodeid) < 0)
				break;
			continue;
		}
		if (in.opcode == FUSE_OPEN || in.opcode == FUSE_OPENDIR) {
			if (reply_open(dev, in.unique) < 0)
				break;
			continue;
		}
		if (in.opcode == FUSE_READ) {
			if (handle_read(dev, in.unique, arg, arglen) < 0)
				break;
			continue;
		}
		if (in.opcode == FUSE_WRITE) {
			if (handle_write(dev, in.unique, arg, arglen) < 0)
				break;
			continue;
		}
		if (in.opcode == FUSE_SETATTR) {
			if (reply_attr(dev, in.unique, in.nodeid) < 0)
				break;
			continue;
		}
		if (in.opcode == FUSE_STATFS) {
			struct fuse_statfs_out st;

			memset(&st, 0, sizeof(st));
			st.st.bsize = PAGE;
			st.st.frsize = PAGE;
			st.st.namelen = 255;
			st.st.blocks = FILE_SIZE / PAGE;
			st.st.bfree = FILE_SIZE / PAGE;
			st.st.bavail = FILE_SIZE / PAGE;
			st.st.files = 2;
			if (reply_payload(dev, in.unique, &st, sizeof(st)) < 0)
				break;
			continue;
		}
		if (in.opcode == FUSE_FLUSH || in.opcode == FUSE_RELEASE ||
		    in.opcode == FUSE_RELEASEDIR || in.opcode == FUSE_FSYNC ||
		    in.opcode == FUSE_ACCESS || in.opcode == FUSE_INTERRUPT) {
			if (reply_payload(dev, in.unique, NULL, 0) < 0)
				break;
			continue;
		}
		printf("loop-short-write: opcode=%u node=%llu\n", in.opcode,
		       (unsigned long long)in.nodeid);
		fflush(stdout);
		if (reply_err(dev, in.unique, ENOSYS) < 0)
			break;
	}

	printf("loop-short-write: writes=%d\n", write_count);
	fflush(stdout);
	free(buf);
	return 0;
}

static int read_text(const char *path, char *out, size_t n)
{
	int fd;
	ssize_t r;

	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	r = read(fd, out, n - 1);
	close(fd);
	if (r < 0)
		return -1;
	while (r > 0 && (out[r - 1] == '\n' || out[r - 1] == ' '))
		r--;
	out[r] = 0;
	return 0;
}

static int child_tests(void)
{
	char mode[16];
	char dio[32];
	char lbs[32];
	char sectors[32];
	char path[64];
	char sysfs[128];
	unsigned char *pat = NULL;
	unsigned char *got = NULL;
	int ctl = -1;
	int backing = -1;
	int loopfd = -1;
	int diofd = -1;
	int number;
	int pwrite_n = -1;
	int pread_n = -1;
	int match = 0;
	int tail0 = 0;
	int i;
	ssize_t n;

	memset(dio, 0, sizeof(dio));
	memset(lbs, 0, sizeof(lbs));
	memset(sectors, 0, sizeof(sectors));
	kernel_arg(mode, sizeof(mode));
	if (strcmp(mode, "old") != 0 && strcmp(mode, "new") != 0)
		note("kernel mode is old or new", 0);

	backing = open("/mnt/backing", O_RDWR);
	if (backing < 0) {
		printf("FAIL  open backing: %s\n", strerror(errno));
		checks++;
		goto report;
	}
	ctl = open("/dev/loop-control", O_RDWR);
	if (ctl < 0) {
		printf("FAIL  open loop-control: %s\n", strerror(errno));
		checks++;
		goto report;
	}
	number = ioctl(ctl, LOOP_CTL_GET_FREE);
	if (number < 0) {
		printf("FAIL  LOOP_CTL_GET_FREE: %s\n", strerror(errno));
		checks++;
		goto report;
	}
	snprintf(path, sizeof(path), "/dev/loop%d", number);
	loopfd = open(path, O_RDWR);
	if (loopfd < 0) {
		printf("FAIL  open %s: %s\n", path, strerror(errno));
		checks++;
		goto report;
	}
	if (ioctl(loopfd, LOOP_SET_FD, backing) < 0) {
		printf("FAIL  LOOP_SET_FD: %s\n", strerror(errno));
		checks++;
		goto report;
	}
	if (ioctl(loopfd, LOOP_SET_DIRECT_IO, 0) < 0) {
		printf("FAIL  LOOP_SET_DIRECT_IO 0: %s\n", strerror(errno));
		checks++;
		goto report;
	}
	if (ioctl(loopfd, LOOP_SET_BLOCK_SIZE, 512) < 0) {
		printf("FAIL  LOOP_SET_BLOCK_SIZE 512: %s\n", strerror(errno));
		checks++;
		goto report;
	}
	snprintf(sysfs, sizeof(sysfs), "/sys/block/loop%d/loop/dio", number);
	if (read_text(sysfs, dio, sizeof(dio)) < 0) {
		printf("FAIL  read %s: %s\n", sysfs, strerror(errno));
		checks++;
		snprintf(dio, sizeof(dio), "missing");
	}
	snprintf(sysfs, sizeof(sysfs),
		 "/sys/block/loop%d/queue/logical_block_size", number);
	if (read_text(sysfs, lbs, sizeof(lbs)) < 0) {
		printf("FAIL  read %s: %s\n", sysfs, strerror(errno));
		checks++;
		snprintf(lbs, sizeof(lbs), "missing");
	}
	snprintf(sysfs, sizeof(sysfs),
		 "/sys/block/loop%d/queue/max_sectors_kb", number);
	if (read_text(sysfs, sectors, sizeof(sectors)) < 0)
		snprintf(sectors, sizeof(sectors), "missing");
	printf("loop-short-write: queue max_sectors_kb=%s\n", sectors);
	fflush(stdout);
	note("loop direct-io is off", strcmp(dio, "0") == 0);
	note("logical block size is 512", strcmp(lbs, "512") == 0);

	{
		void *raw = NULL;

		if (posix_memalign(&raw, PAGE, WRITE_LEN) != 0) {
			note("aligned buffers", 0);
			goto report;
		}
		pat = raw;
		raw = NULL;
		if (posix_memalign(&raw, PAGE, WRITE_LEN) != 0) {
			note("aligned buffers", 0);
			goto report;
		}
		got = raw;
	}
	for (i = 0; i < WRITE_LEN; i++)
		pat[i] = (unsigned char)(0x80 | (i & 0x7f));
	memset(got, 0, WRITE_LEN);

	diofd = open(path, O_RDWR | O_DIRECT);
	if (diofd < 0) {
		printf("FAIL  open %s O_DIRECT: %s\n", path, strerror(errno));
		checks++;
		goto report;
	}
	n = pwrite(diofd, pat, WRITE_LEN, 0);
	if (n < 0) {
		pwrite_n = -errno;
		printf("FAIL  pwrite: %s\n", strerror(errno));
		checks++;
	} else {
		pwrite_n = (int)n;
	}
	n = pread(diofd, got, WRITE_LEN, 0);
	if (n < 0) {
		pread_n = -errno;
		printf("FAIL  pread: %s\n", strerror(errno));
		checks++;
	} else {
		pread_n = (int)n;
		for (i = 0; i < pread_n && i < WRITE_LEN; i++) {
			if (got[i] == pat[i])
				match++;
			if (i >= SHORT_REPLY && got[i] == 0)
				tail0++;
		}
	}
	note("pwrite returned the whole request", pwrite_n == WRITE_LEN);
	note("pread returned the whole request", pread_n == WRITE_LEN);

report:
	printf("loop-short-write: result kernel=%s pwrite=%d pread=%d match=%d tail0=%d dio=%s lbs=%s\n",
	       mode[0] ? mode : "missing", pwrite_n, pread_n, match, tail0,
	       dio[0] ? dio : "missing", lbs[0] ? lbs : "missing");
	fflush(stdout);
	free(pat);
	free(got);
	if (diofd >= 0)
		close(diofd);
	if (loopfd >= 0) {
		ioctl(loopfd, LOOP_CLR_FD, 0);
		close(loopfd);
	}
	if (ctl >= 0)
		close(ctl);
	if (backing >= 0)
		close(backing);
	return checks;
}

static int child_main(int dev)
{
	char opts[128];
	int mounted = 0;
	int rc;

	if (mkdir("/mnt", 0755) < 0 && errno != EEXIST) {
		printf("FAIL  mkdir /mnt: %s\n", strerror(errno));
		return 1;
	}
	snprintf(opts, sizeof(opts),
		 "fd=%d,rootmode=%o,user_id=0,group_id=0,default_permissions",
		 dev, S_IFDIR | 0755);
	if (mount("loop-short", "/mnt", "fuse", MS_NOSUID | MS_NODEV, opts) < 0) {
		printf("FAIL  mount: %s\n", strerror(errno));
		fflush(stdout);
		return 1;
	}
	mounted = 1;
	close(dev);
	rc = child_tests();
	fflush(stdout);
	if (mounted && umount("/mnt") < 0) {
		printf("FAIL  umount: %s\n", strerror(errno));
		rc++;
	}
	fflush(stdout);
	return rc;
}

int main(void)
{
	int dev;
	pid_t pid;
	int status = 1;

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
	if (pid == 0)
		_exit(child_main(dev) == 0 ? 0 : 1);
	serve(dev);
	close(dev);
	if (waitpid(pid, &status, 0) < 0)
		note("wait for the tester", 0);
	else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
		note("the tester exited 0", 0);
	note("the daemon saw at least one write", write_count >= 1);
	printf("loop-short-write: daemon %d checks failed\n", checks);
	fflush(stdout);
	return checks == 0 ? 0 : 1;
}
