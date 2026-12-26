// SPDX-License-Identifier: GPL-2.0-only
/* File-descriptor cache and process_madvise batching for snapbpf prefetch.
 * No libbpf, so the address-sanitizer test can build this on its own.
 */
#include "prefetch.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/stat.h>

void snap_fdcache_init(struct snap_fdcache *cache)
{
	memset(cache, 0, sizeof(*cache));
}

static void evict_oldest(struct snap_fdcache *cache)
{
	size_t i, victim = 0;

	for (i = 1; i < cache->n; i++) {
		if (cache->slot[i].stamp < cache->slot[victim].stamp)
			victim = i;
	}
	close(cache->slot[victim].fd);
	cache->slot[victim] = cache->slot[cache->n - 1];
	cache->n--;
}

int snap_fdcache_open(struct snap_fdcache *cache, const char *path)
{
	size_t i;
	int fd;
	struct stat st;

	if (!path || path[0] == '\0' || strcmp(path, "-") == 0)
		return -1;
	for (i = 0; i < cache->n; i++) {
		if (strcmp(cache->slot[i].path, path) == 0) {
			cache->slot[i].stamp = ++cache->stamp;
			return cache->slot[i].fd;
		}
	}
	if (cache->n == SNAP_FD_CACHE)
		evict_oldest(cache);
	fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
	if (fd < 0) {
		cache->failed++;
		return -1;
	}
	if (fstat(fd, &st) || !S_ISREG(st.st_mode)) {
		close(fd);
		cache->failed++;
		return -1;
	}
	cache->slot[cache->n].fd = fd;
	cache->slot[cache->n].stamp = ++cache->stamp;
	snprintf(cache->slot[cache->n].path, sizeof(cache->slot[cache->n].path),
		 "%s", path);
	cache->n++;
	cache->opened++;
	if (cache->n > cache->peak)
		cache->peak = cache->n;
	return fd;
}

void snap_fdcache_close(struct snap_fdcache *cache)
{
	size_t i;

	for (i = 0; i < cache->n; i++)
		close(cache->slot[i].fd);
	cache->n = 0;
}

int snap_count_fds(void)
{
	DIR *dir = opendir("/proc/self/fd");
	struct dirent *ent;
	int n = 0;

	if (!dir)
		return -1;
	while ((ent = readdir(dir)) != NULL) {
		if (ent->d_name[0] == '.')
			continue;
		n++;
	}
	closedir(dir);
	/* opendir's own descriptor was in the list. */
	if (n > 0)
		n--;
	return n;
}

int snap_batch_init(struct snap_batch *batch, size_t cap)
{
	memset(batch, 0, sizeof(*batch));
	if (!cap)
		return -1;
	batch->iov = calloc(cap, sizeof(*batch->iov));
	if (!batch->iov)
		return -1;
	batch->cap = cap;
	return 0;
}

void snap_batch_free(struct snap_batch *batch)
{
	free(batch->iov);
	batch->iov = NULL;
	batch->cap = 0;
	batch->n = 0;
}

void snap_batch_flush(struct snap_batch *batch, int pfd, snap_madvise_fn fn,
		      void *ctx)
{
	long ret;

	if (batch->n == 0)
		return;
	if (batch->err) {
		batch->n = 0;
		return;
	}
	ret = fn(pfd, batch->iov, batch->n, ctx);
	batch->calls++;
	if (ret < 0) {
		batch->err = errno ? errno : EPERM;
		batch->total = -1;
	} else {
		batch->total += ret;
	}
	batch->n = 0;
}

int snap_batch_add(struct snap_batch *batch, int pfd, void *base, size_t len,
		   snap_madvise_fn fn, void *ctx)
{
	if (batch->err)
		return 0;
	if (batch->n == batch->cap)
		snap_batch_flush(batch, pfd, fn, ctx);
	if (batch->err)
		return 0;
	if (batch->n >= batch->cap) {
		batch->err = EFAULT;
		batch->total = -1;
		batch->n = 0;
		return -1;
	}
	batch->iov[batch->n].iov_base = base;
	batch->iov[batch->n].iov_len = len;
	batch->n++;
	return 0;
}
