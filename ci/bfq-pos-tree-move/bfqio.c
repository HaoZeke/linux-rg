// SPDX-License-Identifier: GPL-2.0
/*
 * The reader and the device-mapper calls of ci/bfq-pos-tree-move/init. It
 * uses system calls directly, so a static libc is all it needs.
 *
 *   bfqio read DEV FIRST MORE SEED READY
 *	4 KiB direct reads of DEV. FIRST of them, in the lower half of the
 *	disk, are submitted at once, and READY is created. When MORE is 0
 *	they are waited for, and that is all. Otherwise SIGUSR1 submits MORE
 *	reads in the upper half, which BFQ serves after the first ones.
 *	From then on every read that ends is replaced by one in the upper
 *	half, until SIGTERM. Every read that was submitted is waited for.
 *	Prints the number of reads.
 *   bfqio dm create NAME DEV MAJOR:MINOR
 *	A multipath device NAME with the one path DEV, which is request-based.
 *   bfqio dm suspend|resume|remove NAME
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/aio_abi.h>
#include <linux/dm-ioctl.h>
#include <linux/fs.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>

#define BLOCK 4096
#define MAX_DEPTH 256

static volatile sig_atomic_t stop;

static void on_term(int sig)
{
	(void)sig;
	stop = 1;
}

static void die(const char *what)
{
	fprintf(stderr, "bfqio: %s: %s\n", what, strerror(errno));
	exit(1);
}

static uint64_t next_random(uint64_t *state)
{
	*state ^= *state << 13;
	*state ^= *state >> 7;
	*state ^= *state << 17;
	return *state;
}

static void submit(aio_context_t ctx, struct iocb **list, unsigned int nr)
{
	while (nr) {
		long n = syscall(SYS_io_submit, ctx, (long)nr, list);

		if (n < 0)
			die("io_submit");
		list += n;
		nr -= n;
	}
}

static int do_read(char **argv)
{
	static struct iocb iocbs[MAX_DEPTH], *list[MAX_DEPTH];
	static struct io_event events[MAX_DEPTH];
	struct sigaction act = { .sa_handler = on_term };
	unsigned int first = strtoul(argv[3], NULL, 0);
	unsigned int more = strtoul(argv[4], NULL, 0);
	unsigned int depth = first + more;
	uint64_t state = strtoull(argv[5], NULL, 0) * 0x9e3779b97f4a7c15ULL + 1;
	uint64_t size, half, submitted, done = 0;
	aio_context_t ctx = 0;
	sigset_t usr1;
	unsigned int i;
	void *buf;
	int fd, sig;

	if (!first || depth > MAX_DEPTH) {
		errno = EINVAL;
		die("depth");
	}
	/* Blocked, so that it is not lost when it comes before sigwait(). */
	sigemptyset(&usr1);
	sigaddset(&usr1, SIGUSR1);
	if (sigprocmask(SIG_BLOCK, &usr1, NULL) ||
	    sigaction(SIGTERM, &act, NULL))
		die("signals");
	fd = open(argv[2], O_RDONLY | O_DIRECT);
	if (fd < 0)
		die(argv[2]);
	if (ioctl(fd, BLKGETSIZE64, &size))
		die("BLKGETSIZE64");
	half = size / BLOCK / 2;
	if (posix_memalign(&buf, BLOCK, (size_t)depth * BLOCK))
		die("posix_memalign");
	if (syscall(SYS_io_setup, depth, &ctx))
		die("io_setup");

	for (i = 0; i < depth; i++) {
		iocbs[i].aio_lio_opcode = IOCB_CMD_PREAD;
		iocbs[i].aio_fildes = fd;
		iocbs[i].aio_buf = (uintptr_t)buf + (uint64_t)i * BLOCK;
		iocbs[i].aio_nbytes = BLOCK;
		iocbs[i].aio_data = i;
		iocbs[i].aio_offset = (next_random(&state) % half +
				       (i < first ? 0 : half)) * BLOCK;
		list[i] = &iocbs[i];
	}
	submit(ctx, list, first);
	submitted = first;
	fd = open(argv[6], O_WRONLY | O_CREAT, 0600);
	if (fd < 0)
		die(argv[6]);
	close(fd);

	if (more) {
		if (sigwait(&usr1, &sig))
			die("sigwait");
		submit(ctx, list + first, more);
		submitted += more;
	}

	while (done < submitted) {
		long got = syscall(SYS_io_getevents, ctx, 1L, (long)depth,
				   events, NULL);
		unsigned int again = 0;
		long j;

		if (got < 0) {
			if (errno == EINTR)
				continue;
			die("io_getevents");
		}
		for (j = 0; j < got; j++) {
			struct iocb *cb = &iocbs[events[j].data];

			if (events[j].res != BLOCK) {
				errno = -events[j].res;
				die("read");
			}
			if (stop || !more)
				continue;
			cb->aio_offset = (half + next_random(&state) % half) * BLOCK;
			list[again++] = cb;
		}
		done += got;
		submit(ctx, list, again);
		submitted += again;
	}
	printf("%llu\n", (unsigned long long)done);
	return 0;
}

