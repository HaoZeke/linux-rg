/* SPDX-License-Identifier: GPL-2.0 */
/* Open one io_uring, attach the BPF loop, and enter it once.
 * The program submits nothing. The patched kernel is supposed to return
 * here with wait_res == -ETIME and a second loop_step. The kernel without
 * the field stays inside the wait until the alarm.
 */
#define _GNU_SOURCE

#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <linux/io_uring.h>
#include <sys/mman.h>
#include <sys/syscall.h>

#include <bpf/bpf.h>
#include <bpf/libbpf.h>

#include "timeout_loop.skel.h"
#include "timeout.h"

struct ring {
	int fd;
	struct io_uring_params p;
	void *sq_ring;
	void *cq_ring;
	unsigned *sq_tail;
	unsigned *cq_tail;
};

static int libbpf_pr(enum libbpf_print_level level, const char *fmt, va_list ap)
{
	if (level == LIBBPF_DEBUG)
		return 0;
	return vfprintf(stderr, fmt, ap);
}

static void on_alarm(int sig)
{
	(void)sig;
}

static unsigned long long nsec_now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (unsigned long long)ts.tv_sec * 1000000000ull +
	       (unsigned long long)ts.tv_nsec;
}

static void result(const struct rg_timeout_sample *s, int enter,
		   unsigned long long elapsed, unsigned cq_tail, unsigned sq_tail)
{
	const char *wake = "none";

	if (s->wait_res == -RG_ETIME)
		wake = "ETIME";
	printf("uring-bpf-timeout: result steps=%u wait_res_n=%d wake=%s etime=%u enter=%d elapsed_ns=%llu bpf_elapsed_ns=%llu delta_ns=%llu armed=%u timeout_ns=%llu cq_tail=%u sq_tail=%u\n",
	       s->steps, s->wait_res, wake, s->etime, enter, elapsed,
	       (unsigned long long)s->bpf_elapsed_ns,
	       (unsigned long long)s->delta_ns, s->armed,
	       (unsigned long long)s->timeout_ns, cq_tail, sq_tail);
}

static int ring_open(struct ring *r)
{
	size_t sq_sz, cq_sz;

	memset(r, 0, sizeof(*r));
	r->p.flags = IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN |
		     IORING_SETUP_NO_SQARRAY;
	r->fd = (int)syscall(__NR_io_uring_setup, 8, &r->p);
	if (r->fd < 0) {
		fprintf(stderr, "FAIL  io_uring_setup: %s\n", strerror(errno));
		return -1;
	}
	sq_sz = r->p.sq_off.array ? r->p.sq_off.array + r->p.sq_entries * sizeof(unsigned) : 64;
	cq_sz = r->p.cq_off.cqes + (size_t)r->p.cq_entries * sizeof(struct io_uring_cqe);
	if (r->p.features & IORING_FEAT_SINGLE_MMAP) {
		size_t sz = sq_sz > cq_sz ? sq_sz : cq_sz;

		r->sq_ring = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE,
				  r->fd, IORING_OFF_SQ_RING);
		if (r->sq_ring == MAP_FAILED) {
			fprintf(stderr, "FAIL  mmap rings: %s\n", strerror(errno));
			return -1;
		}
		r->cq_ring = r->sq_ring;
	} else {
		r->sq_ring = mmap(NULL, sq_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE,
				  r->fd, IORING_OFF_SQ_RING);
		r->cq_ring = mmap(NULL, cq_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE,
				  r->fd, IORING_OFF_CQ_RING);
		if (r->sq_ring == MAP_FAILED || r->cq_ring == MAP_FAILED) {
			fprintf(stderr, "FAIL  mmap rings: %s\n", strerror(errno));
			return -1;
		}
	}
	r->sq_tail = (unsigned *)((char *)r->sq_ring + r->p.sq_off.tail);
	r->cq_tail = (unsigned *)((char *)r->cq_ring + r->p.cq_off.tail);
	return 0;
}

int main(void)
{
	struct ring r;
	struct timeout_loop *skel = NULL;
	struct rg_timeout_sample sample;
	struct sigaction sa;
	unsigned long long t0, t1;
	unsigned cq_tail = 0, sq_tail = 0;
	unsigned int key = 0;
	int enter = -1;
	int err;

	libbpf_set_print(libbpf_pr);
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_alarm;
	sigaction(SIGALRM, &sa, NULL);
	memset(&sample, 0, sizeof(sample));

	if (ring_open(&r) != 0) {
		result(&sample, enter, 0, 0, 0);
		return 1;
	}
	cq_tail = *r.cq_tail;
	sq_tail = *r.sq_tail;

	skel = timeout_loop__open();
	if (!skel) {
		fprintf(stderr, "FAIL  bpf open\n");
		result(&sample, enter, 0, cq_tail, sq_tail);
		return 1;
	}
	skel->struct_ops.rg_timeout->ring_fd = (unsigned int)r.fd;
	err = timeout_loop__load(skel);
	if (err) {
		fprintf(stderr, "FAIL  bpf load: %s\n", strerror(-err));
		result(&sample, enter, 0, cq_tail, sq_tail);
		timeout_loop__destroy(skel);
		return 1;
	}
	if (bpf_map_update_elem(bpf_map__fd(skel->maps.sample), &key, &sample, BPF_ANY) < 0) {
		fprintf(stderr, "FAIL  map update: %s\n", strerror(errno));
		result(&sample, enter, 0, cq_tail, sq_tail);
		timeout_loop__destroy(skel);
		return 1;
	}
	err = timeout_loop__attach(skel);
	if (err) {
		fprintf(stderr, "FAIL  bpf attach: %s\n", strerror(-err));
		result(&sample, enter, 0, cq_tail, sq_tail);
		timeout_loop__destroy(skel);
		return 1;
	}

	alarm(RG_ALARM_SEC);
	t0 = nsec_now();
	err = (int)syscall(__NR_io_uring_enter, r.fd, 0, 0, 0, NULL, 0);
	t1 = nsec_now();
	alarm(0);
	if (err < 0)
		enter = -errno;
	else
		enter = err;

	memset(&sample, 0, sizeof(sample));
	if (bpf_map_lookup_elem(bpf_map__fd(skel->maps.sample), &key, &sample) < 0) {
		fprintf(stderr, "FAIL  map lookup: %s\n", strerror(errno));
		result(&sample, enter, t1 - t0, cq_tail, sq_tail);
		timeout_loop__destroy(skel);
		return 1;
	}
	result(&sample, enter, t1 - t0, cq_tail, sq_tail);
	timeout_loop__destroy(skel);
	close(r.fd);
	return 0;
}
