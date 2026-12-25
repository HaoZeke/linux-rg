#include "warp.h"

#include "../include/warp_uapi.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/securebits.h>
#include <net/if.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef PR_CAP_AMBIENT
#define PR_CAP_AMBIENT 47
#endif
#ifndef PR_CAP_AMBIENT_CLEAR_ALL
#define PR_CAP_AMBIENT_CLEAR_ALL 4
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
	if (dst[0] == '\0')
		snprintf(dst, cap, "%s", value);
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
	size_t i, n;

	n = strlen(origin);
	if (n == 0 || n >= WARP_PORTAL_ORIGIN_MAX)
		return 0;
	for (i = 0; i < n; i++) {
		unsigned char c = (unsigned char)origin[i];

		if (c <= 32 || c >= 127)
			return 0;
	}
	return 1;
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
	port = strtoul(colon + 1, &end, 10);
	if (!end || *end || port == 0 || port > 65535)
		die("endpoint port is invalid");
	cfg->endpoint_port = (unsigned)port;
	if (inet_addr(cfg->endpoint_ip) == INADDR_NONE &&
	    strcmp(cfg->endpoint_ip, "255.255.255.255") != 0)
		die("endpoint address is invalid");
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
	bits = strtoul(slash + 1, &end, 10);
	if (!end || *end || bits > 32)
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
	snprintf(cfg->prefix, sizeof(cfg->prefix), "%s/%lu", nettext, bits);
	snprintf(cfg->underlay_addr, sizeof(cfg->underlay_addr), "%s/%lu",
		 cfg->warp_gw, bits);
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
			snprintf(cfg->phys, sizeof(cfg->phys), "%s", value);
		else if (!strcmp(key, "endpoint"))
			snprintf(cfg->endpoint, sizeof(cfg->endpoint), "%s", value);
		else if (!strcmp(key, "private_key_file"))
			snprintf(cfg->private_key_file, sizeof(cfg->private_key_file), "%s", value);
		else if (!strcmp(key, "peer_key_file"))
			snprintf(cfg->peer_key_file, sizeof(cfg->peer_key_file), "%s", value);
		else if (!strcmp(key, "listen_port"))
			cfg->listen_port = (unsigned)atoi(value);
		else if (!strcmp(key, "wg_addr"))
			snprintf(cfg->wg_addr, sizeof(cfg->wg_addr), "%s", value);
		else if (!strcmp(key, "tunnel_peer"))
			snprintf(cfg->tunnel_peer, sizeof(cfg->tunnel_peer), "%s", value);
		else if (!strcmp(key, "warp_addr"))
			snprintf(cfg->warp_addr, sizeof(cfg->warp_addr), "%s", value);
		else if (!strcmp(key, "warp_gw"))
			snprintf(cfg->warp_gw, sizeof(cfg->warp_gw), "%s", value);
		else if (!strcmp(key, "origin"))
			snprintf(cfg->origin, sizeof(cfg->origin), "%s", value);
		else if (!strcmp(key, "exec"))
			snprintf(cfg->exec_path, sizeof(cfg->exec_path), "%s", value);
		else if (!strcmp(key, "root"))
			snprintf(cfg->root, sizeof(cfg->root), "%s", value);
		else if (!strcmp(key, "wg_name"))
			snprintf(cfg->wg, sizeof(cfg->wg), "%s", value);
		else if (!strcmp(key, "warp_name"))
			snprintf(cfg->warp, sizeof(cfg->warp), "%s", value);
		else if (!strcmp(key, "underlay_name"))
			snprintf(cfg->underlay, sizeof(cfg->underlay), "%s", value);
		else
			die("unknown configuration key");
	}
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
	int fd;
	ssize_t n;

	fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		die("urandom: %s", strerror(errno));
	n = read(fd, mac, sizeof(mac));
	close(fd);
	if (n != (ssize_t)sizeof(mac))
		die("urandom short read");
	mac[0] = (unsigned char)((mac[0] & 0xfe) | 0x02);
	snprintf(out, cap, "%02x:%02x:%02x:%02x:%02x:%02x",
		 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

static void record_clock(void)
{
	struct timespec ts;
	char text[64];

	if (clock_gettime(CLOCK_REALTIME, &ts) < 0)
		die("clock_gettime: %s", strerror(errno));
	snprintf(text, sizeof(text), "%lld\n", (long long)ts.tv_sec);
	if (write_text_file("/run/warp.clock", text) < 0)
		die("clock stamp");
}

static void lock_creds(void)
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
	int bits;

	bits = SECBIT_NOROOT | SECBIT_NOROOT_LOCKED |
	       SECBIT_NO_SETUID_FIXUP | SECBIT_NO_SETUID_FIXUP_LOCKED |
	       SECBIT_KEEP_CAPS_LOCKED | SECBIT_NO_CAP_AMBIENT_RAISE |
	       SECBIT_NO_CAP_AMBIENT_RAISE_LOCKED;
	prctl(PR_SET_SECUREBITS, bits, 0, 0, 0);
	prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_CLEAR_ALL, 0, 0, 0);
	prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
	memset(&hdr, 0, sizeof(hdr));
	memset(data, 0, sizeof(data));
	hdr.version = 0x20080522;
	syscall(SYS_capset, &hdr, data);
}

