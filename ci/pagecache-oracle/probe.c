// SPDX-License-Identifier: GPL-2.0-only
/*
 * Evict and probe the page cache of four files as UID 65534, with
 * vm.pagecache_sidechannel_restrict at 0 and at 1.
 *
 * Root prepares each state and reads the truth with cachestat(2), which hides
 * nothing from root. The files are on ext4, so a page that is not cached has
 * to come from the disk. The program prints one line per file and checks each
 * number itself; it exits 1 when one is not as expected.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/io_uring.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef __NR_cachestat
#define __NR_cachestat 451
#endif

#define KNOB "/proc/sys/vm/pagecache_sidechannel_restrict"
#define PAGES 64
#define PAGE 4096
#define NOBODY 65534

struct range { __u64 off, len; };
struct stat_cache { __u64 cache, dirty, writeback, evicted, recently; };

struct target {
	const char *name;
	const char *path;	/* what the unprivileged process opens */
	const char *disk;	/* the same data on ext4, where it is cached */
	uid_t owner;
	mode_t mode;
	int foreign;		/* UID 65534 neither owns nor could write it */
	int no_nowait;		/* overlayfs has no RWF_NOWAIT */
};

static const struct target targets[] = {
	{ "root-0644", "/disk/root", "/disk/root", 0, 0644, 1, 0 },
	{ "overlay-root-0644", "/merged/lib", "/disk/lower/lib", 0, 0644, 1, 1 },
	{ "root-0666", "/disk/shared", "/disk/shared", 0, 0666, 0, 0 },
	{ "own-0644", "/disk/own", "/disk/own", NOBODY, 0644, 0, 0 },
};

struct counts { int data, eagain, unsupported, other; };

/* What the unprivileged process hands back through shared memory. */
struct result {
	int fadvise;
	struct counts cold, warm, uring;
	int random_ret;
	int einval, espipe;
	int knob_open;
};

static struct result *shared;
static int failed;

static void die(const char *what)
{
	printf("oracle: FAIL %s: %s\n", what, strerror(errno));
	exit(1);
}

static void expect(int ok, const char *file, const char *what)
{
	if (ok)
		return;
	failed = 1;
	printf("oracle: FAIL %s: %s\n", file, what);
}

static int knob_write(const char *value)
{
	int fd = open(KNOB, O_WRONLY), ret;

	if (fd < 0)
		return -errno;
	ret = write(fd, value, strlen(value)) < 0 ? -errno : 0;
	close(fd);
	return ret;
}

static int knob_read(void)
{
	FILE *f = fopen(KNOB, "r");
	int value;

	if (!f || fscanf(f, "%d", &value) != 1)
		die(KNOB);
	fclose(f);
	return value;
}

static int cached(const struct target *t)
{
	struct range range = { 0, 0 };
	struct stat_cache cs;
	int fd = open(t->disk, O_RDONLY);

	if (fd < 0 || syscall(__NR_cachestat, fd, &range, &cs, 0))
		die("cachestat");
	close(fd);
	return cs.cache;
}

static void warm_up(const struct target *t)
{
	char buf[PAGE];
	int fd = open(t->disk, O_RDONLY);

	if (fd < 0)
		die(t->disk);
	while (read(fd, buf, sizeof(buf)) > 0)
		;
	close(fd);
	if (cached(t) != PAGES)
		die("the file is not in the page cache");
}

/*
 * A read with RWF_NOWAIT that returns -EAGAIN has started the disk, and a page
 * stays locked and in the cache until its read is done. Wait for those.
 */
static void cool_down(const struct target *t)
{
	int fd = open(t->disk, O_RDONLY), tries;

	if (fd < 0)
		die(t->disk);
	for (tries = 0; tries < 1000; tries++) {
		if (posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED))
			die(t->disk);
		if (!cached(t)) {
			close(fd);
			return;
		}
		usleep(10000);
	}
	errno = EBUSY;
	die("root could not evict the file");
}

static void create(const struct target *t)
{
	char buf[PAGE];
	int fd = open(t->disk, O_RDWR | O_CREAT | O_TRUNC, 0600), i;

	if (fd < 0)
		die(t->disk);
	for (i = 0; i < PAGES; i++) {
		memset(buf, 'A' + i % 26, sizeof(buf));
		if (write(fd, buf, sizeof(buf)) != sizeof(buf))
			die("write");
	}
	if (fsync(fd) || fchown(fd, t->owner, t->owner) || fchmod(fd, t->mode))
		die("fsync, fchown or fchmod");
	close(fd);
}

