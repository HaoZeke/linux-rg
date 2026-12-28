// SPDX-License-Identifier: GPL-2.0
/*
 * Reproducers for the io_uring fixes of patch 0106. Each test does what a
 * program would do, with raw system calls, and prints what it saw. The exit
 * status is 0 for the correct behaviour, 1 for the bug and 2 when the test
 * could not run.
 *
 *   probe TEST [ARGUMENT]
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/io_uring.h>
#include <linux/io_uring/zcrx.h>
#include <net/if.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { FIXED = 0, BUG = 1, BROKEN = 2 };

#define PAGE 4096UL
#define HUGE (2UL << 20)

static void broken(const char *format, ...)
{
	int saved = errno;
	va_list args;

	va_start(args, format);
	printf("  cannot run: ");
	vprintf(format, args);
	va_end(args);
	printf(" (errno %d, %s)\n", saved, strerror(saved));
	fflush(stdout);
	_exit(BROKEN);
}

#define need(condition) \
	do { if (!(condition)) broken("line %d: %s", __LINE__, #condition); } while (0)

static double now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* ---- a ring ---- */

struct ring {
	int fd;
	unsigned int flags, entries;
	unsigned int *sq_tail, *sq_mask;
	unsigned int *cq_head, *cq_tail, *cq_mask;
	struct io_uring_sqe *sqes;
	struct io_uring_cqe *cqes;
	unsigned int queued;
};

/* The ring of a 32-bit program: the kernel looks at how it is set up. */
static int setup_compat(unsigned int entries, struct io_uring_params *p)
{
	long ret;

	asm volatile("int $0x80" : "=a"(ret)
		     : "a"(425), "b"(entries), "c"(p)
		     : "memory", "r8", "r9", "r10", "r11");
	if (ret < 0) {
		errno = -ret;
		return -1;
	}
	return ret;
}

static void ring_open(struct ring *r, unsigned int entries, unsigned int flags,
		      unsigned int cq_entries, int compat)
{
	/* static, so that a 32-bit pointer can reach it */
	static struct io_uring_params p;
	unsigned int *array;
	size_t size;
	char *rings;

	memset(&p, 0, sizeof(p));
	p.flags = flags | (cq_entries ? IORING_SETUP_CQSIZE : 0);
	p.cq_entries = cq_entries;
	r->fd = compat ? setup_compat(entries, &p)
		       : (int)syscall(__NR_io_uring_setup, entries, &p);
	need(r->fd >= 0);
	size = p.cq_off.cqes + p.cq_entries * sizeof(struct io_uring_cqe) *
	       (flags & IORING_SETUP_CQE32 ? 2 : 1);
	if (size < p.sq_off.array + p.sq_entries * 4)
		size = p.sq_off.array + p.sq_entries * 4;
	rings = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE,
		     r->fd, IORING_OFF_SQ_RING);
	need(rings != MAP_FAILED);
	r->sqes = mmap(NULL, p.sq_entries * sizeof(struct io_uring_sqe),
		       PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, r->fd,
		       IORING_OFF_SQES);
	need(r->sqes != MAP_FAILED);
	r->flags = flags;
	r->entries = p.sq_entries;
	r->sq_tail = (void *)(rings + p.sq_off.tail);
	r->sq_mask = (void *)(rings + p.sq_off.ring_mask);
	r->cq_head = (void *)(rings + p.cq_off.head);
	r->cq_tail = (void *)(rings + p.cq_off.tail);
	r->cq_mask = (void *)(rings + p.cq_off.ring_mask);
	r->cqes = (void *)(rings + p.cq_off.cqes);
	r->queued = 0;
	array = (void *)(rings + p.sq_off.array);
	for (unsigned int i = 0; i < p.sq_entries; i++)
		array[i] = i;
}

static struct io_uring_sqe *sqe_get(struct ring *r, int opcode, int fd,
				    const void *addr, unsigned int len,
				    uint64_t user_data)
{
	unsigned int tail = *r->sq_tail + r->queued++;
	struct io_uring_sqe *sqe = &r->sqes[tail & *r->sq_mask];

	memset(sqe, 0, sizeof(*sqe));
	sqe->opcode = opcode;
	sqe->fd = fd;
	sqe->addr = (uintptr_t)addr;
	sqe->len = len;
	sqe->user_data = user_data;
	return sqe;
}

static void sqe_publish(struct ring *r)
{
	__atomic_store_n(r->sq_tail, *r->sq_tail + r->queued, __ATOMIC_RELEASE);
	r->queued = 0;
}

static int enter(struct ring *r, unsigned int submit, unsigned int wait,
		 unsigned int flags, void *arg, size_t size)
{
	return syscall(__NR_io_uring_enter, r->fd, submit, wait, flags, arg, size);
}

static void submit(struct ring *r)
{
	unsigned int count = r->queued;

	sqe_publish(r);
	need(enter(r, count, 0, 0, NULL, 0) == (int)count);
}

