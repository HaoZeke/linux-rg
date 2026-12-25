/* SPDX-License-Identifier: GPL-2.0-only */
/* Load radio.bpf.o and send NL80211_CMD_PEER_MEASUREMENT_START.
 *
 *   ftm-live radio.bpf.o
 *
 * Prints "denied" when a caller who is not the registered supplicant is
 * refused with EPERM, then adds this executable to the allowlist and
 * prints "allowed" when the same send is not EPERM. Root in the initial
 * user namespace is required: the allowlist also wants CAP_NET_ADMIN.
 */
#define _GNU_SOURCE
#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/genetlink.h>
#include <linux/netlink.h>
#include <linux/stat.h>
#include <linux/types.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "fence.h"
#include "mountinfo.h"

#define FTM_FAMILY 900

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
_Static_assert(FENCE_NL80211_PMSR_START == 131, "peer measurement command");

static void die(const char *what)
{
	fprintf(stderr, "ftm-live: %s: %s\n", what, strerror(errno));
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

static int allow_self(struct bpf_map *map)
{
	struct fence_statx stx;
	struct ftm_bin key = {};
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
	return 0;
}

/* 0 when send is not EPERM. 1 when the fence returns EPERM. */
static int send_start(void)
{
	struct {
		struct nlmsghdr h;
		struct genlmsghdr g;
	} msg;
	int fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_GENERIC);
	ssize_t n;

	if (fd < 0)
		die("socket");
	memset(&msg, 0, sizeof(msg));
	msg.h.nlmsg_len = sizeof(msg);
	msg.h.nlmsg_type = FTM_FAMILY;
	msg.h.nlmsg_flags = NLM_F_REQUEST;
	msg.g.cmd = FENCE_NL80211_PMSR_START;
	msg.g.version = 1;
	n = send(fd, &msg, sizeof(msg), 0);
	if (n < 0 && errno == EPERM) {
		close(fd);
		return 1;
	}
	if (n < 0)
		fprintf(stderr, "ftm-live: send: %s\n", strerror(errno));
	close(fd);
	return 0;
}

int main(int argc, char **argv)
{
	struct bpf_object *obj;
	struct bpf_program *prog;
	struct bpf_map *ids, *bins;
	struct bpf_link *links[16];
	int nlinks = 0, i, denied;
	__u32 key = FTM_FAMILY, one = 1;

	if (argc != 2) {
		fprintf(stderr, "usage: ftm-live radio.bpf.o\n");
		return 2;
	}
	if (geteuid() != 0) {
		fprintf(stderr, "ftm-live: root is required\n");
		return 1;
	}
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
	ids = bpf_object__find_map_by_name(obj, "nl80211_ids");
	bins = bpf_object__find_map_by_name(obj, "ftm_bins");
	if (!ids || !bins)
		die("maps");
	if (bpf_map__update_elem(ids, &key, sizeof(key), &one, sizeof(one), BPF_ANY))
		die("family");
	denied = send_start();
	printf("%s\n", denied ? "denied" : "not-denied");
	if (!denied)
		return 1;
	allow_self(bins);
	denied = send_start();
	printf("%s\n", denied ? "still-denied" : "allowed");
	for (i = 0; i < nlinks; i++)
		bpf_link__destroy(links[i]);
	bpf_object__close(obj);
	return denied ? 1 : 0;
}