static void count(struct counts *c, long ret, const char *buf, int page)
{
	int i;

	if (ret == -EAGAIN) {
		c->eagain++;
		return;
	}
	if (ret == -EOPNOTSUPP) {
		c->unsupported++;
		return;
	}
	for (i = 0; ret == PAGE && i < PAGE; i++)
		if (buf[i] != 'A' + page % 26)
			ret = 0;
	if (ret == PAGE)
		c->data++;
	else
		c->other++;
}

static void probe_preadv2(int fd, struct counts *c)
{
	char buf[PAGE];
	struct iovec iov = { buf, sizeof(buf) };
	int i;

	for (i = 0; i < PAGES; i++) {
		long ret = preadv2(fd, &iov, 1, (off_t)i * PAGE, RWF_NOWAIT);

		count(c, ret < 0 ? -errno : ret, buf, i);
	}
}

/* The same flag in an io_uring request, one at a time. */
static void probe_uring(int fd, struct counts *c)
{
	struct io_uring_params p = { 0 };
	struct io_uring_sqe *sqe;
	struct io_uring_cqe *cqe;
	char *sq, *cq, buf[PAGE];
	int ring = syscall(__NR_io_uring_setup, 2, &p), i;
	unsigned int *tail, *head, mask;

	if (ring < 0)
		die("io_uring_setup");
	sq = mmap(NULL, p.sq_off.array + p.sq_entries * sizeof(int),
		  PROT_READ | PROT_WRITE, MAP_SHARED, ring, IORING_OFF_SQ_RING);
	cq = mmap(NULL, p.cq_off.cqes + p.cq_entries * sizeof(*cqe),
		  PROT_READ | PROT_WRITE, MAP_SHARED, ring, IORING_OFF_CQ_RING);
	sqe = mmap(NULL, p.sq_entries * sizeof(*sqe), PROT_READ | PROT_WRITE,
		   MAP_SHARED, ring, IORING_OFF_SQES);
	if (sq == MAP_FAILED || cq == MAP_FAILED || sqe == MAP_FAILED)
		die("mmap of the ring");
	tail = (unsigned int *)(sq + p.sq_off.tail);
	head = (unsigned int *)(cq + p.cq_off.head);
	mask = *(unsigned int *)(cq + p.cq_off.ring_mask);

	for (i = 0; i < PAGES; i++) {
		memset(sqe, 0, sizeof(*sqe));
		sqe->opcode = IORING_OP_READ;
		sqe->fd = fd;
		sqe->off = (__u64)i * PAGE;
		sqe->addr = (unsigned long)buf;
		sqe->len = PAGE;
		sqe->rw_flags = RWF_NOWAIT;
		((unsigned int *)(sq + p.sq_off.array))
			[*tail & (p.sq_entries - 1)] = 0;
		__atomic_store_n(tail, *tail + 1, __ATOMIC_RELEASE);
		if (syscall(__NR_io_uring_enter, ring, 1, 1,
			    IORING_ENTER_GETEVENTS, NULL, 0) != 1)
			die("io_uring_enter");
		cqe = (struct io_uring_cqe *)(cq + p.cq_off.cqes) +
		      (*head & mask);
		count(c, cqe->res, buf, i);
		__atomic_store_n(head, *head + 1, __ATOMIC_RELEASE);
	}
	close(ring);
}

enum step { EVICT, WARM, COLD, URING, RANDOM_MISS, ERRORS };

static void unprivileged(const struct target *t, enum step step)
{
	char buf[PAGE];
	int fd = open(t->path, O_RDONLY), pipes[2];

	if (fd < 0)
		die(t->path);
	switch (step) {
	case EVICT:
		shared->fadvise = posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
		break;
	case WARM:
		probe_preadv2(fd, &shared->warm);
		break;
	case COLD:
		posix_fadvise(fd, 0, 0, POSIX_FADV_RANDOM);
		probe_preadv2(fd, &shared->cold);
		break;
	case URING:
		posix_fadvise(fd, 0, 0, POSIX_FADV_RANDOM);
		probe_uring(fd, &shared->uring);
		break;
	case RANDOM_MISS:
		shared->random_ret = posix_fadvise(fd, 0, 0,
						   POSIX_FADV_RANDOM);
		if (pread(fd, buf, sizeof(buf), 0) != sizeof(buf))
			die("pread");
		break;
	case ERRORS:
		if (pipe(pipes))
			die("pipe");
		shared->einval = posix_fadvise(fd, 0, -1, POSIX_FADV_DONTNEED);
		shared->espipe = posix_fadvise(pipes[0], 0, 0,
					       POSIX_FADV_DONTNEED);
		shared->knob_open = open(KNOB, O_WRONLY) < 0 ? errno : 0;
		break;
	}
}

