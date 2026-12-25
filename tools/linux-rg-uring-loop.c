/* SPDX-License-Identifier: GPL-2.0 */
/* 100k-message socketpair ping-pong.
 * standard: one io_uring_enter per batch.
 * bpf: one io_uring_enter. The struct_ops loop refills and submits.
 */
#define _GNU_SOURCE

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <linux/io_uring.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>

#include <bpf/bpf.h>
#include <bpf/libbpf.h>

#include "rg_uring_loop.skel.h"
#include "uring_layout.h"

struct ring {
	int fd;
	struct io_uring_params p;
	void *sq_ring;
	void *cq_ring;
	size_t sq_sz;
	size_t cq_sz;
	struct io_uring_sqe *sqes;
	unsigned *sq_tail;
	unsigned *cq_head;
	unsigned *cq_tail;
	struct io_uring_cqe *cqes;
	unsigned sq_mask;
	unsigned cq_mask;
};

static int libbpf_pr(enum libbpf_print_level level, const char *fmt, va_list ap)
{
	(void)level;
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
	return (unsigned long long)ts.tv_sec * 1000000000ull + (unsigned long long)ts.tv_nsec;
}

static void fail(const char *what)
{
	fprintf(stderr, "linux-rg-uring-loop: %s: %s\n", what, strerror(errno));
	exit(1);
}

static void ring_open(struct ring *r)
{
	memset(r, 0, sizeof(*r));
	r->p.flags = IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN |
		     IORING_SETUP_NO_SQARRAY | IORING_SETUP_CQSIZE | IORING_SETUP_CLAMP;
	r->p.cq_entries = RG_SQ_ENTRIES;
	r->fd = (int)syscall(__NR_io_uring_setup, RG_SQ_ENTRIES, &r->p);
	if (r->fd < 0)
		fail("io_uring_setup");
	if (r->p.sq_entries != RG_SQ_ENTRIES || r->p.cq_entries < RG_SQ_ENTRIES) {
		fprintf(stderr, "linux-rg-uring-loop: ring entries sq %u cq %u\n",
			r->p.sq_entries, r->p.cq_entries);
		exit(1);
	}
	r->sq_sz = r->p.sq_off.array ? r->p.sq_off.array + r->p.sq_entries * sizeof(unsigned) : 64;
	r->cq_sz = r->p.cq_off.cqes + (size_t)r->p.cq_entries * sizeof(struct io_uring_cqe);
	if (r->p.features & IORING_FEAT_SINGLE_MMAP) {
		size_t sz = r->sq_sz > r->cq_sz ? r->sq_sz : r->cq_sz;

		r->sq_ring = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE,
				  r->fd, IORING_OFF_SQ_RING);
		if (r->sq_ring == MAP_FAILED)
			fail("mmap rings");
		r->cq_ring = r->sq_ring;
		r->sq_sz = sz;
		r->cq_sz = sz;
	} else {
		r->sq_ring = mmap(NULL, r->sq_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE,
				  r->fd, IORING_OFF_SQ_RING);
		r->cq_ring = mmap(NULL, r->cq_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE,
				  r->fd, IORING_OFF_CQ_RING);
		if (r->sq_ring == MAP_FAILED || r->cq_ring == MAP_FAILED)
			fail("mmap rings");
	}
	r->sqes = mmap(NULL, (size_t)r->p.sq_entries * sizeof(struct io_uring_sqe),
		       PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, r->fd, IORING_OFF_SQES);
	if (r->sqes == MAP_FAILED)
		fail("mmap sqes");
	r->sq_tail = (unsigned *)((char *)r->sq_ring + r->p.sq_off.tail);
	r->cq_head = (unsigned *)((char *)r->cq_ring + r->p.cq_off.head);
	r->cq_tail = (unsigned *)((char *)r->cq_ring + r->p.cq_off.tail);
	r->cqes = (struct io_uring_cqe *)((char *)r->cq_ring + r->p.cq_off.cqes);
	r->sq_mask = *(unsigned *)((char *)r->sq_ring + r->p.sq_off.ring_mask);
	r->cq_mask = *(unsigned *)((char *)r->cq_ring + r->p.cq_off.ring_mask);
}

static int layout_ok(const struct ring *r)
{
	return r->p.sq_off.head == 0 && r->p.sq_off.tail == 4 && r->p.cq_off.head == 8 &&
	       r->p.cq_off.tail == 12 && r->p.cq_off.cqes == 64 &&
	       sizeof(struct io_uring_sqe) == 64;
}

