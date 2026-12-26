/* SPDX-License-Identifier: GPL-2.0 */
#include <stdio.h>
#include <stdlib.h>

#include "classify.h"

static int fails;

static void expect(int got, int want, const char *what)
{
	if (got == want)
		return;
	fprintf(stderr, "FAIL %s got %d want %d\n", what, got, want);
	fails++;
}

int main(void)
{
	expect(rg_slice_class(5, 5, 9, 0, RG_MARK_SEAT, RG_MARK_AGENT),
	       RG_CLASS_SEAT, "cgroup seat");
	expect(rg_slice_class(9, 5, 9, RG_MARK_SEAT, RG_MARK_SEAT, RG_MARK_AGENT),
	       RG_CLASS_BULK, "cgroup agent beats a seat mark");
	expect(rg_slice_class(0, 5, 9, RG_MARK_SEAT, RG_MARK_SEAT, RG_MARK_AGENT),
	       RG_CLASS_SEAT, "seat mark");
	expect(rg_slice_class(0, 5, 9, RG_MARK_AGENT, RG_MARK_SEAT, RG_MARK_AGENT),
	       RG_CLASS_BULK, "agent mark");
	expect(rg_slice_class(0, 0, 0, 0, 0, 0), RG_CLASS_BULK, "nothing matches");
	expect(rg_slice_class(1, 0, 0, 1, RG_MARK_SEAT, RG_MARK_AGENT),
	       RG_CLASS_BULK, "id zero is not a seat cgroup");
	{
		unsigned long long ids[RG_CG_DEPTH] = {0};

		ids[0] = 40;
		ids[1] = 5;
		ids[2] = 1;
		expect(rg_slice_from_ids(ids, 5, 9, 0, RG_MARK_SEAT, RG_MARK_AGENT),
		       RG_CLASS_SEAT, "child of seat is seat");
		ids[0] = 41;
		ids[1] = 9;
		expect(rg_slice_from_ids(ids, 5, 9, RG_MARK_SEAT, RG_MARK_SEAT, RG_MARK_AGENT),
		       RG_CLASS_BULK, "child of agent stays bulk");
		ids[0] = 40;
		ids[1] = 0;
		expect(rg_slice_from_ids(ids, 5, 9, 0, RG_MARK_SEAT, RG_MARK_AGENT),
		       RG_CLASS_BULK, "unrelated child is bulk without a mark");
	}
	if (fails)
		return 1;
	printf("classify-test: ok\n");
	return 0;
}
