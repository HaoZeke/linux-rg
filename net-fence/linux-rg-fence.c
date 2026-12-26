// SPDX-License-Identifier: GPL-2.0-only
/*
 * Loads the programs of radio.bpf.c, egress.bpf.c, bluetooth.bpf.c, and
 * netlink.bpf.c and pins their links.
 *
 * A pinned link holds until root removes it. It has no lease and no owner: the
 * fences stay when this program ends, fails or is killed. A second load puts
 * the new programs next to the old ones before it removes those, so there is
 * no moment without a fence.
 *
 *   ROOT/NAME/GENERATION/{link_*,hits,seen,config}
 */
#define _GNU_SOURCE
#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <linux/bpf.h>
#include <linux/capability.h>
#include <linux/genetlink.h>
#include <linux/magic.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <unistd.h>
#include "fence.h"
#include "mountinfo.h"
#include "../sandbox/mseal.h"
#include "bluetooth.skel.h"
#include "egress.skel.h"
#include "netlink.skel.h"
#include "radio.skel.h"

#define BPFFS "/sys/fs/bpf"
#define ROOT BPFFS "/linux-rg-fence"
#define RADIO "radio"
#define BLUETOOTH "bluetooth"
#define SIOCGIWNAME 0x8b01

static const char *const ways[WAY_COUNT] = {
	[WAY_NL80211_SEND] = "nl80211-request",
	[WAY_NL80211_RECEIVE] = "nl80211-event",
	[WAY_WEXT_IOCTL] = "wext-ioctl",
	[WAY_WEXT_EVENT] = "wext-event",
	[WAY_HCI_SOCKET] = "hci-socket",
	[WAY_PACKET_SOCKET] = "packet-socket",
	[WAY_EGRESS] = "egress",
	[WAY_GROUP_JOIN] = "group-join",
	[WAY_SOCKET_FAMILY] = "socket-family",
	[WAY_FTM_START] = "ftm-start",
	[WAY_BT_SOCKET] = "bluetooth-socket",
	[WAY_NETLINK_UEVENT] = "netlink-uevent",
	[WAY_NETLINK_NEIGH] = "netlink-neigh",
};

static void __attribute__((format(printf, 1, 2), noreturn)) die(const char *format, ...)
{
	va_list args;

	fputs("linux-rg-fence: ", stderr);
	va_start(args, format);
	vfprintf(stderr, format, args);
	va_end(args);
	fputc('\n', stderr);
	exit(1);
}

static void __attribute__((noreturn)) usage(int status)
{
	fputs("usage: linux-rg-fence radio [--audit] [--exempt-uid UID]...\n"
	      "                             [--allow-ftm-bin PATH]...\n"
	      "       linux-rg-fence bluetooth [--audit] [--allow-bt-bin PATH]...\n"
	      "       linux-rg-fence egress --name NAME --cgroup DIR [--allow INTERFACE]...\n"
	      "                             [--bind INTERFACE] [--audit]\n"
	      "       linux-rg-fence netlink --name NAME --cgroup DIR [--audit]\n"
	      "                              [--allow-bin PATH]...\n"
	      "       linux-rg-fence status\n"
	      "       linux-rg-fence unload NAME\n",
	      status ? stderr : stdout);
	exit(status);
}

static char *path(const char *format, ...)
{
	va_list args;
	char *out;

	va_start(args, format);
	if (vasprintf(&out, format, args) < 0)
		die("no memory");
	va_end(args);
	return out;
}

static unsigned long number(const char *text, unsigned long max)
{
	char *end;
	unsigned long value;

	errno = 0;
	value = strtoul(text, &end, 10);
	if (*text < '0' || *text > '9' || *end || errno || value > max)
		die("%s is not a number up to %lu", text, max);
	return value;
}

/* Programs of a BPF LSM that is not in the boot list attach but never run. */
static void need_bpf_lsm(void)
{
	char list[512] = "", *name, *rest = list;
	int fd = open("/sys/kernel/security/lsm", O_RDONLY | O_CLOEXEC);

	if (fd < 0 || read(fd, list, sizeof(list) - 1) < 0)
		die("cannot read /sys/kernel/security/lsm: %s", strerror(errno));
	close(fd);
	while ((name = strsep(&rest, ",\n")))
		if (!strcmp(name, "bpf"))
			return;
	die("the kernel runs without the BPF LSM, see lsm= and CONFIG_LSM");
}

/*
 * The directory of all fences. A load or an unload locks it with LOCK_EX, and
 * a reader with LOCK_SH. The lock ends with the process.
 */
static void open_root(int lock)
{
	struct statfs fs;
	int fd;

	if (statfs(BPFFS, &fs) || (unsigned long)fs.f_type != BPF_FS_MAGIC)
		die(BPFFS " is not a BPF file system");
	if (lock == LOCK_EX && mkdir(ROOT, 0700) && errno != EEXIST)
		die("cannot make " ROOT ": %s", strerror(errno));
	fd = open(ROOT, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0 && errno == ENOENT)
		die("no fence is loaded");
	if (fd < 0 || flock(fd, lock))
		die("cannot lock " ROOT ": %s", strerror(errno));
}

static void need_name(const char *name)
{
	const char *c;

	for (c = name; *c; c++)
		if (!strchr("abcdefghijklmnopqrstuvwxyz0123456789-_", *c))
			break;
	if (*c || !*name || strlen(name) > 64)
		die("a name has up to 64 of a-z, 0-9, - and _");
}

static int visible(const struct dirent *entry)
{
	return entry->d_name[0] != '.';
}