static void as_nobody(const struct target *t, enum step step)
{
	int status;
	pid_t pid;

	fflush(stdout);
	pid = fork();
	if (pid < 0)
		die("fork");
	if (!pid) {
		if (setgroups(0, NULL) || setresgid(NOBODY, NOBODY, NOBODY) ||
		    setresuid(NOBODY, NOBODY, NOBODY))
			die("setresuid");
		unprivileged(t, step);
		fflush(stdout);
		_exit(0);
	}
	if (waitpid(pid, &status, 0) != pid || status)
		die("the unprivileged process failed");
}

/* A fast disk can win the race for a page of an open file now and then. */
static void expect_cold(const struct target *t, const char *call,
			const struct counts *c, int closed)
{
	int ok = closed ? c->data == PAGES :
		 c->eagain >= PAGES / 2 && c->data + c->eagain == PAGES;

	if (ok)
		return;
	failed = 1;
	printf("oracle: FAIL %s: %s: %s\n", t->name, call, closed ?
	       "a page that is not cached did not return its data" :
	       "RWF_NOWAIT waited for the disk");
}

static void run(const struct target *t, int restricted)
{
	int closed = restricted && t->foreign, left, random_miss;

	memset(shared, 0, sizeof(*shared));

	warm_up(t);
	as_nobody(t, EVICT);
	left = cached(t);

	warm_up(t);
	as_nobody(t, WARM);

	cool_down(t);
	as_nobody(t, COLD);

	cool_down(t);
	as_nobody(t, URING);

	cool_down(t);
	as_nobody(t, RANDOM_MISS);
	random_miss = cached(t);

	as_nobody(t, ERRORS);

	printf("oracle: restrict=%d uid=%d file=%s fadvise_dontneed=%d cached_before=%d cached_after=%d\n",
	       restricted, NOBODY, t->name, shared->fadvise, PAGES, left);
	printf("oracle: restrict=%d uid=%d file=%s preadv2_nowait cold: data=%d eagain=%d unsupported=%d other=%d warm: data=%d eagain=%d unsupported=%d other=%d\n",
	       restricted, NOBODY, t->name,
	       shared->cold.data, shared->cold.eagain,
	       shared->cold.unsupported, shared->cold.other,
	       shared->warm.data, shared->warm.eagain,
	       shared->warm.unsupported, shared->warm.other);
	printf("oracle: restrict=%d uid=%d file=%s io_uring_nowait cold: data=%d eagain=%d unsupported=%d other=%d\n",
	       restricted, NOBODY, t->name, shared->uring.data,
	       shared->uring.eagain, shared->uring.unsupported,
	       shared->uring.other);
	printf("oracle: restrict=%d uid=%d file=%s fadvise_random=%d cached_by_one_read=%d\n",
	       restricted, NOBODY, t->name, shared->random_ret, random_miss);

	expect(!shared->fadvise, t->name, "POSIX_FADV_DONTNEED failed");
	expect(!shared->random_ret, t->name, "POSIX_FADV_RANDOM failed");
	expect(left == (closed ? PAGES : 0), t->name,
	       closed ? "the file was evicted" : "the file was not evicted");
	expect(random_miss == 1 || closed, t->name,
	       "POSIX_FADV_RANDOM did not limit readahead");
	expect(random_miss > 1 || !closed, t->name,
	       "POSIX_FADV_RANDOM turned readahead off");

	if (t->no_nowait) {
		expect(shared->cold.unsupported == PAGES &&
		       shared->warm.unsupported == PAGES &&
		       shared->uring.unsupported == PAGES, t->name,
		       "RWF_NOWAIT is supported now, so test it");
	} else {
		expect(shared->warm.data == PAGES, t->name,
		       "RWF_NOWAIT did not return cached data");
		expect_cold(t, "preadv2", &shared->cold, closed);
		expect_cold(t, "io_uring", &shared->uring, closed);
	}
	expect(shared->einval == EINVAL, t->name, "a bad length was accepted");
	expect(shared->espipe == ESPIPE, t->name, "a pipe was accepted");
	expect(shared->knob_open == EACCES, t->name,
	       "UID 65534 can open the sysctl for writing");
}

int main(void)
{
	size_t i;
	int value;

	setvbuf(stdout, NULL, _IOLBF, 0);
	shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE,
		      MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (shared == MAP_FAILED)
		die("mmap");

	printf("oracle: default %d\n", knob_read());
	expect(knob_read() == 1, KNOB, "the default is not 1");
	expect(knob_write("2") == -EINVAL, KNOB, "2 was accepted");

	for (i = 0; i < sizeof(targets) / sizeof(*targets); i++)
		create(&targets[i]);

	for (value = 0; value <= 1; value++) {
		if (knob_write(value ? "1" : "0") || knob_read() != value)
			die(KNOB);
		for (i = 0; i < sizeof(targets) / sizeof(*targets); i++)
			run(&targets[i], value);
	}
	printf("oracle: %s\n", failed ? "FAIL" : "ok");
	return failed;
}
