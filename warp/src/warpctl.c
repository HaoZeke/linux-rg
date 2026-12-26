#include "warp.h"

#include "../../sandbox/mseal.h"

#include "../include/warp_uapi.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/capability.h>
#include <linux/securebits.h>
#include <net/if.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef SYS_close_range
#define SYS_close_range 436
#endif

#ifndef PR_CAP_AMBIENT
#define PR_CAP_AMBIENT 47
#endif
#ifndef PR_CAP_AMBIENT_CLEAR_ALL
#define PR_CAP_AMBIENT_CLEAR_ALL 4
#endif
#ifndef PR_CAP_AMBIENT_IS_SET
#define PR_CAP_AMBIENT_IS_SET 1
#endif
#ifndef PR_CAPBSET_READ
#define PR_CAPBSET_READ 23
#endif

struct boot_cfg {
	char phys[IFNAMSIZ];
	char wg[IFNAMSIZ];
	char underlay[IFNAMSIZ];
	char warp[IFNAMSIZ];
	char endpoint[64];
	char endpoint_ip[48];
	unsigned endpoint_port;
	char private_key_file[256];
	char peer_key_file[256];
	unsigned listen_port;
	char wg_addr[64];
	char tunnel_peer[64];
	char warp_addr[64];
	char warp_gw[48];
	char prefix[64];
	char underlay_addr[64];
	char origin[WARP_PORTAL_ORIGIN_MAX];
	char exec_path[256];
	char root[256];
	char *exec_argv[16];
	int exec_argc;
};

static void set_default(char *dst, size_t cap, const char *value)
{
	int n;

	if (dst[0] != '\0')
		return;
	n = snprintf(dst, cap, "%s", value);
	if (n < 0 || (size_t)n >= cap)
		die("argument is too long");
}

static int valid_name(const char *name)
{
	size_t i, n;

	n = strlen(name);
	if (n == 0 || n >= IFNAMSIZ)
		return 0;
	for (i = 0; i < n; i++) {
		char c = name[i];

		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		      (c >= '0' && c <= '9') || c == '_' || c == '-'))
			return 0;
	}
	return 1;
}

static int valid_origin(const char *origin)
{
	return origin_ok(origin);
}

static void split_endpoint(struct boot_cfg *cfg)
{
	const char *colon;
	char *end = NULL;
	unsigned long port;

	colon = strrchr(cfg->endpoint, ':');
	if (!colon || colon == cfg->endpoint)
		die("endpoint must be ipv4:port");
	if ((size_t)(colon - cfg->endpoint) >= sizeof(cfg->endpoint_ip))
		die("endpoint address is too long");
	memcpy(cfg->endpoint_ip, cfg->endpoint, (size_t)(colon - cfg->endpoint));
	cfg->endpoint_ip[colon - cfg->endpoint] = '\0';
	errno = 0;
	port = strtoul(colon + 1, &end, 10);
	if (errno || end == colon + 1 || !end || *end || port == 0 || port > 65535)
		die("endpoint port is invalid");
	cfg->endpoint_port = (unsigned)port;
	{
		struct in_addr addr;

		if (inet_pton(AF_INET, cfg->endpoint_ip, &addr) != 1)
			die("endpoint address is invalid");
	}
}

static void derive_prefix(struct boot_cfg *cfg)
{
	char ip[48];
	const char *slash;
	char *end = NULL;
	unsigned long bits;
	struct in_addr addr;
	uint32_t host, mask, net;
	char nettext[INET_ADDRSTRLEN];

	slash = strchr(cfg->warp_addr, '/');
	if (!slash)
		die("warp address must include a prefix length");
	if ((size_t)(slash - cfg->warp_addr) >= sizeof(ip))
		die("warp address is too long");
	memcpy(ip, cfg->warp_addr, (size_t)(slash - cfg->warp_addr));
	ip[slash - cfg->warp_addr] = '\0';
	if (slash[1] == '\0')
		die("warp prefix length is invalid");
	errno = 0;
	bits = strtoul(slash + 1, &end, 10);
	if (errno || end == slash + 1 || !end || *end || bits > 32)
		die("warp prefix length is invalid");
	if (inet_pton(AF_INET, ip, &addr) != 1)
		die("warp address is invalid");
	if (inet_pton(AF_INET, cfg->warp_gw, &addr) != 1)
		die("warp gateway is invalid");
	host = ntohl(addr.s_addr);
	mask = bits == 0 ? 0 : 0xffffffffu << (32 - (unsigned)bits);
	net = htonl(host & mask);
	if (!inet_ntop(AF_INET, &net, nettext, sizeof(nettext)))
		die("warp prefix");
	if (snprintf(cfg->prefix, sizeof(cfg->prefix), "%s/%lu", nettext, bits) >=
	    (int)sizeof(cfg->prefix))
		die("warp prefix");
	if (snprintf(cfg->underlay_addr, sizeof(cfg->underlay_addr), "%s/%lu",
		     cfg->warp_gw, bits) >= (int)sizeof(cfg->underlay_addr))
		die("warp prefix");
}

static void copy_field(char *dst, size_t cap, const char *src)
{
	int n;

	n = snprintf(dst, cap, "%s", src);
	if (n < 0 || (size_t)n >= cap)
		die("argument is too long");
}