/* Waits for one CQE for at most the given time. Returns 0 when none came. */
static int cqe_wait(struct ring *r, double seconds, struct io_uring_cqe *out,
		    uint64_t *extra)
{
	double end = now() + seconds;

	for (;;) {
		unsigned int head = *r->cq_head;
		struct io_uring_cqe *cqe;

		if (head != __atomic_load_n(r->cq_tail, __ATOMIC_ACQUIRE)) {
			unsigned int index = head & *r->cq_mask;

			cqe = &r->cqes[r->flags & IORING_SETUP_CQE32 ? index * 2 : index];
			memcpy(out, cqe, sizeof(*out));
			if (extra)
				*extra = *(uint64_t *)(cqe + 1);
			__atomic_store_n(r->cq_head, head + 1, __ATOMIC_RELEASE);
			return 1;
		}
		if (now() >= end)
			return 0;
		{
			struct __kernel_timespec ts = { .tv_nsec = 20000000 };
			struct io_uring_getevents_arg arg = { .ts = (uintptr_t)&ts };

			enter(r, 0, 1, IORING_ENTER_GETEVENTS | IORING_ENTER_EXT_ARG,
			      &arg, sizeof(arg));
		}
	}
}

static int reg(struct ring *r, unsigned int opcode, void *arg, unsigned int count)
{
	return syscall(__NR_io_uring_register, r->fd, opcode, arg, count);
}

/* ---- provided buffers ---- */

struct buffers {
	struct io_uring_buf_ring *ring;
	unsigned int entries;
};

static void buffers_open(struct ring *r, struct buffers *b, unsigned int entries,
			 int group, int flags)
{
	struct io_uring_buf_reg arg = {
		.ring_entries = entries, .bgid = group, .flags = flags,
	};

	b->entries = entries;
	b->ring = mmap(NULL, entries * sizeof(struct io_uring_buf),
		       PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	need(b->ring != MAP_FAILED);
	arg.ring_addr = (uintptr_t)b->ring;
	need(reg(r, IORING_REGISTER_PBUF_RING, &arg, 1) == 0);
}

static void buffers_add(struct buffers *b, void *addr, unsigned int len, int id)
{
	struct io_uring_buf *buf = &b->ring->bufs[b->ring->tail & (b->entries - 1)];

	buf->addr = (uintptr_t)addr;
	buf->len = len;
	buf->bid = id;
	__atomic_store_n(&b->ring->tail, b->ring->tail + 1, __ATOMIC_RELEASE);
}

static void *pages(size_t size)
{
	void *p = mmap(NULL, size, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);

	need(p != MAP_FAILED);
	return p;
}

static void tcp_pair(int *a, int *b)
{
	struct sockaddr_in addr = {
		.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
	};
	socklen_t length = sizeof(addr);
	int listener = socket(AF_INET, SOCK_STREAM, 0), size = 1 << 20;

	need(listener >= 0);
	need(setsockopt(listener, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size)) == 0);
	need(bind(listener, (void *)&addr, sizeof(addr)) == 0);
	need(listen(listener, 1) == 0);
	need(getsockname(listener, (void *)&addr, &length) == 0);
	*a = socket(AF_INET, SOCK_STREAM, 0);
	need(setsockopt(*a, SOL_SOCKET, SO_SNDBUF, &size, sizeof(size)) == 0);
	need(connect(*a, (void *)&addr, sizeof(addr)) == 0);
	*b = accept(listener, NULL, NULL);
	need(*b >= 0);
	close(listener);
}

/* ---- the tests ---- */

/*
 * A child process waits for its own child through a ring that it shares with
 * this process, which then cancels the request. The siginfo pointer means
 * nothing in this process, so its memory at that address must stay as it is.
 */
static int waitid_cancel_one(int sync)
{
	unsigned char *info = pages(PAGE);
	struct io_uring_cqe cqe;
	struct ring r;
	int ready[2], changed = 0, result = 1;
	pid_t child;

	ring_open(&r, 8, 0, 0, 0);
	memset(info, 0xaa, PAGE);
	need(pipe(ready) == 0);
	child = fork();
	need(child >= 0);
	if (!child) {
		struct io_uring_sqe *sqe;
		pid_t grandchild = fork();

		if (!grandchild) {
			for (;;)
				pause();
		}
		sqe = sqe_get(&r, IORING_OP_WAITID, grandchild, NULL, P_PID, 1);
		sqe->addr2 = (uintptr_t)info;
		sqe->file_index = WEXITED;
		submit(&r);
		need(write(ready[1], &grandchild, sizeof(grandchild)) ==
		     sizeof(grandchild));
		for (;;)
			pause();
	}

	pid_t grandchild;

	need(read(ready[0], &grandchild, sizeof(grandchild)) == sizeof(grandchild));
	if (sync) {
		struct io_uring_sync_cancel_reg arg = {
			.addr = 1, .fd = -1,
			.timeout = { .tv_sec = -1, .tv_nsec = -1 },
		};

		need(reg(&r, IORING_REGISTER_SYNC_CANCEL, &arg, 1) >= 0);
	} else {
		sqe_get(&r, IORING_OP_ASYNC_CANCEL, -1, (void *)1, 0, 2);
		submit(&r);
	}
	do {
		need(cqe_wait(&r, 10, &cqe, NULL));
		if (cqe.user_data == 1)
			result = cqe.res;
	} while (result == 1);
	for (unsigned int i = 0; i < PAGE; i++)
		changed += info[i] != 0xaa;
	printf("  %s: the request ends with %d, bytes written into the canceling process: %d\n",
	       sync ? "IORING_REGISTER_SYNC_CANCEL" : "IORING_OP_ASYNC_CANCEL",
	       result, changed);
	kill(grandchild, SIGKILL);
	kill(child, SIGKILL);
	waitpid(child, NULL, 0);
	need(result == -ECANCELED);
	return changed ? BUG : FIXED;
}

