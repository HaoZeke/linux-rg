/* Short writeback reply, and a store into a bad inode.
 *
 * The daemon answers FUSE_INIT with FUSE_WRITEBACK_CACHE. There is no
 * writeback mount option on this kernel: the flag in the INIT reply is
 * what turns the cache on.
 *
 * "short" is one page. The guest writes that page and fsyncs. The
 * daemon answers the writeback FUSE_WRITE with error 0 and a size of
 * half the request, and prints
 *   fuse-wb: WRITE file=short offset=<bytes> length=<bytes> cache=<0|1> reply=<bytes>
 * Without the fix the page is marked clean and fsync returns 0. With
 * the fix the mapping records -EIO and fsync returns it. The tail is
 * not sent again on either kernel.
 *
 * "bad" is one page. The guest reads it, then a forced statx makes the
 * daemon answer GETATTR with a directory mode. The kernel marks the
 * inode bad. A store into the shared mapping then raises SIGBUS with
 * the fix, and succeeds without it.
 *
 * The guest prints one result line:
 *   RESULT pwrite=<bytes> pread=<bytes> fsync_errno=<n> mark_errno=<n> sigbus=<0|1|2>
 */
#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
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
_Static_assert(offsetof(struct fuse_write_in, write_flags) == 20, "write flags");
_Static_assert(offsetof(struct fuse_write_out, size) == 0, "write out size");

enum {
	PAGE = 4096,
	FILE_SIZE = PAGE,
	SHORT_NODE = 2,
	BAD_NODE = 3,
	SERVE_MS = 90000,
};

static int checks;
static int bad_armed;
static int short_count;
static int short_tail;
static unsigned long long short_offset;
static unsigned int short_length;
static unsigned int short_reply;
static unsigned int short_cache;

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

static uint32_t node_mode(uint64_t node, int marking)
{
	if (node == FUSE_ROOT_ID)
		return S_IFDIR | 0755;
	if (node == BAD_NODE && marking)
		return S_IFDIR | 0755;
	return S_IFREG | 0644;
}

static int known_node(uint64_t node)
{
	return node == FUSE_ROOT_ID || node == SHORT_NODE || node == BAD_NODE;
}

static const char *node_name(uint64_t node)
{
	if (node == SHORT_NODE)
		return "short";
	if (node == BAD_NODE)
		return "bad";
	if (node == FUSE_ROOT_ID)
		return "root";
	return "other";
}

static int reply_attr(int fd, uint64_t unique, uint64_t node, int allow_mark)
{
	struct fuse_attr_out out;
	int marking = 0;

	if (!known_node(node))
		return reply_err(fd, unique, ENOENT);
	if (allow_mark && node == BAD_NODE && bad_armed == 1) {
		marking = 1;
		bad_armed = 2;
		printf("fuse-wb: GETATTR file=bad mode=dir\n");
		fflush(stdout);
	}
	memset(&out, 0, sizeof(out));
	out.attr_valid = 3600;
	fill_attr(&out.attr, node, node == FUSE_ROOT_ID ? 0 : FILE_SIZE,
		  node_mode(node, marking));
	return reply_payload(fd, unique, &out, sizeof(out));
}

static int reply_statx(int fd, uint64_t unique, uint64_t node)
{
	struct fuse_statx_out out;
	int marking = 0;
	uint32_t mode;

	if (!known_node(node))
		return reply_err(fd, unique, ENOENT);
	if (node == BAD_NODE && bad_armed == 1) {
		marking = 1;
		bad_armed = 2;
		printf("fuse-wb: STATX file=bad mode=dir\n");
		fflush(stdout);
	}
	mode = node_mode(node, marking);
	memset(&out, 0, sizeof(out));
	out.attr_valid = 3600;
	out.stat.mask = STATX_TYPE | STATX_MODE | STATX_SIZE | STATX_INO |
			STATX_NLINK;
	out.stat.blksize = PAGE;
	out.stat.nlink = S_ISDIR(mode) ? 2 : 1;
	out.stat.mode = (uint16_t)mode;
	out.stat.ino = node;
	out.stat.size = node == FUSE_ROOT_ID ? 0 : FILE_SIZE;
	return reply_payload(fd, unique, &out, sizeof(out));
}

