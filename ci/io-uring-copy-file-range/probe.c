// SPDX-License-Identifier: GPL-2.0
/*
 * Guest validation and A/B benchmark for patch 0099
 * (IORING_OP_COPY_FILE_RANGE).
 *
 * Uses raw io_uring syscalls so it builds statically without liburing and
 * works identically on base Linux 7.4 (opcode 65 unsupported -> -EINVAL) and
 * patched Linux 7.4 + 0099 (opcode 65 supported).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <linux/io_uring.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#ifndef IORING_OP_COPY_FILE_RANGE
#define IORING_OP_COPY_FILE_RANGE 65
#endif

#ifndef SPLICE_F_FD_IN_FIXED
#define SPLICE_F_FD_IN_FIXED (1U << 31)
#endif

#ifndef IORING_SETUP_SQE128
#define IORING_SETUP_SQE128 (1U << 10)
#endif

#ifndef IORING_SETUP_SQE_MIXED
#define IORING_SETUP_SQE_MIXED (1U << 19)
#endif

#ifndef F_SETPIPE_SZ
#define F_SETPIPE_SZ 1031
#endif

#define SPLICE_CHUNK (1024U * 1024U)
#define MAX_ROUNDS 32

static int failures;

static void check_cond(bool ok, const char *name, const char *detail)
{
	if (ok) {
		printf("ok: %s (%s)\n", name, detail);
	} else {
		printf("FAIL: %s (%s)\n", name, detail);
		failures++;
	}
	fflush(stdout);
}

/* Compact SHA-256 for exact copy verification. */
struct sha256_ctx {
	uint32_t state[8];
	uint64_t bitlen;
	uint8_t buf[64];
	size_t buflen;
};