static int waitid_cancel(void)
{
	int a = waitid_cancel_one(1), b = waitid_cancel_one(0);

	return a | b;
}

/* Registers an area at an offset into a huge page for 128 KiB receive buffers. */
static int zcrx_register_area(char *area, unsigned int index)
{
	struct io_uring_zcrx_area_reg area_reg = {
		.addr = (uintptr_t)area, .len = 1 << 20,
	};
	struct io_uring_region_desc region = {
		.user_addr = (uintptr_t)pages(8 * PAGE), .size = 8 * PAGE,
		.flags = IORING_MEM_REGION_TYPE_USER,
	};
	struct io_uring_zcrx_ifq_reg arg = {
		.if_idx = index, .if_rxq = 0, .rq_entries = 64,
		.area_ptr = (uintptr_t)&area_reg, .region_ptr = (uintptr_t)&region,
		.rx_buf_len = 128 << 10,
	};
	struct ring r;
	int ret;

	ring_open(&r, 8, IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_SINGLE_ISSUER |
		  IORING_SETUP_CQE32, 0, 0);
	ret = reg(&r, IORING_REGISTER_ZCRX_IFQ, &arg, 1) ? -errno : 0;
	close(r.fd);
	return ret;
}

static int zcrx_align(const char *interface)
{
	unsigned int index = if_nametoindex(interface);
	int aligned, misaligned;
	char *huge;

	need(index);
	huge = mmap(NULL, HUGE, PROT_READ | PROT_WRITE,
		    MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB, -1, 0);
	need(huge != MAP_FAILED);
	memset(huge, 0, HUGE);
	aligned = zcrx_register_area(huge, index);
	misaligned = zcrx_register_area(huge + (64 << 10), index);
	printf("  %s, 1 MiB area, rx_buf_len 128 KiB\n", interface);
	printf("  area at the start of a 2 MiB page:  %d (%s)\n", aligned, strerror(-aligned));
	printf("  area 64 KiB into a 2 MiB page:      %d (%s)\n", misaligned, strerror(-misaligned));
	need(aligned == -EOPNOTSUPP);
	if (misaligned == -ERANGE)
		return FIXED;
	need(misaligned == -EOPNOTSUPP);
	return BUG;
}

/*
 * Threads that share a polled ring each submit a read, and then the process
 * exits. The first thread that exits reaps the reads of the others. All of them
 * must go away.
 */
struct polled {
	struct ring ring;
	pthread_mutex_t lock;
	pthread_barrier_t barrier;
	int fd;
};

static void *polled_thread(void *arg)
{
	struct polled *p = arg;
	double spin;

	pthread_mutex_lock(&p->lock);
	sqe_get(&p->ring, IORING_OP_READ, p->fd, pages(PAGE), PAGE, 1);
	submit(&p->ring);
	pthread_mutex_unlock(&p->lock);
	pthread_barrier_wait(&p->barrier);
	for (spin = now() + (gettid() * 37 % 100) / 1e6; now() < spin;)
		;
	_exit(0);
}

static void print_stacks(pid_t pid)
{
	char path[64], line[256];
	struct dirent *entry;
	DIR *dir;

	snprintf(path, sizeof(path), "/proc/%d/task", pid);
	dir = opendir(path);
	while (dir && (entry = readdir(dir))) {
		FILE *f;

		if (entry->d_name[0] == '.')
			continue;
		snprintf(path, sizeof(path), "/proc/%d/task/%.20s/stack", pid, entry->d_name);
		f = fopen(path, "r");
		printf("    thread %s\n", entry->d_name);
		while (f && fgets(line, sizeof(line), f))
			printf("      %s", line);
		if (f)
			fclose(f);
	}
}

static int iopoll_exit(const char *rounds)
{
	enum { THREADS = 4 };
	int count = atoi(rounds);
	double start = now(), slowest = 0;

	for (int i = 1; i <= count; i++) {
		double begin = now();
		pid_t child = fork();

		need(child >= 0);
		if (!child) {
			struct polled p = { .lock = PTHREAD_MUTEX_INITIALIZER };

			p.fd = open("/dev/nullb0", O_RDONLY | O_DIRECT);
			need(p.fd >= 0);
			ring_open(&p.ring, 8, IORING_SETUP_IOPOLL, 0, 0);
			need(pthread_barrier_init(&p.barrier, NULL, THREADS) == 0);
			for (int j = 1; j < THREADS; j++) {
				pthread_t thread;

				need(pthread_create(&thread, NULL, polled_thread, &p) == 0);
			}
			polled_thread(&p);
		}
		for (;;) {
			int status;
			pid_t pid = waitpid(child, &status, WNOHANG);

			if (pid == child) {
				need(WIFEXITED(status) && WEXITSTATUS(status) == 0);
				break;
			}
			need(pid == 0);
			if (now() - begin > 20) {
				printf("  %d threads with a polled read each: process %d of %d still exits after 20 s\n",
				       THREADS, i, count);
				print_stacks(child);
				return BUG;
			}
			usleep(500);
		}
		if (now() - begin > slowest)
			slowest = now() - begin;
	}
	printf("  %d threads with a polled read each: %d of %d processes exited, the slowest in %.2f s, all in %.0f s\n",
	       THREADS, count, count, slowest, now() - start);
	return FIXED;
}

