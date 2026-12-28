/* A congested FUSE read across a split readahead window.
 *
 * The file is 21 pages. The daemon answers FUSE_INIT with max_background
 * 1 and congestion_threshold 1, and the bdi window is 32 pages, so the
 * async tail starts at page 16. Page 10 is read first, with random
 * advice, and stays cached. A sequential fault at page 0 then builds
 * one window and splits it around that page.
 *
 * Pages 0-9 are one background read. With one background slot, pages
 * 11-20 stay queued until that read is answered. The daemon waits
 * before answering it, so the congestion check has already run. Without
 * the fix the second fragment is dropped, and the async tail is never
 * requested. With the fix the daemon receives pages 11-20, which
 * include pages 16-20.
 *
 * Every read the daemon sees is printed as one line:
 *   fuse-ra: READ offset=<bytes> length=<bytes>
 */
#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "linux/fuse.h"

/* sys/mount.h pulls linux/mount.h. The kernel uapi copy of that header
 * warns when a userspace file includes it, so the calls are declared here.
 */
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
_Static_assert(sizeof(struct fuse_read_in) == 40, "fuse_read_in");
_Static_assert(sizeof(struct fuse_attr) == 88, "fuse_attr");
_Static_assert(sizeof(struct fuse_entry_out) == 128, "fuse_entry_out");
_Static_assert(sizeof(struct fuse_attr_out) == 104, "fuse_attr_out");
_Static_assert(sizeof(struct fuse_open_out) == 24, "fuse_open_out");
_Static_assert(sizeof(struct fuse_statfs_out) == 80, "fuse_statfs_out");
_Static_assert(offsetof(struct fuse_init_out, max_background) == 16, "bg");
_Static_assert(offsetof(struct fuse_init_out, congestion_threshold) == 18,
	       "cg");
_Static_assert(offsetof(struct fuse_read_in, offset) == 8, "read offset");
_Static_assert(offsetof(struct fuse_read_in, size) == 16, "read size");

enum {
	RA_PAGE = 4096,
	FILE_PAGES = 21,
	CACHED_INDEX = 10,
	RA_PAGES = 32,
	ASYNC_INDEX = 16,
	HOLD_MS = 5000,
	DRAIN_MS = 2000,
	QUIET_MS = 500,
	FILE_NODE = 2,
};

enum {
	PH_WAIT = 0,
	PH_LIVE,
	PH_HOLD,
	PH_DRAIN,
	PH_SERVE,
};

