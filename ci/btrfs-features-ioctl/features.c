// SPDX-License-Identifier: GPL-2.0
/*
 * Ask /dev/btrfs-control for the supported feature flags.
 *
 * The control ioctl used to copy a 4096-byte struct btrfs_ioctl_vol_args
 * before it looked at the command. BTRFS_IOC_GET_SUPPORTED_FEATURES only
 * needs 72 bytes, three struct btrfs_ioctl_feature_flags. A 72-byte buffer
 * that ends on a page boundary faults that copy. A page-aligned 72-byte
 * buffer in the middle of a writable page does not.
 *
 * The program reports both calls. The host decides which kernel it booted.
 */
#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#define BTRFS_IOCTL_MAGIC 0x94

struct btrfs_ioctl_feature_flags {
	uint64_t compat_flags;
	uint64_t compat_ro_flags;
	uint64_t incompat_flags;
};

#define BTRFS_IOC_GET_SUPPORTED_FEATURES \
	_IOR(BTRFS_IOCTL_MAGIC, 57, struct btrfs_ioctl_feature_flags[3])

#define PAGE_BYTES 4096
#define FEAT_BYTES ((int)sizeof(struct btrfs_ioctl_feature_flags[3]))

_Static_assert(FEAT_BYTES == 72, "the features ioctl buffer is 72 bytes");

struct call_out {
	int ret;
	int err;
	int nz;
	struct btrfs_ioctl_feature_flags flags[3];
};

static int fail_probe(const char *what)
{
	printf("btrfs-features-ioctl: error %s errno=%d\n", what, errno);
	fflush(stdout);
	return 1;
}

static int kernel_tag(char *out, size_t outlen)
{
	char buf[4096];
	char *mark;
	ssize_t n;
	size_t i;
	int fd;

	fd = open("/proc/cmdline", O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n < 0)
		return -1;
	buf[n] = '\0';
	mark = strstr(buf, "features.kernel=");
	if (mark == NULL)
		return -1;
	mark += strlen("features.kernel=");
	i = 0;
	while (mark[i] != '\0' && mark[i] != ' ' && mark[i] != '\n' &&
	       i + 1 < outlen) {
		out[i] = mark[i];
		i++;
	}
	out[i] = '\0';
	if (strcmp(out, "old") != 0 && strcmp(out, "new") != 0)
		return -1;
	return 0;
}

static int nonzero(const unsigned char *buf)
{
	int i;

	for (i = 0; i < FEAT_BYTES; i++) {
		if (buf[i] != 0)
			return 1;
	}
	return 0;
}

static void one_call(int fd, unsigned char *buf, struct call_out *out)
{
	int rc;

	memset(buf, 0, (size_t)FEAT_BYTES);
	errno = 0;
	rc = ioctl(fd, BTRFS_IOC_GET_SUPPORTED_FEATURES, buf);
	out->ret = rc;
	out->err = (rc < 0) ? errno : 0;
	memcpy(out->flags, buf, (size_t)FEAT_BYTES);
	out->nz = nonzero(buf);
}

static void print_words(const char *prefix, const struct call_out *out)
{
	printf(" %s_supp_compat=%llu %s_supp_ro=%llu %s_supp_incompat=%llu",
	       prefix, (unsigned long long)out->flags[0].compat_flags,
	       prefix, (unsigned long long)out->flags[0].compat_ro_flags,
	       prefix, (unsigned long long)out->flags[0].incompat_flags);
	printf(" %s_set_compat=%llu %s_set_ro=%llu %s_set_incompat=%llu",
	       prefix, (unsigned long long)out->flags[1].compat_flags,
	       prefix, (unsigned long long)out->flags[1].compat_ro_flags,
	       prefix, (unsigned long long)out->flags[1].incompat_flags);
	printf(" %s_clear_compat=%llu %s_clear_ro=%llu %s_clear_incompat=%llu",
	       prefix, (unsigned long long)out->flags[2].compat_flags,
	       prefix, (unsigned long long)out->flags[2].compat_ro_flags,
	       prefix, (unsigned long long)out->flags[2].incompat_flags);
}

int main(void)
{
	char tag[16];
	unsigned char *edge_map;
	unsigned char *safe_map;
	unsigned char *edge;
	unsigned char *safe;
	struct call_out edge_out;
	struct call_out safe_out;
	int fd;
	int same;

	if (kernel_tag(tag, sizeof(tag)) != 0)
		return fail_probe("cmdline");
	fd = open("/dev/btrfs-control", O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return fail_probe("open");

	edge_map = mmap(NULL, 2 * PAGE_BYTES, PROT_READ | PROT_WRITE,
			MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (edge_map == MAP_FAILED)
		return fail_probe("mmap edge");
	if (mprotect(edge_map + PAGE_BYTES, PAGE_BYTES, PROT_NONE) != 0)
		return fail_probe("mprotect");
	edge = edge_map + PAGE_BYTES - FEAT_BYTES;

	safe_map = mmap(NULL, 3 * PAGE_BYTES, PROT_READ | PROT_WRITE,
			MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (safe_map == MAP_FAILED)
		return fail_probe("mmap safe");
	/* Middle page. The address is page-aligned and the page is writable. */
	safe = safe_map + PAGE_BYTES;

	one_call(fd, edge, &edge_out);
	one_call(fd, safe, &safe_out);
	same = memcmp(edge, safe, (size_t)FEAT_BYTES) == 0;

	printf("btrfs-features-ioctl: result kernel=%s feat_bytes=%d edge_off=%d safe_off=%d",
	       tag, FEAT_BYTES, PAGE_BYTES - FEAT_BYTES, PAGE_BYTES);
	printf(" edge_ret=%d edge_errno=%d edge_nz=%d",
	       edge_out.ret, edge_out.err, edge_out.nz);
	printf(" safe_ret=%d safe_errno=%d safe_nz=%d match=%d",
	       safe_out.ret, safe_out.err, safe_out.nz, same);
	print_words("edge", &edge_out);
	print_words("safe", &safe_out);
	printf("\n");
	fflush(stdout);
	return 0;
}
