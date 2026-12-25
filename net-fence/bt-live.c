/* SPDX-License-Identifier: GPL-2.0-only */
/* Load bluetooth.bpf.o and verify AF_BLUETOOTH socket creation before and
 * after attaching the fence, both non-allowlisted and allowlisted.
 *
 *   bt-live bluetooth.bpf.o
 *
 * Root in the initial user namespace is required to load the BPF LSM program
 * and drop to nobody (65534) for the unprivileged socket checks.
 */
#define _GNU_SOURCE
#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/stat.h>
#include <linux/types.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include "fence.h"
#include "mountinfo.h"

#define NOBODY 65534

struct fence_statx {
	__u32 stx_mask;
	__u32 stx_blksize;
	__u64 stx_attributes;
	__u32 stx_nlink;
	__u32 stx_uid;
	__u32 stx_gid;
	__u16 stx_mode;
	__u16 spare0;
	__u64 stx_ino;
	__u64 stx_size;
	__u64 stx_blocks;
	__u64 stx_attributes_mask;
	struct {
		__s64 tv_sec;
		__u32 tv_nsec;
		__s32 reserved;
	} stx_atime, stx_btime, stx_ctime, stx_mtime;
	__u32 stx_rdev_major;
	__u32 stx_rdev_minor;
	__u32 stx_dev_major;
	__u32 stx_dev_minor;
	__u64 stx_mnt_id;
	__u64 spare[16];
};

_Static_assert(offsetof(struct fence_statx, stx_dev_major) == 0x88, "stx_dev_major");
_Static_assert(offsetof(struct fence_statx, stx_mnt_id) == 0x90, "stx_mnt_id");
_Static_assert(FENCE_AF_BLUETOOTH == AF_BLUETOOTH, "AF_BLUETOOTH");

struct bt_case {
	const char *name;
	int type;
	int proto;
};

static const struct bt_case cases[3] = {
	{ "hci", SOCK_RAW | SOCK_CLOEXEC, FENCE_BTPROTO_HCI },
	{ "l2cap", SOCK_SEQPACKET | SOCK_CLOEXEC, FENCE_BTPROTO_L2CAP },
	{ "rfcomm", SOCK_STREAM | SOCK_CLOEXEC, FENCE_BTPROTO_RFCOMM },
};

static void __attribute__((noreturn)) die(const char *what)
{
	fprintf(stderr, "bt-live: %s: %s\n", what, strerror(errno));
	exit(1);
}

static int quiet_log(enum libbpf_print_level level, const char *fmt, va_list args)
{
	if (level == LIBBPF_DEBUG)
		return 0;
	return vfprintf(stderr, fmt, args);
}

static int mount_dev(unsigned long long mnt_id, __u32 *dev)
{
	FILE *file = fopen("/proc/self/mountinfo", "r");
	char *line = NULL;
	size_t cap = 0;
	int found = 0;

	if (!file)
		return -1;
	while (getline(&line, &cap, file) != -1) {
		if (fence_mountinfo_line(line, mnt_id, dev)) {
			found = 1;
			break;
		}
	}
	free(line);
	fclose(file);
	return found ? 0 : -1;
}

static void allow_self(struct bpf_map *map)
{
	struct fence_statx stx;
	struct bt_bin key = {};
	__u32 one = 1, dev = 0;
	unsigned long long encoded;
	long rc;

	memset(&stx, 0, sizeof(stx));
	rc = syscall(__NR_statx, AT_FDCWD, "/proc/self/exe", 0,
		     STATX_MNT_ID | STATX_INO | STATX_TYPE, &stx);
	if (rc < 0)
		die("stat");
	if (!(stx.stx_mask & STATX_MNT_ID) || mount_dev(stx.stx_mnt_id, &dev)) {
		encoded = makedev(stx.stx_dev_major, stx.stx_dev_minor);
		if (encoded > UINT32_MAX)
			die("device");
		dev = (__u32)encoded;
	}
	key.dev = dev;
	key.ino = stx.stx_ino;
	if (bpf_map__update_elem(map, &key, sizeof(key), &one, sizeof(one), BPF_ANY))
		die("allowlist");
	printf("allow dev %u ino %llu\n", key.dev, (unsigned long long)key.ino);
}