static void dm_call(int fd, unsigned long cmd, const char *name,
		    uint32_t flags, uint64_t sectors, const char *params)
{
	union {
		struct dm_ioctl io;
		char raw[4096];
	} arg;

	memset(&arg, 0, sizeof(arg));
	arg.io.version[0] = DM_VERSION_MAJOR;
	arg.io.data_size = sizeof(arg);
	arg.io.data_start = sizeof(arg.io);
	arg.io.flags = flags;
	snprintf(arg.io.name, sizeof(arg.io.name), "%s", name);
	if (params) {
		struct dm_target_spec *spec = (void *)(arg.raw + sizeof(arg.io));

		arg.io.target_count = 1;
		spec->length = sectors;
		strcpy(spec->target_type, "multipath");
		snprintf((char *)(spec + 1), 512, "%s", params);
		spec->next = sizeof(*spec) + 512;
	}
	if (ioctl(fd, cmd, &arg))
		die("device-mapper ioctl");
}

static int do_dm(int argc, char **argv)
{
	int fd = open("/dev/mapper/control", O_RDWR);
	const char *verb = argv[2], *name = argv[3];

	if (fd < 0)
		die("/dev/mapper/control");
	if (!strcmp(verb, "create") && argc == 6) {
		char params[256];
		uint64_t size;
		int dev = open(argv[4], O_RDONLY);

		if (dev < 0 || ioctl(dev, BLKGETSIZE64, &size))
			die(argv[4]);
		close(dev);
		snprintf(params, sizeof(params),
			 "0 0 1 1 round-robin 0 1 1 %s 1000", argv[5]);
		dm_call(fd, DM_DEV_CREATE, name, 0, 0, NULL);
		dm_call(fd, DM_TABLE_LOAD, name, 0, size / 512, params);
		dm_call(fd, DM_DEV_SUSPEND, name, 0, 0, NULL);
	} else if (!strcmp(verb, "suspend")) {
		dm_call(fd, DM_DEV_SUSPEND, name,
			DM_SUSPEND_FLAG | DM_SKIP_LOCKFS_FLAG, 0, NULL);
	} else if (!strcmp(verb, "resume")) {
		dm_call(fd, DM_DEV_SUSPEND, name, 0, 0, NULL);
	} else if (!strcmp(verb, "remove")) {
		dm_call(fd, DM_DEV_REMOVE, name, 0, 0, NULL);
	} else {
		errno = EINVAL;
		die(verb);
	}
	return 0;
}

int main(int argc, char **argv)
{
	if (argc == 7 && !strcmp(argv[1], "read"))
		return do_read(argv);
	if (argc >= 4 && !strcmp(argv[1], "dm"))
		return do_dm(argc, argv);
	fprintf(stderr, "usage: bfqio read|dm ...\n");
	return 2;
}