/* A wait for more events than an int holds is a wait for a full CQ ring. */
static int min_events(void)
{
	unsigned int values[] = { 1, 0x7fffffff, 0xffffffff };
	int result = FIXED;
	struct ring r;

	ring_open(&r, 8, 0, 0, 0);
	for (unsigned int i = 0; i < 3; i++) {
		struct __kernel_timespec ts = { .tv_nsec = 500000000 };
		struct io_uring_getevents_arg arg = { .ts = (uintptr_t)&ts };
		double start = now();
		int ret = enter(&r, 0, values[i],
				IORING_ENTER_GETEVENTS | IORING_ENTER_EXT_ARG,
				&arg, sizeof(arg));

		ret = ret < 0 ? -errno : ret;
		printf("  min_complete 0x%x, no events, timeout 500 ms: returns %d after %.0f ms\n",
		       values[i], ret, (now() - start) * 1e3);
		if (ret != -ETIME)
			result = BUG;
	}
	return result;
}

/* MSG_WAITALL must not join two records of a SOCK_SEQPACKET socket. */
static int seqpacket_waitall(void)
{
	char data[128] = { 0 }, buffer[128];
	struct io_uring_cqe cqe;
	int sockets[2], plain;
	struct ring r;

	ring_open(&r, 8, 0, 0, 0);
	need(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sockets) == 0);
	need(send(sockets[0], data, 50, 0) == 50);
	need(send(sockets[0], data, 100, 0) == 100);
	plain = recv(sockets[1], buffer, 120, MSG_WAITALL);
	need(plain == 50);
	need(recv(sockets[1], buffer, 120, 0) == 100);

	need(send(sockets[0], data, 50, 0) == 50);
	need(send(sockets[0], data, 100, 0) == 100);
	sqe_get(&r, IORING_OP_RECV, sockets[1], buffer, 120, 1)->msg_flags = MSG_WAITALL;
	submit(&r);
	need(cqe_wait(&r, 5, &cqe, NULL));
	printf("  records of 50 and 100 bytes, 120-byte buffer: recv(2) gets %d, io_uring gets %d\n",
	       plain, cqe.res);
	return cqe.res == plain ? FIXED : BUG;
}

/* sqe->optlen is the number of bytes that a multishot receive may take. */
static int recv_limit(void)
{
	char *memory = pages(8 * PAGE), data[8192] = { 0 };
	struct io_uring_cqe cqe;
	struct io_uring_sqe *sqe;
	struct buffers b;
	int a, s, total = 0;
	struct ring r;

	ring_open(&r, 8, 0, 0, 0);
	buffers_open(&r, &b, 8, 1, 0);
	for (int i = 0; i < 8; i++)
		buffers_add(&b, memory + i * PAGE, PAGE, i);
	tcp_pair(&a, &s);
	need(send(a, data, sizeof(data), 0) == sizeof(data));
	sqe = sqe_get(&r, IORING_OP_RECV, s, NULL, 0, 1);
	sqe->flags = IOSQE_BUFFER_SELECT;
	sqe->buf_group = 1;
	sqe->ioprio = IORING_RECV_MULTISHOT;
	sqe->optlen = 100;
	submit(&r);
	do {
		need(cqe_wait(&r, 5, &cqe, NULL));
		need(cqe.res > 0);
		total += cqe.res;
	} while (cqe.flags & IORING_CQE_F_MORE);
	printf("  limit 100 bytes, 8192 bytes queued: received %d bytes\n", total);
	return total == 100 ? FIXED : BUG;
}

/* sqe->len is what a multishot receive takes before other sockets have a turn. */
static int recv_cap(void)
{
	enum { SOCKETS = 4, BYTES = 40960, BUFFERS = 512 };
	char *memory = pages(BUFFERS * PAGE), *data = pages(BYTES);
	int run = 0, longest = 0, total = 0, last = -1;
	struct buffers b;
	struct ring r;

	ring_open(&r, 8, IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_SINGLE_ISSUER,
		  1024, 0);
	buffers_open(&r, &b, BUFFERS, 1, 0);
	for (int i = 0; i < BUFFERS; i++)
		buffers_add(&b, memory + i * PAGE, PAGE, i);
	for (int i = 0; i < SOCKETS; i++) {
		struct io_uring_sqe *sqe;
		int a, s;

		tcp_pair(&a, &s);
		need(send(a, data, BYTES, 0) == BYTES);
		sqe = sqe_get(&r, IORING_OP_RECV, s, NULL, 1024, i);
		sqe->flags = IOSQE_BUFFER_SELECT;
		sqe->buf_group = 1;
		sqe->ioprio = IORING_RECV_MULTISHOT;
	}
	submit(&r);
	while (total < SOCKETS * BYTES) {
		struct io_uring_cqe cqe;

		need(cqe_wait(&r, 10, &cqe, NULL));
		need(cqe.res > 0);
		total += cqe.res;
		run = (int)cqe.user_data == last ? run + cqe.res : cqe.res;
		last = cqe.user_data;
		/* the last socket with data has nobody to share with */
		if (total <= SOCKETS * BYTES / 2 && run > longest)
			longest = run;
	}
	printf("  4 TCP sockets with 40960 bytes each, cap 1024: up to %d bytes in a row from one socket\n",
	       longest);
	return longest <= 4096 ? FIXED : BUG;
}