static const uint32_t sha256_k[64] = {
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5,
	0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
	0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
	0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
	0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
	0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
	0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
	0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
	0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
	0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
	0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
	0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
	0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5,
	0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
	0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
	0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

static inline uint32_t rotr32(uint32_t x, unsigned int n)
{
	return (x >> n) | (x << (32 - n));
}

static void sha256_transform(struct sha256_ctx *ctx, const uint8_t block[64])
{
	uint32_t w[64], a, b, c, d, e, f, g, h;
	int i;

	for (i = 0; i < 16; i++) {
		w[i] = ((uint32_t)block[i * 4] << 24) |
		       ((uint32_t)block[i * 4 + 1] << 16) |
		       ((uint32_t)block[i * 4 + 2] << 8) |
		       ((uint32_t)block[i * 4 + 3]);
	}
	for (i = 16; i < 64; i++) {
		uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^
			      (w[i - 15] >> 3);
		uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^
			      (w[i - 2] >> 10);
		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}

	a = ctx->state[0];
	b = ctx->state[1];
	c = ctx->state[2];
	d = ctx->state[3];
	e = ctx->state[4];
	f = ctx->state[5];
	g = ctx->state[6];
	h = ctx->state[7];

	for (i = 0; i < 64; i++) {
		uint32_t s1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
		uint32_t ch = (e & f) ^ ((~e) & g);
		uint32_t t1 = h + s1 + ch + sha256_k[i] + w[i];
		uint32_t s0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
		uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
		uint32_t t2 = s0 + maj;

		h = g;
		g = f;
		f = e;
		e = d + t1;
		d = c;
		c = b;
		b = a;
		a = t1 + t2;
	}

	ctx->state[0] += a;
	ctx->state[1] += b;
	ctx->state[2] += c;
	ctx->state[3] += d;
	ctx->state[4] += e;
	ctx->state[5] += f;
	ctx->state[6] += g;
	ctx->state[7] += h;
}

static void sha256_init(struct sha256_ctx *ctx)
{
	ctx->state[0] = 0x6a09e667;
	ctx->state[1] = 0xbb67ae85;
	ctx->state[2] = 0x3c6ef372;
	ctx->state[3] = 0xa54ff53a;
	ctx->state[4] = 0x510e527f;
	ctx->state[5] = 0x9b05688c;
	ctx->state[6] = 0x1f83d9ab;
	ctx->state[7] = 0x5be0cd19;
	ctx->bitlen = 0;
	ctx->buflen = 0;
}

static void sha256_update(struct sha256_ctx *ctx, const uint8_t *data, size_t len)
{
	size_t i = 0;

	if (ctx->buflen > 0) {
		size_t take = 64 - ctx->buflen;
		if (take > len)
			take = len;
		memcpy(ctx->buf + ctx->buflen, data, take);
		ctx->buflen += take;
		i += take;
		if (ctx->buflen == 64) {
			sha256_transform(ctx, ctx->buf);
			ctx->bitlen += 512;
			ctx->buflen = 0;
		}
	}
	while (i + 64 <= len) {
		sha256_transform(ctx, data + i);
		ctx->bitlen += 512;
		i += 64;
	}
	if (i < len) {
		ctx->buflen = len - i;
		memcpy(ctx->buf, data + i, ctx->buflen);
	}
}

static void sha256_final(struct sha256_ctx *ctx, uint8_t out[32])
{
	uint64_t total_bits = ctx->bitlen + (uint64_t)ctx->buflen * 8;
	int i;

	ctx->buf[ctx->buflen++] = 0x80;
	if (ctx->buflen > 56) {
		memset(ctx->buf + ctx->buflen, 0, 64 - ctx->buflen);
		sha256_transform(ctx, ctx->buf);
		ctx->buflen = 0;
	}
	memset(ctx->buf + ctx->buflen, 0, 56 - ctx->buflen);
	for (i = 0; i < 8; i++)
		ctx->buf[56 + i] = (uint8_t)(total_bits >> (56 - i * 8));
	sha256_transform(ctx, ctx->buf);

	for (i = 0; i < 8; i++) {
		out[i * 4] = (uint8_t)(ctx->state[i] >> 24);
		out[i * 4 + 1] = (uint8_t)(ctx->state[i] >> 16);
		out[i * 4 + 2] = (uint8_t)(ctx->state[i] >> 8);
		out[i * 4 + 3] = (uint8_t)(ctx->state[i]);
	}
}

static int hash_file_range(const char *path, off_t off, size_t len, uint8_t digest[32])
{
	int fd = open(path, O_RDONLY);
	uint8_t buf[65536];
	struct sha256_ctx ctx;
	size_t rem = len;

	if (fd < 0)
		return -errno;
	sha256_init(&ctx);
	while (rem > 0) {
		size_t want = rem < sizeof(buf) ? rem : sizeof(buf);
		ssize_t n = pread(fd, buf, want, off);
		if (n <= 0) {
			int err = n < 0 ? -errno : -EIO;
			close(fd);
			return err;
		}
		sha256_update(&ctx, buf, (size_t)n);
		off += n;
		rem -= (size_t)n;
	}
	close(fd);
	sha256_final(&ctx, digest);
	return 0;
}

static void digest_hex(const uint8_t d[32], char out[17])
{
	static const char hex[] = "0123456789abcdef";
	int i;

	for (i = 0; i < 8; i++) {
		out[i * 2] = hex[d[i] >> 4];
		out[i * 2 + 1] = hex[d[i] & 0xf];
	}
	out[16] = '\0';
}

/* Raw io_uring wrapper supporting normal, SQE128, and SQE_MIXED rings. */
struct ring {
	int fd;
	uint32_t flags;
	size_t sq_stride;
	void *sq_ring;
	size_t sq_ring_sz;
	void *cq_ring;
	size_t cq_ring_sz;
	void *sqes;
	size_t sqes_sz;
	uint32_t *sq_head;
	uint32_t *sq_tail;
	uint32_t *sq_mask;
	uint32_t *sq_array;
	uint32_t *cq_head;
	uint32_t *cq_tail;
	uint32_t *cq_mask;
	struct io_uring_cqe *cqes;
};

static int sys_io_uring_setup(unsigned int entries, struct io_uring_params *p)
{
	return (int)syscall(__NR_io_uring_setup, entries, p);
}

static int sys_io_uring_enter(int fd, unsigned int to_submit,
			      unsigned int min_complete, unsigned int flags)
{
	return (int)syscall(__NR_io_uring_enter, fd, to_submit, min_complete,
			    flags, NULL, 0);
}

static int sys_io_uring_register(int fd, unsigned int opcode, void *arg,
				 unsigned int nr_args)
{
	return (int)syscall(__NR_io_uring_register, fd, opcode, arg, nr_args);
}

static int ring_init(struct ring *r, unsigned int entries, uint32_t flags)
{
	struct io_uring_params p;
	int fd;

	memset(r, 0, sizeof(*r));
	memset(&p, 0, sizeof(p));
	p.flags = flags;
	fd = sys_io_uring_setup(entries, &p);
	if (fd < 0)
		return -errno;

	r->fd = fd;
	r->flags = flags;
	r->sq_stride = (flags & IORING_SETUP_SQE128) ? 128 : sizeof(struct io_uring_sqe);
	r->sq_ring_sz = p.sq_off.array + p.sq_entries * sizeof(uint32_t);
	r->cq_ring_sz = p.cq_off.cqes + p.cq_entries * sizeof(struct io_uring_cqe);
	if (p.features & IORING_FEAT_SINGLE_MMAP) {
		if (r->cq_ring_sz > r->sq_ring_sz)
			r->sq_ring_sz = r->cq_ring_sz;
		r->cq_ring_sz = r->sq_ring_sz;
	}

	r->sq_ring = mmap(NULL, r->sq_ring_sz, PROT_READ | PROT_WRITE,
			  MAP_SHARED | MAP_POPULATE, fd, IORING_OFF_SQ_RING);
	if (r->sq_ring == MAP_FAILED) {
		close(fd);
		return -errno;
	}
	if (p.features & IORING_FEAT_SINGLE_MMAP) {
		r->cq_ring = r->sq_ring;
	} else {
		r->cq_ring = mmap(NULL, r->cq_ring_sz, PROT_READ | PROT_WRITE,
				  MAP_SHARED | MAP_POPULATE, fd, IORING_OFF_CQ_RING);
		if (r->cq_ring == MAP_FAILED) {
			munmap(r->sq_ring, r->sq_ring_sz);
			close(fd);
			return -errno;
		}
	}

	r->sqes_sz = p.sq_entries * r->sq_stride;
	r->sqes = mmap(NULL, r->sqes_sz, PROT_READ | PROT_WRITE,
		       MAP_SHARED | MAP_POPULATE, fd, IORING_OFF_SQES);
	if (r->sqes == MAP_FAILED) {
		if (r->cq_ring != r->sq_ring)
			munmap(r->cq_ring, r->cq_ring_sz);
		munmap(r->sq_ring, r->sq_ring_sz);
		close(fd);
		return -errno;
	}

	r->sq_head = (uint32_t *)((char *)r->sq_ring + p.sq_off.head);
	r->sq_tail = (uint32_t *)((char *)r->sq_ring + p.sq_off.tail);
	r->sq_mask = (uint32_t *)((char *)r->sq_ring + p.sq_off.ring_mask);
	r->sq_array = (uint32_t *)((char *)r->sq_ring + p.sq_off.array);
	r->cq_head = (uint32_t *)((char *)r->cq_ring + p.cq_off.head);
	r->cq_tail = (uint32_t *)((char *)r->cq_ring + p.cq_off.tail);
	r->cq_mask = (uint32_t *)((char *)r->cq_ring + p.cq_off.ring_mask);
	r->cqes = (struct io_uring_cqe *)((char *)r->cq_ring + p.cq_off.cqes);
	return 0;
}

static void ring_exit(struct ring *r)
{
	munmap(r->sqes, r->sqes_sz);
	if (r->cq_ring != r->sq_ring)
		munmap(r->cq_ring, r->cq_ring_sz);
	munmap(r->sq_ring, r->sq_ring_sz);
	close(r->fd);
}

static struct io_uring_sqe *ring_get_sqe(struct ring *r, uint32_t *slot_out)
{
	uint32_t tail = atomic_load_explicit((_Atomic uint32_t *)r->sq_tail,
					     memory_order_relaxed);
	uint32_t idx = tail & *r->sq_mask;
	struct io_uring_sqe *sqe =
		(struct io_uring_sqe *)((char *)r->sqes + (size_t)idx * r->sq_stride);

	memset(sqe, 0, r->sq_stride);
	r->sq_array[idx] = idx;
	if (slot_out)
		*slot_out = tail + 1;
	return sqe;
}

static void ring_commit_sqes(struct ring *r, uint32_t new_tail)
{
	atomic_store_explicit((_Atomic uint32_t *)r->sq_tail, new_tail,
			      memory_order_release);
}

static int ring_submit_and_wait(struct ring *r, unsigned int nr_submit,
				unsigned int min_complete)
{
	int ret;

	do {
		ret = sys_io_uring_enter(r->fd, nr_submit, min_complete,
					 IORING_ENTER_GETEVENTS);
	} while (ret < 0 && errno == EINTR);
	return ret < 0 ? -errno : ret;
}

static bool ring_pop_cqe(struct ring *r, struct io_uring_cqe *out)
{
	uint32_t head = atomic_load_explicit((_Atomic uint32_t *)r->cq_head,
					     memory_order_relaxed);
	uint32_t tail = atomic_load_explicit((_Atomic uint32_t *)r->cq_tail,
					     memory_order_acquire);
	if (head == tail)
		return false;
	*out = r->cqes[head & *r->cq_mask];
	atomic_store_explicit((_Atomic uint32_t *)r->cq_head, head + 1,
			      memory_order_release);
	return true;
}

static int ring_wait_one(struct ring *r, struct io_uring_cqe *out)
{
	while (!ring_pop_cqe(r, out)) {
		int ret = ring_submit_and_wait(r, 0, 1);
		if (ret < 0)
			return ret;
	}
	return 0;
}

static int submit_single_cfr(struct ring *r, int fd_in, uint64_t off_in,
			     int fd_out, uint64_t off_out, uint32_t len,
			     uint32_t splice_flags, uint8_t sqe_flags,
			     int32_t *res_out)
{
	uint32_t next_tail = 0;
	struct io_uring_sqe *sqe = ring_get_sqe(r, &next_tail);
	struct io_uring_cqe cqe;
	int ret;

	sqe->opcode = IORING_OP_COPY_FILE_RANGE;
	sqe->flags = sqe_flags;
	sqe->fd = fd_out;
	sqe->off = off_out;
	sqe->splice_off_in = off_in;
	sqe->len = len;
	sqe->splice_flags = splice_flags;
	sqe->splice_fd_in = fd_in;
	sqe->user_data = 0xcf100001ULL;

	ring_commit_sqes(r, next_tail);
	ret = ring_submit_and_wait(r, 1, 1);
	if (ret < 0)
		return ret;
	ret = ring_wait_one(r, &cqe);
	if (ret < 0)
		return ret;
	*res_out = cqe.res;
	return 0;
}

static int write_random_file(const char *path, size_t size, uint64_t seed)
{
	int fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0600);
	uint8_t buf[65536];
	uint64_t x = seed ? seed : 0x9e3779b97f4a7c15ULL;
	size_t done = 0;

	if (fd < 0)
		return -errno;
	while (done < size) {
		size_t chunk = size - done;
		size_t i;
		if (chunk > sizeof(buf))
			chunk = sizeof(buf);
		for (i = 0; i + 8 <= chunk; i += 8) {
			x ^= x >> 12;
			x ^= x << 25;
			x ^= x >> 27;
			uint64_t v = x * 2685821657736338717ULL;
			memcpy(buf + i, &v, 8);
		}
		for (; i < chunk; i++) {
			x ^= x >> 12;
			x ^= x << 25;
			x ^= x >> 27;
			buf[i] = (uint8_t)(x & 0xff);
		}
		size_t off = 0;
		while (off < chunk) {
			ssize_t n = write(fd, buf + off, chunk - off);
			if (n <= 0) {
				int err = n < 0 ? -errno : -EIO;
				close(fd);
				return err;
			}
			off += (size_t)n;
		}
		done += chunk;
	}
	if (fsync(fd) < 0 || syncfs(fd) < 0) {
		int err = -errno;
		close(fd);
		return err;
	}
	close(fd);
	return 0;
}

static uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* Read field 7 (sectors written) from /sys/block/<dev>/stat. */
static int read_blk_write_bytes(const char *dev, uint64_t *bytes_out)
{
	char path[128];
	FILE *f;
	unsigned long long f1, f2, f3, f4, f5, f6, write_sectors;

	snprintf(path, sizeof(path), "/sys/block/%s/stat", dev);
	f = fopen(path, "r");
	if (!f)
		return -errno;
	if (fscanf(f, "%llu %llu %llu %llu %llu %llu %llu",
		   &f1, &f2, &f3, &f4, &f5, &f6, &write_sectors) != 7) {
		fclose(f);
		return -EIO;
	}
	fclose(f);
	*bytes_out = (uint64_t)write_sectors * 512ULL;
	return 0;
}

static int compare_double(const void *a, const void *b)
{
	double da = *(const double *)a;
	double db = *(const double *)b;
	return (da > db) - (da < db);
}

static int compare_u64(const void *a, const void *b)
{
	uint64_t ua = *(const uint64_t *)a;
	uint64_t ub = *(const uint64_t *)b;
	return (ua > ub) - (ua < ub);
}

static double median_double(const double *vals, int n)
{
	double tmp[MAX_ROUNDS];

	memcpy(tmp, vals, (size_t)n * sizeof(double));
	qsort(tmp, (size_t)n, sizeof(double), compare_double);
	if (n % 2 == 1)
		return tmp[n / 2];
	return 0.5 * (tmp[n / 2 - 1] + tmp[n / 2]);
}

static uint64_t median_u64(const uint64_t *vals, int n)
{
	uint64_t tmp[MAX_ROUNDS];

	memcpy(tmp, vals, (size_t)n * sizeof(uint64_t));
	qsort(tmp, (size_t)n, sizeof(uint64_t), compare_u64);
	if (n % 2 == 1)
		return tmp[n / 2];
	return (tmp[n / 2 - 1] + tmp[n / 2]) / 2;
}

static double min_double(const double *vals, int n)
{
	double m = vals[0];
	for (int i = 1; i < n; i++)
		if (vals[i] < m)
			m = vals[i];
	return m;
}

static double max_double(const double *vals, int n)
{
	double m = vals[0];
	for (int i = 1; i < n; i++)
		if (vals[i] > m)
			m = vals[i];
	return m;
}

static uint64_t min_u64(const uint64_t *vals, int n)
{
	uint64_t m = vals[0];
	for (int i = 1; i < n; i++)
		if (vals[i] < m)
			m = vals[i];
	return m;
}

static uint64_t max_u64(const uint64_t *vals, int n)
{
	uint64_t m = vals[0];
	for (int i = 1; i < n; i++)
		if (vals[i] > m)
			m = vals[i];
	return m;
}

static int check_btrfs_reflink_fiemap(const char *src_path, const char *dst_path,
				      bool *shared_out)
{
	uint8_t b1[sizeof(struct fiemap) + sizeof(struct fiemap_extent)];
	uint8_t b2[sizeof(struct fiemap) + sizeof(struct fiemap_extent)];
	struct fiemap *fm1 = (struct fiemap *)b1;
	struct fiemap *fm2 = (struct fiemap *)b2;
	int fd1 = open(src_path, O_RDONLY);
	int fd2 = open(dst_path, O_RDONLY);

	*shared_out = false;
	if (fd1 < 0 || fd2 < 0) {
		int err = -errno;
		if (fd1 >= 0)
			close(fd1);
		if (fd2 >= 0)
			close(fd2);
		return err;
	}
	memset(b1, 0, sizeof(b1));
	memset(b2, 0, sizeof(b2));
	fm1->fm_length = ~0ULL;
	fm1->fm_extent_count = 1;
	fm1->fm_flags = FIEMAP_FLAG_SYNC;
	fm2->fm_length = ~0ULL;
	fm2->fm_extent_count = 1;
	fm2->fm_flags = FIEMAP_FLAG_SYNC;

	if (ioctl(fd1, FS_IOC_FIEMAP, fm1) < 0 || ioctl(fd2, FS_IOC_FIEMAP, fm2) < 0) {
		int err = -errno;
		close(fd1);
		close(fd2);
		return err;
	}
	close(fd1);
	close(fd2);
	if (fm1->fm_mapped_extents >= 1 && fm2->fm_mapped_extents >= 1) {
		*shared_out = (fm1->fm_extents[0].fe_physical ==
			       fm2->fm_extents[0].fe_physical) &&
			      (fm2->fm_extents[0].fe_flags & FIEMAP_EXTENT_SHARED);
	}
	return 0;
}

static int run_cfr_copy_bench(struct ring *r, const char *src_path,
			      const char *dst_path, size_t size,
			      const char *blkdev, double *ms_out,
			      uint64_t *written_out)
{
	int fd_in = open(src_path, O_RDONLY);
	int fd_out = open(dst_path, O_CREAT | O_TRUNC | O_WRONLY, 0600);
	uint64_t w0 = 0, w1 = 0, t0, t1;
	size_t off = 0;

	if (fd_in < 0 || fd_out < 0) {
		int err = -errno;
		if (fd_in >= 0)
			close(fd_in);
		if (fd_out >= 0)
			close(fd_out);
		return err;
	}
	syncfs(fd_out);
	if (read_blk_write_bytes(blkdev, &w0) < 0)
		w0 = 0;
	t0 = now_ns();
	while (off < size) {
		uint32_t want = (size - off > 0x7ffff000U) ? 0x7ffff000U :
				(uint32_t)(size - off);
		int32_t res = 0;
		int rc = submit_single_cfr(r, fd_in, off, fd_out, off, want,
					   0, 0, &res);
		if (rc < 0) {
			close(fd_in);
			close(fd_out);
			return rc;
		}
		if (res <= 0) {
			close(fd_in);
			close(fd_out);
			return res < 0 ? res : -EIO;
		}
		off += (size_t)res;
	}
	if (fsync(fd_out) < 0 || syncfs(fd_out) < 0) {
		int err = -errno;
		close(fd_in);
		close(fd_out);
		return err;
	}
	t1 = now_ns();
	if (read_blk_write_bytes(blkdev, &w1) < 0)
		w1 = w0;
	close(fd_in);
	close(fd_out);
	*ms_out = (double)(t1 - t0) / 1e6;
	*written_out = (w1 >= w0) ? (w1 - w0) : 0;
	return 0;
}

