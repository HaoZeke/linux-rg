/* Fragment physical memory into movable 4 KiB pages, then stay resident until
 * SIGTERM or SIGINT.
 *
 * Usage: frag READY_FILE [KEEP_FREE_MB]
 *
 * Allocates most of MemAvailable with MADV_NOHUGEPAGE, faults one byte per
 * 4 KiB page across the region, and releases 255 of every 256 pages so one
 * movable 4 KiB page remains in each 1 MiB stride. That drops free 2 MiB
 * buddy blocks close to zero while leaving almost all RAM available.
 */
#define _GNU_SOURCE
#include <err.h>
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define STRIDE_BYTES (1ULL << 20)
#define ALIGN_BYTES (2ULL << 20)
#define MIN_TARGET_BYTES (512ULL << 20)

static uint64_t read_mem_available_kb(void)
{
	FILE *fp = fopen("/proc/meminfo", "r");
	char line[256];
	unsigned long long kb = 0;

	if (!fp)
		err(1, "fopen /proc/meminfo");
	while (fgets(line, sizeof(line), fp)) {
		if (sscanf(line, "MemAvailable: %llu kB", &kb) == 1) {
			fclose(fp);
			return (uint64_t)kb;
		}
	}
	fclose(fp);
	errx(1, "MemAvailable not found in /proc/meminfo");
}

static void write_ready(const char *path)
{
	char tmp[4096];
	FILE *fp;

	if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp))
		errx(1, "ready path too long");
	fp = fopen(tmp, "w");
	if (!fp)
		err(1, "fopen %s", tmp);
	if (fputs("ok\n", fp) == EOF || fflush(fp) != 0 || fclose(fp) != 0)
		err(1, "write %s", tmp);
	if (rename(tmp, path) != 0)
		err(1, "rename %s -> %s", tmp, path);
}

int main(int argc, char **argv)
{
	uint64_t keep_mb = 512;
	uint64_t avail_bytes, keep_bytes, target;
	long page_size;
	uint8_t *buf;
	sigset_t signals;
	int sig;

	if (argc < 2 || argc > 3)
		errx(2, "usage: frag READY_FILE [KEEP_FREE_MB]");
	if (argc == 3) {
		char *end = NULL;
		unsigned long long parsed = strtoull(argv[2], &end, 10);
		if (!end || *end != '\0')
			errx(2, "invalid KEEP_FREE_MB: %s", argv[2]);
		keep_mb = (uint64_t)parsed;
	}

	page_size = sysconf(_SC_PAGESIZE);
	if (page_size <= 0 || (uint64_t)page_size >= STRIDE_BYTES)
		errx(1, "unexpected page size %ld", page_size);

	sigemptyset(&signals);
	sigaddset(&signals, SIGTERM);
	sigaddset(&signals, SIGINT);
	if (sigprocmask(SIG_BLOCK, &signals, NULL) != 0)
		err(1, "sigprocmask");

	avail_bytes = read_mem_available_kb() * 1024ULL;
	keep_bytes = keep_mb * 1024ULL * 1024ULL;
	if (avail_bytes <= keep_bytes + MIN_TARGET_BYTES)
		errx(1, "not enough MemAvailable (%llu MiB) for keep=%llu MiB",
		     (unsigned long long)(avail_bytes >> 20),
		     (unsigned long long)keep_mb);

	target = (avail_bytes - keep_bytes) & ~(ALIGN_BYTES - 1);
	buf = mmap(NULL, (size_t)target, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (buf == MAP_FAILED)
		err(1, "mmap %llu MiB", (unsigned long long)(target >> 20));
	if (madvise(buf, (size_t)target, MADV_NOHUGEPAGE) != 0)
		err(1, "madvise MADV_NOHUGEPAGE");

	for (uint64_t off = 0; off < target; off += (uint64_t)page_size)
		buf[off] = (uint8_t)(off >> 12);

	for (uint64_t off = 0; off < target; off += STRIDE_BYTES) {
		if (madvise(buf + off + page_size,
			    (size_t)(STRIDE_BYTES - (uint64_t)page_size),
			    MADV_DONTNEED) != 0)
			err(1, "madvise MADV_DONTNEED");
	}

	write_ready(argv[1]);
	sigwait(&signals, &sig);
	munmap(buf, (size_t)target);
	return 0;
}
