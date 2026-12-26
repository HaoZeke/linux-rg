// SPDX-License-Identifier: GPL-2.0-only
/* Address-sanitizer checks for the prefetch queue and the fd cache.
 * A refused batch of more than 4096 ranges must not write past the
 * queue, and more than 1024 files must not leak descriptors.
 */
#include "prefetch.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/resource.h>
#include <sys/stat.h>

static int failed;

static void expect(int cond, const char *what)
{
	if (cond) {
		printf("ok    %s\n", what);
		return;
	}
	printf("FAIL  %s\n", what);
	failed++;
}

static long refuse(int pfd, const struct iovec *iov, size_t n, void *ctx)
{
	int *calls = ctx;

	(void)pfd;
	(void)iov;
	if (n > 1024) {
		fprintf(stderr, "flush handed %zu entries to a 1024 queue\n", n);
		abort();
	}
	(*calls)++;
	errno = EPERM;
	return -1;
}

static long accept_all(int pfd, const struct iovec *iov, size_t n, void *ctx)
{
	int *calls = ctx;
	size_t i;
	long bytes = 0;

	(void)pfd;
	(*calls)++;
	for (i = 0; i < n; i++)
		bytes += (long)iov[i].iov_len;
	return bytes;
}

static void test_refused_batch(void)
{
	struct snap_batch batch;
	int calls = 0;
	size_t i;

	expect(snap_batch_init(&batch, 1024) == 0, "queue allocated");
	for (i = 0; i < 5000; i++)
		snap_batch_add(&batch, 3, (void *)(i * 8192UL), 4096, refuse,
			       &calls);
	snap_batch_flush(&batch, 3, refuse, &calls);
	expect(calls == 1, "one refused batch, then no more queues");
	expect(batch.err == EPERM, "refused batch records EPERM");
	expect(batch.total == -1, "refused batch has no byte count");
	expect(batch.n == 0, "refused batch leaves the queue empty");
	snap_batch_free(&batch);
}

static void test_accepted_batches(void)
{
	struct snap_batch batch;
	int calls = 0;
	size_t i;

	expect(snap_batch_init(&batch, 1024) == 0, "accept queue allocated");
	for (i = 0; i < 5000; i++)
		snap_batch_add(&batch, 3, (void *)(i * 4096UL), 4096,
			       accept_all, &calls);
	snap_batch_flush(&batch, 3, accept_all, &calls);
	expect(calls == 5, "5000 ranges flush as five batches");
	expect(batch.err == 0, "accepted batches have no error");
	expect(batch.total == 5000L * 4096L, "accepted batches sum the bytes");
	snap_batch_free(&batch);
}

static void test_many_files(void)
{
	char dir[] = "/tmp/snapbpf-fd-XXXXXX";
	char path[512];
	struct snap_fdcache cache;
	struct rlimit limit;
	int base_fds, open_fds, after;
	int i;

	if (!mkdtemp(dir)) {
		perror("mkdtemp");
		failed++;
		return;
	}
	for (i = 0; i < 1200; i++) {
		FILE *file;

		snprintf(path, sizeof(path), "%s/%d", dir, i);
		file = fopen(path, "w");
		if (!file) {
			perror(path);
			failed++;
			return;
		}
		fputc('x', file);
		fclose(file);
	}
	base_fds = snap_count_fds();
	if (getrlimit(RLIMIT_NOFILE, &limit)) {
		perror("getrlimit");
		failed++;
		return;
	}
	limit.rlim_cur = 64;
	if (setrlimit(RLIMIT_NOFILE, &limit)) {
		perror("setrlimit");
		failed++;
		return;
	}
	snap_fdcache_init(&cache);
	for (i = 0; i < 1200; i++) {
		int fd;

		snprintf(path, sizeof(path), "%s/%d", dir, i);
		fd = snap_fdcache_open(&cache, path);
		if (fd < 0) {
			printf("FAIL  open %s errno=%d failed=%d\n", path, errno,
			       cache.failed);
			failed++;
			break;
		}
	}
	open_fds = snap_count_fds();
	expect(cache.failed == 0, "no file was skipped");
	expect(cache.opened == 1200, "every file was opened");
	expect(cache.peak <= SNAP_FD_CACHE, "cache never grew past 32");
	expect(cache.n <= SNAP_FD_CACHE, "cache holds at most 32");
	expect(open_fds >= 0 && open_fds <= base_fds + SNAP_FD_CACHE + 4,
	       "open descriptors stay within the cache");
	snap_fdcache_close(&cache);
	after = snap_count_fds();
	expect(after >= 0 && after <= base_fds + 2, "closing the cache frees the descriptors");
	limit.rlim_cur = limit.rlim_max;
	setrlimit(RLIMIT_NOFILE, &limit);
	for (i = 0; i < 1200; i++) {
		snprintf(path, sizeof(path), "%s/%d", dir, i);
		unlink(path);
	}
	rmdir(dir);
}

int main(void)
{
	test_refused_batch();
	test_accepted_batches();
	test_many_files();
	printf("prefetch-test: %d failed\n", failed);
	return failed ? 1 : 0;
}
