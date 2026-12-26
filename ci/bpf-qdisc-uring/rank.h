/* SPDX-License-Identifier: GPL-2.0 */
#ifndef RG_RANK_H
#define RG_RANK_H

#include <stdlib.h>

static int rg_u64_cmp(const void *a, const void *b)
{
	unsigned long long x = *(const unsigned long long *)a;
	unsigned long long y = *(const unsigned long long *)b;

	return (x > y) - (x < y);
}

/* Nearest rank. pct is 1..100. The input is sorted in place. */
static unsigned long long rg_percentile(unsigned long long *v, int n, int pct)
{
	int idx;

	if (n <= 0)
		return 0;
	qsort(v, (size_t)n, sizeof(*v), rg_u64_cmp);
	idx = (n * pct + 99) / 100 - 1;
	if (idx < 0)
		idx = 0;
	if (idx >= n)
		idx = n - 1;
	return v[idx];
}

#endif