static void try_all(int errs[3])
{
	int i;

	for (i = 0; i < 3; i++) {
		int fd = socket(FENCE_AF_BLUETOOTH, cases[i].type, cases[i].proto);

		if (fd >= 0) {
			errs[i] = 0;
			close(fd);
		} else {
			errs[i] = errno;
		}
	}
}

static const char *err_text(int err)
{
	if (!err)
		return "ok";
	if (err == EPERM)
		return "EPERM";
	return strerror(err);
}

static int probe_sockets(const char *label, int as_nobody, int want_eperm)
{
	int errs[3] = { -1, -1, -1 };
	int i, ok = 1;

	if (as_nobody) {
		int pfd[2];
		pid_t child;
		int status = 0;

		if (pipe(pfd))
			die("pipe");
		child = fork();
		if (child < 0)
			die("fork");
		if (!child) {
			close(pfd[0]);
			if (setgroups(0, NULL) || setresgid(NOBODY, NOBODY, NOBODY) ||
			    setresuid(NOBODY, NOBODY, NOBODY))
				_exit(2);
			try_all(errs);
			if (write(pfd[1], errs, sizeof(errs)) != (ssize_t)sizeof(errs))
				_exit(3);
			close(pfd[1]);
			_exit(0);
		}
		close(pfd[1]);
		if (read(pfd[0], errs, sizeof(errs)) != (ssize_t)sizeof(errs))
			die("read");
		close(pfd[0]);
		if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
		    WEXITSTATUS(status) != 0)
			die("child");
	} else {
		try_all(errs);
	}

	printf("%s:", label);
	for (i = 0; i < 3; i++) {
		printf(" %s=%s", cases[i].name, err_text(errs[i]));
		if (want_eperm) {
			if (errs[i] != EPERM)
				ok = 0;
		} else {
			if (errs[i] != 0)
				ok = 0;
		}
	}
	printf("\n");
	return ok ? 0 : 1;
}

int main(int argc, char **argv)
{
	struct bpf_object *obj;
	struct bpf_program *prog;
	struct bpf_map *bins;
	struct bpf_link *links[16];
	int nlinks = 0, i, failed = 0;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc != 2) {
		fprintf(stderr, "usage: bt-live bluetooth.bpf.o\n");
		return 2;
	}
	if (geteuid() != 0) {
		fprintf(stderr, "bt-live: root is required\n");
		return 1;
	}

	failed |= probe_sockets("before unpriv", 1, 0);
	failed |= probe_sockets("before root", 0, 0);

	libbpf_set_print(quiet_log);
	obj = bpf_object__open_file(argv[1], NULL);
	if (!obj)
		die("open");
	if (bpf_object__load(obj))
		die("load");
	bpf_object__for_each_program(prog, obj) {
		struct bpf_link *link;

		if (nlinks == (int)(sizeof(links) / sizeof(links[0])))
			die("programs");
		link = bpf_program__attach(prog);
		if (!link)
			die(bpf_program__name(prog));
		links[nlinks++] = link;
	}
	bins = bpf_object__find_map_by_name(obj, "bt_bins");
	if (!bins)
		die("maps");

	failed |= probe_sockets("after unpriv non-allowlisted", 1, 1);
	failed |= probe_sockets("after root non-allowlisted", 0, 1);

	allow_self(bins);

	failed |= probe_sockets("after root allowlisted", 0, 0);
	failed |= probe_sockets("after unpriv allowlisted", 1, 0);

	for (i = 0; i < nlinks; i++)
		bpf_link__destroy(links[i]);
	bpf_object__close(obj);

	printf("bt-live: %s\n", failed ? "fail" : "pass");
	return failed ? 1 : 0;
}