/* The program behind a pinned link, or 0. */
static __u32 program_of(const char *pin)
{
	struct bpf_link_info info = {};
	__u32 size = sizeof(info), id = 0;
	int fd = bpf_obj_get(pin);

	if (fd < 0)
		return 0;
	if (!bpf_link_get_info_by_fd(fd, &info, &size))
		id = info.prog_id;
	close(fd);
	return id;
}

/*
 * The kernel detaches a link some time after its pin is gone, and lets go of
 * the program after that. Without the wait, the command would end while the
 * old mode still holds. All programs of a command share the ten seconds.
 */
static bool wait_gone(__u32 program)
{
	static int tries = 1000;
	int fd;

	for (;;) {
		fd = bpf_prog_get_fd_by_id(program);
		if (fd < 0 && errno == ENOENT)
			return true;
		if (fd < 0) {
			fprintf(stderr, "linux-rg-fence: cannot look for the old program %u: %s\n",
				program, strerror(errno));
			return false;
		}
		close(fd);
		if (!tries--)
			break;
		usleep(10000);
	}
	tries = 0;
	fprintf(stderr, "linux-rg-fence: the old program %u is still there\n", program);
	return false;
}

/*
 * Unpins what one load left. The links let go of their programs. Returns
 * whether they are gone, if it has to wait for that.
 */
static bool drop(const char *dir, bool wait)
{
	struct dirent **list;
	int n = scandir(dir, &list, visible, alphasort), i, programs = 0;
	__u32 *program;
	bool gone = true;

	if (n < 0)
		die("cannot read %s: %s", dir, strerror(errno));
	program = calloc(n + 1, sizeof(*program));
	if (!program)
		die("no memory");
	for (i = 0; i < n; i++) {
		char *pin = path("%s/%s", dir, list[i]->d_name);

		if (wait && !strncmp(list[i]->d_name, "link_", 5)) {
			program[programs] = program_of(pin);
			if (program[programs]) {
				programs++;
			} else {
				fprintf(stderr, "linux-rg-fence: cannot read %s\n", pin);
				gone = false;
			}
		}
		if (unlink(pin))
			die("cannot remove %s: %s", pin, strerror(errno));
	}
	if (rmdir(dir))
		die("cannot remove %s: %s", dir, strerror(errno));
	for (i = 0; i < programs; i++)
		gone &= wait_gone(program[i]);
	free(program);
	return gone;
}

/* Removes all loads of a name but one. Returns whether they are gone. */
static bool drop_generations(const char *name, const char *keep)
{
	char *dir = path(ROOT "/%s", name);
	struct dirent **list;
	int n = scandir(dir, &list, visible, alphasort), i;
	bool gone = true;

	if (n < 0)
		die("there is no fence %s", name);
	for (i = 0; i < n; i++)
		if (!keep || strcmp(list[i]->d_name, keep))
			gone &= drop(path("%s/%s", dir, list[i]->d_name), true);
	if (!keep && rmdir(dir))
		die("cannot remove %s: %s", dir, strerror(errno));
	return gone;
}

/* The directory for the pins of this load, with a number of its own. */
static char *new_generation(const char *name, char *number_out, size_t size)
{
	unsigned int i;

	if (mkdir(path(ROOT "/%s", name), 0700) && errno != EEXIST)
		die("cannot make the directory of %s: %s", name, strerror(errno));
	for (i = 1; i; i++) {
		char *dir = path(ROOT "/%s/%u", name, i);

		if (!mkdir(dir, 0700)) {
			snprintf(number_out, size, "%u", i);
			return dir;
		}
		if (errno != EEXIST)
			die("cannot make %s: %s", dir, strerror(errno));
		free(dir);
	}
	die("no number is left for %s", name);
}

/* Undoes a load that failed halfway. An older one of the same name stays. */
static void __attribute__((noreturn)) give_up(const char *name, const char *dir, const char *why)
{
	int error = errno;

	/* This process still holds the programs, so there is nothing to wait for. */
	drop(dir, false);
	rmdir(path(ROOT "/%s", name));
	die("%s: %s: %s", name, why, strerror(error));
}

static bool pin_maps(struct bpf_object *object, const char *dir)
{
	struct bpf_map *map;

	bpf_object__for_each_map(map, object) {
		const char *name = bpf_map__name(map);

		if (strstr(name, ".rodata") && !strstr(name, ".rodata."))
			name = "config";
		else if (strcmp(name, "hits") && strcmp(name, "seen"))
			continue;
		if (bpf_map__pin(map, path("%s/%s", dir, name)))
			return false;
	}
	return true;
}

/* Attaches each program, to the cgroup if there is one, and pins the link. */
static bool attach(struct bpf_object *object, const char *dir, int cgroup)
{
	struct bpf_program *program;

	bpf_object__for_each_program(program, object) {
		struct bpf_link *link = cgroup < 0 ? bpf_program__attach(program) :
						     bpf_program__attach_cgroup(program, cgroup);

		if (!link || bpf_link__pin(link, path("%s/link_%s", dir, bpf_program__name(program))))
			return false;
	}
	return true;
}