static void load_conf(struct boot_cfg *cfg, const char *path)
{
	FILE *fp;
	char line[512];

	fp = fopen(path, "r");
	if (!fp)
		die("open %s: %s", path, strerror(errno));
	while (fgets(line, sizeof(line), fp)) {
		char *eq, *key, *value;
		unsigned long port;

		if (strchr(line, '\n') == NULL && !feof(fp))
			die("configuration line is too long");
		if (line[0] == '#' || line[0] == '\n')
			continue;
		eq = strchr(line, '=');
		if (!eq)
			die("configuration line has no '='");
		*eq = '\0';
		key = line;
		value = eq + 1;
		value[strcspn(value, "\r\n")] = '\0';
		if (!strcmp(key, "phys"))
			copy_field(cfg->phys, sizeof(cfg->phys), value);
		else if (!strcmp(key, "endpoint"))
			copy_field(cfg->endpoint, sizeof(cfg->endpoint), value);
		else if (!strcmp(key, "private_key_file"))
			copy_field(cfg->private_key_file, sizeof(cfg->private_key_file), value);
		else if (!strcmp(key, "peer_key_file"))
			copy_field(cfg->peer_key_file, sizeof(cfg->peer_key_file), value);
		else if (!strcmp(key, "listen_port")) {
			if (parse_bounded(value, 65535, &port))
				die("listen_port is invalid");
			cfg->listen_port = (unsigned)port;
		} else if (!strcmp(key, "wg_addr"))
			copy_field(cfg->wg_addr, sizeof(cfg->wg_addr), value);
		else if (!strcmp(key, "tunnel_peer"))
			copy_field(cfg->tunnel_peer, sizeof(cfg->tunnel_peer), value);
		else if (!strcmp(key, "warp_addr"))
			copy_field(cfg->warp_addr, sizeof(cfg->warp_addr), value);
		else if (!strcmp(key, "warp_gw"))
			copy_field(cfg->warp_gw, sizeof(cfg->warp_gw), value);
		else if (!strcmp(key, "origin"))
			copy_field(cfg->origin, sizeof(cfg->origin), value);
		else if (!strcmp(key, "exec"))
			copy_field(cfg->exec_path, sizeof(cfg->exec_path), value);
		else if (!strcmp(key, "root"))
			copy_field(cfg->root, sizeof(cfg->root), value);
		else if (!strcmp(key, "wg_name"))
			copy_field(cfg->wg, sizeof(cfg->wg), value);
		else if (!strcmp(key, "warp_name"))
			copy_field(cfg->warp, sizeof(cfg->warp), value);
		else if (!strcmp(key, "underlay_name"))
			copy_field(cfg->underlay, sizeof(cfg->underlay), value);
		else
			die("unknown configuration key");
	}
	if (ferror(fp))
		die("read configuration: %s", strerror(errno));
	fclose(fp);
}

static void ip_cmd(const char *a, const char *b, const char *c,
		   const char *d, const char *e, const char *f)
{
	char *argv[8];
	int n = 0;

	argv[n++] = "ip";
	if (a)
		argv[n++] = (char *)a;
	if (b)
		argv[n++] = (char *)b;
	if (c)
		argv[n++] = (char *)c;
	if (d)
		argv[n++] = (char *)d;
	if (e)
		argv[n++] = (char *)e;
	if (f)
		argv[n++] = (char *)f;
	argv[n] = NULL;
	if (run_cmd(argv))
		die("network setup failed");
}

static void sysctl_must(const char *path, const char *value)
{
	int rc = write_sysctl(path, value);

	if (rc < 0)
		die("sysctl %s: %s", path, strerror(-rc));
}

static void rp_off(const char *ifname)
{
	char path[128];

	snprintf(path, sizeof(path), "/proc/sys/net/ipv4/conf/%s/rp_filter", ifname);
	sysctl_must(path, "0");
}

static void quiet_phys(const char *ifname)
{
	char path[128];

	snprintf(path, sizeof(path), "/proc/sys/net/ipv6/conf/%s/disable_ipv6", ifname);
	write_sysctl(path, "1");
	snprintf(path, sizeof(path), "/proc/sys/net/ipv6/conf/%s/accept_ra", ifname);
	write_sysctl(path, "0");
}

static void quiet_warp(const char *ifname)
{
	char path[128];

	snprintf(path, sizeof(path), "/proc/sys/net/ipv6/conf/%s/accept_ra", ifname);
	sysctl_must(path, "0");
	snprintf(path, sizeof(path), "/proc/sys/net/ipv6/conf/%s/addr_gen_mode", ifname);
	sysctl_must(path, "1");
}

static void random_mac(char *out, size_t cap)
{
	unsigned char mac[6];

	if (fill_random(mac, sizeof(mac)) < 0)
		die("random mac");
	mac[0] = (unsigned char)((mac[0] & 0xfe) | 0x02);
	if (snprintf(out, cap, "%02x:%02x:%02x:%02x:%02x:%02x",
		     mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]) >= (int)cap)
		die("random mac");
	secret_wipe(mac, sizeof(mac));
}

static long long host_clock;

static void record_clock(void)
{
	struct timespec ts;
	char text[64];
	int n;

	if (clock_gettime(CLOCK_REALTIME, &ts) < 0)
		die("clock_gettime: %s", strerror(errno));
	host_clock = (long long)ts.tv_sec;
	n = snprintf(text, sizeof(text), "%lld\n", host_clock);
	if (n < 0 || (size_t)n >= sizeof(text))
		die("clock stamp");
	if (write_text_file("/run/warp.clock", text) < 0)
		die("clock stamp");
}

static int status_caps_clear(void)
{
	struct {
		uint32_t version;
		int pid;
	} hdr;
	struct {
		uint32_t effective;
		uint32_t permitted;
		uint32_t inheritable;
	} data[2];
	int cap;

	memset(&hdr, 0, sizeof(hdr));
	memset(data, 0, sizeof(data));
	hdr.version = 0x20080522;
	if (syscall(SYS_capget, &hdr, data) < 0)
		return 0;
	if (data[0].effective | data[0].permitted | data[0].inheritable |
	    data[1].effective | data[1].permitted | data[1].inheritable)
		return 0;
	for (cap = 0; cap <= CAP_LAST_CAP; cap++) {
		int bound = prctl(PR_CAPBSET_READ, cap, 0, 0, 0);
		int ambient = prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_IS_SET,
				    cap, 0, 0);

		if (bound != 0 || ambient != 0)
			return 0;
	}
	return 1;
}

static void capset_data(uint32_t low, uint32_t high)
{
	struct {
		uint32_t version;
		int pid;
	} hdr;
	struct {
		uint32_t effective;
		uint32_t permitted;
		uint32_t inheritable;
	} data[2];

	memset(&hdr, 0, sizeof(hdr));
	memset(data, 0, sizeof(data));
	hdr.version = 0x20080522;
	data[0].effective = low;
	data[0].permitted = low;
	data[1].effective = high;
	data[1].permitted = high;
	if (syscall(SYS_capset, &hdr, data) < 0)
		die("capset: %s", strerror(errno));
}

