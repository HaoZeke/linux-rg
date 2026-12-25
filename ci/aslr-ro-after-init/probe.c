// SPDX-License-Identifier: GPL-2.0-only
/*
 * Guest probe for patch 0078 (userspace ASLR hardening and __ro_after_init
 * kernel metadata / read-only sysctl bounds).
 *
 * Modes:
 *   probe                    Measure brk, bss gap, brk rw/shrink round-trip,
 *                            argv[0] sub-page offset, and stack address.
 *   probe --check-sym NAME   Resolve NAME and kernel RO section bounds from
 *                            /proc/kallsyms and check its live hardware PTE in
 *                            /sys/kernel/debug/page_tables/kernel.
 *   probe --span             Read hex addresses from stdin (one per line) and
 *                            report 64-bit min, max, and span without overflow.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

extern char _end[];

static unsigned long raw_brk(unsigned long addr)
{
	return (unsigned long)syscall(SYS_brk, addr);
}

static int test_brk_roundtrip(unsigned long brk0)
{
	unsigned long b1, b2, b3, b4, b5;
	unsigned char *p = (unsigned char *)brk0;
	size_t i;

	b1 = raw_brk(brk0 + 64);
	if (b1 != brk0 + 64)
		return -1;
	for (i = 0; i < 64; i++)
		p[i] = 0xa5;
	for (i = 0; i < 64; i++) {
		if (p[i] != 0xa5)
			return -2;
	}

	b2 = raw_brk(brk0 + 4160);
	if (b2 != brk0 + 4160)
		return -3;
	p[64] = 0x5a;
	p[4159] = 0x5a;
	if (p[0] != 0xa5 || p[63] != 0xa5 || p[64] != 0x5a || p[4159] != 0x5a)
		return -4;

	/* Shrink back to initial unaligned min_brk and re-expand. */
	b3 = raw_brk(brk0);
	if (b3 != brk0)
		return -5;

	b4 = raw_brk(brk0 + 32);
	if (b4 != brk0 + 32)
		return -6;
	for (i = 0; i < 32; i++) {
		if (p[i] != 0)
			return -7;
		p[i] = 0x3c;
	}
	for (i = 0; i < 32; i++) {
		if (p[i] != 0x3c)
			return -8;
	}

	b5 = raw_brk(brk0);
	if (b5 != brk0)
		return -9;

	return 0;
}

static int read_stat_fields(unsigned long *end_data, unsigned long *start_brk)
{
	char buf[4096];
	int fd = open("/proc/self/stat", O_RDONLY);
	ssize_t n;
	char *p;
	int field;

	if (fd < 0)
		return -1;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return -1;
	buf[n] = '\0';

	p = strrchr(buf, ')');
	if (!p || p[1] != ' ')
		return -1;
	p += 2;

	/* Field 3 starts right after ") ". proc(5): 46=end_data, 47=start_brk. */
	field = 3;
	while (*p) {
		char *endp;
		unsigned long val = strtoul(p, &endp, 10);

		if (field == 46)
			*end_data = val;
		else if (field == 47) {
			*start_brk = val;
			return 0;
		}
		while (*p && *p != ' ')
			p++;
		while (*p == ' ')
			p++;
		field++;
	}
	return -1;
}

static int lookup_kallsyms(const char *target, uint64_t *addr_out,
			   char *type_out)
{
	FILE *f = fopen("/proc/kallsyms", "r");
	char line[512];

	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		unsigned long long addr = 0;
		char type = 0;
		char name[256];

		if (sscanf(line, "%llx %c %255s", &addr, &type, name) == 3 &&
		    strcmp(name, target) == 0) {
			*addr_out = (uint64_t)addr;
			if (type_out)
				*type_out = type;
			fclose(f);
			return 0;
		}
	}
	fclose(f);
	return -1;
}