/* A 2 GiB buffer that a read has used must not be handed out again. */
static int buffer_2g(void)
{
	int file = memfd_create("file", 0), ids[2] = { -1, -1 }, results[2];
	struct io_uring_cqe cqe;
	struct buffers b;
	struct ring r;

	need(file >= 0 && ftruncate(file, PAGE) == 0);
	ring_open(&r, 8, 0, 0, 0);
	buffers_open(&r, &b, 8, 1, 0);
	buffers_add(&b, pages(0x80000000UL), 0x80000000U, 7);
	for (int i = 0; i < 2; i++) {
		struct io_uring_sqe *sqe = sqe_get(&r, IORING_OP_READ, file, NULL, 0, i);

		sqe->flags = IOSQE_BUFFER_SELECT;
		sqe->buf_group = 1;
		submit(&r);
		need(cqe_wait(&r, 5, &cqe, NULL));
		results[i] = cqe.res;
		if (cqe.flags & IORING_CQE_F_BUFFER)
			ids[i] = cqe.flags >> IORING_CQE_BUFFER_SHIFT;
	}
	printf("  one 2 GiB buffer in the ring: read 1 gives %d with buffer %d, read 2 gives %d with buffer %d\n",
	       results[0], ids[0], results[1], ids[1]);
	need(results[0] == (int)PAGE && ids[0] == 7);
	return results[1] == -ENOBUFS ? FIXED : BUG;
}

/* A pipe that cannot be reported must leave the fixed files that were there. */
static int pipe_rollback(void)
{
	char byte = 0;
	int files[2], results[3];
	struct io_uring_cqe cqe;
	struct ring r;

	ring_open(&r, 8, 0, 0, 0);
	for (int i = 0; i < 2; i++) {
		files[i] = memfd_create("file", 0);
		need(write(files[i], "x", 1) == 1);
	}
	need(reg(&r, IORING_REGISTER_FILES, files, 2) == 0);
	sqe_get(&r, IORING_OP_PIPE, 0, (void *)8, 0, 0)->file_index = 1;
	submit(&r);
	need(cqe_wait(&r, 5, &cqe, NULL));
	results[0] = cqe.res;
	for (int i = 0; i < 2; i++) {
		sqe_get(&r, IORING_OP_READ, i, &byte, 1, 1)->flags = IOSQE_FIXED_FILE;
		submit(&r);
		need(cqe_wait(&r, 5, &cqe, NULL));
		results[i + 1] = cqe.res;
	}
	printf("  IORING_OP_PIPE with a bad pointer gives %d, then reads of the two old fixed files give %d and %d\n",
	       results[0], results[1], results[2]);
	need(results[0] == -EFAULT);
	return results[1] == 1 && results[2] == 1 ? FIXED : BUG;
}

/* fdinfo must list the request behind a 128-byte one. */
static int fdinfo_sqe128(void)
{
	char path[64], line[1024];
	int seen = 0, listed = 0;
	struct ring r;
	FILE *f;

	ring_open(&r, 8, IORING_SETUP_SQE_MIXED, 0, 0);
	sqe_get(&r, IORING_OP_NOP128, -1, NULL, 0, 11);
	sqe_get(&r, IORING_OP_NOP, -1, NULL, 0, 0);
	sqe_get(&r, IORING_OP_NOP, -1, NULL, 0, 22);
	sqe_get(&r, IORING_OP_NOP, -1, NULL, 0, 33);
	sqe_publish(&r);
	snprintf(path, sizeof(path), "/proc/self/fdinfo/%d", r.fd);
	f = fopen(path, "r");
	need(f);
	printf("  queued: a 128-byte request 11, then requests 22 and 33. fdinfo lists:");
	while (fgets(line, sizeof(line), f)) {
		char *data = strstr(line, "user_data:");

		if (!strstr(line, "opcode:") || !data)
			continue;
		data += strlen("user_data:");
		listed++;
		seen += atoi(data) == 22;
		printf(" %d", atoi(data));
	}
	printf("\n");
	need(listed);
	return seen == 1 && listed == 3 ? FIXED : BUG;
}