static void fill_msg(struct io_uring_sqe *sqes, unsigned tail, unsigned mask, int fd0, int fd1,
		     unsigned char *bufs, unsigned msgno)
{
	unsigned base = tail;
	unsigned char *b0 = bufs + (msgno % RG_BATCH_MAX) * 2 * RG_MSG_LEN;
	unsigned char *b1 = b0 + RG_MSG_LEN;
	struct io_uring_sqe *s;

	s = &sqes[base & mask];
	memset(s, 0, sizeof(*s));
	s->opcode = IORING_OP_SEND;
	s->flags = IOSQE_IO_LINK;
	s->fd = fd0;
	s->addr = (unsigned long)b0;
	s->len = RG_MSG_LEN;
	s->msg_flags = MSG_NOSIGNAL;
	s->user_data = msgno;

	s = &sqes[(base + 1) & mask];
	memset(s, 0, sizeof(*s));
	s->opcode = IORING_OP_RECV;
	s->flags = IOSQE_IO_LINK;
	s->fd = fd1;
	s->addr = (unsigned long)b0;
	s->len = RG_MSG_LEN;
	s->msg_flags = MSG_NOSIGNAL;
	s->user_data = msgno;

	s = &sqes[(base + 2) & mask];
	memset(s, 0, sizeof(*s));
	s->opcode = IORING_OP_SEND;
	s->flags = IOSQE_IO_LINK;
	s->fd = fd1;
	s->addr = (unsigned long)b1;
	s->len = RG_MSG_LEN;
	s->msg_flags = MSG_NOSIGNAL;
	s->user_data = msgno;

	s = &sqes[(base + 3) & mask];
	memset(s, 0, sizeof(*s));
	s->opcode = IORING_OP_RECV;
	s->fd = fd0;
	s->addr = (unsigned long)b1;
	s->len = RG_MSG_LEN;
	s->msg_flags = MSG_NOSIGNAL;
	s->user_data = msgno;
}

static void reap(struct ring *r, unsigned want)
{
	unsigned head = *r->cq_head;
	unsigned tail = __atomic_load_n(r->cq_tail, __ATOMIC_ACQUIRE);
	unsigned got = 0;

	while (head != tail) {
		struct io_uring_cqe *cqe = &r->cqes[head & r->cq_mask];

		if (cqe->res != RG_MSG_LEN) {
			fprintf(stderr, "linux-rg-uring-loop: cqe res %d\n", cqe->res);
			exit(1);
		}
		head++;
		got++;
		if (got == want)
			break;
		tail = __atomic_load_n(r->cq_tail, __ATOMIC_ACQUIRE);
	}
	__atomic_store_n(r->cq_head, head, __ATOMIC_RELEASE);
	if (got != want) {
		fprintf(stderr, "linux-rg-uring-loop: reaped %u want %u\n", got, want);
		exit(1);
	}
}

static void run_standard(unsigned msgs, unsigned batch, int *sv, unsigned char *bufs,
			 unsigned *enters, unsigned long long *us)
{
	struct ring r;
	unsigned done = 0;
	unsigned long long t0, t1;

	ring_open(&r);
	*enters = 0;
	t0 = nsec_now();
	while (done < msgs) {
		unsigned nmsg = batch;
		unsigned nsqes, i, tail;
		int rc;

		if (done + nmsg > msgs)
			nmsg = msgs - done;
		nsqes = nmsg * RG_OPS_PER_MSG;
		tail = *r.sq_tail;
		for (i = 0; i < nmsg; i++)
			fill_msg(r.sqes, tail + i * RG_OPS_PER_MSG, r.sq_mask, sv[0], sv[1], bufs,
				 done + i);
		__atomic_store_n(r.sq_tail, tail + nsqes, __ATOMIC_RELEASE);
		(*enters)++;
		rc = (int)syscall(__NR_io_uring_enter, r.fd, nsqes, nsqes, IORING_ENTER_GETEVENTS,
				  NULL, 0);
		if (rc < 0)
			fail("io_uring_enter");
		reap(&r, nsqes);
		done += nmsg;
	}
	t1 = nsec_now();
	*us = (t1 - t0) / 1000ull;
	close(r.fd);
}

