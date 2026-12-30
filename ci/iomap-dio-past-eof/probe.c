#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

/*
 * An 8192-byte btrfs file, then an O_DIRECT pread at offset 4096 for
 * 8192 bytes. The buffer is two anonymous pages. The second page of the
 * first buffer is PROT_NONE, so a zero-fill past the last block faults.
 * A second buffer leaves both pages writable. The probe only reports the
 * two preads. The host decides which kernel it was.
 */

#define PAGE_BYTES 4096
#define FILE_BYTES 8192
#define READ_OFF 4096
#define READ_LEN 8192
#define TAIL_MARK 0xee
#define HEAD_MARK 0x11
#define FILE_PATH "/mnt/diofile"

static unsigned char file_bytes[FILE_BYTES];

struct read_out {
	long ret;
	int err;
	int match;
	int head;
	int tail;
};

static void fill_pattern(unsigned char *buf, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++)
		buf[i] = (unsigned char)(0x5a ^ ((unsigned int)(i * 17) & 0xff));
}

static int fail_probe(const char *msg)
{
	printf("iomap-dio-past-eof: error %s errno=%d\n", msg, errno);
	printf("iomap-dio-past-eof: probe 1 checks failed\n");
	fflush(stdout);
	return 1;
}

static int write_file(void)
{
	int fd;
	ssize_t wrote;

	fd = open(FILE_PATH, O_CREAT | O_RDWR | O_TRUNC, 0644);
	if (fd < 0)
		return fail_probe("open write");
	wrote = pwrite(fd, file_bytes, FILE_BYTES, 0);
	if (wrote != FILE_BYTES) {
		close(fd);
		return fail_probe("pwrite");
	}
	if (fsync(fd) < 0) {
		close(fd);
		return fail_probe("fsync");
	}
	if (posix_fadvise(fd, 0, FILE_BYTES, POSIX_FADV_DONTNEED) < 0) {
		close(fd);
		return fail_probe("fadvise");
	}
	if (close(fd) < 0)
		return fail_probe("close write");
	return 0;
}

static int one_read(int fd, unsigned char *buf, int protect_tail,
		    struct read_out *out)
{
	ssize_t n;

	memset(buf, HEAD_MARK, PAGE_BYTES);
	memset(buf + PAGE_BYTES, TAIL_MARK, PAGE_BYTES);
	if (protect_tail &&
	    mprotect(buf + PAGE_BYTES, PAGE_BYTES, PROT_NONE) < 0)
		return -1;
	errno = 0;
	n = pread(fd, buf, READ_LEN, READ_OFF);
	out->err = errno;
	out->ret = (long)n;
	out->head = buf[0];
	if (n == PAGE_BYTES &&
	    memcmp(buf, file_bytes + PAGE_BYTES, PAGE_BYTES) == 0)
		out->match = 1;
	else
		out->match = 0;
	if (protect_tail) {
		out->tail = -1;
		if (mprotect(buf + PAGE_BYTES, PAGE_BYTES,
			     PROT_READ | PROT_WRITE) < 0)
			return -1;
	} else {
		out->tail = buf[PAGE_BYTES];
	}
	return 0;
}

int main(void)
{
	long pagesize;
	int fd;
	int i;
	unsigned char *fault_buf;
	unsigned char *good_buf;
	struct stat st;
	struct read_out fault;
	struct read_out good;

	pagesize = sysconf(_SC_PAGESIZE);
	if (pagesize != PAGE_BYTES)
		return fail_probe("page size");
	fill_pattern(file_bytes, FILE_BYTES);
	for (i = 0; i < 50; i++) {
		if (access("/dev/vda", F_OK) == 0)
			break;
		usleep(100000);
	}
	if (access("/dev/vda", F_OK) != 0)
		return fail_probe("no vda");
	if (mount("/dev/vda", "/mnt", "btrfs", 0, NULL) < 0)
		return fail_probe("mount");
	if (write_file() != 0)
		return 1;
	fd = open(FILE_PATH, O_RDONLY | O_DIRECT);
	if (fd < 0)
		return fail_probe("open direct");
	if (fstat(fd, &st) < 0) {
		close(fd);
		return fail_probe("fstat");
	}
	if (st.st_size != FILE_BYTES) {
		close(fd);
		return fail_probe("file size");
	}
	fault_buf = mmap(NULL, READ_LEN, PROT_READ | PROT_WRITE,
			 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	good_buf = mmap(NULL, READ_LEN, PROT_READ | PROT_WRITE,
			MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (fault_buf == MAP_FAILED || good_buf == MAP_FAILED) {
		close(fd);
		return fail_probe("mmap");
	}
	memset(&fault, 0, sizeof(fault));
	memset(&good, 0, sizeof(good));
	if (one_read(fd, fault_buf, 1, &fault) < 0) {
		close(fd);
		return fail_probe("fault read");
	}
	if (one_read(fd, good_buf, 0, &good) < 0) {
		close(fd);
		return fail_probe("writable read");
	}
	printf("iomap-dio-past-eof: result fault_ret=%ld fault_errno=%d fault_match=%d fault_head=%d good_ret=%ld good_errno=%d good_match=%d good_tail=%d file_size=%lld read_off=%d read_len=%d\n",
	       fault.ret, fault.err, fault.match, fault.head,
	       good.ret, good.err, good.match, good.tail,
	       (long long)st.st_size, READ_OFF, READ_LEN);
	printf("iomap-dio-past-eof: probe 0 checks failed\n");
	fflush(stdout);
	close(fd);
	return 0;
}