static int reply_lookup(int fd, uint64_t unique, const char *name)
{
	struct fuse_entry_out out;
	uint64_t node;

	if (strcmp(name, "short") == 0)
		node = SHORT_NODE;
	else if (strcmp(name, "bad") == 0)
		node = BAD_NODE;
	else
		return reply_err(fd, unique, ENOENT);
	memset(&out, 0, sizeof(out));
	out.nodeid = node;
	out.generation = 1;
	out.entry_valid = 3600;
	out.attr_valid = 3600;
	fill_attr(&out.attr, node, FILE_SIZE, S_IFREG | 0644);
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
	out.flags = FUSE_ASYNC_READ | FUSE_ATOMIC_O_TRUNC | FUSE_BIG_WRITES |
		    FUSE_WRITEBACK_CACHE | FUSE_MAX_PAGES;
	out.max_background = 12;
	out.congestion_threshold = 9;
	out.max_write = PAGE;
	out.time_gran = 1;
	out.max_pages = 1;
	printf("fuse-wb: INIT minor=%u writeback=1 max_write=%u\n", in->minor,
	       out.max_write);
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
	p = strstr(buf, "fusewb.kernel=");
	if (!p)
		return;
	p += strlen("fusewb.kernel=");
	while (p[i] && p[i] != ' ' && p[i] != '\n' && i + 1 < n) {
		out[i] = p[i];
		i++;
	}
	out[i] = 0;
}

static int handle_write(int fd, uint64_t unique, uint64_t node,
			const unsigned char *arg, uint32_t arglen)
{
	struct fuse_write_in wr;
	struct fuse_write_out out;
	uint32_t reply;

	if (arglen < sizeof(wr))
		return reply_err(fd, unique, EIO);
	memcpy(&wr, arg, sizeof(wr));
	reply = wr.size;
	if (node == SHORT_NODE && (wr.write_flags & FUSE_WRITE_CACHE))
		reply = wr.size / 2;
	memset(&out, 0, sizeof(out));
	out.size = reply;
	printf("fuse-wb: WRITE file=%s offset=%llu length=%u cache=%u reply=%u\n",
	       node_name(node), (unsigned long long)wr.offset, wr.size,
	       (wr.write_flags & FUSE_WRITE_CACHE) ? 1u : 0u, reply);
	fflush(stdout);
	if (node == SHORT_NODE) {
		if (short_count == 0) {
			short_offset = wr.offset;
			short_length = wr.size;
			short_reply = reply;
			short_cache = (wr.write_flags & FUSE_WRITE_CACHE) ? 1u : 0u;
		}
		short_count++;
		if (wr.offset != 0 || short_count != 1)
			short_tail = 1;
	}
	return reply_payload(fd, unique, &out, sizeof(out));
}

static int serve(int dev)
{
	unsigned char buf[65536];
	long long start = now_ms();
	char mode[16];

	kernel_arg(mode, sizeof(mode));
	printf("fuse-wb: kernel=%s\n", mode[0] ? mode : "missing");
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
			if (reply_attr(dev, in.unique, in.nodeid, 1) < 0)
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
			struct fuse_read_in rd;

			if (arglen < sizeof(rd)) {
				note("short READ", 0);
				break;
			}
			memcpy(&rd, arg, sizeof(rd));
			if (in.nodeid == BAD_NODE && bad_armed < 1)
				bad_armed = 1;
			if (rd.size > 65536) {
				if (reply_err(dev, in.unique, EIO) < 0)
					break;
				continue;
			}
			if (reply_payload(dev, in.unique, NULL, rd.size) < 0)
				break;
			continue;
		}
		if (in.opcode == FUSE_WRITE) {
			if (handle_write(dev, in.unique, in.nodeid, arg, arglen) < 0)
				break;
			continue;
		}
		if (in.opcode == FUSE_SETATTR) {
			if (reply_attr(dev, in.unique, in.nodeid, 0) < 0)
				break;
			continue;
		}
		if (in.opcode == FUSE_FLUSH || in.opcode == FUSE_RELEASE ||
		    in.opcode == FUSE_FSYNC || in.opcode == FUSE_ACCESS ||
		    in.opcode == FUSE_INTERRUPT || in.opcode == FUSE_STATFS) {
			if (in.opcode == FUSE_STATFS) {
				struct fuse_statfs_out st;

				memset(&st, 0, sizeof(st));
				st.st.bsize = PAGE;
				st.st.frsize = PAGE;
				st.st.namelen = 255;
				st.st.blocks = 1024;
				st.st.bfree = 1024;
				st.st.bavail = 1024;
				st.st.files = 3;
				if (reply_payload(dev, in.unique, &st, sizeof(st)) < 0)
					break;
				continue;
			}
			if (reply_payload(dev, in.unique, NULL, 0) < 0)
				break;
			continue;
		}
		printf("fuse-wb: opcode=%u node=%llu\n", in.opcode,
		       (unsigned long long)in.nodeid);
		fflush(stdout);
		if (reply_err(dev, in.unique, ENOSYS) < 0)
			break;
	}

	printf("fuse-wb: short_count=%d offset=%llu length=%u reply=%u cache=%u tail=%d\n",
	       short_count, short_offset, short_length, short_reply, short_cache,
	       short_tail);
	fflush(stdout);
	note("one writeback of the short file",
	     short_count == 1 && short_tail == 0 && short_offset == 0 &&
		     short_length == PAGE && short_reply == PAGE / 2 &&
		     short_cache == 1);
	return 0;
}