struct held_read {
	uint64_t unique;
	uint64_t offset;
	uint32_t size;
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

static int cover_pages(uint64_t offset, uint32_t length, uint64_t *bits)
{
	uint64_t first, count, i;

	if (length == 0 || (offset % RA_PAGE) != 0 || (length % RA_PAGE) != 0)
		return -1;
	first = offset / RA_PAGE;
	count = (uint64_t)length / RA_PAGE;
	if (first > 63 || count > 64 || first + count > 64)
		return -1;
	for (i = 0; i < count; i++)
		*bits |= 1ull << (first + i);
	return 0;
}

static void print_pages(const char *label, uint64_t bits)
{
	int i, any = 0;

	printf("fuse-ra: %s", label);
	for (i = 0; i < 64; i++) {
		if (bits & (1ull << i)) {
			printf(" %d", i);
			any = 1;
		}
	}
	if (!any)
		printf(" none");
	printf("\n");
	fflush(stdout);
}

static uint64_t pages_through(int last)
{
	if (last < 0)
		return 0;
	if (last >= 63)
		return ~0ull;
	return (1ull << (last + 1)) - 1;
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
	attr->blksize = RA_PAGE;
	attr->atime = 1700000000;
	attr->mtime = 1700000000;
	attr->ctime = 1700000000;
}

static int reply_attr(int fd, uint64_t unique, uint64_t node)
{
	struct fuse_attr_out out;
	uint64_t size = (uint64_t)FILE_PAGES * RA_PAGE;

	memset(&out, 0, sizeof(out));
	out.attr_valid = 3600;
	if (node == FUSE_ROOT_ID)
		fill_attr(&out.attr, node, 0, S_IFDIR | 0755);
	else if (node == FILE_NODE)
		fill_attr(&out.attr, node, size, S_IFREG | 0644);
	else
		return reply_err(fd, unique, ENOENT);
	return reply_payload(fd, unique, &out, sizeof(out));
}

static int reply_lookup(int fd, uint64_t unique, const char *name)
{
	struct fuse_entry_out out;
	uint64_t size = (uint64_t)FILE_PAGES * RA_PAGE;

	if (strcmp(name, "data") != 0)
		return reply_err(fd, unique, ENOENT);
	memset(&out, 0, sizeof(out));
	out.nodeid = FILE_NODE;
	out.generation = 1;
	out.entry_valid = 3600;
	out.attr_valid = 3600;
	fill_attr(&out.attr, FILE_NODE, size, S_IFREG | 0644);
	return reply_payload(fd, unique, &out, sizeof(out));
}

static int reply_open(int fd, uint64_t unique)
{
	struct fuse_open_out out;

	memset(&out, 0, sizeof(out));
	out.fh = 1;
	return reply_payload(fd, unique, &out, sizeof(out));
}

static int reply_statfs(int fd, uint64_t unique)
{
	struct fuse_statfs_out out;

	memset(&out, 0, sizeof(out));
	out.st.bsize = RA_PAGE;
	out.st.frsize = RA_PAGE;
	out.st.namelen = 255;
	out.st.blocks = 1024;
	out.st.bfree = 1024;
	out.st.bavail = 1024;
	out.st.files = 2;
	return reply_payload(fd, unique, &out, sizeof(out));
}

static int reply_init(int fd, uint64_t unique, const struct fuse_init_in *in)
{
	struct fuse_init_out out;

	memset(&out, 0, sizeof(out));
	out.major = in->major;
	out.minor = in->minor;
	out.max_readahead = RA_PAGES * RA_PAGE;
	out.flags = FUSE_ASYNC_READ | FUSE_ATOMIC_O_TRUNC | FUSE_BIG_WRITES |
		    FUSE_MAX_PAGES;
	out.max_background = 1;
	out.congestion_threshold = 1;
	out.max_write = 4096;
	out.time_gran = 1;
	out.max_pages = 32;
	printf("fuse-ra: INIT minor=%u max_background=1 congestion_threshold=1\n",
	       in->minor);
	fflush(stdout);
	return reply_payload(fd, unique, &out, sizeof(out));
}

static int reply_held(int fd, struct held_read *held, int nheld)
{
	int i;

	for (i = 0; i < nheld; i++) {
		if (reply_payload(fd, held[i].unique, NULL, held[i].size) < 0)
			return -1;
	}
	return 0;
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
	p = strstr(buf, "fuse_ra.kernel=");
	if (!p)
		return;
	p += strlen("fuse_ra.kernel=");
	while (p[i] && p[i] != ' ' && p[i] != '\n' && i + 1 < n) {
		out[i] = p[i];
		i++;
	}
	out[i] = 0;
}

static int serve(int dev, uint32_t *minor_out)
{
	unsigned char buf[8192];
	struct held_read held[8];
	int nheld = 0;
	int phase = PH_WAIT;
	long long start = now_ms();
	long long deadline = 0;
	long long drain_end = 0;
	long long serve_start = 0;
	uint64_t precache_bits = 0;
	uint64_t ra_bits = 0;
	uint64_t late_bits = 0;
	int precache_reads = 0;
	int ra_reads = 0;
	int late_reads = 0;
	int bad_align = 0;
	uint32_t minor = 0;
	char mode[16];
	uint64_t head = pages_through(CACHED_INDEX - 1);
	uint64_t tail = pages_through(FILE_PAGES - 1) & ~pages_through(CACHED_INDEX);
	uint64_t async = pages_through(FILE_PAGES - 1) & ~pages_through(ASYNC_INDEX - 1);
	uint64_t expect;

	kernel_arg(mode, sizeof(mode));
	printf("fuse-ra: kernel=%s\n", mode[0] ? mode : "missing");
	fflush(stdout);

	for (;;) {
		struct pollfd pfd;
		int timeout;
		int pr;
		ssize_t n;
		struct fuse_in_header in;
		const unsigned char *arg;
		long long t = now_ms();

		if (phase == PH_WAIT || phase == PH_LIVE) {
			if (t - start > 60000) {
				note("the sequential read arrived", 0);
				break;
			}
			timeout = 1000;
		} else if (phase == PH_HOLD || phase == PH_DRAIN) {
			timeout = (int)(deadline - t);
			if (timeout < 0)
				timeout = 0;
		} else {
			if (t - serve_start > 30000)
				break;
			timeout = 1000;
		}

		pfd.fd = dev;
		pfd.events = POLLIN;
		pr = poll(&pfd, 1, timeout);
		if (pr < 0) {
			if (errno == EINTR)
				continue;
			note("poll on /dev/fuse", 0);
			break;
		}
		if (pr == 0) {
			if (phase == PH_HOLD) {
				printf("fuse-ra: replied to %d held read(s)\n", nheld);
				fflush(stdout);
				if (reply_held(dev, held, nheld) < 0) {
					note("reply to the head read", 0);
					break;
				}
				nheld = 0;
				phase = PH_DRAIN;
				drain_end = now_ms() + DRAIN_MS;
				deadline = drain_end;
			} else if (phase == PH_DRAIN) {
				if (nheld && reply_held(dev, held, nheld) < 0) {
					note("reply to the tail read", 0);
					break;
				}
				nheld = 0;
				phase = PH_SERVE;
				serve_start = now_ms();
				printf("fuse-ra: readahead closed\n");
				fflush(stdout);
			}
			continue;
		}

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
			minor = init_in.minor;
			if (reply_init(dev, in.unique, &init_in) < 0) {
				note("INIT reply", 0);
				break;
			}
			phase = PH_LIVE;
			continue;
		}

		if (in.opcode == FUSE_READ) {
			struct fuse_read_in rd;
			int precache;
			uint64_t *bits;

			if (in.len < sizeof(in) + sizeof(rd)) {
				note("short READ", 0);
				break;
			}
			memcpy(&rd, arg, sizeof(rd));
			printf("fuse-ra: READ offset=%llu length=%u\n",
			       (unsigned long long)rd.offset, rd.size);
			fflush(stdout);
			precache = phase == PH_LIVE &&
				   rd.offset == (uint64_t)CACHED_INDEX * RA_PAGE &&
				   rd.size == RA_PAGE;
			if (precache) {
				bits = &precache_bits;
				precache_reads++;
				if (cover_pages(rd.offset, rd.size, bits) < 0)
					bad_align = 1;
				if (reply_payload(dev, in.unique, NULL, rd.size) < 0) {
					note("precache reply", 0);
					break;
				}
				continue;
			}
			if (phase == PH_SERVE) {
				late_reads++;
				if (cover_pages(rd.offset, rd.size, &late_bits) < 0)
					bad_align = 1;
				if (reply_payload(dev, in.unique, NULL, rd.size) < 0) {
					note("late read reply", 0);
					break;
				}
				continue;
			}
			if (nheld == 8) {
				note("too many held reads", 0);
				break;
			}
			if (cover_pages(rd.offset, rd.size, &ra_bits) < 0)
				bad_align = 1;
			ra_reads++;
			held[nheld].unique = in.unique;
			held[nheld].offset = rd.offset;
			held[nheld].size = rd.size;
			nheld++;
			if (phase == PH_LIVE) {
				phase = PH_HOLD;
				deadline = now_ms() + HOLD_MS;
			} else if (phase == PH_DRAIN) {
				long long quiet = now_ms() + QUIET_MS;

				deadline = quiet < drain_end ? quiet : drain_end;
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
		if (in.opcode == FUSE_STATFS) {
			if (reply_statfs(dev, in.unique) < 0)
				break;
			continue;
		}
		if (in.opcode == FUSE_FLUSH || in.opcode == FUSE_RELEASE ||
		    in.opcode == FUSE_FSYNC || in.opcode == FUSE_ACCESS ||
		    in.opcode == FUSE_INTERRUPT) {
			if (reply_payload(dev, in.unique, NULL, 0) < 0)
				break;
			continue;
		}
		if (reply_err(dev, in.unique, ENOSYS) < 0)
			break;
	}

	if (nheld)
		reply_held(dev, held, nheld);
	*minor_out = minor;

	print_pages("pages", ra_bits);
	printf("fuse-ra: async-tail %s\n",
	       (ra_bits & async) == async ? "yes" : "no");
	fflush(stdout);

	note("INIT minor can carry the limits", minor >= 13);
	note("one precache read of the middle page",
	     precache_reads == 1 && precache_bits == (1ull << CACHED_INDEX));
	note("reads are whole pages", !bad_align);
	note("no read after the window closed", late_reads == 0 && late_bits == 0);
	if (strcmp(mode, "old") == 0) {
		expect = head;
		note("readahead stops short of the async tail", ra_bits == expect);
	} else if (strcmp(mode, "new") == 0) {
		expect = head | tail;
		note("readahead requests every page including the async tail",
		     ra_bits == expect && (ra_bits & async) == async);
	} else {
		expect = 0;
		note("kernel mode is old or new", 0);
	}
	print_pages("expect", expect);
	return 0;
}

static int write_sysfs(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY);
	size_t len;
	ssize_t n;

	if (fd < 0)
		return -1;
	len = strlen(text);
	n = write(fd, text, len);
	close(fd);
	return n == (ssize_t)len ? 0 : -1;
}

static int read_sysfs_uint(const char *path, unsigned *out)
{
	char buf[64];
	char *end = NULL;
	int fd = open(path, O_RDONLY);
	ssize_t n;
	unsigned long v;

	if (fd < 0)
		return -1;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return -1;
	buf[n] = 0;
	v = strtoul(buf, &end, 10);
	if (end == buf)
		return -1;
	*out = (unsigned)v;
	return 0;
}

static int set_readahead(void)
{
	FILE *fp;
	char line[512];
	char path[160];
	char text[32];
	unsigned kb = 0;
	int found = 0;

	fp = fopen("/proc/self/mountinfo", "r");
	if (!fp)
		return -1;
	while (fgets(line, sizeof(line), fp)) {
		char maj[64], root[64], mnt[64];

		if (sscanf(line, "%*u %*u %63s %63s %63s", maj, root, mnt) == 3 &&
		    strcmp(mnt, "/mnt") == 0) {
			snprintf(path, sizeof(path),
				 "/sys/class/bdi/%s/read_ahead_kb", maj);
			found = 1;
			break;
		}
	}
	fclose(fp);
	if (!found)
		return -1;
	snprintf(text, sizeof(text), "%u\n",
		 (unsigned)(RA_PAGES * RA_PAGE / 1024));
	if (write_sysfs(path, text) < 0)
		return -1;
	if (read_sysfs_uint(path, &kb) < 0)
		return -1;
	printf("fuse-ra: read_ahead_kb=%u\n", kb);
	fflush(stdout);
	return kb == (unsigned)(RA_PAGES * RA_PAGE / 1024) ? 0 : -1;
}

static int read_one_conn(const char *dir, const char *name, unsigned *out)
{
	char path[512];

	snprintf(path, sizeof(path), "%s/%s", dir, name);
	return read_sysfs_uint(path, out);
}

static int read_limits(void)
{
	DIR *dp;
	struct dirent *de;
	unsigned bg = 0, cg = 0;
	int found = 0;

	if (mkdir("/sys/fs/fuse", 0755) < 0 && errno != EEXIST)
		return -1;
	if (mount("fusectl", "/sys/fs/fuse", "fusectl", 0, NULL) < 0 &&
	    errno != EBUSY)
		return -1;
	dp = opendir("/sys/fs/fuse");
	if (!dp)
		return -1;
	while ((de = readdir(dp)) != NULL) {
		char dir[288];
		unsigned one_bg, one_cg;

		if (de->d_name[0] == '.')
			continue;
		snprintf(dir, sizeof(dir), "/sys/fs/fuse/%s", de->d_name);
		if (read_one_conn(dir, "max_background", &one_bg) < 0)
			continue;
		if (read_one_conn(dir, "congestion_threshold", &one_cg) < 0)
			continue;
		bg = one_bg;
		cg = one_cg;
		found = 1;
		break;
	}
	closedir(dp);
	if (!found)
		return -1;
	printf("fuse-ra: max_background=%u\n", bg);
	printf("fuse-ra: congestion_threshold=%u\n", cg);
	fflush(stdout);
	return bg == 1 && cg == 1 ? 0 : -1;
}

static int child_io(void)
{
	int fd;
	unsigned char page[RA_PAGE];
	ssize_t n;
	size_t maplen = (size_t)FILE_PAGES * RA_PAGE;
	void *p;
	unsigned char byte;

	fd = open("/mnt/data", O_RDONLY);
	if (fd < 0) {
		printf("FAIL  open /mnt/data: %s\n", strerror(errno));
		return -1;
	}
	if (posix_fadvise(fd, 0, 0, POSIX_FADV_RANDOM) != 0) {
		printf("FAIL  random advice: %s\n", strerror(errno));
		close(fd);
		return -1;
	}
	n = pread(fd, page, sizeof(page), (off_t)CACHED_INDEX * RA_PAGE);
	if (n != (ssize_t)sizeof(page)) {
		printf("FAIL  precache read returned %zd\n", n);
		close(fd);
		return -1;
	}
	if (posix_fadvise(fd, 0, 0, POSIX_FADV_NORMAL) != 0) {
		printf("FAIL  normal advice: %s\n", strerror(errno));
		close(fd);
		return -1;
	}
	p = mmap(NULL, maplen, PROT_READ, MAP_PRIVATE, fd, 0);
	if (p == MAP_FAILED) {
		printf("FAIL  mmap: %s\n", strerror(errno));
		close(fd);
		return -1;
	}
	if (madvise(p, maplen, MADV_SEQUENTIAL) != 0) {
		printf("FAIL  sequential advice: %s\n", strerror(errno));
		munmap(p, maplen);
		close(fd);
		return -1;
	}
	byte = ((volatile unsigned char *)p)[0];
	printf("fuse-ra: child byte=%u\n", byte);
	fflush(stdout);
	munmap(p, maplen);
	close(fd);
	return 0;
}

static int child_main(int dev)
{
	char opts[128];
	int mounted = 0;
	int rc = 1;

	if (mkdir("/mnt", 0755) < 0 && errno != EEXIST) {
		printf("FAIL  mkdir /mnt: %s\n", strerror(errno));
		return 1;
	}
	snprintf(opts, sizeof(opts),
		 "fd=%d,rootmode=%o,user_id=0,group_id=0,default_permissions",
		 dev, S_IFDIR | 0755);
	if (mount("fuse-ra", "/mnt", "fuse", MS_NOSUID | MS_NODEV, opts) < 0) {
		printf("FAIL  mount: %s\n", strerror(errno));
		fflush(stdout);
		return 1;
	}
	mounted = 1;
	close(dev);
	if (set_readahead() < 0) {
		printf("FAIL  read_ahead_kb\n");
		goto out;
	}
	if (read_limits() < 0) {
		printf("FAIL  max_background or congestion_threshold\n");
		goto out;
	}
	if (child_io() < 0)
		goto out;
	rc = 0;
out:
	fflush(stdout);
	if (mounted && umount("/mnt") < 0)
		printf("FAIL  umount: %s\n", strerror(errno));
	fflush(stdout);
	return rc;
}

int main(void)
{
	int dev;
	pid_t pid;
	int status = 1;
	uint32_t minor = 0;
	int child_ok = 0;

	setvbuf(stdout, NULL, _IOLBF, 0);
	dev = open("/dev/fuse", O_RDWR);
	if (dev < 0) {
		printf("FAIL  open /dev/fuse: %s\n", strerror(errno));
		printf("fuse-ra test: 1 checks failed\n");
		return 1;
	}
	/*
	 * A read before the mount returns EPERM unless the device is
	 * marked for synchronous INIT. The mount then waits for the
	 * INIT reply, which is where max_background is set.
	 */
	if (ioctl(dev, FUSE_DEV_IOC_SYNC_INIT) < 0) {
		printf("FAIL  FUSE_DEV_IOC_SYNC_INIT: %s\n", strerror(errno));
		printf("fuse-ra test: 1 checks failed\n");
		return 1;
	}
	pid = fork();
	if (pid < 0) {
		printf("FAIL  fork: %s\n", strerror(errno));
		printf("fuse-ra test: 1 checks failed\n");
		return 1;
	}
	if (pid == 0) {
		int rc = child_main(dev);

		exit(rc == 0 ? 0 : 1);
	}
	serve(dev, &minor);
	if (waitpid(pid, &status, 0) < 0)
		note("wait for the reader", 0);
	else if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
		child_ok = 1;
	note("the reader exited 0", child_ok);
	printf("fuse-ra test: %d checks failed\n", checks);
	fflush(stdout);
	return checks == 0 ? 0 : 1;
}