static void lock_after_seal(void)
{
	int bits, rc;

	bits = SECBIT_NOROOT | SECBIT_NOROOT_LOCKED |
	       SECBIT_NO_SETUID_FIXUP | SECBIT_NO_SETUID_FIXUP_LOCKED |
	       SECBIT_KEEP_CAPS_LOCKED | SECBIT_NO_CAP_AMBIENT_RAISE |
	       SECBIT_NO_CAP_AMBIENT_RAISE_LOCKED;
	rc = prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_CLEAR_ALL, 0, 0, 0);
	if (rc < 0 && errno != EPERM)
		die("clear ambient: %s", strerror(errno));
	rc = prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
	if (rc < 0 && errno != EPERM)
		die("no new privs: %s", strerror(errno));
	rc = prctl(PR_SET_SECUREBITS, bits, 0, 0, 0);
	if (rc < 0 && errno != EPERM)
		die("securebits: %s", strerror(errno));
	{
		struct {
			uint32_t version;
			int pid;
		} hdr;
		struct {
			uint32_t effective;
			uint32_t permitted;
			uint32_t inheritable;
		} data[2];

		memset(&hdr, 0, sizeof(hdr));
		memset(data, 0, sizeof(data));
		hdr.version = 0x20080522;
		rc = (int)syscall(SYS_capset, &hdr, data);
		if (rc < 0 && errno != EPERM)
			die("capset: %s", strerror(errno));
	}
	if (!status_caps_clear())
		die("capabilities were not cleared");
}

static void keep_net_caps(void)
{
	const uint32_t keep = (1u << 10) | (1u << 12) | (1u << 13);

	if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_CLEAR_ALL, 0, 0, 0) < 0)
		die("clear ambient: %s", strerror(errno));
	capset_data(keep, 0);
}

static void path_at(char *out, size_t cap, const char *root, const char *rel)
{
	int n;

	if (root[0])
		n = snprintf(out, cap, "%s%s", root, rel);
	else
		n = snprintf(out, cap, "%s", rel);
	if (n < 0 || (size_t)n >= cap)
		die("path is too long");
}

static void ensure_dir(const char *path, mode_t mode)
{
	if (mkdir(path, mode) < 0 && errno != EEXIST)
		die("mkdir %s: %s", path, strerror(errno));
}

static void mount_at(const char *src, const char *target, const char *type,
		     unsigned long flags)
{
	if (mount(src, target, type, flags, NULL) < 0)
		die("mount %s: %s", target, strerror(errno));
}

static void cover(const char *path)
{
	if (access(path, F_OK) != 0)
		return;
	if (mount("tmpfs", path, "tmpfs",
		  MS_NOSUID | MS_NODEV | MS_NOEXEC | MS_RDONLY, "size=64k") < 0)
		die("cover %s: %s", path, strerror(errno));
}

static void mount_session(const struct boot_cfg *cfg)
{
	char path[512];
	static const char *covers[] = {
		"/sys/devices",
		"/sys/firmware",
		"/sys/class/dmi",
		"/sys/kernel/debug",
		"/sys/fs/bpf",
		NULL
	};
	int i;

	if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) < 0)
		die("private mount: %s", strerror(errno));
	if (cfg->root[0]) {
		if (mount(NULL, cfg->root, NULL, MS_REC | MS_PRIVATE, NULL) < 0)
			die("private root: %s", strerror(errno));
	}
	path_at(path, sizeof(path), cfg->root, "/proc");
	mount_at("proc", path, "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC);
	path_at(path, sizeof(path), cfg->root, "/sys");
	mount_at("sysfs", path, "sysfs", MS_NOSUID | MS_NODEV | MS_NOEXEC);
	path_at(path, sizeof(path), cfg->root, "/sys/kernel/security");
	ensure_dir(path, 0755);
	if (mount("securityfs", path, "securityfs",
		  MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) < 0 && errno != EBUSY)
		die("securityfs: %s", strerror(errno));
	for (i = 0; covers[i]; i++) {
		path_at(path, sizeof(path), cfg->root, covers[i]);
		cover(path);
	}
	path_at(path, sizeof(path), cfg->root, "/dev");
	if (mount("devtmpfs", path, "devtmpfs", MS_NOSUID | MS_NOEXEC, NULL) < 0 &&
	    errno != EBUSY)
		mount_at("tmpfs", path, "tmpfs", MS_NOSUID | MS_NOEXEC);
	path_at(path, sizeof(path), cfg->root, "/run");
	ensure_dir(path, 0755);
	mount_at("tmpfs", path, "tmpfs", MS_NOSUID | MS_NODEV | MS_NOEXEC);
	path_at(path, sizeof(path), cfg->root, "/tmp");
	ensure_dir(path, 01777);
	mount_at("tmpfs", path, "tmpfs", MS_NOSUID | MS_NODEV | MS_NOEXEC);
	if (cfg->root[0]) {
		if (chdir(cfg->root) < 0)
			die("chdir root: %s", strerror(errno));
		if (mount(".", "/", NULL, MS_MOVE, NULL) < 0)
			die("move root: %s", strerror(errno));
		if (chroot(".") < 0)
			die("chroot: %s", strerror(errno));
		if (chdir("/") < 0)
			die("chdir: %s", strerror(errno));
	}
}

static void configure_warp_net(const struct boot_cfg *cfg)
{
	char *route[] = {
		"ip", "route", "replace", "default", "via",
		(char *)cfg->warp_gw, "dev", (char *)cfg->warp, NULL
	};

	ip_cmd("link", "set", "lo", "up", NULL, NULL);
	quiet_warp(cfg->warp);
	ip_cmd("link", "set", cfg->warp, "mtu", "1420", NULL);
	ip_cmd("link", "set", cfg->warp, "up", NULL, NULL);
	ip_cmd("addr", "add", cfg->warp_addr, "dev", cfg->warp, NULL);
	if (run_cmd(route))
		die("default route failed");
}

static int fd_kept(int fd, const int *keep, int nkeep)
{
	int i;

	for (i = 0; i < nkeep; i++) {
		if (keep[i] == fd)
			return 1;
	}
	return 0;
}

static int close_span(unsigned int first, unsigned int last)
{
	if (first > last)
		return 0;
	if (syscall(SYS_close_range, first, last, 0) == 0)
		return 0;
	return -errno;
}