static int child_tests(void)
{
	char mode[16];
	unsigned char page[PAGE];
	int fd;
	ssize_t n;
	int fsync_errno = 0;
	int mark_errno = 0;
	int pread_n = -1;
	int pwrite_n = -1;
	int sigbus = 2;
	void *map;
	pid_t pid;
	int status;
	struct statx sx;

	kernel_arg(mode, sizeof(mode));
	memset(page, 0xa5, sizeof(page));
	fd = open("/mnt/short", O_RDWR);
	if (fd < 0) {
		printf("FAIL  open short: %s\n", strerror(errno));
		checks++;
		return checks;
	}
	n = pwrite(fd, page, PAGE, 0);
	if (n < 0) {
		pwrite_n = -errno;
		printf("FAIL  pwrite: %s\n", strerror(errno));
	} else {
		pwrite_n = (int)n;
	}
	if (fsync(fd) < 0)
		fsync_errno = errno;
	close(fd);

	fd = open("/mnt/bad", O_RDWR);
	if (fd < 0) {
		printf("FAIL  open bad: %s\n", strerror(errno));
		checks++;
		goto report;
	}
	n = pread(fd, page, PAGE, 0);
	if (n < 0) {
		pread_n = -errno;
		printf("FAIL  pread: %s\n", strerror(errno));
	} else {
		pread_n = (int)n;
	}
	map = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (map == MAP_FAILED) {
		printf("FAIL  mmap: %s\n", strerror(errno));
		checks++;
		close(fd);
		goto report;
	}
	memset(&sx, 0, sizeof(sx));
	if (statx(fd, "", AT_EMPTY_PATH | AT_STATX_FORCE_SYNC, STATX_TYPE,
		  &sx) < 0)
		mark_errno = errno;
	pid = fork();
	if (pid < 0) {
		printf("FAIL  fork for the store: %s\n", strerror(errno));
		checks++;
		sigbus = 2;
	} else if (pid == 0) {
		volatile unsigned char *p = map;

		*p = 0x5a;
		_exit(0);
	} else if (waitpid(pid, &status, 0) < 0) {
		sigbus = 2;
	} else if (WIFSIGNALED(status) && WTERMSIG(status) == SIGBUS) {
		sigbus = 1;
	} else if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
		sigbus = 0;
	} else {
		sigbus = 2;
	}
	munmap(map, PAGE);
	close(fd);

report:
	printf("RESULT pwrite=%d pread=%d fsync_errno=%d mark_errno=%d sigbus=%d\n",
	       pwrite_n, pread_n, fsync_errno, mark_errno, sigbus);
	fflush(stdout);
	note("pwrite stored one page", pwrite_n == PAGE);
	note("pread filled one page", pread_n == PAGE);
	note("statx marked the inode bad", mark_errno == EIO);
	if (strcmp(mode, "old") == 0) {
		note("fsync accepts the short writeback", fsync_errno == 0);
		note("the store into the bad inode completes", sigbus == 0);
	} else if (strcmp(mode, "new") == 0) {
		note("fsync reports the short writeback", fsync_errno == EIO);
		note("the store into the bad inode raises SIGBUS", sigbus == 1);
	} else {
		note("kernel mode is old or new", 0);
	}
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
	if (mount("fuse-wb", "/mnt", "fuse", MS_NOSUID | MS_NODEV, opts) < 0) {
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
		printf("fuse-wb test: 1 checks failed\n");
		return 1;
	}
	/*
	 * A read before the mount returns EPERM unless the device is
	 * marked for synchronous INIT. The mount then waits for the
	 * INIT reply, which is where writeback is turned on.
	 */
	if (ioctl(dev, FUSE_DEV_IOC_SYNC_INIT) < 0) {
		printf("FAIL  FUSE_DEV_IOC_SYNC_INIT: %s\n", strerror(errno));
		printf("fuse-wb test: 1 checks failed\n");
		return 1;
	}
	pid = fork();
	if (pid < 0) {
		printf("FAIL  fork: %s\n", strerror(errno));
		printf("fuse-wb test: 1 checks failed\n");
		return 1;
	}
	if (pid == 0)
		exit(child_main(dev) == 0 ? 0 : 1);
	serve(dev);
	close(dev);
	if (waitpid(pid, &status, 0) < 0)
		note("wait for the tester", 0);
	else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
		note("the tester exited 0", 0);
	printf("fuse-wb test: %d checks failed\n", checks);
	fflush(stdout);
	return checks == 0 ? 0 : 1;
}