/* The number of the nl80211 family, 0 if there is none yet, or -1. */
static int nl80211_id(void)
{
	struct {
		struct nlmsghdr h;
		struct genlmsghdr g;
		struct nlattr a;
		char name[8];
	} request = {
		.h = { .nlmsg_len = sizeof(request), .nlmsg_type = GENL_ID_CTRL,
		       .nlmsg_flags = NLM_F_REQUEST },
		.g = { .cmd = CTRL_CMD_GETFAMILY, .version = 1 },
		.a = { .nla_len = NLA_HDRLEN + sizeof(request.name),
		       .nla_type = CTRL_ATTR_FAMILY_NAME },
		.name = "nl80211",
	};
	union {
		struct nlmsghdr h;
		char bytes[32768];
	} answer;
	int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_GENERIC);
	size_t at = NLMSG_LENGTH(GENL_HDRLEN), length;
	ssize_t got;

	if (fd < 0)
		return -1;
	if (send(fd, &request, sizeof(request), 0) != sizeof(request)) {
		close(fd);
		return -1;
	}
	got = recv(fd, &answer, sizeof(answer), 0);
	close(fd);
	if (got < (ssize_t)sizeof(answer.h) || answer.h.nlmsg_len > (size_t)got)
		return -1;
	if (answer.h.nlmsg_type == NLMSG_ERROR) {
		struct nlmsgerr *error = NLMSG_DATA(&answer.h);

		if (answer.h.nlmsg_len < NLMSG_LENGTH(sizeof(*error)))
			return -1;
		return error->error == -ENOENT ? 0 : -1;
	}
	for (; at + NLA_HDRLEN <= answer.h.nlmsg_len; at += NLA_ALIGN(length)) {
		struct nlattr *a = (void *)(answer.bytes + at);

		length = a->nla_len;
		if (length < NLA_HDRLEN || length > answer.h.nlmsg_len - at)
			break;
		if (a->nla_type == CTRL_ATTR_FAMILY_ID && length >= NLA_HDRLEN + sizeof(__u16))
			return *(__u16 *)((char *)a + NLA_HDRLEN);
	}
	return -1;
}

/*
 * Waits while cfg80211 is in its init function. A registration that began
 * before on_register was attached does not run it, and may not be done yet.
 * One that begins later runs it. A module has the file before its init runs,
 * and cfg80211 without a module is done before any program starts.
 */
static bool cfg80211_settled(void)
{
	int tries;

	for (tries = 0; tries < 1000; tries++) {
		char state[16] = "";
		int fd = open("/sys/module/cfg80211/initstate", O_RDONLY | O_CLOEXEC);
		ssize_t got;

		if (fd < 0)
			return errno == ENOENT;
		got = read(fd, state, sizeof(state) - 1);
		close(fd);
		/* The module can go away between the two calls. */
		if (got < 0 && errno != ENODEV)
			return false;
		if (got >= 0 && strcmp(state, "coming\n"))
			return true;
		usleep(10000);
	}
	errno = ETIMEDOUT;
	return false;
}

static __u64 hits(int map, __u32 way)
{
	__u64 count = 0;

	if (bpf_map_lookup_elem(map, &way, &count))
		return 0;
	return count;
}

/*
 * Asks for the name of a wireless interface without any capability, as a check
 * that the hooks run. The loopback device never answers, so only the error
 * tells who refused.
 */
static bool fence_works(int map, bool audit)
{
	__u64 before = hits(map, WAY_WEXT_IOCTL);
	int status;
	pid_t child = fork();

	if (!child) {
		struct __user_cap_header_struct header = { .version = _LINUX_CAPABILITY_VERSION_3 };
		struct __user_cap_data_struct none[2] = {};
		struct ifreq request = { .ifr_name = "lo" };
		int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);

		if (fd < 0 || syscall(SYS_capset, &header, none))
			_exit(2);
		_exit(ioctl(fd, SIOCGIWNAME, &request) && (audit || errno == EPERM) ? 0 : 1);
	}
	return child > 0 && waitpid(child, &status, 0) == child && !status &&
	       hits(map, WAY_WEXT_IOCTL) > before;
}

/* glibc 2.39's struct statx has no stx_mnt_id. The kernel writes it at
 * byte 0x90, immediately after stx_dev_minor.
 */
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

