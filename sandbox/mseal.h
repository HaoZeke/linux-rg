/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef LINUX_RG_MSEAL_H
#define LINUX_RG_MSEAL_H
/*
 * Seal file-backed read-only and executable mappings of this process.
 *
 * Linux 7.4 numbers mseal 462 on x86_64 (arch/x86/entry/syscalls/syscall_64.tbl).
 * The call refuses mprotect, munmap and mremap of those ranges. Writable
 * data, the heap, the stack and special mappings such as [vdso] and [vvar]
 * are left alone: sealing them would break the process or a restore.
 * A kernel from before 6.10 returns -ENOSYS and nothing is sealed.
 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef SYS_mseal
#define SYS_mseal 462
#endif

#define LINUX_RG_SEAL_MAX 1024

struct linux_rg_span {
	unsigned long start;
	unsigned long end;
};

static int linux_rg_span_line(const char *line, struct linux_rg_span *span, int executable)
{
	char *endptr;
	unsigned long start, end;
	const char *mark;
	int field;

	errno = 0;
	start = strtoul(line, &endptr, 16);
	if (endptr == line || *endptr != '-' || errno)
		return 0;
	mark = endptr + 1;
	errno = 0;
	end = strtoul(mark, &endptr, 16);
	if (endptr == mark || *endptr != ' ' || errno || end <= start)
		return 0;
	mark = endptr + 1;
	/* Four permission characters, then a space: rwxp. */
	if (mark[0] == '\0' || mark[1] == '\0' || mark[2] == '\0' ||
	    mark[3] == '\0' || mark[4] != ' ')
		return 0;
	/* Writable data, including the heap and a writable GOT, stays open. */
	if (mark[1] == 'w')
		return 0;
	if (mark[0] != 'r' && mark[2] != 'x')
		return 0;
	if (executable && mark[2] != 'x')
		return 0;
	mark += 5;
	for (field = 0; field < 3; field++) {
		while (*mark == ' ')
			mark++;
		if (*mark == '\0' || *mark == '\n')
			return 0;
		while (*mark != '\0' && *mark != ' ' && *mark != '\n')
			mark++;
	}
	while (*mark == ' ')
		mark++;
	/* Anonymous memory and [stack], [heap], [vdso], [vvar]. */
	if (*mark == '\0' || *mark == '\n' || *mark == '[')
		return 0;
	span->start = start;
	span->end = end;
	return 1;
}

static int linux_rg_collect(struct linux_rg_span *spans, size_t *count, int executable)
{
	FILE *maps;
	char line[8192];
	size_t n = 0;

	maps = fopen("/proc/self/maps", "re");
	if (!maps)
		return -errno;
	while (fgets(line, (int)sizeof(line), maps)) {
		struct linux_rg_span span;

		if (!strchr(line, '\n')) {
			int ch;

			while ((ch = fgetc(maps)) != EOF && ch != '\n')
				;
			continue;
		}
		if (!linux_rg_span_line(line, &span, executable))
			continue;
		if (n == LINUX_RG_SEAL_MAX) {
			fclose(maps);
			return -E2BIG;
		}
		spans[n] = span;
		n++;
	}
	fclose(maps);
	*count = n;
	return 0;
}

static int linux_rg_mseal(unsigned long start, size_t len)
{
	long rc;

	if (len == 0)
		return 0;
	rc = syscall(SYS_mseal, start, len, 0UL);
	if (rc == 0)
		return 0;
	return -errno;
}

/* 0 when every chosen mapping is sealed. -ENOSYS when the kernel has no mseal. */
static int linux_rg_seal_resident(void)
{
	struct linux_rg_span spans[LINUX_RG_SEAL_MAX];
	size_t n = 0, i;
	int rc;

	rc = linux_rg_collect(spans, &n, 0);
	if (rc)
		return rc;
	for (i = 0; i < n; i++) {
		unsigned long start = spans[i].start;
		unsigned long end = spans[i].end;

		if (end - start > (unsigned long)SIZE_MAX)
			return -E2BIG;
		rc = linux_rg_mseal(start, (size_t)(end - start));
		if (rc)
			return rc;
	}
	return 0;
}

static void __attribute__((unused)) linux_rg_seal_warn(const char *name)
{
	int rc = linux_rg_seal_resident();

	if (rc == 0 || rc == -ENOSYS)
		return;
	fprintf(stderr, "%s: cannot seal mappings: %s\n", name, strerror(-rc));
}

/* First file-backed executable mapping. 1 when one exists. */
static int __attribute__((unused)) linux_rg_text_span(unsigned long *start, size_t *len)
{
	struct linux_rg_span spans[LINUX_RG_SEAL_MAX];
	size_t n = 0;
	int rc;

	rc = linux_rg_collect(spans, &n, 1);
	if (rc || n == 0)
		return 0;
	if (spans[0].end - spans[0].start > (unsigned long)SIZE_MAX)
		return 0;
	*start = spans[0].start;
	*len = (size_t)(spans[0].end - spans[0].start);
	return 1;
}

static int __attribute__((unused)) linux_rg_line_sealed(const char *line)
{
	const char *flag;

	if (strncmp(line, "VmFlags:", 8))
		return 0;
	flag = line;
	while ((flag = strstr(flag, " sl")) != NULL) {
		flag += 3;
		if (*flag == '\0' || *flag == ' ' || *flag == '\n')
			return 1;
	}
	return 0;
}

static int __attribute__((unused)) linux_rg_smaps_sealed(void)
{
	FILE *smaps;
	char line[512];
	int sealed = 0;

	smaps = fopen("/proc/self/smaps", "re");
	if (!smaps)
		return 0;
	while (fgets(line, (int)sizeof(line), smaps)) {
		if (linux_rg_line_sealed(line)) {
			sealed = 1;
			break;
		}
	}
	fclose(smaps);
	return sealed;
}

/* Copy one sealed VmFlags line. The newline is kept when it fits. */
static int __attribute__((unused)) linux_rg_smaps_copy_sealed(char *buf, size_t len)
{
	FILE *smaps;
	char line[512];

	if (!buf || len == 0)
		return 0;
	buf[0] = '\0';
	smaps = fopen("/proc/self/smaps", "re");
	if (!smaps)
		return 0;
	while (fgets(line, (int)sizeof(line), smaps)) {
		size_t n;

		if (!strchr(line, '\n') || !linux_rg_line_sealed(line))
			continue;
		n = strlen(line);
		if (n >= len)
			break;
		memcpy(buf, line, n + 1);
		fclose(smaps);
		return 1;
	}
	fclose(smaps);
	return 0;
}
#endif