static int run_splice_copy_bench(struct ring *r, const char *src_path,
				 const char *dst_path, size_t size,
				 const char *blkdev, double *ms_out,
				 uint64_t *written_out)
{
	int fd_in = open(src_path, O_RDONLY);
	int fd_out = open(dst_path, O_CREAT | O_TRUNC | O_WRONLY, 0600);
	int pfd[2] = { -1, -1 };
	uint64_t w0 = 0, w1 = 0, t0, t1;
	size_t off = 0;

	if (fd_in < 0 || fd_out < 0 || pipe2(pfd, O_CLOEXEC) < 0) {
		int err = -errno;
		if (fd_in >= 0)
			close(fd_in);
		if (fd_out >= 0)
			close(fd_out);
		return err;
	}
	(void)fcntl(pfd[1], F_SETPIPE_SZ, SPLICE_CHUNK);

	syncfs(fd_out);
	if (read_blk_write_bytes(blkdev, &w0) < 0)
		w0 = 0;
	t0 = now_ns();
	while (off < size) {
		uint32_t chunk = (size - off > SPLICE_CHUNK) ? SPLICE_CHUNK :
				 (uint32_t)(size - off);
		uint32_t t_a = 0, t_b = 0;
		struct io_uring_sqe *s1, *s2;
		struct io_uring_cqe c1, c2;
		int rc;

		s1 = ring_get_sqe(r, &t_a);
		s1->opcode = IORING_OP_SPLICE;
		s1->flags = IOSQE_IO_LINK;
		s1->fd = pfd[1];
		s1->off = (uint64_t)-1;
		s1->splice_off_in = off;
		s1->len = chunk;
		s1->splice_flags = 0;
		s1->splice_fd_in = fd_in;
		s1->user_data = 1;
		ring_commit_sqes(r, t_a);

		s2 = ring_get_sqe(r, &t_b);
		s2->opcode = IORING_OP_SPLICE;
		s2->flags = 0;
		s2->fd = fd_out;
		s2->off = off;
		s2->splice_off_in = (uint64_t)-1;
		s2->len = chunk;
		s2->splice_flags = 0;
		s2->splice_fd_in = pfd[0];
		s2->user_data = 2;
		ring_commit_sqes(r, t_b);

		rc = ring_submit_and_wait(r, 2, 2);
		if (rc < 0) {
			close(pfd[0]);
			close(pfd[1]);
			close(fd_in);
			close(fd_out);
			return rc;
		}
		if (ring_wait_one(r, &c1) < 0 || ring_wait_one(r, &c2) < 0 ||
		    c1.res <= 0 || c2.res <= 0 || c1.res != c2.res) {
			close(pfd[0]);
			close(pfd[1]);
			close(fd_in);
			close(fd_out);
			return -EIO;
		}
		off += (size_t)c2.res;
	}
	if (fsync(fd_out) < 0 || syncfs(fd_out) < 0) {
		int err = -errno;
		close(pfd[0]);
		close(pfd[1]);
		close(fd_in);
		close(fd_out);
		return err;
	}
	t1 = now_ns();
	if (read_blk_write_bytes(blkdev, &w1) < 0)
		w1 = w0;
	close(pfd[0]);
	close(pfd[1]);
	close(fd_in);
	close(fd_out);
	*ms_out = (double)(t1 - t0) / 1e6;
	*written_out = (w1 >= w0) ? (w1 - w0) : 0;
	return 0;
}

static bool probe_opcode_supported(struct ring *r, uint8_t op, uint8_t *last_op_out)
{
	struct {
		struct io_uring_probe hdr;
		struct io_uring_probe_op ops[128];
	} pr;

	memset(&pr, 0, sizeof(pr));
	if (sys_io_uring_register(r->fd, IORING_REGISTER_PROBE, &pr, 128) < 0) {
		*last_op_out = 0;
		return false;
	}
	*last_op_out = pr.hdr.last_op;
	if (op > pr.hdr.last_op)
		return false;
	return (pr.ops[op].flags & IO_URING_OP_SUPPORTED) != 0;
}

static void must_ftruncate(int fd, off_t len)
{
	if (ftruncate(fd, len) < 0)
		check_cond(false, "ftruncate", strerror(errno));
}