static int mountinfo_super_dev(unsigned long long mnt_id, __u32 *dev)
{
	FILE *file;
	char *line = NULL;
	size_t cap = 0;
	int found = 0;

	file = fopen("/proc/self/mountinfo", "r");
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

/* The device is the superblock from mountinfo, not stat.st_dev: on a Btrfs
 * subvolume those differ. makedev(stx_dev_major, stx_dev_minor) is used only
 * when that lookup fails. A missing optional path returns false.
 */
static bool bin_identity(const char *path, bool required, __u32 *dev_out, __u64 *ino_out)
{
	struct fence_statx stx;
	__u32 dev = 0;
	unsigned long long encoded;
	long rc;

	memset(&stx, 0, sizeof(stx));
	rc = syscall(__NR_statx, AT_FDCWD, path, 0, STATX_MNT_ID | STATX_INO | STATX_TYPE, &stx);
	if (rc < 0) {
		if (!required && errno == ENOENT)
			return false;
		die("cannot stat %s: %s", path, strerror(errno));
	}
	if (!(stx.stx_mask & STATX_TYPE) || !S_ISREG(stx.stx_mode))
		die("%s is not a regular file", path);
	if (!(stx.stx_mask & STATX_INO) || !stx.stx_ino)
		die("%s has no inode the fence can name", path);
	if ((stx.stx_mask & STATX_MNT_ID) && mountinfo_super_dev(stx.stx_mnt_id, &dev) == 0) {
		*dev_out = dev;
	} else {
		encoded = makedev(stx.stx_dev_major, stx.stx_dev_minor);
		if (encoded > UINT32_MAX)
			die("%s device does not fit the fence key", path);
		*dev_out = (__u32)encoded;
		fprintf(stderr,
			"noted: %s: mountinfo has no mount id %llu, using device %u:%u\n",
			path, (unsigned long long)stx.stx_mnt_id, stx.stx_dev_major,
			stx.stx_dev_minor);
	}
	*ino_out = stx.stx_ino;
	return true;
}

/* The installed supplicants, plus every --allow-ftm-bin. A missing default
 * is skipped. An explicit path has to exist.
 */
static int allow_ftm_bin(struct bpf_map *map, const char *path, bool required, int noted)
{
	struct ftm_bin key = {};
	__u32 one = 1;

	if (!bin_identity(path, required, &key.dev, &key.ino))
		return noted;
	if (noted == FENCE_FTM_BINS)
		die("more than %d fine timing binaries", FENCE_FTM_BINS);
	if (bpf_map__update_elem(map, &key, sizeof(key), &one, sizeof(one), BPF_ANY))
		die("cannot allow %s: %s", path, strerror(errno));
	printf("ftm binary %s dev %u ino %llu\n", path, key.dev, (unsigned long long)key.ino);
	return noted + 1;
}

/* The installed Bluetooth daemons, plus every --allow-bt-bin. Duplicate
 * inodes (e.g. when /usr/libexec links to /usr/lib) are counted once.
 */
static int allow_bt_bin(struct bpf_map *map, const char *path, bool required, int noted)
{
	struct bt_bin key = {};
	__u32 one = 1, existing = 0;

	if (!bin_identity(path, required, &key.dev, &key.ino))
		return noted;
	if (bpf_map__lookup_elem(map, &key, sizeof(key), &existing, sizeof(existing), 0) == 0)
		return noted;
	if (noted == FENCE_BT_BINS)
		die("more than %d bluetooth binaries", FENCE_BT_BINS);
	if (bpf_map__update_elem(map, &key, sizeof(key), &one, sizeof(one), BPF_ANY))
		die("cannot allow %s: %s", path, strerror(errno));
	printf("bt binary %s dev %u ino %llu\n", path, key.dev, (unsigned long long)key.ino);
	return noted + 1;
}

/* The installed supplicants and daemons, plus every extra path. A missing
 * default is skipped. An explicit path has to exist. The device is the
 * superblock from mountinfo, not stat.st_dev: on a Btrfs subvolume those
 * differ. makedev(stx_dev_major, stx_dev_minor) is used only when that
 * lookup fails.
 */
static int allow_bin(struct bpf_map *map, const char *path, bool required,
		      int noted, int limit, const char *label)
{
	struct fence_statx stx;
	struct ftm_bin key = {};
	__u32 one = 1, existing = 0;
	__u32 dev = 0;
	unsigned long long encoded;
	long rc;
	bool fallback = false;

	memset(&stx, 0, sizeof(stx));
	rc = syscall(__NR_statx, AT_FDCWD, path, 0, STATX_MNT_ID | STATX_INO | STATX_TYPE, &stx);
	if (rc < 0) {
		if (!required && errno == ENOENT)
			return noted;
		die("cannot stat %s: %s", path, strerror(errno));
	}
	if (!(stx.stx_mask & STATX_TYPE) || !S_ISREG(stx.stx_mode))
		die("%s is not a regular file", path);
	if (!(stx.stx_mask & STATX_INO) || !stx.stx_ino)
		die("%s has no inode the fence can name", path);
	if ((stx.stx_mask & STATX_MNT_ID) && mountinfo_super_dev(stx.stx_mnt_id, &dev) == 0) {
		key.dev = dev;
	} else {
		encoded = makedev(stx.stx_dev_major, stx.stx_dev_minor);
		if (encoded > UINT32_MAX)
			die("%s device does not fit the fence key", path);
		key.dev = (__u32)encoded;
		fallback = true;
	}
	key.ino = stx.stx_ino;
	/* A usr-merge symlink and its target are one inode. Counting both
	 * would use two of the eight netlink slots for one binary.
	 */
	if (!bpf_map__lookup_elem(map, &key, sizeof(key), &existing, sizeof(existing), 0))
		return noted;
	if (noted == limit)
		die("more than %d %s binaries", limit, label);
	if (fallback)
		fprintf(stderr,
			"noted: %s: mountinfo has no mount id %llu, using device %u:%u\n",
			path, (unsigned long long)stx.stx_mnt_id, stx.stx_dev_major,
			stx.stx_dev_minor);
	if (bpf_map__update_elem(map, &key, sizeof(key), &one, sizeof(one), BPF_ANY))
		die("cannot allow %s: %s", path, strerror(errno));
	printf("%s %s dev %u ino %llu\n", label, path, key.dev, (unsigned long long)key.ino);
	return noted + 1;
}

/* Attempts an AF_BLUETOOTH socket from this loader, as a check that the hook runs. */
static bool bt_fence_works(int map, bool audit)
{
	__u64 before = hits(map, WAY_BT_SOCKET);
	int status;
	pid_t child = fork();

	if (!child) {
		int fd = socket(FENCE_AF_BLUETOOTH, SOCK_SEQPACKET | SOCK_CLOEXEC,
				FENCE_BTPROTO_L2CAP);

		if (fd >= 0) {
			close(fd);
			_exit(audit ? 0 : 1);
		}
		_exit((audit || errno == EPERM) ? 0 : 1);
	}
	return child > 0 && waitpid(child, &status, 0) == child && !status &&
	       hits(map, WAY_BT_SOCKET) > before;
}

static int load_radio(int argc, char **argv)
{
	static const struct option options[] = {
		{ "audit", no_argument, NULL, 'a' },
		{ "exempt-uid", required_argument, NULL, 'e' },
		{ "allow-ftm-bin", required_argument, NULL, 'f' },
		{},
	};
	const char *extra[FENCE_FTM_BINS];
	struct radio_bpf *skel = radio_bpf__open();
	char generation[16], *dir;
	int option, id, extra_count = 0, noted = 0;
	bool gone;

	if (!skel)
		die("cannot read the programs: %s", strerror(errno));
	while ((option = getopt_long(argc, argv, "", options, NULL)) != -1) {
		if (option == 'a') {
			skel->rodata->audit = true;
		} else if (option == 'e') {
			__u32 uid = number(optarg, UINT_MAX - 1);

			if (!uid)
				die("root is exempt by its capabilities, not by its number");
			if (skel->rodata->exempt_count == FENCE_EXEMPT)
				die("more than %d exempt users", FENCE_EXEMPT);
			skel->rodata->exempt_uids[skel->rodata->exempt_count++] = uid;
		} else if (option == 'f') {
			if (extra_count == FENCE_FTM_BINS)
				die("more than %d fine timing binaries", FENCE_FTM_BINS);
			extra[extra_count++] = optarg;
		} else {
			usage(2);
		}
	}
	if (optind != argc)
		usage(2);
	need_bpf_lsm();
	open_root(LOCK_EX);
	if (radio_bpf__load(skel))
		die("the kernel refuses the programs: %s", strerror(errno));
	noted = allow_ftm_bin(skel->maps.ftm_bins, "/usr/bin/wpa_supplicant", false, noted);
	noted = allow_ftm_bin(skel->maps.ftm_bins, "/usr/lib/iwd/iwd", false, noted);
	for (option = 0; option < extra_count; option++)
		noted = allow_ftm_bin(skel->maps.ftm_bins, extra[option], true, noted);
	{
		int frozen = bpf_map_freeze(bpf_map__fd(skel->maps.ftm_bins));

		if (frozen) {
			int err = errno ? errno : -frozen;

			/* An older kernel has no BPF_MAP_FREEZE. The map stays writable. */
			if (err != ENOTSUP && err != EOPNOTSUPP && err != EINVAL)
				die("cannot freeze the fine timing allowlist: %s", strerror(err));
		}
	}
	dir = new_generation(RADIO, generation, sizeof(generation));
	if (!pin_maps(skel->obj, dir) || !attach(skel->obj, dir, -1))
		give_up(RADIO, dir, "cannot attach");
	if (!cfg80211_settled())
		give_up(RADIO, dir, "cannot wait for cfg80211");
	id = nl80211_id();
	if (id < 0 || id >= FENCE_GENL_IDS)
		give_up(RADIO, dir, "cannot ask for the nl80211 family");
	if (id) {
		__u32 key = id, one = 1;

		if (bpf_map__update_elem(skel->maps.nl80211_ids, &key, sizeof(key),
					 &one, sizeof(one), BPF_ANY))
			give_up(RADIO, dir, "cannot note the nl80211 family");
	}
	errno = 0;
	if (!fence_works(bpf_map__fd(skel->maps.hits), skel->rodata->audit))
		give_up(RADIO, dir, "the hooks do not run");
	gone = drop_generations(RADIO, generation);
	printf("radio: %s, nl80211 is family %d, ftm binaries %d\n",
	       skel->rodata->audit ? "audit" : "enforce", id, noted);
	return !gone;
}

static int load_bluetooth(int argc, char **argv)
{
	static const struct option options[] = {
		{ "audit", no_argument, NULL, 'a' },
		{ "allow-bt-bin", required_argument, NULL, 'b' },
		{},
	};
	const char *extra[FENCE_BT_BINS];
	struct bluetooth_bpf *skel = bluetooth_bpf__open();
	struct bt_bin self_key = {};
	__u32 existing = 0;
	char generation[16], *dir;
	int option, extra_count = 0, noted = 0;
	bool gone, self_allowed = false;

	if (!skel)
		die("cannot read the programs: %s", strerror(errno));
	while ((option = getopt_long(argc, argv, "", options, NULL)) != -1) {
		if (option == 'a') {
			skel->rodata->audit = true;
		} else if (option == 'b') {
			if (extra_count == FENCE_BT_BINS)
				die("more than %d bluetooth binaries", FENCE_BT_BINS);
			extra[extra_count++] = optarg;
		} else {
			usage(2);
		}
	}
	if (optind != argc)
		usage(2);
	need_bpf_lsm();
	open_root(LOCK_EX);
	if (bluetooth_bpf__load(skel))
		die("the kernel refuses the programs: %s", strerror(errno));
	noted = allow_bt_bin(skel->maps.bt_bins, "/usr/lib/bluetooth/bluetoothd", false, noted);
	noted = allow_bt_bin(skel->maps.bt_bins, "/usr/libexec/bluetooth/bluetoothd", false, noted);
	for (option = 0; option < extra_count; option++)
		noted = allow_bt_bin(skel->maps.bt_bins, extra[option], true, noted);
	if (bin_identity("/proc/self/exe", false, &self_key.dev, &self_key.ino) &&
	    bpf_map__lookup_elem(skel->maps.bt_bins, &self_key, sizeof(self_key),
				 &existing, sizeof(existing), 0) == 0)
		self_allowed = true;
	{
		int frozen = bpf_map_freeze(bpf_map__fd(skel->maps.bt_bins));

		if (frozen) {
			int err = errno ? errno : -frozen;

			/* An older kernel has no BPF_MAP_FREEZE. The map stays writable. */
			if (err != ENOTSUP && err != EOPNOTSUPP && err != EINVAL)
				die("cannot freeze the bluetooth allowlist: %s", strerror(err));
		}
	}
	dir = new_generation(BLUETOOTH, generation, sizeof(generation));
	if (!pin_maps(skel->obj, dir) || !attach(skel->obj, dir, -1))
		give_up(BLUETOOTH, dir, "cannot attach");
	errno = 0;
	if (!self_allowed && !bt_fence_works(bpf_map__fd(skel->maps.hits), skel->rodata->audit))
		give_up(BLUETOOTH, dir, "the hooks do not run");
	gone = drop_generations(BLUETOOTH, generation);
	printf("bluetooth: %s, bt binaries %d\n",
	       skel->rodata->audit ? "audit" : "enforce", noted);
	return !gone;
}

static int load_egress(int argc, char **argv)
{
	static const struct option options[] = {
		{ "name", required_argument, NULL, 'n' },
		{ "cgroup", required_argument, NULL, 'c' },
		{ "allow", required_argument, NULL, 'i' },
		{ "bind", required_argument, NULL, 'b' },
		{ "audit", no_argument, NULL, 'a' },
		{},
	};
	struct egress_bpf *skel = egress_bpf__open();
	const char *name = NULL, *cgroup = NULL, *bind_to = NULL, *allow[FENCE_ALLOW];
	char generation[16], *dir;
	__u64 cookie;
	socklen_t size = sizeof(cookie);
	struct statfs fs;
	int option, fd, named = 0, i;
	bool gone;

	if (!skel)
		die("cannot read the programs: %s", strerror(errno));
	while ((option = getopt_long(argc, argv, "", options, NULL)) != -1) {
		switch (option) {
		case 'n':
			name = optarg;
			break;
		case 'c':
			cgroup = optarg;
			break;
		case 'i':
			if (named == FENCE_ALLOW)
				die("more than %d interfaces", FENCE_ALLOW);
			allow[named++] = optarg;
			break;
		case 'b':
			bind_to = optarg;
			break;
		case 'a':
			skel->rodata->audit = true;
			break;
		default:
			usage(2);
		}
	}
	if (optind != argc || !name || !cgroup)
		usage(2);
	need_name(name);
	if (!strcmp(name, RADIO) || !strcmp(name, BLUETOOTH) || !strncmp(name, "netlink-", 8))
		die("the name %s is taken", name);
	for (i = 0; bind_to && i < named && strcmp(allow[i], bind_to); i++)
		;
	if (bind_to && i == named)
		die("--bind needs an interface that --allow names");
	for (i = 0; i < named; i++) {
		__u32 index = if_nametoindex(allow[i]);
		bool bound = bind_to && !strcmp(allow[i], bind_to);

		/* Without an index, new sockets would stay unbound. */
		if (!index && bound)
			die("there is no %s to bind to", allow[i]);
		if (!index) {
			fprintf(stderr, "linux-rg-fence: there is no %s, so it is not allowed\n",
				allow[i]);
			continue;
		}
		skel->rodata->allow[skel->rodata->allow_count++] = index;
		if (bound)
			skel->rodata->bind_to = index;
	}
	fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0 || getsockopt(fd, SOL_SOCKET, SO_NETNS_COOKIE, &cookie, &size))
		die("cannot name the network namespace: %s", strerror(errno));
	close(fd);
	skel->rodata->netns = cookie;

	fd = open(cgroup, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0 || fstatfs(fd, &fs) || (unsigned long)fs.f_type != CGROUP2_SUPER_MAGIC)
		die("%s is not a directory of cgroup v2", cgroup);
	need_bpf_lsm();
	open_root(LOCK_EX);
	if (egress_bpf__load(skel))
		die("the kernel refuses the programs: %s", strerror(errno));
	dir = new_generation(name, generation, sizeof(generation));
	if (!pin_maps(skel->obj, dir) || !attach(skel->obj, dir, fd))
		give_up(name, dir, "cannot attach");
	gone = drop_generations(name, generation);
	printf("%s: %s, %u of %d interfaces allowed on %s\n", name,
	       skel->rodata->audit ? "audit" : "enforce", skel->rodata->allow_count, named, cgroup);
	return !gone;
}