static void close_except_walk(const int *keep, int nkeep)
{
	for (;;) {
		DIR *dir;
		struct dirent *de;
		int dirfd_no, n = 0, i;
		int list[256];

		dir = opendir("/proc/self/fd");
		if (!dir)
			die("open /proc/self/fd: %s", strerror(errno));
		dirfd_no = dirfd(dir);
		while ((de = readdir(dir)) != NULL && n < 256) {
			char *end = NULL;
			long value;

			if (de->d_name[0] < '0' || de->d_name[0] > '9')
				continue;
			errno = 0;
			value = strtol(de->d_name, &end, 10);
			if (errno || end == de->d_name || !end || *end ||
			    value < 0 || value > INT_MAX)
				continue;
			if ((int)value == dirfd_no ||
			    fd_kept((int)value, keep, nkeep))
				continue;
			list[n++] = (int)value;
		}
		closedir(dir);
		if (n == 0)
			return;
		for (i = 0; i < n; i++) {
			if (close(list[i]) < 0 && errno != EBADF)
				die("close %d: %s", list[i], strerror(errno));
		}
	}
}

static void close_except(const int *keep, int nkeep)
{
	int sorted[16];
	int n = 0, i, j;
	unsigned int next = 0;
	int range_ok = 1;

	if (nkeep > (int)(sizeof(sorted) / sizeof(sorted[0])))
		die("too many descriptors to keep");
	for (i = 0; i < nkeep; i++) {
		if (keep[i] >= 0)
			sorted[n++] = keep[i];
	}
	for (i = 1; i < n; i++) {
		int value = sorted[i];

		j = i;
		while (j > 0 && sorted[j - 1] > value) {
			sorted[j] = sorted[j - 1];
			j--;
		}
		sorted[j] = value;
	}
	for (i = 0; i < n && range_ok; i++) {
		unsigned int fd;

		if (i > 0 && sorted[i] == sorted[i - 1])
			continue;
		fd = (unsigned int)sorted[i];
		if (fd > next && close_span(next, fd - 1) < 0)
			range_ok = 0;
		if (fd == UINT_MAX)
			next = fd;
		else
			next = fd + 1;
	}
	if (range_ok && close_span(next, ~0U) < 0)
		range_ok = 0;
	if (!range_ok)
		close_except_walk(keep, nkeep);
}

static void note_death(pid_t parent)
{
	if (prctl(PR_SET_PDEATHSIG, SIGKILL) < 0)
		die("parent death signal: %s", strerror(errno));
	if (parent > 0 && getppid() != parent)
		_exit(1);
}

static void exec_session(const struct boot_cfg *cfg)
{
	char *argv[18];
	char clock[32];
	int i, n, rc;
	int keep[3] = {0, 1, 2};

	close_except(keep, 3);
	rc = seal_command("seal");
	if (rc < 0)
		die("local seal: %s", strerror(-rc));
	lock_after_seal();
	n = snprintf(clock, sizeof(clock), "%lld", host_clock);
	if (n < 0 || (size_t)n >= sizeof(clock))
		die("clock stamp");
	if (setenv("WARP_HOST_CLOCK", clock, 1) < 0)
		die("clock env: %s", strerror(errno));
	unsetenv("WARP_INIT_NET_FD");
	unsetenv("WARP_SESSION_NET_FD");
	argv[0] = (char *)cfg->exec_path;
	for (i = 0; i < cfg->exec_argc; i++)
		argv[i + 1] = cfg->exec_argv[i];
	argv[cfg->exec_argc + 1] = NULL;
	execv(cfg->exec_path, argv);
	fprintf(stderr, "warpctl: exec %s: %s\n", cfg->exec_path, strerror(errno));
	_exit(127);
}

static void session_pid1(const struct boot_cfg *cfg, int rx, int tx)
{
	char line[16];

	note_death(0);
	mount_session(cfg);
	if (write_full(tx, "M\n", 2) < 0)
		die("session pipe");
	if (read_line_fd(rx, line, sizeof(line), 30000) < 0)
		die("seal handshake timed out");
	if (line[0] != 'L')
		die("seal handshake rejected");
	close(rx);
	close(tx);
	exec_session(cfg);
	_exit(127);
}

