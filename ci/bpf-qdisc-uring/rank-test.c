/* SPDX-License-Identifier: GPL-2.0 */
#include <stdio.h>

#include "rank.h"

int main(void)
{
	unsigned long long v[] = {10, 40, 20, 100, 30};
	unsigned long long p50, p99;

	p99 = rg_percentile(v, 5, 99);
	p50 = rg_percentile(v, 5, 50);
	if (p99 != 100 || p50 != 30) {
		fprintf(stderr, "rank-test: p99 %llu p50 %llu\n", p99, p50);
		return 1;
	}
	printf("rank-test: ok\n");
	return 0;
}