/* Whether a pinned link still acts. It does not once its cgroup is removed. */
static bool link_acts(const char *pin)
{
	struct bpf_link_info info = {};
	__u32 size = sizeof(info);
	int fd = bpf_obj_get(pin);
	bool acts;

	if (fd < 0)
		return false;
	acts = !bpf_link_get_info_by_fd(fd, &info, &size);
	close(fd);
	if (!acts)
		return false;
	if (info.type == BPF_LINK_TYPE_CGROUP)
		return info.cgroup.cgroup_id;
	return info.type == BPF_LINK_TYPE_TRACING;
}

/* Reads the settings of a load. Those of another version have another size. */
static bool read_config(const char *dir, const struct bpf_map *map, void *config)
{
	struct bpf_map_info info = {};
	__u32 size = sizeof(info), zero = 0;
	int fd = bpf_obj_get(path("%s/config", dir));
	bool good = fd >= 0 && !bpf_map_get_info_by_fd(fd, &info, &size) &&
		    info.value_size == bpf_map__value_size(map) &&
		    !bpf_map_lookup_elem(fd, &zero, config);

	if (fd >= 0)
		close(fd);
	return good;
}

static bool links_act(const char *dir, const struct bpf_object *object)
{
	struct bpf_program *program;
	bool all = true;

	bpf_object__for_each_program(program, object) {
		const char *name = bpf_program__name(program);

		if (!link_acts(path("%s/link_%s", dir, name))) {
			printf("  %s does not act\n", name);
			all = false;
		}
	}
	return all;
}

