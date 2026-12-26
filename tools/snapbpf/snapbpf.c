// SPDX-License-Identifier: GPL-2.0-only
/*
 * snapbpf record -o FILE [-f PATH]... -- CMD
 *   Trace CMD and write the file pages it pulls into the cache.
 * snapbpf prefetch [-p PID] FILE
 *   Put that working set back into the shared page cache. -p also asks
 *   the kernel to readahead those bytes in PID, with process_madvise().
 *
 * The pages stay in the page cache, so later processes share them. A copy
 * into anonymous memory would not.
 */
#include <bpf/bpf.h>
#include <bpf/libbpf.h>

#include "snapbpf.h"
#include "snapbpf.skel.h"
#include "ws.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/uio.h>
#include <sys/wait.h>

#ifndef __NR_pidfd_open
#define __NR_pidfd_open 434
#endif
#ifndef __NR_process_madvise
#define __NR_process_madvise 440
#endif

#define KNOWN_MAX 256
#define BATCH 1024

struct known {
	unsigned long long dev;
	unsigned long long ino;
	char path[512];
};

struct mapent {
	unsigned long start;
	unsigned long end;
	unsigned long offset;
	unsigned long long dev;
	unsigned long long ino;
};

static struct known known[KNOWN_MAX];
static size_t known_n;

static void die(const char *what)
{
	fprintf(stderr, "snapbpf: %s: %s\n", what, strerror(errno));
	exit(1);
}

static void usage(void)
{
	fprintf(stderr,
		"usage: snapbpf record -o FILE [-f PATH]... -- CMD\n"
		"       snapbpf prefetch [-p PID] FILE\n");
	exit(2);
}

static const char *errname(int err)
{
	if (err == 0)
		return "0";
	if (err == EPERM)
		return "EPERM";
	if (err == EACCES)
		return "EACCES";
	if (err == EINVAL)
		return "EINVAL";
	if (err == ENOMEM)
		return "ENOMEM";
	if (err == ESRCH)
		return "ESRCH";
	return "ERR";
}

static int libbpf_quiet(enum libbpf_print_level level, const char *fmt, va_list ap)
{
	if (level == LIBBPF_DEBUG)
		return 0;
	return vfprintf(stderr, fmt, ap);
}

static void remember(unsigned long long dev, unsigned long long ino, const char *path)
{
	size_t i;

	if (!ino || !path || path[0] == '\0' || known_n == KNOWN_MAX)
		return;
	for (i = 0; i < known_n; i++) {
		if (known[i].dev == dev && known[i].ino == ino)
			return;
	}
	known[known_n].dev = dev;
	known[known_n].ino = ino;
	snprintf(known[known_n].path, sizeof(known[known_n].path), "%s", path);
	known_n++;
}

static const char *path_of(unsigned long long dev, unsigned long long ino)
{
	size_t i, hits = 0;
	const char *ino_path = "-";

	for (i = 0; i < known_n; i++) {
		if (known[i].dev == dev && known[i].ino == ino)
			return known[i].path;
		if (known[i].ino == ino) {
			hits++;
			ino_path = known[i].path;
		}
	}
	/* stat and the kernel encode dev_t the same way on x86_64. If a
	 * hook reports a different encoding, the inode still names one file.
	 */
	if (hits == 1)
		return ino_path;
	return "-";
}

static void seed_path(const char *path)
{
	struct stat st;

	if (stat(path, &st))
		die(path);
	remember(st.st_dev, st.st_ino, path);
}

static void snapshot_maps(pid_t pid)
{
	char file[64], line[1024];
	FILE *maps;

	snprintf(file, sizeof(file), "/proc/%d/maps", (int)pid);
	maps = fopen(file, "r");
	if (!maps)
		return;
	while (fgets(line, sizeof(line), maps)) {
		unsigned long start, end, offset;
		unsigned int maj, min;
		unsigned long long ino;
		int used = 0;
		char perm[8];
		char *rest;

		if (sscanf(line, "%lx-%lx %7s %lx %x:%x %llu %n",
			   &start, &end, perm, &offset, &maj, &min, &ino, &used) < 7 ||
		    used <= 0)
			continue;
		rest = line + used;
		rest[strcspn(rest, "\n")] = '\0';
		if (rest[0] == '\0' || rest[0] == '[')
			continue;
		remember(makedev(maj, min), ino, rest);
	}
	fclose(maps);
}

static struct snapbpf_bpf *load_tracer(void)
{
	int fentry;

	libbpf_set_print(libbpf_quiet);
	for (fentry = 1; fentry >= 0; fentry--) {
		struct snapbpf_bpf *skel = snapbpf_bpf__open();

		if (!skel)
			continue;
		bpf_program__set_autoload(skel->progs.trace_filemap_add_folio, fentry);
		bpf_program__set_autoload(skel->progs.trace_filemap_add_folio_kprobe, !fentry);
		if (snapbpf_bpf__load(skel) || snapbpf_bpf__attach(skel)) {
			snapbpf_bpf__destroy(skel);
			continue;
		}
		fprintf(stderr, "snapbpf: attached %s\n", fentry ? "fentry" : "kprobe");
		return skel;
	}
	errno = ENODEV;
	return NULL;
}