static void run_functional_tests(struct ring *r, const char *btrfs_dir,
				 const char *ext4_dir)
{
	char p_in[256], p_out[256], detail[160];
	uint8_t h_in[32], h_out[32];
	int fd_in, fd_out, fd_ro, fd_wo, fd_dir;
	int32_t res = 0;
	int rc;

	/* 1. Btrfs unaligned fallback (regular copy on btrfs) + f_pos invariance. */
	snprintf(p_in, sizeof(p_in), "%s/unalign_in.bin", btrfs_dir);
	snprintf(p_out, sizeof(p_out), "%s/unalign_out.bin", btrfs_dir);
	rc = write_random_file(p_in, 65536, 0x1111);
	check_cond(rc == 0, "btrfs_unaligned_setup", rc == 0 ? "ok" : "setup failed");
	fd_in = open(p_in, O_RDONLY);
	fd_out = open(p_out, O_CREAT | O_TRUNC | O_RDWR, 0600);
	lseek(fd_in, 777, SEEK_SET);
	lseek(fd_out, 333, SEEK_SET);
	rc = submit_single_cfr(r, fd_in, 123, fd_out, 456, 32768, 0, 0, &res);
	off_t pos_in_after = lseek(fd_in, 0, SEEK_CUR);
	off_t pos_out_after = lseek(fd_out, 0, SEEK_CUR);
	close(fd_in);
	close(fd_out);
	hash_file_range(p_in, 123, 32768, h_in);
	hash_file_range(p_out, 456, 32768, h_out);
	snprintf(detail, sizeof(detail), "res=%d pos_in=%lld pos_out=%lld",
		 res, (long long)pos_in_after, (long long)pos_out_after);
	check_cond(rc == 0 && res == 32768 && memcmp(h_in, h_out, 32) == 0 &&
		   pos_in_after == 777 && pos_out_after == 333,
		   "btrfs_unaligned_and_fpos", detail);

	/* 2. Ext4 regular copy (full + offset) + f_pos invariance. */
	snprintf(p_in, sizeof(p_in), "%s/ext4_in.bin", ext4_dir);
	snprintf(p_out, sizeof(p_out), "%s/ext4_out.bin", ext4_dir);
	rc = write_random_file(p_in, 1024 * 1024, 0x2222);
	check_cond(rc == 0, "ext4_setup", rc == 0 ? "ok" : "setup failed");
	fd_in = open(p_in, O_RDONLY);
	fd_out = open(p_out, O_CREAT | O_TRUNC | O_RDWR, 0600);
	lseek(fd_in, 100, SEEK_SET);
	lseek(fd_out, 200, SEEK_SET);
	rc = submit_single_cfr(r, fd_in, 0, fd_out, 0, 1024 * 1024, 0, 0, &res);
	pos_in_after = lseek(fd_in, 0, SEEK_CUR);
	pos_out_after = lseek(fd_out, 0, SEEK_CUR);
	close(fd_in);
	close(fd_out);
	hash_file_range(p_in, 0, 1024 * 1024, h_in);
	hash_file_range(p_out, 0, 1024 * 1024, h_out);
	snprintf(detail, sizeof(detail), "res=%d pos_in=%lld pos_out=%lld",
		 res, (long long)pos_in_after, (long long)pos_out_after);
	check_cond(rc == 0 && res == 1024 * 1024 && memcmp(h_in, h_out, 32) == 0 &&
		   pos_in_after == 100 && pos_out_after == 200,
		   "ext4_regular_copy", detail);

	/* Ext4 partial offset copy. */
	snprintf(p_out, sizeof(p_out), "%s/ext4_part.bin", ext4_dir);
	fd_in = open(p_in, O_RDONLY);
	fd_out = open(p_out, O_CREAT | O_TRUNC | O_RDWR, 0600);
	rc = submit_single_cfr(r, fd_in, 4096, fd_out, 8192, 65536, 0, 0, &res);
	close(fd_in);
	close(fd_out);
	hash_file_range(p_in, 4096, 65536, h_in);
	hash_file_range(p_out, 8192, 65536, h_out);
	snprintf(detail, sizeof(detail), "res=%d", res);
	check_cond(rc == 0 && res == 65536 && memcmp(h_in, h_out, 32) == 0,
		   "ext4_offset_copy", detail);

	/* 3. Same-fs tmpfs regular copy. */
	rc = write_random_file("/tmp/cfr_tmp_in", 131072, 0x3333);
	fd_in = open("/tmp/cfr_tmp_in", O_RDONLY);
	fd_out = open("/tmp/cfr_tmp_out", O_CREAT | O_TRUNC | O_RDWR, 0600);
	rc = submit_single_cfr(r, fd_in, 0, fd_out, 0, 131072, 0, 0, &res);
	close(fd_in);
	close(fd_out);
	hash_file_range("/tmp/cfr_tmp_in", 0, 131072, h_in);
	hash_file_range("/tmp/cfr_tmp_out", 0, 131072, h_out);
	snprintf(detail, sizeof(detail), "res=%d", res);
	check_cond(rc == 0 && res == 131072 && memcmp(h_in, h_out, 32) == 0,
		   "tmpfs_same_fs_copy", detail);

	/* 4. Cross-fs copy (btrfs -> ext4 and tmpfs -> btrfs) matches syscall (-EXDEV). */
	snprintf(p_in, sizeof(p_in), "%s/unalign_in.bin", btrfs_dir);
	snprintf(p_out, sizeof(p_out), "%s/xfs_out.bin", ext4_dir);
	fd_in = open(p_in, O_RDONLY);
	fd_out = open(p_out, O_CREAT | O_TRUNC | O_RDWR, 0600);
	loff_t sys_off_in = 0, sys_off_out = 0;
	ssize_t sys_rc = syscall(__NR_copy_file_range, fd_in, &sys_off_in,
				 fd_out, &sys_off_out, 4096, 0);
	int sys_err = sys_rc < 0 ? -errno : (int)sys_rc;
	rc = submit_single_cfr(r, fd_in, 0, fd_out, 0, 4096, 0, 0, &res);
	close(fd_in);
	close(fd_out);
	snprintf(detail, sizeof(detail), "uring=%d syscall=%d", res, sys_err);
	check_cond(rc == 0 && res == -EXDEV && sys_err == -EXDEV,
		   "cross_fs_btrfs_to_ext4_exdev", detail);

	snprintf(p_out, sizeof(p_out), "%s/xfs_from_tmp.bin", btrfs_dir);
	fd_in = open("/tmp/cfr_tmp_in", O_RDONLY);
	fd_out = open(p_out, O_CREAT | O_TRUNC | O_RDWR, 0600);
	rc = submit_single_cfr(r, fd_in, 0, fd_out, 0, 4096, 0, 0, &res);
	close(fd_in);
	close(fd_out);
	snprintf(detail, sizeof(detail), "uring=%d", res);
	check_cond(rc == 0 && res == -EXDEV, "cross_fs_tmpfs_to_btrfs_exdev", detail);

	/* 5. Fixed files: fd_in fixed, fd_out fixed, both fixed, bad fixed indices. */
	snprintf(p_in, sizeof(p_in), "%s/unalign_in.bin", btrfs_dir);
	snprintf(p_out, sizeof(p_out), "%s/fixed_out.bin", btrfs_dir);
	fd_in = open(p_in, O_RDONLY);
	fd_out = open(p_out, O_CREAT | O_TRUNC | O_RDWR, 0600);
	int reg_fds[2] = { fd_in, fd_out };
	rc = sys_io_uring_register(r->fd, IORING_REGISTER_FILES, reg_fds, 2);
	check_cond(rc == 0, "register_fixed_files", rc == 0 ? "ok" : "failed");

	rc = submit_single_cfr(r, 0, 0, fd_out, 0, 65536, SPLICE_F_FD_IN_FIXED, 0, &res);
	hash_file_range(p_in, 0, 65536, h_in);
	hash_file_range(p_out, 0, 65536, h_out);
	snprintf(detail, sizeof(detail), "res=%d", res);
	check_cond(rc == 0 && res == 65536 && memcmp(h_in, h_out, 32) == 0,
		   "fixed_fd_in_only", detail);

	must_ftruncate(fd_out, 0);
	rc = submit_single_cfr(r, fd_in, 0, 1, 0, 65536, 0, IOSQE_FIXED_FILE, &res);
	hash_file_range(p_out, 0, 65536, h_out);
	snprintf(detail, sizeof(detail), "res=%d", res);
	check_cond(rc == 0 && res == 65536 && memcmp(h_in, h_out, 32) == 0,
		   "fixed_fd_out_only", detail);

	must_ftruncate(fd_out, 0);
	rc = submit_single_cfr(r, 0, 0, 1, 0, 65536, SPLICE_F_FD_IN_FIXED,
			       IOSQE_FIXED_FILE, &res);
	hash_file_range(p_out, 0, 65536, h_out);
	snprintf(detail, sizeof(detail), "res=%d", res);
	check_cond(rc == 0 && res == 65536 && memcmp(h_in, h_out, 32) == 0,
		   "fixed_both_fds", detail);

	rc = submit_single_cfr(r, 99, 0, fd_out, 0, 4096, SPLICE_F_FD_IN_FIXED, 0, &res);
	snprintf(detail, sizeof(detail), "res=%d", res);
	check_cond(rc == 0 && res == -EBADF, "fixed_bad_fd_in_ebadf", detail);

	rc = submit_single_cfr(r, fd_in, 0, 99, 0, 4096, 0, IOSQE_FIXED_FILE, &res);
	snprintf(detail, sizeof(detail), "res=%d", res);
	check_cond(rc == 0 && res == -EBADF, "fixed_bad_fd_out_ebadf", detail);

	sys_io_uring_register(r->fd, IORING_UNREGISTER_FILES, NULL, 0);

	/* 6. Invalid flags, offsets, reserved SQE fields, error paths. */
	rc = submit_single_cfr(r, fd_in, 0, fd_out, 0, 4096, 1U, 0, &res);
	snprintf(detail, sizeof(detail), "res=%d", res);
	check_cond(rc == 0 && res == -EINVAL, "invalid_splice_flag_move", detail);

	rc = submit_single_cfr(r, fd_in, 0, fd_out, 0, 4096,
			       SPLICE_F_FD_IN_FIXED | 0x42U, 0, &res);
	snprintf(detail, sizeof(detail), "res=%d", res);
	check_cond(rc == 0 && res == -EINVAL, "invalid_splice_flag_combo", detail);

	rc = submit_single_cfr(r, fd_in, (uint64_t)-1, fd_out, 0, 4096, 0, 0, &res);
	snprintf(detail, sizeof(detail), "res=%d", res);
	check_cond(rc == 0 && res == -EINVAL, "negative_off_in", detail);

	rc = submit_single_cfr(r, fd_in, 0, fd_out, (uint64_t)-1, 4096, 0, 0, &res);
	snprintf(detail, sizeof(detail), "res=%d", res);
	check_cond(rc == 0 && res == -EINVAL, "negative_off_out", detail);

	rc = submit_single_cfr(r, fd_in, (uint64_t)INT64_MIN, fd_out, 0, 4096, 0, 0, &res);
	snprintf(detail, sizeof(detail), "res=%d", res);
	check_cond(rc == 0 && res == -EINVAL, "int64_min_off_in", detail);

	/* Reserved SQE fields: addr3, __pad2[0], buf_index, ioprio, IOSQE_BUFFER_SELECT. */
	for (int k = 0; k < 5; k++) {
		uint32_t nt = 0;
		struct io_uring_sqe *sqe = ring_get_sqe(r, &nt);
		struct io_uring_cqe cqe;
		const char *names[5] = {
			"nonzero_addr3", "nonzero_pad2", "nonzero_buf_index",
			"nonzero_ioprio", "buffer_select_flag"
		};
		int expected[5] = { -EINVAL, -EINVAL, -EINVAL, -EINVAL, -EOPNOTSUPP };

		sqe->opcode = IORING_OP_COPY_FILE_RANGE;
		sqe->fd = fd_out;
		sqe->off = 0;
		sqe->splice_off_in = 0;
		sqe->len = 4096;
		sqe->splice_fd_in = fd_in;
		if (k == 0)
			sqe->addr3 = 1;
		else if (k == 1)
			sqe->__pad2[0] = 1;
		else if (k == 2)
			sqe->buf_index = 1;
		else if (k == 3)
			sqe->ioprio = 1;
		else if (k == 4)
			sqe->flags = IOSQE_BUFFER_SELECT;
		ring_commit_sqes(r, nt);
		rc = ring_submit_and_wait(r, 1, 1);
		if (rc >= 0)
			rc = ring_wait_one(r, &cqe);
		snprintf(detail, sizeof(detail), "res=%d expected=%d", cqe.res, expected[k]);
		check_cond(rc == 0 && cqe.res == expected[k], names[k], detail);
	}

	/* Bad normal fds, wrong open modes, directory, overlapping range, zero len. */
	rc = submit_single_cfr(r, 9999, 0, fd_out, 0, 4096, 0, 0, &res);
	snprintf(detail, sizeof(detail), "res=%d", res);
	check_cond(rc == 0 && res == -EBADF, "bad_normal_fd_in", detail);

	rc = submit_single_cfr(r, fd_in, 0, 9999, 0, 4096, 0, 0, &res);
	snprintf(detail, sizeof(detail), "res=%d", res);
	check_cond(rc == 0 && res == -EBADF, "bad_normal_fd_out", detail);

	fd_ro = open(p_out, O_RDONLY);
	rc = submit_single_cfr(r, fd_in, 0, fd_ro, 0, 4096, 0, 0, &res);
	snprintf(detail, sizeof(detail), "res=%d", res);
	check_cond(rc == 0 && res == -EBADF, "readonly_fd_out", detail);

	/* Zero-length pass-through: read-only fd_out still gets -EBADF; valid gets 0. */
	rc = submit_single_cfr(r, fd_in, 0, fd_ro, 0, 0, 0, 0, &res);
	snprintf(detail, sizeof(detail), "res=%d", res);
	check_cond(rc == 0 && res == -EBADF, "zero_len_readonly_fd_out_ebadf", detail);
	close(fd_ro);

	rc = submit_single_cfr(r, fd_in, 0, fd_out, 0, 0, 0, 0, &res);
	snprintf(detail, sizeof(detail), "res=%d", res);
	check_cond(rc == 0 && res == 0, "zero_len_valid_fds", detail);

	fd_wo = open(p_out, O_WRONLY);
	rc = submit_single_cfr(r, fd_wo, 0, fd_out, 0, 4096, 0, 0, &res);
	close(fd_wo);
	snprintf(detail, sizeof(detail), "res=%d", res);
	check_cond(rc == 0 && res == -EBADF, "writeonly_fd_in", detail);

	fd_dir = open(btrfs_dir, O_RDONLY | O_DIRECTORY);
	rc = submit_single_cfr(r, fd_dir, 0, fd_out, 0, 4096, 0, 0, &res);
	close(fd_dir);
	snprintf(detail, sizeof(detail), "res=%d", res);
	check_cond(rc == 0 && res == -EISDIR, "directory_fd_in", detail);

	/* Overlapping copy within the same file -> -EINVAL. */
	rc = submit_single_cfr(r, fd_out, 0, fd_out, 4096, 8192, 0, 0, &res);
	snprintf(detail, sizeof(detail), "res=%d", res);
	check_cond(rc == 0 && res == -EINVAL, "same_file_overlap_einval", detail);

	/* 7. Short copy + IOSQE_IO_LINK cancels linked NOP; HARDLINK runs NOP; >MAX_RW_COUNT breaks link. */
	for (int mode = 0; mode < 3; mode++) {
		uint32_t t1 = 0, t2 = 0;
		struct io_uring_sqe *s1, *s2;
		struct io_uring_cqe c1, c2;
		const char *names[3] = {
			"short_copy_io_link_cancels",
			"short_copy_hardlink_continues",
			"len_gt_max_rw_count_breaks_link"
		};

		must_ftruncate(fd_out, 0);
		s1 = ring_get_sqe(r, &t1);
		s1->opcode = IORING_OP_COPY_FILE_RANGE;
		s1->flags = (mode == 1) ? IOSQE_IO_HARDLINK : IOSQE_IO_LINK;
		s1->fd = fd_out;
		s1->off = 0;
		s1->splice_off_in = 0;
		s1->len = (mode == 2) ? 0x80000000U : 131072U;
		s1->splice_fd_in = fd_in;
		s1->user_data = 10;
		ring_commit_sqes(r, t1);

		s2 = ring_get_sqe(r, &t2);
		s2->opcode = IORING_OP_NOP;
		s2->user_data = 20;
		ring_commit_sqes(r, t2);

		rc = ring_submit_and_wait(r, 2, 2);
		if (rc >= 0) {
			ring_wait_one(r, &c1);
			ring_wait_one(r, &c2);
		}
		int32_t cfr_res = (c1.user_data == 10) ? c1.res : c2.res;
		int32_t nop_res = (c1.user_data == 20) ? c1.res : c2.res;
		int32_t want_nop = (mode == 1) ? 0 : -ECANCELED;
		snprintf(detail, sizeof(detail), "cfr_res=%d nop_res=%d", cfr_res, nop_res);
		check_cond(rc >= 0 && cfr_res == 65536 && nop_res == want_nop,
			   names[mode], detail);
	}

	/* 8. Concurrent non-overlapping copies into one output file (hash_reg_file). */
	{
		char conc_out[256];
		int cfd;
		const int nops = 16;
		const uint32_t slice = 4096;
		uint32_t nt = 0;
		int ok_cnt = 0;

		snprintf(conc_out, sizeof(conc_out), "%s/concurrent_out.bin", btrfs_dir);
		cfd = open(conc_out, O_CREAT | O_TRUNC | O_RDWR, 0600);
		for (int i = 0; i < nops; i++) {
			struct io_uring_sqe *sqe = ring_get_sqe(r, &nt);
			sqe->opcode = IORING_OP_COPY_FILE_RANGE;
			sqe->fd = cfd;
			sqe->off = (uint64_t)i * slice;
			sqe->splice_off_in = (uint64_t)i * slice;
			sqe->len = slice;
			sqe->splice_fd_in = fd_in;
			sqe->user_data = (uint64_t)(100 + i);
			ring_commit_sqes(r, nt);
		}
		rc = ring_submit_and_wait(r, nops, nops);
		for (int i = 0; i < nops; i++) {
			struct io_uring_cqe cqe;
			if (ring_wait_one(r, &cqe) == 0 && cqe.res == (int32_t)slice)
				ok_cnt++;
		}
		close(cfd);
		hash_file_range(p_in, 0, nops * slice, h_in);
		hash_file_range(conc_out, 0, nops * slice, h_out);
		snprintf(detail, sizeof(detail), "completed=%d/%d", ok_cnt, nops);
		check_cond(rc >= 0 && ok_cnt == nops && memcmp(h_in, h_out, 32) == 0,
			   "concurrent_hash_reg_file", detail);
	}

	/* 9. SQE128, SQE_MIXED, and IOPOLL rings. */
	{
		struct ring r128, rmix, riop;

		rc = ring_init(&r128, 16, IORING_SETUP_SQE128);
		if (rc == 0) {
			must_ftruncate(fd_out, 0);
			rc = submit_single_cfr(&r128, fd_in, 0, fd_out, 0, 65536, 0, 0, &res);
			hash_file_range(p_out, 0, 65536, h_out);
			snprintf(detail, sizeof(detail), "res=%d", res);
			check_cond(rc == 0 && res == 65536 && memcmp(h_in, h_out, 32) == 0,
				   "sqe128_ring_valid_copy", detail);

			uint32_t nt = 0;
			struct io_uring_sqe *sqe = ring_get_sqe(&r128, &nt);
			struct io_uring_cqe cqe;
			sqe->opcode = IORING_OP_COPY_FILE_RANGE;
			sqe->fd = fd_out;
			sqe->splice_fd_in = fd_in;
			sqe->len = 4096;
			sqe->addr3 = 0xdeadbeefULL;
			ring_commit_sqes(&r128, nt);
			ring_submit_and_wait(&r128, 1, 1);
			ring_wait_one(&r128, &cqe);
			snprintf(detail, sizeof(detail), "res=%d", cqe.res);
			check_cond(cqe.res == -EINVAL, "sqe128_ring_rejects_addr3", detail);
			ring_exit(&r128);
		} else {
			snprintf(detail, sizeof(detail), "setup rc=%d", rc);
			check_cond(false, "sqe128_ring_setup", detail);
		}

		rc = ring_init(&rmix, 16, IORING_SETUP_SQE_MIXED);
		if (rc == 0) {
			must_ftruncate(fd_out, 0);
			rc = submit_single_cfr(&rmix, fd_in, 0, fd_out, 0, 65536, 0, 0, &res);
			hash_file_range(p_out, 0, 65536, h_out);
			snprintf(detail, sizeof(detail), "res=%d", res);
			check_cond(rc == 0 && res == 65536 && memcmp(h_in, h_out, 32) == 0,
				   "sqe_mixed_ring_valid_copy", detail);
			ring_exit(&rmix);
		} else {
			snprintf(detail, sizeof(detail), "setup rc=%d", rc);
			check_cond(false, "sqe_mixed_ring_setup", detail);
		}

		rc = ring_init(&riop, 16, IORING_SETUP_IOPOLL);
		if (rc == 0) {
			rc = submit_single_cfr(&riop, fd_in, 0, fd_out, 0, 4096, 0, 0, &res);
			snprintf(detail, sizeof(detail), "res=%d", res);
			check_cond(rc == 0 && res == -EINVAL, "iopoll_ring_einval", detail);
			ring_exit(&riop);
		} else {
			snprintf(detail, sizeof(detail), "setup rc=%d", rc);
			check_cond(false, "iopoll_ring_setup", detail);
		}
	}

	close(fd_in);
	close(fd_out);
}

