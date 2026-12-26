// SPDX-License-Identifier: GPL-2.0-only
/* Read, write and merge a working-set file. No libbpf, so the selftest
 * can build this on its own.
 */
#include "ws.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int cmp_range(const void *va, const void *vb)
{
	const struct snap_range *a = va;
	const struct snap_range *b = vb;
	int c;

	if (a->dev != b->dev)
		return a->dev < b->dev ? -1 : 1;
	if (a->ino != b->ino)
		return a->ino < b->ino ? -1 : 1;
	c = strcmp(a->path, b->path);
	if (c)
		return c;
	if (a->offset != b->offset)
		return a->offset < b->offset ? -1 : 1;
	if (a->len != b->len)
		return a->len < b->len ? -1 : 1;
	return 0;
}

static void trim(char *s)
{
	size_t n = strlen(s);

	while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' '))
		s[--n] = '\0';
}

int snap_ranges_read(const char *path, struct snap_range **out, size_t *n)
{
	FILE *file;
	char line[1024];
	struct snap_range *items = NULL;
	size_t count = 0, cap = 0;

	*out = NULL;
	*n = 0;
	file = fopen(path, "r");
	if (!file)
		return -1;
	if (!fgets(line, sizeof(line), file) || strcmp(line, "SNAPBPF1\n") != 0) {
		fclose(file);
		return -1;
	}
	while (fgets(line, sizeof(line), file)) {
		struct snap_range item;
		unsigned long long dev, ino, offset;
		unsigned int len;
		int used = 0;
		char *rest;

		if (strchr(line, '\n') == NULL && !feof(file)) {
			free(items);
			fclose(file);
			return -1;
		}
		if (sscanf(line, "%llu %llu %llu %u %n",
			   &dev, &ino, &offset, &len, &used) < 4 || used <= 0) {
			free(items);
			fclose(file);
			return -1;
		}
		rest = line + used;
		trim(rest);
		if (rest[0] == '\0') {
			free(items);
			fclose(file);
			return -1;
		}
		if (strlen(rest) >= sizeof(item.path)) {
			free(items);
			fclose(file);
			return -1;
		}
		memset(&item, 0, sizeof(item));
		item.dev = dev;
		item.ino = ino;
		item.offset = offset;
		item.len = len;
		memcpy(item.path, rest, strlen(rest) + 1);
		if (count == cap) {
			size_t next = cap ? cap * 2 : 16;
			struct snap_range *grown;

			if (next > 65536) {
				free(items);
				fclose(file);
				return -1;
			}
			grown = realloc(items, next * sizeof(*items));
			if (!grown) {
				free(items);
				fclose(file);
				return -1;
			}
			items = grown;
			cap = next;
		}
		items[count++] = item;
	}
	fclose(file);
	*out = items;
	*n = count;
	return 0;
}

int snap_ranges_write(const char *path, const struct snap_range *ranges, size_t n)
{
	FILE *file;
	size_t i;

	file = fopen(path, "w");
	if (!file)
		return -1;
	if (fprintf(file, "SNAPBPF1\n") < 0) {
		fclose(file);
		return -1;
	}
	for (i = 0; i < n; i++) {
		if (fprintf(file, "%llu %llu %llu %u %s\n",
			    ranges[i].dev, ranges[i].ino, ranges[i].offset,
			    ranges[i].len, ranges[i].path) < 0) {
			fclose(file);
			return -1;
		}
	}
	if (fclose(file))
		return -1;
	return 0;
}

void snap_ranges_merge(struct snap_range *ranges, size_t *n)
{
	size_t i, w;

	if (*n < 2)
		return;
	qsort(ranges, *n, sizeof(*ranges), cmp_range);
	w = 0;
	for (i = 1; i < *n; i++) {
		struct snap_range *cur = &ranges[w];
		struct snap_range *next = &ranges[i];
		unsigned long long end, nend;

		end = cur->offset + cur->len;
		nend = next->offset + next->len;
		if (cur->dev == next->dev && cur->ino == next->ino &&
		    strcmp(cur->path, next->path) == 0 &&
		    next->offset <= end &&
		    nend >= cur->offset &&
		    nend - cur->offset <= UINT_MAX) {
			if (nend > end)
				cur->len = (unsigned int)(nend - cur->offset);
			continue;
		}
		w++;
		if (w != i)
			ranges[w] = *next;
	}
	*n = w + 1;
}