static void run_bpf(unsigned msgs, unsigned batch, int *sv, unsigned char *bufs, unsigned *enters,
		    unsigned *submits, unsigned long long *us)
{
	struct ring r;
	struct rg_uring_loop *skel;
	struct rg_loop_cfg cfg;
	unsigned long long t0, t1;
	unsigned int key = 0;
	int rc, err;

	ring_open(&r);
	if (!layout_ok(&r)) {
		fprintf(stderr, "linux-rg-uring-loop: kernel ring layout is not the 7.4 x86_64 one\n");
		exit(1);
	}
	skel = rg_uring_loop__open();
	if (!skel) {
		fprintf(stderr, "linux-rg-uring-loop: open failed\n");
		exit(1);
	}
	skel->struct_ops.rg_uring_loop->ring_fd = (unsigned int)r.fd;
	err = rg_uring_loop__load(skel);
	if (err) {
		fprintf(stderr, "linux-rg-uring-loop: load failed: %s\n", strerror(-err));
		exit(1);
	}
	memset(&cfg, 0, sizeof(cfg));
	cfg.bufs = (unsigned long)bufs;
	cfg.target = msgs;
	cfg.batch = batch;
	cfg.fd0 = sv[0];
	cfg.fd1 = sv[1];
	cfg.len = RG_MSG_LEN;
	if (bpf_map_update_elem(bpf_map__fd(skel->maps.rg_loop), &key, &cfg, BPF_ANY) < 0)
		fail("map update");
	err = rg_uring_loop__attach(skel);
	if (err) {
		fprintf(stderr, "linux-rg-uring-loop: attach failed: %s\n", strerror(-err));
		exit(1);
	}
	alarm(60);
	*enters = 1;
	t0 = nsec_now();
	rc = (int)syscall(__NR_io_uring_enter, r.fd, 0, 0, 0, NULL, 0);
	t1 = nsec_now();
	alarm(0);
	if (rc < 0)
		fail("bpf io_uring_enter");
	memset(&cfg, 0, sizeof(cfg));
	if (bpf_map_lookup_elem(bpf_map__fd(skel->maps.rg_loop), &key, &cfg) < 0)
		fail("map lookup");
	*submits = cfg.submits;
	*us = (t1 - t0) / 1000ull;
	if (cfg.err || cfg.done != msgs) {
		fprintf(stderr, "linux-rg-uring-loop: bpf done %u err %d last %d submits %u\n",
			cfg.done, cfg.err, cfg.last_ret, cfg.submits);
		exit(1);
	}
	rg_uring_loop__destroy(skel);
	close(r.fd);
}

static unsigned arg_u(const char *s)
{
	char *end = NULL;
	unsigned long v;

	errno = 0;
	v = strtoul(s, &end, 10);
	if (errno || !end || *end || v > 100000000ul) {
		fprintf(stderr, "linux-rg-uring-loop: bad number %s\n", s);
		exit(2);
	}
	return (unsigned)v;
}

int main(int argc, char **argv)
{
	unsigned msgs = RG_TARGET_MSGS;
	unsigned batch = RG_BATCH_MAX;
	unsigned char *bufs;
	int sv[2];
	unsigned std_enters = 0, bpf_enters = 0, submits = 0;
	unsigned long long std_us = 0, bpf_us = 0;
	int i;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--unit")) {
			if (rg_standard_enters(RG_TARGET_MSGS, RG_BATCH_MAX) != 12500)
				return 1;
			printf("uring-unit: ok\n");
			return 0;
		}
		if (!strcmp(argv[i], "--msgs") && i + 1 < argc)
			msgs = arg_u(argv[++i]);
		else if (!strcmp(argv[i], "--batch") && i + 1 < argc)
			batch = arg_u(argv[++i]);
		else {
			fprintf(stderr, "usage: linux-rg-uring-loop [--msgs N] [--batch N] [--unit]\n");
			return 2;
		}
	}
	if (!batch || batch > RG_BATCH_MAX || !msgs) {
		fprintf(stderr, "linux-rg-uring-loop: batch must be 1..%d\n", RG_BATCH_MAX);
		return 2;
	}

	libbpf_set_print(libbpf_pr);
	signal(SIGALRM, on_alarm);
	bufs = aligned_alloc(64, (size_t)RG_BATCH_MAX * 2 * RG_MSG_LEN);
	if (!bufs)
		fail("alloc");
	memset(bufs, 0x5a, (size_t)RG_BATCH_MAX * 2 * RG_MSG_LEN);
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0)
		fail("socketpair");

	run_standard(msgs, batch, sv, bufs, &std_enters, &std_us);
	printf("uring: standard enters=%u msgs=%u us=%llu\n", std_enters, msgs, std_us);
	run_bpf(msgs, batch, sv, bufs, &bpf_enters, &submits, &bpf_us);
	printf("uring: bpf enters=%u msgs=%u submits=%u us=%llu\n", bpf_enters, msgs, submits, bpf_us);
	if (bpf_enters >= std_enters) {
		printf("uring: result not_fewer\n");
		return 1;
	}
	printf("uring: result fewer_enters\n");
	return 0;
}