/* Any program chooses its own name, and the terminal belongs to root. */
static void make_printable(char *comm)
{
	int i;

	for (i = 0; i < FENCE_COMM && comm[i]; i++)
		if (comm[i] < ' ' || comm[i] > '~')
			comm[i] = '?';
}

static void print_hits(const char *dir)
{
	int map = bpf_obj_get(path("%s/hits", dir));
	struct fence_who who, key, *previous = NULL;
	__u64 count;
	__u32 way;
	int left = 2 * FENCE_SEEN;

	for (way = 0; way < WAY_COUNT; way++)
		if ((count = hits(map, way)))
			printf("  %s %llu\n", ways[way], count);
	close(map);
	map = bpf_obj_get(path("%s/seen", dir));
	/* The walk starts again when its last key is gone, so it needs an end. */
	while (left-- && !bpf_map_get_next_key(map, previous, &key)) {
		if (key.way < WAY_COUNT && !bpf_map_lookup_elem(map, &key, &count)) {
			who = key;
			make_printable(who.comm);
			printf("    %s uid %u %.*s %llu\n", ways[who.way], who.uid,
			       FENCE_COMM, *who.comm ? who.comm : "-", count);
		}
		previous = &key;
	}
	close(map);
}

static int cgroup_enter(int cgroup, pid_t pid)
{
	char text[32];
	int fd, n;
	ssize_t wrote;

	n = snprintf(text, sizeof(text), "%d\n", (int)pid);
	if (n < 2 || (size_t)n >= sizeof(text))
		return -1;
	fd = openat(cgroup, "cgroup.procs", O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	wrote = write(fd, text, (size_t)n);
	close(fd);
	return wrote == n ? 0 : -1;
}

static void become_nobody(void)
{
	if (setgid(65534) || setuid(65534) || geteuid() == 0)
		_exit(2);
}

static int open_uevent(void)
{
	int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT);

	if (fd >= 0) {
		close(fd);
		return 0;
	}
	return errno ? errno : -1;
}