int main(int argc, char **argv)
{
	const char *btrfs_dir = "/mnt/btrfs";
	const char *ext4_dir = "/mnt/ext4";
	const char *blkdev = "vda";
	bool expect_unsupported = false;
	bool skip_bench = false;
	int bench_mib = 64;
	int rounds = 5;
	struct ring r;
	uint8_t last_op = 0;
	bool supported;
	char src_path[256], dst_cfr[256], dst_spl[256], detail[160];
	uint8_t src_hash[32];
	char src_hex[17];
	int rc;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--expect-unsupported") == 0)
			expect_unsupported = true;
		else if (strcmp(argv[i], "--skip-bench") == 0)
			skip_bench = true;
		else if (strcmp(argv[i], "--bench-mib") == 0 && i + 1 < argc)
			bench_mib = atoi(argv[++i]);
		else if (strcmp(argv[i], "--rounds") == 0 && i + 1 < argc)
			rounds = atoi(argv[++i]);
		else if (strcmp(argv[i], "--btrfs") == 0 && i + 1 < argc)
			btrfs_dir = argv[++i];
		else if (strcmp(argv[i], "--ext4") == 0 && i + 1 < argc)
			ext4_dir = argv[++i];
		else if (strcmp(argv[i], "--blkdev") == 0 && i + 1 < argc)
			blkdev = argv[++i];
	}
	if (rounds < 1)
		rounds = 1;
	if (rounds > MAX_ROUNDS)
		rounds = MAX_ROUNDS;

	rc = ring_init(&r, 64, 0);
	if (rc < 0) {
		fprintf(stderr, "FAIL: io_uring_setup failed: %d\n", rc);
		return 1;
	}

	supported = probe_opcode_supported(&r, IORING_OP_COPY_FILE_RANGE, &last_op);
	snprintf(detail, sizeof(detail), "last_op=%u opcode=%u supported=%d",
		 last_op, IORING_OP_COPY_FILE_RANGE, supported ? 1 : 0);
	check_cond(expect_unsupported ? !supported : supported,
		   "io_uring_probe_opcode", detail);

	snprintf(src_path, sizeof(src_path), "%s/bench_src.bin", btrfs_dir);
	snprintf(dst_cfr, sizeof(dst_cfr), "%s/bench_cfr.bin", btrfs_dir);
	snprintf(dst_spl, sizeof(dst_spl), "%s/bench_splice.bin", btrfs_dir);

	if (expect_unsupported) {
		/* Verify opcode 65 returns -EINVAL on base 7.4. */
		rc = write_random_file(src_path, (size_t)bench_mib * 1024 * 1024, 0x7400);
		check_cond(rc == 0, "base_bench_src_create", rc == 0 ? "ok" : "failed");
		hash_file_range(src_path, 0, (size_t)bench_mib * 1024 * 1024, src_hash);
		digest_hex(src_hash, src_hex);

		int fd_in = open(src_path, O_RDONLY);
		int fd_out = open(dst_cfr, O_CREAT | O_TRUNC | O_WRONLY, 0600);
		int32_t res = 0;
		rc = submit_single_cfr(&r, fd_in, 0, fd_out, 0, 4096, 0, 0, &res);
		close(fd_in);
		close(fd_out);
		unlink(dst_cfr);
		snprintf(detail, sizeof(detail), "res=%d", res);
		check_cond(rc == 0 && res == -EINVAL,
			   "base_rejects_copy_file_range_einval", detail);

		if (!skip_bench) {
			double spl_ms[MAX_ROUNDS];
			uint64_t spl_bytes[MAX_ROUNDS];
			size_t sz = (size_t)bench_mib * 1024 * 1024;
			bool hashes_ok = true;

			for (int round = 0; round < rounds; round++) {
				uint8_t dh[32];
				rc = run_splice_copy_bench(&r, src_path, dst_spl, sz,
							   blkdev, &spl_ms[round],
							   &spl_bytes[round]);
				if (rc < 0) {
					hashes_ok = false;
					break;
				}
				hash_file_range(dst_spl, 0, sz, dh);
				if (memcmp(dh, src_hash, 32) != 0)
					hashes_ok = false;
				printf("bench: base_splice round=%d size_mib=%d ms=%.3f written_bytes=%" PRIu64 " sha256_prefix=%s\n",
				       round + 1, bench_mib, spl_ms[round],
				       spl_bytes[round], src_hex);
				fflush(stdout);
				unlink(dst_spl);
			}
			double med_ms = median_double(spl_ms, rounds);
			uint64_t med_b = median_u64(spl_bytes, rounds);
			printf("summary: base_splice rounds=%d size_mib=%d median_ms=%.3f range_ms=%.3f..%.3f median_written_bytes=%" PRIu64 " range_written_bytes=%" PRIu64 "..%" PRIu64 "\n",
			       rounds, bench_mib, med_ms,
			       min_double(spl_ms, rounds), max_double(spl_ms, rounds),
			       med_b, min_u64(spl_bytes, rounds), max_u64(spl_bytes, rounds));
			snprintf(detail, sizeof(detail), "median_ms=%.3f median_written_mib=%.2f",
				 med_ms, (double)med_b / (1024.0 * 1024.0));
			check_cond(hashes_ok && med_b >= (uint64_t)sz * 9 / 10,
				   "base_two_stage_splice_baseline", detail);
		}
		ring_exit(&r);
		printf("io-uring-copy-file-range probe: %d checks failed\n", failures);
		return failures == 0 ? 0 : 1;
	}

	/* Patched 0099: btrfs reflink vs two-stage io_uring splice A/B benchmark. */
	if (!skip_bench) {
		size_t sz = (size_t)bench_mib * 1024 * 1024;
		double cfr_ms[MAX_ROUNDS], spl_ms[MAX_ROUNDS];
		uint64_t cfr_bytes[MAX_ROUNDS], spl_bytes[MAX_ROUNDS];
		bool hashes_ok = true;
		bool reflink_verified = false;

		rc = write_random_file(src_path, sz, 0x9900);
		check_cond(rc == 0, "patched_bench_src_create", rc == 0 ? "ok" : "failed");
		hash_file_range(src_path, 0, sz, src_hash);
		digest_hex(src_hash, src_hex);

		for (int round = 0; round < rounds; round++) {
			uint8_t h1[32], h2[32];

			rc = run_cfr_copy_bench(&r, src_path, dst_cfr, sz, blkdev,
						&cfr_ms[round], &cfr_bytes[round]);
			if (rc < 0) {
				hashes_ok = false;
				printf("FAIL: cfr bench round %d rc=%d\n", round + 1, rc);
				break;
			}
			hash_file_range(dst_cfr, 0, sz, h1);
			if (memcmp(h1, src_hash, 32) != 0)
				hashes_ok = false;
			if (round == 0)
				check_btrfs_reflink_fiemap(src_path, dst_cfr,
							   &reflink_verified);
			printf("bench: cfr_reflink round=%d size_mib=%d ms=%.3f written_bytes=%" PRIu64 " sha256_prefix=%s\n",
			       round + 1, bench_mib, cfr_ms[round],
			       cfr_bytes[round], src_hex);
			fflush(stdout);
			unlink(dst_cfr);

			rc = run_splice_copy_bench(&r, src_path, dst_spl, sz, blkdev,
						   &spl_ms[round], &spl_bytes[round]);
			if (rc < 0) {
				hashes_ok = false;
				printf("FAIL: splice bench round %d rc=%d\n", round + 1, rc);
				break;
			}
			hash_file_range(dst_spl, 0, sz, h2);
			if (memcmp(h2, src_hash, 32) != 0)
				hashes_ok = false;
			printf("bench: two_stage_splice round=%d size_mib=%d ms=%.3f written_bytes=%" PRIu64 " sha256_prefix=%s\n",
			       round + 1, bench_mib, spl_ms[round],
			       spl_bytes[round], src_hex);
			fflush(stdout);
			unlink(dst_spl);
		}

		double med_cfr_ms = median_double(cfr_ms, rounds);
		double med_spl_ms = median_double(spl_ms, rounds);
		uint64_t med_cfr_b = median_u64(cfr_bytes, rounds);
		uint64_t med_spl_b = median_u64(spl_bytes, rounds);

		printf("summary: cfr_reflink rounds=%d size_mib=%d median_ms=%.3f range_ms=%.3f..%.3f median_written_bytes=%" PRIu64 " range_written_bytes=%" PRIu64 "..%" PRIu64 "\n",
		       rounds, bench_mib, med_cfr_ms,
		       min_double(cfr_ms, rounds), max_double(cfr_ms, rounds),
		       med_cfr_b, min_u64(cfr_bytes, rounds), max_u64(cfr_bytes, rounds));
		printf("summary: two_stage_splice rounds=%d size_mib=%d median_ms=%.3f range_ms=%.3f..%.3f median_written_bytes=%" PRIu64 " range_written_bytes=%" PRIu64 "..%" PRIu64 "\n",
		       rounds, bench_mib, med_spl_ms,
		       min_double(spl_ms, rounds), max_double(spl_ms, rounds),
		       med_spl_b, min_u64(spl_bytes, rounds), max_u64(spl_bytes, rounds));

		check_cond(hashes_ok, "btrfs_bench_sha256_match", src_hex);
		check_cond(reflink_verified, "btrfs_fiemap_shared_extent",
			   reflink_verified ? "shared physical extent" : "not shared");

		snprintf(detail, sizeof(detail),
			 "cfr_written_mib=%.3f splice_written_mib=%.2f",
			 (double)med_cfr_b / (1024.0 * 1024.0),
			 (double)med_spl_b / (1024.0 * 1024.0));
		check_cond(med_cfr_b < 2ULL * 1024 * 1024 &&
			   med_spl_b >= (uint64_t)sz * 9 / 10,
			   "btrfs_reflink_near_zero_write", detail);

		snprintf(detail, sizeof(detail),
			 "cfr_ms=%.3f splice_ms=%.3f speedup=%.2fx",
			 med_cfr_ms, med_spl_ms,
			 med_cfr_ms > 0.0 ? med_spl_ms / med_cfr_ms : 0.0);
		check_cond(med_cfr_ms < med_spl_ms,
			   "btrfs_reflink_faster_than_splice", detail);
	}

	run_functional_tests(&r, btrfs_dir, ext4_dir);

	ring_exit(&r);
	printf("io-uring-copy-file-range probe: %d checks failed\n", failures);
	return failures == 0 ? 0 : 1;
}