static void session_child(const struct boot_cfg *cfg, int rx, int tx,
			   pid_t parent)
{
	char line[16];
	pid_t pid;
	int status;
	int rc;
	int keep[3] = {0, 1, 2};

	note_death(parent);
	if (unshare(CLONE_NEWNET) < 0)
		die("unshare net: %s", strerror(errno));
	if (write_full(tx, "N\n", 2) < 0)
		die("session pipe");
	if (read_line_fd(rx, line, sizeof(line), 20000) < 0 || line[0] != 'C')
		die("underlay move was not confirmed");
	if (unshare(CLONE_NEWNS | CLONE_NEWIPC | CLONE_NEWUTS) < 0)
		die("unshare mount: %s", strerror(errno));
	if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) < 0)
		die("private mount: %s", strerror(errno));
	if (mount("proc", "/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) < 0)
		die("mount proc: %s", strerror(errno));
	configure_warp_net(cfg);
	if (unshare(CLONE_NEWPID) < 0)
		die("unshare pid: %s", strerror(errno));
	/* The child overmounts /proc with its own pid namespace. Seal
	 * while this /proc still names the supervisor.
	 */
	linux_rg_seal_warn("warpctl");
	{
		char flags[512];

		/*
		 * The session seal denies the underlay ptrace, which hides
		 * this smaps. Record the line first.
		 */
		if (linux_rg_smaps_copy_sealed(flags, sizeof(flags)))
			fprintf(stderr, "%s", flags);
		else
			fprintf(stderr, "warpctl: smaps open\n");
		fflush(stderr);
	}
	pid = fork();
	if (pid < 0)
		die("fork pid namespace: %s", strerror(errno));
	if (pid == 0)
		session_pid1(cfg, rx, tx);
	close(rx);
	close(tx);
	close_except(keep, 3);
	rc = seal_command("seal");
	if (rc < 0)
		die("supervisor seal: %s", strerror(-rc));
	lock_after_seal();
	/* The supervisor stays until the session pid 1 exits. */
	for (;;) {
		if (waitpid(pid, &status, 0) < 0) {
			if (errno == EINTR)
				continue;
			_exit(1);
		}
		break;
	}
	_exit(WIFEXITED(status) ? WEXITSTATUS(status) : 1);
}

static char *portal_binary(void)
{
	static char path[512];
	char exe[256];
	ssize_t n;
	char *slash;

	n = readlink("/proc/self/exe", exe, sizeof(exe));
	if (n > 0 && n < (ssize_t)sizeof(exe)) {
		int wrote;

		exe[n] = '\0';
		slash = strrchr(exe, '/');
		if (slash) {
			*slash = '\0';
			wrote = snprintf(path, sizeof(path), "%s/warp-portal", exe);
			if (wrote > 0 && (size_t)wrote < sizeof(path) &&
			    access(path, X_OK) == 0)
				return path;
		}
	}
	return "warp-portal";
}

static void start_portal(const char *origin, pid_t *pid, int *go_fd, int *st_fd)
{
	int go[2], st[2];
	pid_t child;
	char go_text[16], st_text[16];
	char *argv[8];

	if (pipe2(go, O_CLOEXEC) < 0 || pipe2(st, O_CLOEXEC) < 0)
		die("pipe: %s", strerror(errno));
	{
		pid_t parent = getpid();

		child = fork();
		if (child < 0)
			die("fork portal: %s", strerror(errno));
		if (child == 0) {
		int in = go[0];
		int out = st[1];
		int keep[5] = {0, 1, 2, 3, 4};

		note_death(parent);
		close(go[1]);
		close(st[0]);
		if (in == 3 || in == 4) {
			int parked = fcntl(in, F_DUPFD_CLOEXEC, 5);

			if (parked < 0)
				_exit(127);
			close(in);
			in = parked;
		}
		if (out == 3 || out == 4 || out == in) {
			int parked = fcntl(out, F_DUPFD_CLOEXEC, 5);

			if (parked < 0)
				_exit(127);
			if (out != in)
				close(out);
			out = parked;
		}
		if (dup2(in, 3) < 0 || dup2(out, 4) < 0)
			_exit(127);
		if (in != 3 && in != 4)
			close(in);
		if (out != 3 && out != 4)
			close(out);
		if (fcntl(3, F_SETFD, 0) < 0 || fcntl(4, F_SETFD, 0) < 0)
			_exit(127);
		close_except(keep, 5);
		argv[0] = portal_binary();
		argv[1] = "--origin";
		argv[2] = (char *)origin;
		argv[3] = "--go-fd";
		argv[4] = go_text;
		argv[5] = "--status-fd";
		argv[6] = st_text;
		if (snprintf(go_text, sizeof(go_text), "3") >= (int)sizeof(go_text) ||
		    snprintf(st_text, sizeof(st_text), "4") >= (int)sizeof(st_text))
			_exit(127);
		argv[7] = NULL;
		execv(argv[0], argv);
		execvp("warp-portal", argv);
		fprintf(stderr, "warpctl: exec warp-portal: %s\n", strerror(errno));
		_exit(127);
	}
	close(go[0]);
	close(st[1]);
	*pid = child;
	watch_child(child);
	*go_fd = go[1];
	*st_fd = st[0];
	}
}

static int ephemeral_key(const char *path)
{
	struct statfs st;
	unsigned int type;

	if (statfs(path, &st) < 0)
		return 0;
	type = (unsigned int)st.f_type;
	return type == 0x01021994u || type == 0x858458f6u;
}

static int cmd_boot(struct boot_cfg *cfg)
{
	struct secret_buf priv, peer;
	char mac[32];
	char pidtext[32];
	int udp, go_fd, st_fd, rx[2], tx[2];
	int rc;
	pid_t child, portal = -1;
	char line[16];
	char portal_line[16];
	char seal_cmd[4];
	int rc_seal;

	if (!valid_name(cfg->phys) || !valid_name(cfg->wg) ||
	    !valid_name(cfg->underlay) || !valid_name(cfg->warp))
		die("interface name is invalid");
	if (!valid_origin(cfg->origin))
		die("origin is invalid");
	if (!cfg->exec_path[0])
		die("missing exec path");
	if (cfg->listen_port == 0 || cfg->listen_port > 65535)
		die("listen port is invalid");
	split_endpoint(cfg);
	derive_prefix(cfg);
	memset(&priv, 0, sizeof(priv));
	memset(&peer, 0, sizeof(peer));
	priv.fd = -1;
	peer.fd = -1;
	if (secret_buf_create(&priv, 32) < 0 || secret_buf_create(&peer, 32) < 0) {
		secret_buf_free(&priv);
		secret_buf_free(&peer);
		die("secret memory");
	}
	if (read_key_file(cfg->private_key_file, priv.p) < 0) {
		secret_buf_free(&priv);
		secret_buf_free(&peer);
		die("private key file");
	}
	if (read_key_file(cfg->peer_key_file, peer.p) < 0) {
		secret_buf_free(&priv);
		secret_buf_free(&peer);
		die("peer key file");
	}
	mkdir("/run", 0755);
	record_clock();
	ip_cmd("link", "add", cfg->wg, "type", "wireguard", NULL);
	rc = wg_set_device(cfg->wg, priv.p, cfg->listen_port, peer.p,
			   cfg->endpoint, cfg->tunnel_peer);
	secret_buf_free(&priv);
	secret_buf_free(&peer);
	if (rc < 0)
		die("wireguard setup: %s", strerror(-rc));
	if (ephemeral_key(cfg->private_key_file) &&
	    unlink(cfg->private_key_file) < 0 && errno != ENOENT)
		die("unlink private key: %s", strerror(errno));
	ip_cmd("addr", "add", cfg->wg_addr, "dev", cfg->wg, NULL);
	ip_cmd("link", "set", cfg->wg, "mtu", "1420", NULL);
	ip_cmd("link", "set", cfg->wg, "up", NULL, NULL);
	ip_cmd("route", "replace", cfg->tunnel_peer, "dev", cfg->wg, NULL);
	random_mac(mac, sizeof(mac));
	{
		char *argv[] = {
			"ip", "link", "add", cfg->warp, "type", "veth",
			"peer", "name", cfg->underlay, NULL
		};

		if (run_cmd(argv))
			die("veth setup failed");
	}
	ip_cmd("link", "set", cfg->warp, "mtu", "1420", NULL);
	ip_cmd("link", "set", cfg->warp, "address", mac, NULL);
	ip_cmd("link", "set", cfg->underlay, "mtu", "1420", NULL);
	ip_cmd("addr", "add", cfg->underlay_addr, "dev", cfg->underlay, NULL);
	ip_cmd("link", "set", cfg->underlay, "up", NULL, NULL);
	sysctl_must("/proc/sys/net/ipv4/ip_forward", "1");
	sysctl_must("/proc/sys/net/ipv4/conf/all/rp_filter", "0");
	sysctl_must("/proc/sys/net/ipv4/conf/default/rp_filter", "0");
	rp_off(cfg->phys);
	rp_off(cfg->wg);
	rp_off(cfg->underlay);
	quiet_phys(cfg->phys);
	udp = hold_underlay_socket(cfg->phys, cfg->endpoint_ip, cfg->endpoint_port);
	if (udp < 0)
		die("underlay socket: %s", strerror(-udp));
	if (udp != 250) {
		if (dup2(udp, 250) < 0)
			die("dup underlay socket: %s", strerror(errno));
		close(udp);
		udp = 250;
	}
	if (fcntl(udp, F_SETFD, FD_CLOEXEC) < 0)
		die("underlay socket cloexec: %s", strerror(errno));
	rc = underlay_setup(cfg->phys, cfg->endpoint_ip, cfg->endpoint_port,
			    cfg->listen_port, udp);
	if (rc < 0)
		die("underlay: %s", strerror(-rc));
	start_portal(cfg->origin, &portal, &go_fd, &st_fd);
	if (read_line_fd(st_fd, portal_line, sizeof(portal_line), 10000) < 0 ||
	    portal_line[0] != 'R')
		die("portal did not take the underlay role");
	if (pipe2(rx, O_CLOEXEC) < 0 || pipe2(tx, O_CLOEXEC) < 0)
		die("pipe: %s", strerror(errno));
	{
		pid_t parent = getpid();

		child = fork();
		if (child < 0)
			die("fork session: %s", strerror(errno));
		if (child == 0) {
			close(udp);
			close(go_fd);
			close(st_fd);
			close(rx[1]);
			close(tx[0]);
			session_child(cfg, rx[0], tx[1], parent);
		}
	}
	watch_child(child);
	close(rx[0]);
	close(tx[1]);
	if (read_line_fd(tx[0], line, sizeof(line), 10000) < 0 || line[0] != 'N')
		die("session net namespace was not created");
	if (snprintf(pidtext, sizeof(pidtext), "%d", (int)child) >= (int)sizeof(pidtext))
		die("session pid");
	ip_cmd("link", "set", cfg->warp, "netns", pidtext, NULL);
	if (write_full(rx[1], "C\n", 2) < 0)
		die("session pipe");
	if (read_line_fd(tx[0], line, sizeof(line), 20000) < 0 || line[0] != 'M')
		die("session mounts were not reported");
	rc_seal = seal_command("underlay");
	if (rc_seal < 0)
		die("underlay role: %s", strerror(-rc_seal));
	rc_seal = seal_command("global_seal");
	if (rc_seal < 0)
		die("global seal: %s", strerror(-rc_seal));
	keep_net_caps();
	if (snprintf(seal_cmd, sizeof(seal_cmd), "L\n") >= (int)sizeof(seal_cmd))
		die("seal handshake");
	if (write_full(go_fd, "go\n", 3) < 0)
		die("portal go");
	if (read_line_fd(st_fd, line, sizeof(line), 5000) < 0 || line[0] != 'P')
		die("portal publish failed");
	if (write_full(rx[1], seal_cmd, 2) < 0)
		die("session pipe");
	{
		int status = 1;

		for (;;) {
			if (waitpid(child, &status, 0) < 0) {
				if (errno == EINTR)
					continue;
				die("wait session: %s", strerror(errno));
			}
			break;
		}
		kill(portal, SIGTERM);
		while (waitpid(portal, NULL, 0) < 0 && errno == EINTR)
			continue;
		close(udp);
		if (WIFEXITED(status))
			return WEXITSTATUS(status);
		return 1;
	}
}

static int cmd_keygen(int argc, char **argv)
{
	unsigned char pub[32];
	const char *priv_path = NULL, *pub_path = NULL;
	int selftest = 0;
	int i;

	for (i = 0; i < argc; i++) {
		if (!strcmp(argv[i], "--selftest"))
			selftest = 1;
		else if (!strcmp(argv[i], "--private") && i + 1 < argc)
			priv_path = argv[++i];
		else if (!strcmp(argv[i], "--public") && i + 1 < argc)
			pub_path = argv[++i];
		else
			die("unknown keygen option");
	}
	if (selftest) {
		if (x25519_selftest())
			die("x25519 selftest failed");
		puts("x25519 selftest ok");
		if (secret_buf_selftest())
			die("memfd_secret selftest failed");
		if (!priv_path && !pub_path)
			return 0;
	}
	{
		struct secret_buf key;

		memset(&key, 0, sizeof(key));
		key.fd = -1;
		if (secret_buf_create(&key, 32) < 0)
			die("secret memory");
		if (fill_random(key.p, 32) < 0) {
			secret_buf_free(&key);
			die("random key");
		}
		key_clamp(key.p);
		if (x25519_base(pub, key.p)) {
			secret_buf_free(&key);
			die("x25519 failed");
		}
		if (priv_path && write_hex_file(priv_path, key.p, 32) < 0) {
			secret_buf_free(&key);
			die("write private key");
		}
		if (pub_path && write_hex_file(pub_path, pub, 32) < 0) {
			secret_buf_free(&key);
			die("write public key");
		}
		secret_buf_free(&key);
	}
	if (!priv_path && !pub_path) {
		char text[65];

		hex_format(pub, 32, text);
		puts(text);
	}
	return 0;
}

static int cmd_wg_set(int argc, char **argv)
{
	const char *ifname = NULL, *priv_path = NULL, *peer_path = NULL;
	const char *endpoint = NULL, *allowed = NULL;
	unsigned port = 0;
	struct secret_buf priv, peer;
	int i, rc;

	for (i = 0; i < argc; i++) {
		if (!strcmp(argv[i], "--ifname") && i + 1 < argc)
			ifname = argv[++i];
		else if (!strcmp(argv[i], "--private-key-file") && i + 1 < argc)
			priv_path = argv[++i];
		else if (!strcmp(argv[i], "--peer-key-file") && i + 1 < argc)
			peer_path = argv[++i];
		else if (!strcmp(argv[i], "--listen-port") && i + 1 < argc) {
			unsigned long parsed;

			if (parse_bounded(argv[++i], 65535, &parsed) || parsed == 0)
				die("listen port is invalid");
			port = (unsigned)parsed;
		}
		else if (!strcmp(argv[i], "--endpoint") && i + 1 < argc)
			endpoint = argv[++i];
		else if (!strcmp(argv[i], "--allowed") && i + 1 < argc)
			allowed = argv[++i];
		else
			die("unknown wg-set option");
	}
	if (!ifname || !priv_path || !peer_path || !port || !endpoint || !allowed)
		die("wg-set is missing an argument");
	memset(&priv, 0, sizeof(priv));
	memset(&peer, 0, sizeof(peer));
	priv.fd = -1;
	peer.fd = -1;
	if (secret_buf_create(&priv, 32) < 0 || secret_buf_create(&peer, 32) < 0) {
		secret_buf_free(&priv);
		secret_buf_free(&peer);
		die("secret memory");
	}
	if (read_key_file(priv_path, priv.p) < 0 || read_key_file(peer_path, peer.p) < 0) {
		secret_buf_free(&priv);
		secret_buf_free(&peer);
		die("key file");
	}
	rc = wg_set_device(ifname, priv.p, port, peer.p, endpoint, allowed);
	secret_buf_free(&priv);
	secret_buf_free(&peer);
	if (rc < 0)
		die("wg-set: %s", strerror(-rc));
	return 0;
}

static int cmd_wg_public(int argc, char **argv)
{
	const char *ifname = NULL;
	unsigned char pub[32];
	char text[65];
	int rc;

	if (argc == 2 && !strcmp(argv[0], "--ifname"))
		ifname = argv[1];
	else
		die("usage: warpctl wg-public --ifname IFACE");
	rc = wg_public_key(ifname, pub);
	if (rc < 0)
		die("wg-public: %s", strerror(-rc));
	hex_format(pub, 32, text);
	puts(text);
	return 0;
}

static int read_secret_line(int fd, char *buf, size_t cap)
{
	size_t n = 0;

	if (cap < 2)
		return -EINVAL;
	for (;;) {
		char c;
		ssize_t r = read(fd, &c, 1);

		if (r < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		if (r == 0 || c == '\n')
			break;
		if ((unsigned char)c <= 32 || (unsigned char)c >= 127)
			return -EINVAL;
		if (n + 1 >= cap)
			return -E2BIG;
		buf[n++] = c;
	}
	if (n == 0)
		return -EINVAL;
	buf[n] = '\0';
	return 0;
}

static int submit_ready(int argc, char **argv)
{
	const char *name = NULL;
	int value_fd = -1;
	int use_stdin = 0;
	int j;

	for (j = 1; j < argc; j++) {
		if (!strcmp(argv[j], "--name") && j + 1 < argc)
			name = argv[++j];
		else if (!strcmp(argv[j], "--stdin"))
			use_stdin = 1;
		else if (!strcmp(argv[j], "--value-fd") && j + 1 < argc) {
			unsigned long parsed;

			if (parse_bounded(argv[++j], INT_MAX, &parsed))
				return 0;
			value_fd = (int)parsed;
		} else {
			return 0;
		}
	}
	if (!name || !valid_name(name) || use_stdin == (value_fd >= 0))
		return 0;
	return 1;
}

static int open_portal(uint32_t *family)
{
	int fd, rc;

	fd = genl_open();
	if (fd < 0)
		die("netlink: %s", strerror(-fd));
	rc = portal_family(fd, family);
	if (rc < 0)
		die("warp family: %s", strerror(-rc));
	return fd;
}

static int cmd_portal(int argc, char **argv)
{
	uint32_t family;
	int fd, rc;

	if (argc < 1)
		die("usage: warpctl portal get|submit|status");
	if (strcmp(argv[0], "get") != 0 && strcmp(argv[0], "status") != 0 &&
	    strcmp(argv[0], "submit") != 0)
		die("unknown portal command");
	if (!strcmp(argv[0], "submit") && !submit_ready(argc, argv))
		die("usage: warpctl portal submit --name NAME (--stdin | --value-fd N)");
	fd = open_portal(&family);
	if (!strcmp(argv[0], "get")) {
		char out[2048];

		rc = portal_get(fd, family, out, sizeof(out));
		if (rc < 0)
			die("portal get: %s", strerror(-rc));
		fputs(out, stdout);
	} else if (!strcmp(argv[0], "submit")) {
		const char *name = NULL;
		int value_fd = -1;
		int use_stdin = 0;
		char value[WARP_PORTAL_SUBMIT_MAX];
		int j;

		memset(value, 0, sizeof(value));
		for (j = 1; j < argc; j++) {
			if (!strcmp(argv[j], "--name") && j + 1 < argc)
				name = argv[++j];
			else if (!strcmp(argv[j], "--stdin"))
				use_stdin = 1;
			else if (!strcmp(argv[j], "--value-fd") && j + 1 < argc) {
				unsigned long parsed;

				if (parse_bounded(argv[++j], INT_MAX, &parsed))
					die("value fd is invalid");
				value_fd = (int)parsed;
			} else {
				die("usage: warpctl portal submit --name NAME (--stdin | --value-fd N)");
			}
		}
		if (!name || !valid_name(name) || use_stdin == (value_fd >= 0))
			die("usage: warpctl portal submit --name NAME (--stdin | --value-fd N)");
		if (read_secret_line(use_stdin ? 0 : value_fd, value, sizeof(value)) < 0) {
			secret_wipe(value, sizeof(value));
			die("submit value");
		}
		rc = portal_submit(fd, family, name, value);
		secret_wipe(value, sizeof(value));
		if (rc < 0)
			die("portal submit: %s", strerror(-rc));
		puts("submit ok");
	} else if (!strcmp(argv[0], "status")) {
		unsigned associated = 0, tunnel = 0;

		rc = portal_status(fd, family, &associated, &tunnel);
		if (rc < 0)
			die("portal status: %s", strerror(-rc));
		printf("associated %u\ntunnel %u\n", associated, tunnel);
	} else {
		die("unknown portal command");
	}
	close(fd);
	return 0;
}

static int cmd_session(int argc, char **argv)
{
	int i, fd, status;
	pid_t pid;
	ssize_t n;

	for (i = 0; i < argc; i++) {
		if (strcmp(argv[i], "--") != 0)
			continue;
		if (i + 1 >= argc)
			die("usage: warpctl session -- CMD [ARGS]");
		pid = fork();
		if (pid < 0)
			die("fork: %s", strerror(errno));
		if (pid == 0) {
			for (fd = 3; fd < 1024; fd++)
				close(fd);
			fd = open("/sys/kernel/security/warp/seal", O_WRONLY);
			if (fd < 0)
				die("open seal: %s", strerror(errno));
			n = write(fd, "session_seal\n", 13);
			if (n != 13)
				die("session_seal: %s", strerror(errno));
			close(fd);
			execvp(argv[i + 1], &argv[i + 1]);
			die("exec %s: %s", argv[i + 1], strerror(errno));
		}
		if (waitpid(pid, &status, 0) < 0)
			die("wait: %s", strerror(errno));
		if (WIFEXITED(status))
			return WEXITSTATUS(status);
		return 1;
	}
	die("usage: warpctl session -- CMD [ARGS]");
	return 2;
}

static void usage(void)
{
	fprintf(stderr,
		"usage: warpctl keygen [--selftest] [--private FILE --public FILE]\n"
		"       warpctl wg-set --ifname IFACE --private-key-file FILE\n"
		"              --peer-key-file FILE --listen-port PORT\n"
		"              --endpoint IP:PORT --allowed CIDR\n"
		"       warpctl wg-public --ifname IFACE\n"
		"       warpctl boot --conf FILE --exec PATH [--root PATH] [-- ARGS]\n"
		"       warpctl session -- CMD [ARGS]\n"
		"       warpctl portal get|submit --name NAME (--stdin|--value-fd N)|status\n");
	exit(2);
}

int main(int argc, char **argv)
{
	struct boot_cfg cfg;
	const char *conf = NULL;
	int i;

	warp_prog = "warpctl";
	if (argc < 2)
		usage();
	if (!strcmp(argv[1], "keygen"))
		return cmd_keygen(argc - 2, argv + 2);
	if (!strcmp(argv[1], "wg-set"))
		return cmd_wg_set(argc - 2, argv + 2);
	if (!strcmp(argv[1], "wg-public"))
		return cmd_wg_public(argc - 2, argv + 2);
	if (!strcmp(argv[1], "portal"))
		return cmd_portal(argc - 2, argv + 2);
	if (!strcmp(argv[1], "session"))
		return cmd_session(argc - 2, argv + 2);
	if (strcmp(argv[1], "boot") != 0)
		usage();

	memset(&cfg, 0, sizeof(cfg));
	cfg.listen_port = 51820;
	for (i = 2; i < argc; i++) {
		if (!strcmp(argv[i], "--"))
			break;
		if (!strcmp(argv[i], "--conf") && i + 1 < argc)
			conf = argv[++i];
	}
	if (conf)
		load_conf(&cfg, conf);
	for (i = 2; i < argc; i++) {
		unsigned long port;

		if (!strcmp(argv[i], "--")) {
			i++;
			break;
		}
		if (!strcmp(argv[i], "--conf") && i + 1 < argc) {
			i++;
			continue;
		}
		if (!strcmp(argv[i], "--phys") && i + 1 < argc)
			copy_field(cfg.phys, sizeof(cfg.phys), argv[++i]);
		else if (!strcmp(argv[i], "--endpoint") && i + 1 < argc)
			copy_field(cfg.endpoint, sizeof(cfg.endpoint), argv[++i]);
		else if (!strcmp(argv[i], "--private-key-file") && i + 1 < argc)
			copy_field(cfg.private_key_file, sizeof(cfg.private_key_file), argv[++i]);
		else if (!strcmp(argv[i], "--peer-key-file") && i + 1 < argc)
			copy_field(cfg.peer_key_file, sizeof(cfg.peer_key_file), argv[++i]);
		else if (!strcmp(argv[i], "--listen-port") && i + 1 < argc) {
			if (parse_bounded(argv[++i], 65535, &port) || port == 0)
				die("listen port is invalid");
			cfg.listen_port = (unsigned)port;
		} else if (!strcmp(argv[i], "--wg-addr") && i + 1 < argc)
			copy_field(cfg.wg_addr, sizeof(cfg.wg_addr), argv[++i]);
		else if (!strcmp(argv[i], "--tunnel-peer") && i + 1 < argc)
			copy_field(cfg.tunnel_peer, sizeof(cfg.tunnel_peer), argv[++i]);
		else if (!strcmp(argv[i], "--warp-addr") && i + 1 < argc)
			copy_field(cfg.warp_addr, sizeof(cfg.warp_addr), argv[++i]);
		else if (!strcmp(argv[i], "--warp-gw") && i + 1 < argc)
			copy_field(cfg.warp_gw, sizeof(cfg.warp_gw), argv[++i]);
		else if (!strcmp(argv[i], "--origin") && i + 1 < argc)
			copy_field(cfg.origin, sizeof(cfg.origin), argv[++i]);
		else if (!strcmp(argv[i], "--exec") && i + 1 < argc)
			copy_field(cfg.exec_path, sizeof(cfg.exec_path), argv[++i]);
		else if (!strcmp(argv[i], "--root") && i + 1 < argc)
			copy_field(cfg.root, sizeof(cfg.root), argv[++i]);
		else if (!strcmp(argv[i], "--wg-name") && i + 1 < argc)
			copy_field(cfg.wg, sizeof(cfg.wg), argv[++i]);
		else if (!strcmp(argv[i], "--warp-name") && i + 1 < argc)
			copy_field(cfg.warp, sizeof(cfg.warp), argv[++i]);
		else if (!strcmp(argv[i], "--underlay-name") && i + 1 < argc)
			copy_field(cfg.underlay, sizeof(cfg.underlay), argv[++i]);
		else
			usage();
	}
	while (i < argc) {
		if (cfg.exec_argc >= 15)
			die("too many exec arguments");
		cfg.exec_argv[cfg.exec_argc++] = argv[i++];
	}
	set_default(cfg.wg, sizeof(cfg.wg), "wg0");
	set_default(cfg.underlay, sizeof(cfg.underlay), "wu");
	set_default(cfg.warp, sizeof(cfg.warp), "w0");
	set_default(cfg.exec_path, sizeof(cfg.exec_path), "/bin/sh");
	if (!cfg.phys[0] || !cfg.endpoint[0] || !cfg.private_key_file[0] ||
	    !cfg.peer_key_file[0] || !cfg.wg_addr[0] || !cfg.tunnel_peer[0] ||
	    !cfg.warp_addr[0] || !cfg.warp_gw[0] || !cfg.origin[0])
		die("boot is missing an argument");
	return cmd_boot(&cfg);
}