static int lookup_ptdump(uint64_t target, char *perm_out, size_t perm_len)
{
	FILE *f = fopen("/sys/kernel/debug/page_tables/kernel", "r");
	char line[512];

	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		unsigned long long start = 0, end = 0;
		char size_tok[64], perm[64];

		if (sscanf(line, "0x%llx-0x%llx %63s %63s",
			   &start, &end, size_tok, perm) == 4) {
			if (target >= (uint64_t)start &&
			    target < (uint64_t)end) {
				snprintf(perm_out, perm_len, "%s", perm);
				fclose(f);
				return 0;
			}
		}
	}
	fclose(f);
	return -1;
}

static int check_sym(const char *name)
{
	uint64_t addr = 0;
	uint64_t ro_start = 0, ro_end = 0;
	uint64_t roai_start = 0, roai_end = 0;
	char type = '?';
	char perm[64] = "unknown";
	const char *section = "writable";

	if (lookup_kallsyms(name, &addr, &type) != 0) {
		printf("sym=%s status=missing\n", name);
		return 1;
	}
	lookup_kallsyms("__start_rodata", &ro_start, NULL);
	lookup_kallsyms("__end_rodata", &ro_end, NULL);
	lookup_kallsyms("__start_ro_after_init", &roai_start, NULL);
	lookup_kallsyms("__end_ro_after_init", &roai_end, NULL);

	if (roai_start && roai_end && addr >= roai_start && addr < roai_end)
		section = "ro_after_init";
	else if (ro_start && ro_end && addr >= ro_start && addr < ro_end)
		section = "rodata";

	lookup_ptdump(addr, perm, sizeof(perm));

	printf("sym=%s addr=0x%016llx type=%c section=%s pte=%s aligned4k=%d\n",
	       name, (unsigned long long)addr, type, section, perm,
	       (addr & 0xfffULL) == 0 ? 1 : 0);
	return 0;
}

static int compute_span(void)
{
	char line[128];
	uint64_t min_v = UINT64_MAX;
	uint64_t max_v = 0;
	unsigned long count = 0;

	while (fgets(line, sizeof(line), stdin)) {
		char *endp = NULL;
		unsigned long long v;

		if (line[0] == '\n' || line[0] == '\0')
			continue;
		errno = 0;
		v = strtoull(line, &endp, 16);
		if (errno != 0 || endp == line)
			continue;
		if ((uint64_t)v < min_v)
			min_v = (uint64_t)v;
		if ((uint64_t)v > max_v)
			max_v = (uint64_t)v;
		count++;
	}
	if (count == 0) {
		printf("count=0 min=0x0 max=0x0 span=0x0 span_bytes=0\n");
		return 1;
	}
	printf("count=%lu min=0x%llx max=0x%llx span=0x%llx span_bytes=%llu\n",
	       count, (unsigned long long)min_v, (unsigned long long)max_v,
	       (unsigned long long)(max_v - min_v),
	       (unsigned long long)(max_v - min_v));
	return 0;
}

int main(int argc, char **argv)
{
	volatile unsigned long stack_marker = 0;
	unsigned long brk0, end, end_data = 0, start_brk = 0;
	long gap;
	int rw_rc;

	if (argc == 3 && strcmp(argv[1], "--check-sym") == 0)
		return check_sym(argv[2]);
	if (argc == 2 && strcmp(argv[1], "--span") == 0)
		return compute_span();

	/* Probe raw brk before any stdio or allocator activity. */
	brk0 = raw_brk(0);
	end = (unsigned long)_end;
	rw_rc = test_brk_roundtrip(brk0);
	read_stat_fields(&end_data, &start_brk);
	gap = (long)(brk0 - end);

	printf("brk=0x%lx start_brk=0x%lx end=0x%lx end_data=0x%lx gap=%ld off=0x%lx argv0=0x%lx argv_off=0x%lx stack=0x%lx brk_rw=%s\n",
	       brk0, start_brk, end, end_data, gap, brk0 & 0xfffUL,
	       (unsigned long)argv[0], (unsigned long)argv[0] & 0xfffUL,
	       (unsigned long)&stack_marker, rw_rc == 0 ? "ok" : "fail");
	return rw_rc == 0 ? 0 : 1;
}
