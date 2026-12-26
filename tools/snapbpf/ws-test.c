// SPDX-License-Identifier: GPL-2.0-only
/* Checks the working-set file: a bad header, a round trip, and that
 * adjacent and repeated pages of one file become one range.
 */
#include "ws.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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

static void add(struct snap_range *r, unsigned long long dev,
		unsigned long long ino, unsigned long long offset,
		unsigned int len, const char *path)
{
	memset(r, 0, sizeof(*r));
	r->dev = dev;
	r->ino = ino;
	r->offset = offset;
	r->len = len;
	snprintf(r->path, sizeof(r->path), "%s", path);
}

int main(void)
{
	char path[] = "/tmp/snapbpf-ws-XXXXXX";
	int fd;
	struct snap_range in[5], *out = NULL;
	size_t n = 0;
	FILE *bad;

	fd = mkstemp(path);
	if (fd < 0) {
		perror(path);
		return 1;
	}
	close(fd);

	bad = fopen(path, "w");
	if (!bad || fputs("NOPE\n", bad) < 0) {
		perror(path);
		return 1;
	}
	fclose(bad);
	expect(snap_ranges_read(path, &out, &n) != 0, "bad header is refused");
	expect(out == NULL && n == 0, "bad header leaves no ranges");

	add(&in[0], 1, 2, 0, 4096, "/disk/sparse");
	add(&in[1], 1, 2, 4096, 4096, "/disk/sparse");
	add(&in[2], 1, 2, 0, 4096, "/disk/sparse");
	add(&in[3], 1, 2, 8192, 4096, "/disk/other file");
	add(&in[4], 1, 2, 16384, 4096, "/disk/sparse");
	expect(snap_ranges_write(path, in, 5) == 0, "write");
	expect(snap_ranges_read(path, &out, &n) == 0, "read back");
	expect(n == 5, "five ranges round-trip");
	if (n == 5) {
		expect(out[1].offset == 4096 && out[1].len == 4096, "second range");
		expect(strcmp(out[3].path, "/disk/other file") == 0, "path with a space");
	}
	snap_ranges_merge(out, &n);
	/* 0+4096 and the duplicate collapse. 16384 is a gap, so it stays.
	 * The other path stays. Sort order is path, then offset.
	 */
	expect(n == 3, "adjacent and duplicate ranges collapse");
	if (n == 3) {
		int i, merged = 0, other = 0, gap = 0;

		for (i = 0; i < 3; i++) {
			if (strcmp(out[i].path, "/disk/other file") == 0 &&
			    out[i].offset == 8192)
				other = 1;
			if (strcmp(out[i].path, "/disk/sparse") == 0 &&
			    out[i].offset == 0 && out[i].len == 8192)
				merged = 1;
			if (strcmp(out[i].path, "/disk/sparse") == 0 &&
			    out[i].offset == 16384 && out[i].len == 4096)
				gap = 1;
		}
		expect(merged, "merged length");
		expect(other, "other path kept");
		expect(gap, "gap kept");
	}
	free(out);
	unlink(path);
	printf("ws-test: %d failed\n", failed);
	return failed ? 1 : 0;
}