static int send_neigh(void)
{
	struct {
		struct nlmsghdr h;
		struct ndmsg n;
	} req = {
		.h = {
			.nlmsg_len = sizeof(req),
			.nlmsg_type = RTM_GETNEIGH,
			.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP,
		},
		.n = { .ndm_family = AF_UNSPEC },
	};
	int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
	ssize_t sent;

	if (fd < 0)
		return errno ? errno : -1;
	sent = send(fd, &req, sizeof(req), 0);
	close(fd);
	return sent == (ssize_t)sizeof(req) ? 0 : (errno ? errno : -1);
}

/* which bit 0 is an unprivileged caller. Below 2 is a uevent socket. */
static bool netlink_check(int map, int cgroup, bool audit, int which, __u32 way)
{
	int wake[2] = { -1, -1 };
	int status = 0;
	pid_t child;
	__u64 before = hits(map, way);
	char go = 1;
	bool unpriv = which & 1;
	bool ok;

	if (pipe(wake))
		return false;
	child = fork();
	if (!child) {
		char bit;
		int err;

		close(wake[1]);
		if (read(wake[0], &bit, 1) != 1)
			_exit(2);
		close(wake[0]);
		if (unpriv)
			become_nobody();
		err = which < 2 ? open_uevent() : send_neigh();
		if (unpriv && !audit)
			_exit(err == EPERM ? 0 : 1);
		_exit(err == 0 ? 0 : 1);
	}
	close(wake[0]);
	if (child < 0 || cgroup_enter(cgroup, child) || write(wake[1], &go, 1) != 1) {
		if (child > 0) {
			kill(child, SIGKILL);
			waitpid(child, &status, 0);
		}
		close(wake[1]);
		return false;
	}
	close(wake[1]);
	ok = waitpid(child, &status, 0) == child && status == 0;
	if (!ok)
		return false;
	if (unpriv)
		return hits(map, way) > before;
	return hits(map, way) == before;
}

static bool netlink_works(int map, int cgroup, bool audit)
{
	return netlink_check(map, cgroup, audit, 1, WAY_NETLINK_UEVENT) &&
	       netlink_check(map, cgroup, audit, 0, WAY_NETLINK_UEVENT) &&
	       netlink_check(map, cgroup, audit, 3, WAY_NETLINK_NEIGH) &&
	       netlink_check(map, cgroup, audit, 2, WAY_NETLINK_NEIGH);
}

