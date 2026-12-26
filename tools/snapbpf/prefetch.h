/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SNAPBPF_PREFETCH_H
#define SNAPBPF_PREFETCH_H

#include <stddef.h>
#include <sys/types.h>
#include <sys/uio.h>

/* A small cache of regular-file descriptors. A full cache closes the
 * least recently used descriptor before opening another, so a working
 * set of thousands of files never keeps more than SNAP_FD_CACHE open.
 */
#define SNAP_FD_CACHE 32

struct snap_fdcache {
	struct {
		char path[512];
		int fd;
		unsigned long stamp;
	} slot[SNAP_FD_CACHE];
	size_t n;
	unsigned long stamp;
	unsigned long peak;
	unsigned long opened;
	int failed;
};

void snap_fdcache_init(struct snap_fdcache *cache);
/* "-" and an empty path are unknown and return -1 without counting a
 * failure. A path that cannot be opened, or is not a regular file,
 * counts as a failure and returns -1.
 */
int snap_fdcache_open(struct snap_fdcache *cache, const char *path);
void snap_fdcache_close(struct snap_fdcache *cache);
int snap_count_fds(void);

/* Queues process_madvise iovecs in a heap buffer of exactly @cap
 * entries. A refused batch clears the queue and later adds do not
 * write into it.
 */
struct snap_batch {
	struct iovec *iov;
	size_t cap;
	size_t n;
	long total;
	int err;
	int calls;
};

typedef long (*snap_madvise_fn)(int pfd, const struct iovec *iov, size_t n,
				void *ctx);

int snap_batch_init(struct snap_batch *batch, size_t cap);
void snap_batch_free(struct snap_batch *batch);
void snap_batch_flush(struct snap_batch *batch, int pfd, snap_madvise_fn fn,
		      void *ctx);
int snap_batch_add(struct snap_batch *batch, int pfd, void *base, size_t len,
		   snap_madvise_fn fn, void *ctx);

#endif