static void set_tgid(struct snapbpf_bpf *skel, pid_t pid)
{
	__u32 key = 0;
	__u32 tgid = ( __u32)pid;

	if (bpf_map__update_elem(skel->maps.target_tgid, &key, sizeof(key),
				 &tgid, sizeof(tgid), BPF_ANY))
		die("target pid");
}

static int dump_map(struct snapbpf_bpf *skel, const char *out)
{
	int fd = bpf_map__fd(skel->maps.working_set);
	struct snap_key prev, next;
	struct snap_range *ranges = NULL;
	size_t n = 0, cap = 0;
	int have = 0;

	while (bpf_map_get_next_key(fd, have ? &prev : NULL, &next) == 0) {
		struct snap_val val;
		struct snap_range item;

		if (bpf_map_lookup_elem(fd, &next, &val))
			break;
		if (n == cap) {
			size_t more = cap ? cap * 2 : 64;
			struct snap_range *grown = realloc(ranges, more * sizeof(*ranges));

			if (!grown)
				die("ranges");
			ranges = grown;
			cap = more;
		}
		memset(&item, 0, sizeof(item));
		item.dev = next.dev;
		item.ino = next.ino;
		item.offset = next.offset;
		item.len = val.len ? val.len : 4096;
		snprintf(item.path, sizeof(item.path), "%s", path_of(next.dev, next.ino));
		ranges[n++] = item;
		prev = next;
		have = 1;
	}
	if (snap_ranges_write(out, ranges, n))
		die(out);
	free(ranges);
	return (int)n;
}

static void cmd_record(int argc, char **argv)
{
	const char *out = NULL;
	int i, fds[2], status;
	pid_t pid;
	struct snapbpf_bpf *skel;
	int entries;

	for (i = 0; i < argc; i++) {
		if (strcmp(argv[i], "--") == 0) {
			i++;
			break;
		}
		if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
			out = argv[++i];
			continue;
		}
		if (strcmp(argv[i], "-f") == 0 && i + 1 < argc) {
			seed_path(argv[++i]);
			continue;
		}
		usage();
	}
	if (!out || i >= argc)
		usage();
	skel = load_tracer();
	if (!skel)
		die("load filemap tracer");
	if (pipe(fds))
		die("pipe");
	pid = fork();
	if (pid < 0)
		die("fork");
	if (pid == 0) {
		char go;

		close(fds[1]);
		if (read(fds[0], &go, 1) != 1)
			_exit(1);
		close(fds[0]);
		execvp(argv[i], argv + i);
		_exit(127);
	}
	close(fds[0]);
	set_tgid(skel, pid);
	if (write(fds[1], "g", 1) != 1)
		die("release");
	close(fds[1]);
	for (;;) {
		pid_t got = waitpid(pid, &status, WNOHANG);

		snapshot_maps(pid);
		if (got == pid)
			break;
		if (got < 0) {
			if (errno == EINTR)
				continue;
			die("wait");
		}
		usleep(2000);
	}
	snapshot_maps(pid);
	entries = dump_map(skel, out);
	snapbpf_bpf__destroy(skel);
	printf("snapbpf record entries=%d\n", entries);
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
		exit(WIFEXITED(status) ? WEXITSTATUS(status) : 1);
}

struct fdcache {
	char path[512];
	int fd;
};

static int open_path(struct fdcache *cache, size_t *n, const char *path)
{
	size_t i;

	if (strcmp(path, "-") == 0)
		return -1;
	for (i = 0; i < *n; i++) {
		if (strcmp(cache[i].path, path) == 0)
			return cache[i].fd;
	}
	if (*n == 32)
		return open(path, O_RDONLY);
	cache[*n].fd = open(path, O_RDONLY);
	if (cache[*n].fd < 0)
		return -1;
	snprintf(cache[*n].path, sizeof(cache[*n].path), "%s", path);
	return cache[(*n)++].fd;
}

static int read_maps(pid_t pid, struct mapent **out, size_t *n)
{
	char file[64], line[1024];
	FILE *maps;
	struct mapent *items = NULL;
	size_t count = 0, cap = 0;

	*out = NULL;
	*n = 0;
	snprintf(file, sizeof(file), "/proc/%d/maps", (int)pid);
	maps = fopen(file, "r");
	if (!maps)
		return -1;
	while (fgets(line, sizeof(line), maps)) {
		struct mapent item;
		unsigned int maj, min;
		char perm[8];

		memset(&item, 0, sizeof(item));
		if (sscanf(line, "%lx-%lx %7s %lx %x:%x %llu",
			   &item.start, &item.end, perm, &item.offset,
			   &maj, &min, &item.ino) < 7)
			continue;
		item.dev = makedev(maj, min);
		if (count == cap) {
			size_t more = cap ? cap * 2 : 16;
			struct mapent *grown = realloc(items, more * sizeof(*items));

			if (!grown) {
				free(items);
				fclose(maps);
				return -1;
			}
			items = grown;
			cap = more;
		}
		items[count++] = item;
	}
	fclose(maps);
	*out = items;
	*n = count;
	return 0;
}