static int load_netlink(int argc, char **argv)
{
	static const struct option options[] = {
		{ "name", required_argument, NULL, 'n' },
		{ "cgroup", required_argument, NULL, 'c' },
		{ "allow-bin", required_argument, NULL, 'b' },
		{ "audit", no_argument, NULL, 'a' },
		{},
	};
	static const char *defaults[] = {
		"/usr/bin/NetworkManager",
		"/usr/sbin/NetworkManager",
		"/usr/lib/systemd/systemd-networkd",
		"/lib/systemd/systemd-networkd",
		"/usr/sbin/tailscaled",
		"/usr/bin/tailscaled",
	};
	const char *extra[FENCE_NETLINK_BINS];
	struct netlink_bpf *skel = netlink_bpf__open();
	const char *name = NULL, *cgroup = NULL;
	char generation[16], *dir, prefixed[80];
	struct statfs fs;
	int option, fd, extra_count = 0, noted = 0, i;
	bool gone;

	if (!skel)
		die("cannot read the programs: %s", strerror(errno));
	while ((option = getopt_long(argc, argv, "", options, NULL)) != -1) {
		switch (option) {
		case 'n':
			name = optarg;
			break;
		case 'c':
			cgroup = optarg;
			break;
		case 'b':
			if (extra_count == FENCE_NETLINK_BINS)
				die("more than %d netlink binaries", FENCE_NETLINK_BINS);
			extra[extra_count++] = optarg;
			break;
		case 'a':
			skel->rodata->audit = true;
			break;
		default:
			usage(2);
		}
	}
	if (optind != argc || !name || !cgroup)
		usage(2);
	need_name(name);
	if (strlen(name) > 56)
		die("a netlink name has up to 56 characters");
	snprintf(prefixed, sizeof(prefixed), "netlink-%s", name);
	fd = open(cgroup, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0 || fstatfs(fd, &fs) || (unsigned long)fs.f_type != CGROUP2_SUPER_MAGIC)
		die("%s is not a directory of cgroup v2", cgroup);
	need_bpf_lsm();
	open_root(LOCK_EX);
	if (netlink_bpf__load(skel))
		die("the kernel refuses the programs: %s", strerror(errno));
	for (i = 0; i < (int)(sizeof(defaults) / sizeof(defaults[0])); i++)
		noted = allow_bin(skel->maps.netlink_bins, defaults[i], false, noted,
				  FENCE_NETLINK_BINS, "netlink");
	for (i = 0; i < extra_count; i++)
		noted = allow_bin(skel->maps.netlink_bins, extra[i], true, noted,
				  FENCE_NETLINK_BINS, "netlink");
	{
		int frozen = bpf_map_freeze(bpf_map__fd(skel->maps.netlink_bins));

		if (frozen) {
			int err = errno ? errno : -frozen;

			if (err != ENOTSUP && err != EOPNOTSUPP && err != EINVAL)
				die("cannot freeze the netlink allowlist: %s", strerror(err));
		}
	}
	dir = new_generation(prefixed, generation, sizeof(generation));
	if (!pin_maps(skel->obj, dir) || !attach(skel->obj, dir, fd))
		give_up(prefixed, dir, "cannot attach");
	if (!netlink_works(bpf_map__fd(skel->maps.hits), fd, skel->rodata->audit)) {
		errno = EPERM;
		give_up(prefixed, dir, "the netlink gate did not act");
	}
	gone = drop_generations(prefixed, generation);
	printf("%s: %s on %s\n", prefixed, skel->rodata->audit ? "audit" : "enforce", cgroup);
	return !gone;
}

static int status(void)
{
	struct radio_bpf *radio = radio_bpf__open();
	struct egress_bpf *egress = egress_bpf__open();
	struct bluetooth_bpf *bluetooth = bluetooth_bpf__open();
	struct netlink_bpf *netlink = netlink_bpf__open();
	struct dirent **names, **list;
	int n, i, k, generations;
	bool good = true;

	if (!radio || !egress || !bluetooth || !netlink)
		die("cannot read the programs: %s", strerror(errno));
	need_bpf_lsm();
	open_root(LOCK_SH);
	n = scandir(ROOT, &names, visible, alphasort);
	if (n < 0)
		die("cannot read " ROOT ": %s", strerror(errno));
	if (!n)
		die("no fence is loaded");
	for (i = 0; i < n; i++) {
		const char *name = names[i]->d_name;
		bool is_radio = !strcmp(name, RADIO);
		bool is_bluetooth = !strcmp(name, BLUETOOTH);
		bool is_netlink = !strncmp(name, "netlink-", 8);
		bool acts = false, audit;

		generations = scandir(path(ROOT "/%s", name), &list, visible, alphasort);
		for (k = 0; k < generations; k++) {
			char *dir = path(ROOT "/%s/%s", name, list[k]->d_name);
			const struct bpf_object *obj;
			bool known;

			if (is_radio) {
				known = read_config(dir, radio->maps.rodata, radio->rodata);
				audit = radio->rodata->audit;
				obj = radio->obj;
			} else if (is_bluetooth) {
				known = read_config(dir, bluetooth->maps.rodata, bluetooth->rodata);
				audit = bluetooth->rodata->audit;
				obj = bluetooth->obj;
			} else if (is_netlink) {
				known = read_config(dir, netlink->maps.rodata, netlink->rodata);
				audit = netlink->rodata->audit;
				obj = netlink->obj;
			} else {
				known = read_config(dir, egress->maps.rodata, egress->rodata);
				audit = egress->rodata->audit;
				obj = egress->obj;
			}
			printf("%s: %s\n", name, !known ? "unknown" : audit ? "audit" : "enforce");
			acts |= known & links_act(dir, obj);
			print_hits(dir);
		}
		if (!acts)
			printf("%s: NOT FENCED\n", name);
		good &= acts;
	}
	return !good;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	umask(077);
	/* The pins outlive this process. Seal the loader while it still runs. */
	linux_rg_seal_warn("linux-rg-fence");
	if (argc < 2)
		usage(2);
	if (!strcmp(argv[1], "--help"))
		usage(0);
	if (!strcmp(argv[1], "radio"))
		return load_radio(argc - 1, argv + 1);
	if (!strcmp(argv[1], "bluetooth"))
		return load_bluetooth(argc - 1, argv + 1);
	if (!strcmp(argv[1], "egress"))
		return load_egress(argc - 1, argv + 1);
	if (!strcmp(argv[1], "netlink"))
		return load_netlink(argc - 1, argv + 1);
	if (!strcmp(argv[1], "status") && argc == 2)
		return status();
	if (!strcmp(argv[1], "unload") && argc == 3) {
		need_name(argv[2]);
		open_root(LOCK_EX);
		return !drop_generations(argv[2], NULL);
	}
	usage(2);
}