/* A 32-bit program sends a file descriptor to a socket that is full at first. */
static int compat_cmsg(void)
{
	struct msg32 { uint32_t name, namelen, iov, iovlen, control, controllen, flags; };
	struct cmsg32 { uint32_t len; int32_t level, type, fd; };
	/* static memory of a static binary is below 4 GiB */
	static struct msg32 msg;
	static struct { uint32_t base, len; } iov;
	static struct { struct cmsg32 cmsg; char rest[32]; } control;
	static char byte = 'x';
	char drain[65536];
	struct io_uring_cqe cqe;
	int sockets[2];
	struct ring r;

	ring_open(&r, 8, 0, 0, 1);
	need(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
	while (send(sockets[0], drain, sizeof(drain), MSG_DONTWAIT) > 0)
		;
	need(errno == EAGAIN);
	control.cmsg = (struct cmsg32){ 16, SOL_SOCKET, SCM_RIGHTS, 1 };
	iov.base = (uintptr_t)&byte;
	iov.len = 1;
	msg.iov = (uintptr_t)&iov;
	msg.iovlen = 1;
	msg.control = (uintptr_t)&control;
	msg.controllen = 16;
	sqe_get(&r, IORING_OP_SENDMSG, sockets[0], &msg, 1, 1);
	submit(&r);
	need(!cqe_wait(&r, 0.2, &cqe, NULL));
	while (recv(sockets[1], drain, sizeof(drain), MSG_DONTWAIT) > 0)
		;
	need(cqe_wait(&r, 5, &cqe, NULL));
	printf("  32-bit ring, sendmsg of a file descriptor that has to be retried: %d (%s)\n",
	       cqe.res, cqe.res < 0 ? strerror(-cqe.res) : "sent");
	return cqe.res == 1 ? FIXED : BUG;
}

/* Copies the CPU list of the newest io-wq worker of this process. */
static int newest_worker(char *list, size_t size)
{
	DIR *dir = opendir("/proc/self/task");
	struct dirent *entry;
	int newest = 0, count = 0;
	char path[300], line[256];
	FILE *f;

	need(dir);
	while ((entry = readdir(dir))) {
		int tid = atoi(entry->d_name);

		snprintf(path, sizeof(path), "/proc/self/task/%s/comm", entry->d_name);
		f = fopen(path, "r");
		if (!f)
			continue;
		if (fgets(line, sizeof(line), f) && !strncmp(line, "iou-wrk", 7)) {
			count++;
			if (tid > newest)
				newest = tid;
		}
		fclose(f);
	}
	closedir(dir);
	snprintf(path, sizeof(path), "/proc/self/task/%d/status", newest);
	f = fopen(path, "r");
	need(f);
	while (fgets(line, sizeof(line), f))
		if (sscanf(line, "Cpus_allowed_list: %63s", list) == 1)
			break;
	fclose(f);
	(void)size;
	return count;
}

static void cpu3(const char *online)
{
	int fd = open("/sys/devices/system/cpu/cpu3/online", O_WRONLY);

	need(fd >= 0);
	need(write(fd, online, 1) == 1);
	close(fd);
}

/* The CPUs that a program picked for its workers must survive CPU hotplug. */
static int worker_cpus(void)
{
	char before[64] = "", after[64] = "";
	struct ring r;
	cpu_set_t set;

	CPU_ZERO(&set);
	CPU_SET(0, &set);
	CPU_SET(1, &set);
	unlink("/tmp/fifo");
	need(mkfifo("/tmp/fifo", 0600) == 0);
	ring_open(&r, 8, 0, 0, 0);
	need(reg(&r, IORING_REGISTER_IOWQ_AFF, &set, sizeof(set)) == 0);
	/* the open of a FIFO without a writer keeps its worker busy */
	sqe_get(&r, IORING_OP_OPENAT, AT_FDCWD, "/tmp/fifo", 0, 1)->flags = IOSQE_ASYNC;
	submit(&r);
	usleep(500000);
	need(newest_worker(before, sizeof(before)) == 1);
	cpu3("0");
	cpu3("1");
	sqe_get(&r, IORING_OP_OPENAT, AT_FDCWD, "/tmp/fifo", 0, 2)->flags = IOSQE_ASYNC;
	submit(&r);
	usleep(500000);
	need(newest_worker(after, sizeof(after)) == 2);
	printf("  registered CPUs 0-1, first worker: %s, new worker after CPU 3 went offline and online: %s\n",
	       before, after);
	need(open("/tmp/fifo", O_RDWR) >= 0);
	need(!strcmp(before, "0-1"));
	return strcmp(after, "0-1") ? BUG : FIXED;
}

/* A bundle must go on while its incremental buffer has bytes left. */
static int send_bundle(void)
{
	struct io_uring_cqe cqe;
	struct io_uring_sqe *sqe;
	int sockets[2], total = 0, count = 0;
	struct buffers b;
	struct ring r;

	ring_open(&r, 8, 0, 0, 0);
	need(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
	buffers_open(&r, &b, 8, 1, IOU_PBUF_RING_INC);
	buffers_add(&b, pages(4 * PAGE), 4 * PAGE, 0);
	sqe = sqe_get(&r, IORING_OP_SEND, sockets[0], NULL, PAGE, 1);
	sqe->flags = IOSQE_BUFFER_SELECT;
	sqe->buf_group = 1;
	sqe->ioprio = IORING_RECVSEND_BUNDLE;
	submit(&r);
	do {
		need(cqe_wait(&r, 5, &cqe, NULL));
		if (cqe.res <= 0)
			break;
		total += cqe.res;
		count++;
	} while (cqe.flags & IORING_CQE_F_MORE);
	printf("  16384 bytes in one incremental buffer, sent in bundles of 4096: %d bytes in %d completions\n",
	       total, count);
	return total == 4 * (int)PAGE ? FIXED : BUG;
}

enum { WRITES = 512, SIZE = 16384 };

static void queue_writes(struct ring *r, int file, char *data, int value)
{
	struct iovec registered = { data, SIZE };
	/* One worker for bounded work, so that a fast disk is not done first. */
	unsigned int workers[2] = { 1, 0 };

	memset(data, value, SIZE);
	ring_open(r, WRITES, 0, 0, 0);
	need(reg(r, IORING_REGISTER_BUFFERS, &registered, 1) == 0);
	need(reg(r, IORING_REGISTER_IOWQ_MAX_WORKERS, workers, 2) == 0);
	for (int i = 0; i < WRITES; i++) {
		struct io_uring_sqe *sqe;

		sqe = sqe_get(r, IORING_OP_WRITE_FIXED, file, data, SIZE, i);
		sqe->off = (uint64_t)i * SIZE;
		sqe->flags = IOSQE_ASYNC;
	}
	submit(r);
}

static int exit_writes_one(const char *path, int flags)
{
	char *data = pages(SIZE), *back = pages(SIZE);
	struct io_uring_cqe cqe;
	int file, done = 0;
	struct ring r;
	pid_t child;

	unlink(path);
	file = open(path, O_CREAT | O_RDWR | flags, 0600);
	need(file >= 0);
	/* The second time is over blocks that exist, as in the child. */
	for (int fill = 0; fill < 2; fill++) {
		queue_writes(&r, file, data, 'a');
		for (int i = 0; i < WRITES; i++)
			need(cqe_wait(&r, 30, &cqe, NULL) && cqe.res == SIZE);
		close(r.fd);
	}
	child = fork();
	need(child >= 0);
	if (!child) {
		queue_writes(&r, file, data, 'x');
		_exit(0);
	}
	need(waitpid(child, NULL, 0) == child);
	memset(data, 'x', SIZE);
	for (int i = 0; i < WRITES; i++)
		done += pread(file, back, SIZE, (off_t)i * SIZE) == SIZE &&
			!memcmp(data, back, SIZE);
	close(file);
	munmap(data, SIZE);
	munmap(back, SIZE);
	return done;
}

/*
 * Writes that a program has queued before it exits must be done. The exit sends
 * a fatal signal to the workers, and generic_perform_write() gives up then, so
 * buffered writes are for information. A direct write gives up as well if it
 * has to pin a page the slow way or is the first one on the filesystem that
 * does not extend a file, so the buffer is registered and the file is written
 * twice before.
 */
static int exit_writes(const char *path)
{
	enum { ROUNDS = 5 };
	int least[2] = { WRITES, WRITES };

	for (int i = 0; i < 2 * ROUNDS; i++) {
		int done = exit_writes_one(path, i & 1 ? O_DIRECT : 0);

		if (done < least[i & 1])
			least[i & 1] = done;
	}
	printf("  %d writes of 16 KiB over a file queued to one io-wq worker, then exit. Fewest in the file in %d rounds:\n",
	       WRITES, ROUNDS);
	printf("  O_DIRECT %d, buffered %d (for information)\n", least[1], least[0]);
	return least[1] == WRITES ? FIXED : BUG;
}

/*
 * A device that keeps failing a read must fail the request after one attempt
 * that may not block and one that may. The guest's init has set up 20 failures.
 */
static int reissue(const char *device)
{
	char path[128], text[32] = "";
	struct io_uring_cqe cqe;
	struct ring r;
	int fd, times, left;
	void *buffer = pages(PAGE);

	snprintf(path, sizeof(path), "/sys/kernel/debug/%s/fault_inject/times", device);
	times = open(path, O_RDONLY);
	need(times >= 0);
	snprintf(path, sizeof(path), "/dev/%s", device);
	fd = open(path, O_RDONLY | O_DIRECT);
	need(fd >= 0);
	ring_open(&r, 8, 0, 0, 0);
	sqe_get(&r, IORING_OP_READ, fd, buffer, PAGE, 1);
	submit(&r);
	need(cqe_wait(&r, 30, &cqe, NULL));
	need(read(times, text, sizeof(text) - 1) > 0);
	left = atoi(text);
	printf("  the device fails the next 20 reads: the request gives %d after %d failed attempts\n",
	       cqe.res, 20 - left);
	return cqe.res == -EOPNOTSUPP && left == 18 ? FIXED : BUG;
}

/*
 * Zero-copy receive without a device copies into the area. Buffers that the
 * program has given back must be used again when the others run out.
 */
static int zcrx_reclaim(void)
{
	enum { BUFFERS = 4 };
	struct io_uring_zcrx_area_reg area = {
		.addr = (uintptr_t)pages(BUFFERS * PAGE), .len = BUFFERS * PAGE,
	};
	char *memory = pages(4 * PAGE);
	struct io_uring_region_desc region = {
		.user_addr = (uintptr_t)memory, .size = 4 * PAGE,
		.flags = IORING_MEM_REGION_TYPE_USER,
	};
	struct io_uring_zcrx_ifq_reg arg = {
		.rq_entries = 64, .flags = ZCRX_REG_NODEV,
		.area_ptr = (uintptr_t)&area, .region_ptr = (uintptr_t)&region,
	};
	struct io_uring_zcrx_rqe *rqes;
	struct io_uring_sqe *sqe;
	struct io_uring_cqe cqe;
	unsigned int *tail;
	struct ring r;
	uint64_t off;
	int a, s;

	ring_open(&r, 8, IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_SINGLE_ISSUER |
		  IORING_SETUP_CQE32, 0, 0);
	need(reg(&r, IORING_REGISTER_ZCRX_IFQ, &arg, 1) == 0);
	rqes = (void *)(memory + arg.offsets.rqes);
	tail = (void *)(memory + arg.offsets.tail);
	tcp_pair(&a, &s);
	sqe = sqe_get(&r, IORING_OP_RECV_ZC, s, NULL, 0, 1);
	sqe->ioprio = IORING_RECV_MULTISHOT;
	sqe->zcrx_ifq_idx = arg.zcrx_id;
	submit(&r);
	for (int i = 0; i < 2 * BUFFERS; i++) {
		need(send(a, "x", 1, 0) == 1);
		need(cqe_wait(&r, 5, &cqe, &off));
		if (cqe.res != 1) {
			printf("  %d buffers, all given back: receive %d gives %d (%s)\n",
			       BUFFERS, i + 1, cqe.res, strerror(-cqe.res));
			return BUG;
		}
		rqes[*tail & (arg.rq_entries - 1)] = (struct io_uring_zcrx_rqe){
			.off = (off & ~IORING_ZCRX_AREA_MASK) | area.rq_area_token,
			.len = cqe.res,
		};
		__atomic_store_n(tail, *tail + 1, __ATOMIC_RELEASE);
	}
	printf("  %d buffers, each given back: %d receives work\n", BUFFERS, 2 * BUFFERS);
	return FIXED;
}

/*
 * Many children with a request for each, and short jobs next to them. Checks
 * that every request reports its own child. The rate is for information.
 */
static int waitid_many(const char *children)
{
	int count = atoi(children), jobs = 300, wrong = 0;
	pid_t *pids = calloc(count, sizeof(*pids));
	siginfo_t *infos = calloc(count + 1, sizeof(*infos));
	struct io_uring_cqe cqe;
	struct ring r;
	double start;

	ring_open(&r, 64, IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_SINGLE_ISSUER,
		  4096, 0);
	for (int i = 0; i < count; i++) {
		pids[i] = fork();
		need(pids[i] >= 0);
		if (!pids[i]) {
			for (;;)
				pause();
		}
		struct io_uring_sqe *sqe = sqe_get(&r, IORING_OP_WAITID, pids[i],
						   NULL, P_PID, i);

		sqe->addr2 = (uintptr_t)&infos[i];
		sqe->file_index = WEXITED;
		submit(&r);
	}
	start = now();
	for (int i = 0; i < jobs; i++) {
		struct io_uring_sqe *sqe;
		pid_t pid = fork();

		if (!pid)
			_exit(i & 127);
		need(pid > 0);
		sqe = sqe_get(&r, IORING_OP_WAITID, pid, NULL, P_PID, count);
		sqe->addr2 = (uintptr_t)&infos[count];
		sqe->file_index = WEXITED;
		submit(&r);
		need(cqe_wait(&r, 10, &cqe, NULL));
		wrong += cqe.user_data != (uint64_t)count || cqe.res ||
			 infos[count].si_pid != pid ||
			 infos[count].si_status != (i & 127);
	}
	printf("  %d children with a request each: %.0f short jobs per second next to them\n",
	       count, jobs / (now() - start));
	for (int i = 0; i < count; i++)
		kill(pids[(i * 7) % count], SIGKILL);
	for (int i = 0; i < count; i++) {
		int id;

		need(cqe_wait(&r, 30, &cqe, NULL));
		id = cqe.user_data;
		wrong += id >= count || cqe.res || infos[id].si_pid != pids[id] ||
			 infos[id].si_status != SIGKILL;
	}
	printf("  wrong pids or states in %d completions: %d\n", count + jobs, wrong);
	return wrong ? BUG : FIXED;
}

int main(int argc, char **argv)
{
	const char *test = argc > 1 ? argv[1] : "";
	const char *argument = argc > 2 ? argv[2] : "";
	int result = BROKEN;

	setvbuf(stdout, NULL, _IOLBF, 0);
	signal(SIGPIPE, SIG_IGN);
	if (!strcmp(test, "waitid_cancel"))
		result = waitid_cancel();
	else if (!strcmp(test, "zcrx_align"))
		result = zcrx_align(argument);
	else if (!strcmp(test, "iopoll_exit"))
		result = iopoll_exit(argument);
	else if (!strcmp(test, "min_events"))
		result = min_events();
	else if (!strcmp(test, "seqpacket_waitall"))
		result = seqpacket_waitall();
	else if (!strcmp(test, "recv_limit"))
		result = recv_limit();
	else if (!strcmp(test, "recv_cap"))
		result = recv_cap();
	else if (!strcmp(test, "buffer_2g"))
		result = buffer_2g();
	else if (!strcmp(test, "pipe_rollback"))
		result = pipe_rollback();
	else if (!strcmp(test, "fdinfo_sqe128"))
		result = fdinfo_sqe128();
	else if (!strcmp(test, "compat_cmsg"))
		result = compat_cmsg();
	else if (!strcmp(test, "worker_cpus"))
		result = worker_cpus();
	else if (!strcmp(test, "send_bundle"))
		result = send_bundle();
	else if (!strcmp(test, "exit_writes"))
		result = exit_writes(argument);
	else if (!strcmp(test, "reissue"))
		result = reissue(argument);
	else if (!strcmp(test, "zcrx_reclaim"))
		result = zcrx_reclaim();
	else if (!strcmp(test, "waitid_many"))
		result = waitid_many(argument);
	else
		fprintf(stderr, "usage: probe TEST [ARGUMENT]\n");
	return result;
}