static int cover(struct mapent *map, struct snap_range *range, unsigned long *addr)
{
	unsigned long long moff = map->offset;
	unsigned long long mend = moff + (map->end - map->start);

	if (range->offset < moff || range->offset + range->len > mend)
		return 0;
	*addr = map->start + (unsigned long)(range->offset - moff);
	return 1;
}

static int range_addr(struct mapent *maps, size_t nmaps, struct snap_range *range,
		      unsigned long *addr)
{
	size_t i, hits = 0;
	int found = 0;
	unsigned long ino_addr = 0;

	for (i = 0; i < nmaps; i++) {
		if (maps[i].ino != range->ino)
			continue;
		if (maps[i].dev == range->dev && cover(&maps[i], range, addr))
			return 1;
		if (cover(&maps[i], range, &ino_addr)) {
			hits++;
			found = 1;
		}
	}
	if (found && hits == 1) {
		*addr = ino_addr;
		return 1;
	}
	return 0;
}

static void flush_madvise(int pfd, struct iovec *iov, int *niov, long *total, int *err)
{
	long ret;

	if (*niov == 0 || *err)
		return;
	ret = syscall(SYS_process_madvise, pfd, iov, (size_t)*niov, MADV_WILLNEED, 0);
	if (ret < 0) {
		*err = errno;
		*total = -1;
	} else {
		*total += ret;
	}
	*niov = 0;
}

static int warm_fd(int fd, unsigned long long offset, unsigned int len)
{
	char buf[4096];
	unsigned int done = 0;

	while (done < len) {
		unsigned int chunk = len - done;
		ssize_t n;

		if (chunk > sizeof(buf))
			chunk = sizeof(buf);
		n = pread(fd, buf, chunk, (off_t)(offset + done));
		if (n < 0)
			return -1;
		if (n == 0)
			break;
		done += (unsigned int)n;
	}
	return 0;
}

static void cmd_prefetch(int argc, char **argv)
{
	const char *file = NULL;
	pid_t pid = -1;
	struct snap_range *ranges = NULL;
	struct mapent *maps = NULL;
	struct fdcache cache[32];
	struct iovec iov[BATCH];
	size_t n = 0, nmaps = 0, nc = 0, i;
	int fadvise_ok = 0, niov = 0, pfd = -1, merr = 0;
	long mret = 0;
	int arg;

	for (arg = 0; arg < argc; arg++) {
		if (strcmp(argv[arg], "-p") == 0 && arg + 1 < argc) {
			pid = atoi(argv[++arg]);
			continue;
		}
		if (argv[arg][0] == '-')
			usage();
		if (file)
			usage();
		file = argv[arg];
	}
	if (!file)
		usage();
	if (snap_ranges_read(file, &ranges, &n))
		die(file);
	snap_ranges_merge(ranges, &n);
	if (pid > 0) {
		if (read_maps(pid, &maps, &nmaps))
			die("maps");
		pfd = (int)syscall(SYS_pidfd_open, pid, 0);
		if (pfd < 0) {
			merr = errno;
			mret = -1;
		}
	}
	for (i = 0; i < n; i++) {
		int fd = open_path(cache, &nc, ranges[i].path);
		unsigned long addr;

		if (fd >= 0) {
			if (posix_fadvise(fd, (off_t)ranges[i].offset, ranges[i].len,
					  POSIX_FADV_WILLNEED) == 0)
				fadvise_ok++;
		}
		if (pfd >= 0 && range_addr(maps, nmaps, &ranges[i], &addr)) {
			if (niov == BATCH)
				flush_madvise(pfd, iov, &niov, &mret, &merr);
			iov[niov].iov_base = (void *)addr;
			iov[niov].iov_len = ranges[i].len;
			niov++;
		}
	}
	if (pfd >= 0)
		flush_madvise(pfd, iov, &niov, &mret, &merr);
	/* fadvise and process_madvise submit the read and return. The touch
	 * that follows has to see the pages resident, so finish the I/O here.
	 */
	for (i = 0; i < n; i++) {
		int fd = open_path(cache, &nc, ranges[i].path);

		if (fd >= 0)
			warm_fd(fd, ranges[i].offset, ranges[i].len);
	}
	printf("snapbpf fadvise=%d\n", fadvise_ok);
	printf("snapbpf process_madvise_ret=%ld errno=%s\n", mret, errname(merr));
	if (pfd >= 0)
		close(pfd);
	for (i = 0; i < nc; i++)
		close(cache[i].fd);
	free(ranges);
	free(maps);
}

int main(int argc, char **argv)
{
	if (argc < 2)
		usage();
	if (strcmp(argv[1], "record") == 0)
		cmd_record(argc - 2, argv + 2);
	else if (strcmp(argv[1], "prefetch") == 0)
		cmd_prefetch(argc - 2, argv + 2);
	else
		usage();
	return 0;
}