static void path_at(char *out, size_t cap, const char *root, const char *rel)
{
	if (root[0])
		snprintf(out, cap, "%s%s", root, rel);
	else
		snprintf(out, cap, "%s", rel);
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
	if (mount("tmpfs", path, "tmpfs", MS_NOSUID | MS_NODEV | MS_NOEXEC, "size=64k") < 0)
		die("cover %s: %s", path, strerror(errno));
}

static void make_node(const char *path, unsigned major, unsigned minor)
{
	dev_t dev = makedev(major, minor);
	struct stat st;

	if (stat(path, &st) == 0)
		return;
	if (mknod(path, S_IFCHR | 0600, dev) < 0 && errno != EEXIST)
		die("mknod %s: %s", path, strerror(errno));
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
	path_at(path, sizeof(path), cfg->root, "/dev/vfio");
	ensure_dir(path, 0755);
	path_at(path, sizeof(path), cfg->root, "/dev/mem");
	make_node(path, 1, 1);
	path_at(path, sizeof(path), cfg->root, "/dev/vfio/vfio");
	make_node(path, 10, 196);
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

static void close_except(int keep0, int keep1, int keep2, int keep3, int keep4)
{
	long max = sysconf(_SC_OPEN_MAX);
	int fd;

	if (max < 0 || max > 4096)
		max = 1024;
	for (fd = (int)max - 1; fd >= 0; fd--) {
		if (fd == keep0 || fd == keep1 || fd == keep2 ||
		    fd == keep3 || fd == keep4)
			continue;
		close(fd);
	}
}

static void exec_session(const struct boot_cfg *cfg, int local_seal)
{
	char *argv[18];
	int i;

	if (local_seal) {
		int rc = seal_command("seal");

		if (rc < 0)
			die("local seal: %s", strerror(-rc));
	}
	lock_creds();
	setenv("WARP_INIT_NET_FD", "3", 1);
	setenv("WARP_SESSION_NET_FD", "200", 1);
	argv[0] = (char *)cfg->exec_path;
	for (i = 0; i < cfg->exec_argc; i++)
		argv[i + 1] = cfg->exec_argv[i];
	argv[cfg->exec_argc + 1] = NULL;
	execv(cfg->exec_path, argv);
	fprintf(stderr, "warpctl: exec %s: %s\n", cfg->exec_path, strerror(errno));
}

static void session_pid1(const struct boot_cfg *cfg, int rx, int tx)
{
	char line[16];

	mount_session(cfg);
	{
		int fd = open("/proc/self/ns/net", O_RDONLY | O_CLOEXEC);

		if (fd < 0)
			die("open session net: %s", strerror(errno));
		if (fd != 200) {
			if (dup2(fd, 200) < 0)
				die("dup session net: %s", strerror(errno));
			close(fd);
		}
		if (fcntl(200, F_SETFD, 0) < 0)
			die("session net cloexec: %s", strerror(errno));
	}
	if (write_full(tx, "M\n", 2) < 0)
		die("session pipe");
	if (read_line_fd(rx, line, sizeof(line), 30000) < 0)
		die("seal handshake timed out");
	if (line[0] != 'L' && line[0] != 'S')
		die("seal handshake rejected");
	close(rx);
	close(tx);
	close_except(0, 1, 2, 3, 200);
	exec_session(cfg, line[0] == 'L');
	_exit(127);
}

static void session_child(const struct boot_cfg *cfg, int rx, int tx)
{
	char line[16];
	pid_t pid;
	int status;

	if (unshare(CLONE_NEWNET) < 0)
		die("unshare net: %s", strerror(errno));
	if (write_full(tx, "N\n", 2) < 0)
		die("session pipe");
	if (read_line_fd(rx, line, sizeof(line), 20000) < 0 || line[0] != 'C')
		die("underlay move was not confirmed");
	if (unshare(CLONE_NEWNS) < 0)
		die("unshare mount: %s", strerror(errno));
	if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) < 0)
		die("private mount: %s", strerror(errno));
	if (mount("proc", "/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) < 0)
		die("mount proc: %s", strerror(errno));
	configure_warp_net(cfg);
	if (unshare(CLONE_NEWPID) < 0)
		die("unshare pid: %s", strerror(errno));
	pid = fork();
	if (pid < 0)
		die("fork pid namespace: %s", strerror(errno));
	if (pid == 0)
		session_pid1(cfg, rx, tx);
	if (waitpid(pid, &status, 0) < 0)
		_exit(1);
	_exit(WIFEXITED(status) ? WEXITSTATUS(status) : 1);
}

static char *portal_binary(void)
{
	static char path[512];
	char exe[256];
	ssize_t n;
	char *slash;

	n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
	if (n > 0) {
		exe[n] = '\0';
		slash = strrchr(exe, '/');
		if (slash) {
			*slash = '\0';
			snprintf(path, sizeof(path), "%s/warp-portal", exe);
			if (access(path, X_OK) == 0)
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
	child = fork();
	if (child < 0)
		die("fork portal: %s", strerror(errno));
	if (child == 0) {
		dup2(go[0], 3);
		dup2(st[1], 4);
		fcntl(3, F_SETFD, 0);
		fcntl(4, F_SETFD, 0);
		argv[0] = portal_binary();
		argv[1] = "--origin";
		argv[2] = (char *)origin;
		argv[3] = "--go-fd";
		argv[4] = go_text;
		argv[5] = "--status-fd";
		argv[6] = st_text;
		snprintf(go_text, sizeof(go_text), "3");
		snprintf(st_text, sizeof(st_text), "4");
		argv[7] = NULL;
		execv(argv[0], argv);
		execvp("warp-portal", argv);
		fprintf(stderr, "warpctl: exec warp-portal: %s\n", strerror(errno));
		_exit(127);
	}
	close(go[0]);
	close(st[1]);
	*pid = child;
	*go_fd = go[1];
	*st_fd = st[0];
}

static int keep_init_net(void)
{
	int fd;

	fd = open("/proc/self/ns/net", O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		die("open init net: %s", strerror(errno));
	if (fd != 3) {
		if (dup2(fd, 3) < 0)
			die("dup init net: %s", strerror(errno));
		close(fd);
	}
	if (fcntl(3, F_SETFD, 0) < 0)
		die("clear cloexec: %s", strerror(errno));
	return 3;
}

static int cmd_boot(struct boot_cfg *cfg)
{
	unsigned char priv[32], peer[32];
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
	split_endpoint(cfg);
	derive_prefix(cfg);
	if (read_key_file(cfg->private_key_file, priv) < 0)
		die("private key file");
	if (read_key_file(cfg->peer_key_file, peer) < 0)
		die("peer key file");
	mkdir("/run", 0755);
	record_clock();
	ip_cmd("link", "add", cfg->wg, "type", "wireguard", NULL);
	rc = wg_set_device(cfg->wg, priv, cfg->listen_port, peer,
			   cfg->endpoint, cfg->tunnel_peer);
	if (rc < 0)
		die("wireguard setup: %s", strerror(-rc));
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
	keep_init_net();
	if (pipe2(rx, O_CLOEXEC) < 0 || pipe2(tx, O_CLOEXEC) < 0)
		die("pipe: %s", strerror(errno));
	child = fork();
	if (child < 0)
		die("fork session: %s", strerror(errno));
	if (child == 0) {
		close(udp);
		close(go_fd);
		close(st_fd);
		close(rx[1]);
		close(tx[0]);
		session_child(cfg, rx[0], tx[1]);
	}
	close(rx[0]);
	close(tx[1]);
	if (read_line_fd(tx[0], line, sizeof(line), 10000) < 0 || line[0] != 'N')
		die("session net namespace was not created");
	snprintf(pidtext, sizeof(pidtext), "%d", (int)child);
	ip_cmd("link", "set", cfg->warp, "netns", pidtext, NULL);
	if (write_full(rx[1], "C\n", 2) < 0)
		die("session pipe");
	if (read_line_fd(tx[0], line, sizeof(line), 20000) < 0 || line[0] != 'M')
		die("session mounts were not reported");
	rc_seal = seal_command("global_seal");
	if (rc_seal < 0)
		die("global seal: %s", strerror(-rc_seal));
	snprintf(seal_cmd, sizeof(seal_cmd), "L\n");
	if (write_full(go_fd, "go\n", 3) == 0) {
		if (read_line_fd(st_fd, line, sizeof(line), 5000) < 0)
			fprintf(stderr, "warpctl: portal publish timed out\n");
		else if (line[0] != 'P')
			fprintf(stderr, "warpctl: portal publish failed\n");
	}
	if (write_full(rx[1], seal_cmd, 2) < 0)
		die("session pipe");
	{
		int status = 1;

		if (waitpid(child, &status, 0) < 0)
			die("wait session: %s", strerror(errno));
		kill(portal, SIGTERM);
		waitpid(portal, NULL, 0);
		close(udp);
		if (WIFEXITED(status))
			return WEXITSTATUS(status);
		return 1;
	}
}

static int cmd_keygen(int argc, char **argv)
{
	unsigned char sec[32], pub[32];
	const char *priv_path = NULL, *pub_path = NULL;
	int selftest = 0;
	int i, fd;
	ssize_t n;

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
		if (!priv_path && !pub_path)
			return 0;
	}
	fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		die("urandom: %s", strerror(errno));
	n = read(fd, sec, sizeof(sec));
	close(fd);
	if (n != (ssize_t)sizeof(sec))
		die("urandom short read");
	key_clamp(sec);
	if (x25519_base(pub, sec))
		die("x25519 failed");
	if (priv_path && write_hex_file(priv_path, sec, 32) < 0)
		die("write private key");
	if (pub_path && write_hex_file(pub_path, pub, 32) < 0)
		die("write public key");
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
	unsigned char priv[32], peer[32];
	int i, rc;

	for (i = 0; i < argc; i++) {
		if (!strcmp(argv[i], "--ifname") && i + 1 < argc)
			ifname = argv[++i];
		else if (!strcmp(argv[i], "--private-key-file") && i + 1 < argc)
			priv_path = argv[++i];
		else if (!strcmp(argv[i], "--peer-key-file") && i + 1 < argc)
			peer_path = argv[++i];
		else if (!strcmp(argv[i], "--listen-port") && i + 1 < argc)
			port = (unsigned)atoi(argv[++i]);
		else if (!strcmp(argv[i], "--endpoint") && i + 1 < argc)
			endpoint = argv[++i];
		else if (!strcmp(argv[i], "--allowed") && i + 1 < argc)
			allowed = argv[++i];
		else
			die("unknown wg-set option");
	}
	if (!ifname || !priv_path || !peer_path || !port || !endpoint || !allowed)
		die("wg-set is missing an argument");
	if (read_key_file(priv_path, priv) < 0 || read_key_file(peer_path, peer) < 0)
		die("key file");
	rc = wg_set_device(ifname, priv, port, peer, endpoint, allowed);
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
	fd = open_portal(&family);
	if (!strcmp(argv[0], "get")) {
		char out[2048];

		rc = portal_get(fd, family, out, sizeof(out));
		if (rc < 0)
			die("portal get: %s", strerror(-rc));
		fputs(out, stdout);
	} else if (!strcmp(argv[0], "submit")) {
		if (argc != 3)
			die("usage: warpctl portal submit NAME VALUE");
		rc = portal_submit(fd, family, argv[1], argv[2]);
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

static void usage(void)
{
	fprintf(stderr,
		"usage: warpctl keygen [--selftest] [--private FILE --public FILE]\n"
		"       warpctl wg-set --ifname IFACE --private-key-file FILE\n"
		"              --peer-key-file FILE --listen-port PORT\n"
		"              --endpoint IP:PORT --allowed CIDR\n"
		"       warpctl wg-public --ifname IFACE\n"
		"       warpctl boot --conf FILE --exec PATH [--root PATH] [-- ARGS]\n"
		"       warpctl portal get|submit|status\n");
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
	if (strcmp(argv[1], "boot") != 0)
		usage();

	memset(&cfg, 0, sizeof(cfg));
	cfg.listen_port = 51820;
	for (i = 2; i < argc; i++) {
		if (!strcmp(argv[i], "--")) {
			i++;
			break;
		}
		if (!strcmp(argv[i], "--conf") && i + 1 < argc)
			conf = argv[++i];
		else if (!strcmp(argv[i], "--phys") && i + 1 < argc)
			snprintf(cfg.phys, sizeof(cfg.phys), "%s", argv[++i]);
		else if (!strcmp(argv[i], "--endpoint") && i + 1 < argc)
			snprintf(cfg.endpoint, sizeof(cfg.endpoint), "%s", argv[++i]);
		else if (!strcmp(argv[i], "--private-key-file") && i + 1 < argc)
			snprintf(cfg.private_key_file, sizeof(cfg.private_key_file), "%s", argv[++i]);
		else if (!strcmp(argv[i], "--peer-key-file") && i + 1 < argc)
			snprintf(cfg.peer_key_file, sizeof(cfg.peer_key_file), "%s", argv[++i]);
		else if (!strcmp(argv[i], "--listen-port") && i + 1 < argc)
			cfg.listen_port = (unsigned)atoi(argv[++i]);
		else if (!strcmp(argv[i], "--wg-addr") && i + 1 < argc)
			snprintf(cfg.wg_addr, sizeof(cfg.wg_addr), "%s", argv[++i]);
		else if (!strcmp(argv[i], "--tunnel-peer") && i + 1 < argc)
			snprintf(cfg.tunnel_peer, sizeof(cfg.tunnel_peer), "%s", argv[++i]);
		else if (!strcmp(argv[i], "--warp-addr") && i + 1 < argc)
			snprintf(cfg.warp_addr, sizeof(cfg.warp_addr), "%s", argv[++i]);
		else if (!strcmp(argv[i], "--warp-gw") && i + 1 < argc)
			snprintf(cfg.warp_gw, sizeof(cfg.warp_gw), "%s", argv[++i]);
		else if (!strcmp(argv[i], "--origin") && i + 1 < argc)
			snprintf(cfg.origin, sizeof(cfg.origin), "%s", argv[++i]);
		else if (!strcmp(argv[i], "--exec") && i + 1 < argc)
			snprintf(cfg.exec_path, sizeof(cfg.exec_path), "%s", argv[++i]);
		else if (!strcmp(argv[i], "--root") && i + 1 < argc)
			snprintf(cfg.root, sizeof(cfg.root), "%s", argv[++i]);
		else if (!strcmp(argv[i], "--wg-name") && i + 1 < argc)
			snprintf(cfg.wg, sizeof(cfg.wg), "%s", argv[++i]);
		else if (!strcmp(argv[i], "--warp-name") && i + 1 < argc)
			snprintf(cfg.warp, sizeof(cfg.warp), "%s", argv[++i]);
		else if (!strcmp(argv[i], "--underlay-name") && i + 1 < argc)
			snprintf(cfg.underlay, sizeof(cfg.underlay), "%s", argv[++i]);
		else
			usage();
	}
	if (conf)
		load_conf(&cfg, conf);
	/* Flags after --conf already overwrote the file. Reload is the
	 * wrong order: parse the file first by making a second pass only
	 * when the file was named before the flags. The loop above applies
	 * flags as it sees them, then a file named last would win. Read the
	 * file first when it appears, which the loop already did if --conf
	 * is first. Callers pass --conf before other flags.
	 */
	while (i < argc && cfg.exec_argc < 15)
		cfg.exec_argv[cfg.exec_argc++] = argv[i++];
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
