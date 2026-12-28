/* Register an epoll fd at fixed slot 0 and add a pipe with IOSQE_FIXED_FILE.
 *
 * fd 0 is closed after every other fd exists, so it is not a normal
 * descriptor and it is not the epoll fd. sqe->fd is 0. Without
 * .needs_file the kernel looks that number up and returns -EBADF. With
 * the fixed file it adds the pipe, and epoll_wait reports the write.
 *
 *   epoll-fixed old
 *   epoll-fixed new
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/io_uring.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

_Static_assert(sizeof(struct io_uring_sqe) == 64, "sqe size");
_Static_assert(offsetof(struct io_uring_sqe, fd) == 4, "sqe fd");
_Static_assert(offsetof(struct io_uring_sqe, off) == 8, "sqe off");
_Static_assert(offsetof(struct io_uring_sqe, addr) == 16, "sqe addr");
_Static_assert(offsetof(struct io_uring_sqe, len) == 24, "sqe len");
_Static_assert(IORING_OP_EPOLL_CTL == 29, "epoll ctl opcode");

static void fail(const char *msg)
{
	printf("FAIL %s: %s\n", msg, strerror(errno));
	exit(1);
}

struct ring {
	int fd;
	unsigned int *sq_tail;
	unsigned int *sq_mask;
	unsigned int *cq_head;
	unsigned int *cq_tail;
	unsigned int *cq_mask;
	struct io_uring_sqe *sqes;
	struct io_uring_cqe *cqes;
	unsigned int queued;
};

static void ring_open(struct ring *r)
{
	struct io_uring_params p;
	unsigned int *array;
	size_t size;
	char *rings;
	unsigned int i;

	memset(&p, 0, sizeof(p));
	memset(r, 0, sizeof(*r));
	r->fd = (int)syscall(__NR_io_uring_setup, 8, &p);
	if (r->fd < 0)
		fail("io_uring_setup");
	size = p.sq_off.array + p.sq_entries * sizeof(unsigned int);
	if (size < p.cq_off.cqes + p.cq_entries * sizeof(struct io_uring_cqe))
		size = p.cq_off.cqes + p.cq_entries * sizeof(struct io_uring_cqe);
	rings = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE,
		     r->fd, IORING_OFF_SQ_RING);
	if (rings == MAP_FAILED)
		fail("mmap sq ring");
	r->sqes = mmap(NULL, p.sq_entries * sizeof(struct io_uring_sqe),
		       PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE,
		       r->fd, IORING_OFF_SQES);
	if (r->sqes == MAP_FAILED)
		fail("mmap sqes");
	r->sq_tail = (void *)(rings + p.sq_off.tail);
	r->sq_mask = (void *)(rings + p.sq_off.ring_mask);
	r->cq_head = (void *)(rings + p.cq_off.head);
	r->cq_tail = (void *)(rings + p.cq_off.tail);
	r->cq_mask = (void *)(rings + p.cq_off.ring_mask);
	r->cqes = (void *)(rings + p.cq_off.cqes);
	array = (void *)(rings + p.sq_off.array);
	for (i = 0; i < p.sq_entries; i++)
		array[i] = i;
}

static int fd_is_closed(int fd)
{
	if (fcntl(fd, F_GETFD) != -1)
		return 0;
	return errno == EBADF;
}

int main(int argc, char **argv)
{
	struct ring r;
	struct epoll_event ev, got;
	struct io_uring_sqe *sqe;
	struct io_uring_cqe cqe;
	int files[1];
	int epfd, pipefd[2], n, ret;
	unsigned int head, tail;
	const char *mode;
	char byte = 'x';
	int want_new;

	if (argc != 2 || (strcmp(argv[1], "old") != 0 && strcmp(argv[1], "new") != 0)) {
		printf("usage: epoll-fixed old|new\n");
		return 1;
	}
	mode = argv[1];
	want_new = strcmp(mode, "new") == 0;

	epfd = epoll_create1(EPOLL_CLOEXEC);
	if (epfd < 0)
		fail("epoll_create1");
	if (pipe(pipefd) != 0)
		fail("pipe");
	ring_open(&r);
	if (epfd == 0 || pipefd[0] == 0 || pipefd[1] == 0 || r.fd == 0) {
		printf("FAIL an early fd is 0 epfd=%d pipe=%d,%d ring=%d\n",
		       epfd, pipefd[0], pipefd[1], r.fd);
		return 1;
	}
	if (close(0) != 0)
		fail("close fd 0");
	if (!fd_is_closed(0)) {
		printf("FAIL fd 0 is still open after close\n");
		return 1;
	}

	files[0] = epfd;
	ret = (int)syscall(__NR_io_uring_register, r.fd, IORING_REGISTER_FILES,
			   files, 1);
	if (ret != 0)
		fail("IORING_REGISTER_FILES");
	if (!fd_is_closed(0)) {
		printf("FAIL fd 0 was reopened by register\n");
		return 1;
	}
	if (fcntl(epfd, F_GETFD) < 0)
		fail("epoll fd lost");

	memset(&ev, 0, sizeof(ev));
	ev.events = EPOLLIN;
	ev.data.fd = pipefd[0];
	tail = *r.sq_tail;
	sqe = &r.sqes[tail & *r.sq_mask];
	memset(sqe, 0, sizeof(*sqe));
	sqe->opcode = IORING_OP_EPOLL_CTL;
	sqe->flags = IOSQE_FIXED_FILE;
	sqe->fd = 0;
	sqe->off = (unsigned long)pipefd[0];
	sqe->addr = (unsigned long)&ev;
	sqe->len = EPOLL_CTL_ADD;
	sqe->user_data = 0xE701;
	__atomic_store_n(r.sq_tail, tail + 1, __ATOMIC_RELEASE);

	ret = (int)syscall(__NR_io_uring_enter, r.fd, 1, 1, IORING_ENTER_GETEVENTS,
			   NULL, 0);
	if (ret < 0)
		fail("io_uring_enter");
	head = *r.cq_head;
	if (head == __atomic_load_n(r.cq_tail, __ATOMIC_ACQUIRE)) {
		printf("FAIL no completion\n");
		return 1;
	}
	cqe = r.cqes[head & *r.cq_mask];
	__atomic_store_n(r.cq_head, head + 1, __ATOMIC_RELEASE);
	if (cqe.user_data != 0xE701) {
		printf("FAIL user_data %llu\n", (unsigned long long)cqe.user_data);
		return 1;
	}

	if (write(pipefd[1], &byte, 1) != 1)
		fail("write pipe");
	memset(&got, 0, sizeof(got));
	n = epoll_wait(epfd, &got, 1, 0);
	if (n < 0)
		fail("epoll_wait");

	printf("RESULT slot=0 fd0=closed epfd=%d pipe=%d cqe=%d epoll_wait=%d event_fd=%d\n",
	       epfd, pipefd[0], cqe.res, n, n == 1 ? got.data.fd : -1);
	fflush(stdout);

	if (want_new) {
		if (cqe.res != 0 || n != 1 || got.data.fd != pipefd[0] ||
		    (got.events & EPOLLIN) == 0) {
			printf("FAIL new kernel wanted cqe 0 and a readable pipe\n");
			return 1;
		}
	} else if (cqe.res != -EBADF || n != 0) {
		printf("FAIL old kernel wanted cqe -EBADF and no event\n");
		return 1;
	}
	return 0;
}
