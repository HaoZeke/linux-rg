/* Session probe, tunnel listener, and physical sniffer for the warp guest.
 * The listener and the sniffer run in the underlay namespace. The probe is
 * the program sealed inside Net_W.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/bpf.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <linux/netlink.h>
#include <linux/genetlink.h>
#include <linux/securebits.h>
#include <net/if.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* NL80211_CMD_GET_REG in the uapi enum. */
#define WARP_NL80211_GET_REG 31

static int fails;

static void note(const char *name, int ok, const char *detail)
{
	if (ok)
		printf("%s %s\n", name, detail);
	else {
		printf("%s FAIL %s\n", name, detail);
		fails++;
	}
	fflush(stdout);
}

static int denied(int err)
{
	return err == EPERM;
}

static const char *ename(int err)
{
	if (err == EPERM)
		return "EPERM";
	if (err == EAFNOSUPPORT)
		return "EAFNOSUPPORT";
	if (err == ENOENT)
		return "ENOENT";
	if (err == ENOKEY)
		return "ENOKEY";
	return "OTHER";
}

static void expect_fail(const char *name, int rc, int err)
{
	char detail[64];

	if (rc == 0) {
		note(name, 0, "succeeded");
		return;
	}
	snprintf(detail, sizeof(detail), "%s %d", ename(err), err);
	note(name, denied(err), detail);
}

static void write_pid(const char *path)
{
	FILE *fp = fopen(path, "w");

	if (!fp)
		exit(1);
	fprintf(fp, "%ld\n", (long)getpid());
	fclose(fp);
}

static volatile sig_atomic_t stop_flag;

static void on_stop(int sig)
{
	(void)sig;
	stop_flag = 1;
}

static int parse_port(const char *text)
{
	char *end = NULL;
	unsigned long value;

	errno = 0;
	value = strtoul(text, &end, 10);
	if (errno || end == text || !end || *end || value == 0 || value > 65535)
		return -1;
	return (int)value;
}

static int cmd_listen(int argc, char **argv)
{
	struct sockaddr_in addr, from;
	int fd, port;
	char buf[512];

	if (argc != 5)
		return 2;
	port = parse_port(argv[2]);
	if (port < 0)
		return 2;
	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0)
		return 1;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons((uint16_t)port);
	if (inet_pton(AF_INET, argv[1], &addr.sin_addr) != 1)
		return 1;
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0)
		return 1;
	write_pid("/run/listen.pid");
	signal(SIGTERM, on_stop);
	while (!stop_flag) {
		struct pollfd pfd = {.fd = fd, .events = POLLIN};
		socklen_t flen = sizeof(from);
		ssize_t n;

		if (poll(&pfd, 1, 200) <= 0)
			continue;
		n = recvfrom(fd, buf, sizeof(buf), 0, (struct sockaddr *)&from, &flen);
		if (n < 0)
			continue;
		if (n >= (ssize_t)strlen(argv[4]) &&
		    memmem(buf, (size_t)n, argv[4], strlen(argv[4]))) {
			FILE *fp = fopen(argv[3], "w");
			const char ok[] = "ok\n";

			if (fp) {
				fputs("ok\n", fp);
				fclose(fp);
			}
			sendto(fd, ok, sizeof(ok) - 1, 0,
			       (struct sockaddr *)&from, flen);
		}
	}
	return 0;
}

static int udp_port(const unsigned char *frame, size_t len, unsigned port)
{
	unsigned ihl;
	const unsigned char *udp;
	unsigned sport, dport;

	if (len < 14 + 20)
		return 0;
	if (frame[12] != 0x08 || frame[13] != 0x00)
		return 0;
	ihl = (frame[14] & 0x0f) * 4u;
	if (ihl < 20 || len < 14 + ihl + 8)
		return 0;
	if (frame[23] != 17)
		return 0;
	udp = frame + 14 + ihl;
	sport = ((unsigned)udp[0] << 8) | udp[1];
	dport = ((unsigned)udp[2] << 8) | udp[3];
	return sport == port || dport == port;
}

static int cmd_sniff(int argc, char **argv)
{
	int fd;
	unsigned port;
	unsigned long clear = 0, wg = 0, other = 0;
	struct sockaddr_ll sa;
	const char *tag;

	if (argc != 5)
		return 2;
	tag = argv[3];
	if (parse_port(argv[4]) < 0)
		return 2;
	port = (unsigned)parse_port(argv[4]);
	fd = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
	if (fd < 0)
		return 1;
	memset(&sa, 0, sizeof(sa));
	sa.sll_family = AF_PACKET;
	sa.sll_protocol = htons(ETH_P_ALL);
	sa.sll_ifindex = (int)if_nametoindex(argv[1]);
	if (!sa.sll_ifindex || bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0)
		return 1;
	write_pid("/run/sniff.pid");
	signal(SIGTERM, on_stop);
	while (!stop_flag) {
		unsigned char frame[2048];
		struct pollfd pfd = {.fd = fd, .events = POLLIN};
		ssize_t n;

		if (poll(&pfd, 1, 200) <= 0)
			continue;
		n = recv(fd, frame, sizeof(frame), 0);
		if (n < 14)
			continue;
		if (memmem(frame, (size_t)n, tag, strlen(tag)))
			clear++;
		else if (frame[12] == 0x08 && frame[13] == 0x06)
			continue;
		else if (udp_port(frame, (size_t)n, port))
			wg++;
		else
			other++;
	}
	{
		FILE *fp = fopen(argv[2], "w");

		if (!fp)
			return 1;
		fprintf(fp, "clear=%lu\nwg=%lu\nother=%lu\n", clear, wg, other);
		fclose(fp);
	}
	return 0;
}

static int read_file(const char *path, char *buf, size_t cap)
{
	int fd;
	ssize_t n;

	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	n = read(fd, buf, cap - 1);
	close(fd);
	if (n < 0)
		return -1;
	buf[n] = '\0';
	return 0;
}

static int caps_clear(void)
{
	FILE *fp;
	char line[256];
	int saw = 0;

	fp = fopen("/proc/self/status", "r");
	if (!fp)
		return -1;
	while (fgets(line, sizeof(line), fp)) {
		char *p;

		if (strncmp(line, "CapEff:", 7) && strncmp(line, "CapPrm:", 7) &&
		    strncmp(line, "CapBnd:", 7) && strncmp(line, "CapAmb:", 7))
			continue;
		p = strchr(line, ':');
		if (!p)
			continue;
		for (p++; *p == ' ' || *p == '\t'; p++)
			;
		saw++;
		for (; *p && *p != '\n'; p++) {
			if (*p != '0') {
				fclose(fp);
				return -1;
			}
		}
	}
	fclose(fp);
	return saw >= 3 ? 0 : -1;
}

static int capture_in(char *const argv[], const char *input, char *out, size_t cap)
{
	int pipes[2];
	int in[2] = {-1, -1};
	pid_t pid;
	size_t used = 0;
	int status;

	if (pipe(pipes) < 0)
		return -1;
	if (input && pipe(in) < 0)
		return -1;
	pid = fork();
	if (pid < 0)
		return -1;
	if (pid == 0) {
		dup2(pipes[1], 1);
		dup2(pipes[1], 2);
		close(pipes[0]);
		close(pipes[1]);
		if (input) {
			dup2(in[0], 0);
			close(in[0]);
			close(in[1]);
		}
		execv(argv[0], argv);
		_exit(127);
	}
	close(pipes[1]);
	if (input) {
		size_t left = strlen(input);
		const char *p = input;

		close(in[0]);
		while (left) {
			ssize_t n = write(in[1], p, left);

			if (n < 0) {
				if (errno == EINTR)
					continue;
				break;
			}
			p += (size_t)n;
			left -= (size_t)n;
		}
		close(in[1]);
	}
	while (used + 1 < cap) {
		ssize_t n = read(pipes[0], out + used, cap - 1 - used);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (n == 0)
			break;
		used += (size_t)n;
	}
	out[used] = '\0';
	close(pipes[0]);
	if (waitpid(pid, &status, 0) < 0)
		return -1;
	if (!WIFEXITED(status))
		return -1;
	return WEXITSTATUS(status);
}

static int capture(char *const argv[], char *out, size_t cap)
{
	return capture_in(argv, NULL, out, cap);
}

static int leaky(const char *text, const char *ip)
{
	if (ip[0] && strstr(text, ip))
		return 1;
	if (strstr(text, "bssid") || strstr(text, "BSSID"))
		return 1;
	if (strstr(text, "scan") || strstr(text, "SCAN"))
		return 1;
	return 0;
}

static void nl_put(unsigned char *buf, size_t *len, uint16_t type,
		   const void *data, size_t dlen)
{
	struct nlattr hdr;

	hdr.nla_len = (uint16_t)(sizeof(hdr) + dlen);
	hdr.nla_type = type;
	memcpy(buf + *len, &hdr, sizeof(hdr));
	*len += sizeof(hdr);
	if (dlen)
		memcpy(buf + *len, data, dlen);
	*len += dlen;
	while (*len & 3u)
		buf[(*len)++] = 0;
}

static int nl_send(int fd, uint16_t type, uint8_t cmd, const void *attr, size_t alen)
{
	unsigned char msg[256];
	struct nlmsghdr *nl = (struct nlmsghdr *)msg;
	struct genlmsghdr *gh;
	struct sockaddr_nl da;

	memset(msg, 0, sizeof(msg));
	nl->nlmsg_len = (uint32_t)(NLMSG_HDRLEN + GENL_HDRLEN + alen);
	nl->nlmsg_type = type;
	nl->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
	nl->nlmsg_seq = 1;
	gh = (struct genlmsghdr *)(msg + NLMSG_HDRLEN);
	gh->cmd = cmd;
	gh->version = 1;
	if (alen)
		memcpy(msg + NLMSG_HDRLEN + GENL_HDRLEN, attr, alen);
	memset(&da, 0, sizeof(da));
	da.nl_family = AF_NETLINK;
	if (sendto(fd, msg, nl->nlmsg_len, 0, (struct sockaddr *)&da, sizeof(da)) < 0)
		return -errno;
	return 0;
}

static int check_nl80211(void)
{
	int fd, rc;
	struct sockaddr_nl sa;
	unsigned char attr[128];
	size_t alen = 0;
	unsigned char rx[1024];
	ssize_t n;
	struct timeval tv;

	fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_GENERIC);
	if (fd < 0) {
		expect_fail("deny nl80211", -1, errno);
		return 0;
	}
	memset(&sa, 0, sizeof(sa));
	sa.nl_family = AF_NETLINK;
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		expect_fail("deny nl80211", -1, errno);
		close(fd);
		return 0;
	}
	tv.tv_sec = 2;
	tv.tv_usec = 0;
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	nl_put(attr, &alen, CTRL_ATTR_FAMILY_NAME, "nl80211", sizeof("nl80211"));
	rc = nl_send(fd, GENL_ID_CTRL, CTRL_CMD_GETFAMILY, attr, alen);
	if (rc < 0) {
		expect_fail("deny nl80211", -1, -rc);
		close(fd);
		return 0;
	}
	n = recv(fd, rx, sizeof(rx), 0);
	if (n < 0) {
		expect_fail("deny nl80211", -1, errno);
		close(fd);
		return 0;
	}
	{
		size_t off = 0;
		uint16_t family = 0;
		int found = 0;

		while (off + sizeof(struct nlmsghdr) <= (size_t)n) {
			struct nlmsghdr nh;

			memcpy(&nh, rx + off, sizeof(nh));
			if (nh.nlmsg_len < sizeof(nh) || off + nh.nlmsg_len > (size_t)n)
				break;
			if (nh.nlmsg_type == NLMSG_ERROR &&
			    nh.nlmsg_len >= sizeof(nh) + sizeof(int)) {
				int err;

				memcpy(&err, rx + off + sizeof(nh), sizeof(err));
				if (err < 0) {
					expect_fail("deny nl80211", -1, -err);
					close(fd);
					return 0;
				}
			} else if (nh.nlmsg_len >= NLMSG_HDRLEN + GENL_HDRLEN) {
				size_t at = off + NLMSG_HDRLEN + GENL_HDRLEN;
				size_t end = off + nh.nlmsg_len;

				while (at + sizeof(struct nlattr) <= end) {
					uint16_t alen_n, atype;

					memcpy(&alen_n, rx + at, sizeof(alen_n));
					memcpy(&atype, rx + at + sizeof(alen_n), sizeof(atype));
					if (alen_n < sizeof(struct nlattr) || at + alen_n > end)
						break;
					if ((atype & 0x3fff) == CTRL_ATTR_FAMILY_ID &&
					    alen_n >= sizeof(struct nlattr) + sizeof(family)) {
						memcpy(&family, rx + at + sizeof(struct nlattr),
						       sizeof(family));
						found = 1;
					}
					at += (alen_n + 3u) & ~3u;
				}
			}
			off += NLMSG_ALIGN(nh.nlmsg_len);
		}
		if (!found) {
			expect_fail("deny nl80211", -1, EPERM);
			close(fd);
			return 0;
		}
		rc = nl_send(fd, family, WARP_NL80211_GET_REG, NULL, 0);
	}
	if (rc < 0) {
		expect_fail("deny nl80211", -1, -rc);
		close(fd);
		return 0;
	}
	n = recv(fd, rx, sizeof(rx), 0);
	close(fd);
	if (n < (ssize_t)(sizeof(struct nlmsghdr) + sizeof(int))) {
		expect_fail("deny nl80211", -1, n < 0 ? errno : EPERM);
		return 0;
	}
	{
		struct nlmsghdr nh;
		int err = -1;

		memcpy(&nh, rx, sizeof(nh));
		if (nh.nlmsg_type == NLMSG_ERROR)
			memcpy(&err, rx + sizeof(nh), sizeof(err));
		expect_fail("deny nl80211", err == 0 ? 0 : -1, err < 0 ? -err : EPERM);
	}
	return 0;
}

static void check_portal(const char *origin, const char *phys)
{
	char out[4096];
	char *get_argv[] = {"/bin/warpctl", "portal", "get", NULL};
	char *sub_argv[] = {"/bin/warpctl", "portal", "submit", "--name", "user",
			    "--stdin", NULL};
	char *st_argv[] = {"/bin/warpctl", "portal", "status", NULL};
	int rc;
	int leak = 0;

	rc = capture(get_argv, out, sizeof(out));
	leak |= leaky(out, phys);
	note("portal_get", rc == 0 && strstr(out, origin) && strstr(out, "user") &&
			       strstr(out, "token"),
	     rc == 0 ? "ok" : "failed");
	fputs(out, stdout);
	rc = capture_in(sub_argv, "w\n", out, sizeof(out));
	leak |= leaky(out, phys);
	note("portal_submit", rc == 0 && strstr(out, "submit ok"), rc == 0 ? "ok" : "failed");
	rc = capture(st_argv, out, sizeof(out));
	leak |= leaky(out, phys);
	note("portal_status",
	     rc == 0 && strstr(out, "associated 1") && strstr(out, "tunnel 1"),
	     rc == 0 ? "ok" : "failed");
	fputs(out, stdout);
	note("portal_leak", !leak, leak ? "present" : "none");
}

static int cmd_probe(int argc, char **argv)
{
	const char *tunnel = NULL, *tag = NULL, *phys = NULL, *origin = NULL;
	const char *clock_path = "/run/warp.clock";
	int port = 9;
	int i;
	char text[256];
	int fd, rc;
	struct timespec now, set;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--tunnel") && i + 1 < argc)
			tunnel = argv[++i];
		else if (!strcmp(argv[i], "--port") && i + 1 < argc) {
			port = parse_port(argv[++i]);
			if (port < 0)
				return 2;
		}
		else if (!strcmp(argv[i], "--tag") && i + 1 < argc)
			tag = argv[++i];
		else if (!strcmp(argv[i], "--phys") && i + 1 < argc)
			phys = argv[++i];
		else if (!strcmp(argv[i], "--origin") && i + 1 < argc)
			origin = argv[++i];
		else if (!strcmp(argv[i], "--clock") && i + 1 < argc)
			clock_path = argv[++i];
		else
			return 2;
	}
	if (!tunnel || !tag || !phys || !origin)
		return 2;

	note("uid", getuid() == 0, getuid() == 0 ? "0" : "not root");
	if (read_file("/sys/kernel/security/warp/seal", text, sizeof(text)) == 0)
		note("seal", strstr(text, "sealed") != NULL, text);
	else
		note("seal", 0, "unreadable");
	note("caps", caps_clear() == 0, caps_clear() == 0 ? "0" : "not empty");
	rc = prctl(PR_GET_SECUREBITS, 0, 0, 0, 0);
	note("securebits",
	     rc >= 0 && (rc & (SECBIT_NOROOT | SECBIT_NOROOT_LOCKED)) ==
				(SECBIT_NOROOT | SECBIT_NOROOT_LOCKED),
	     "noroot-locked");

	if (clock_gettime(CLOCK_REALTIME, &now) == 0) {
		char stamp[64];
		long long recorded = 0;
		long long delta;

		printf("clock_realtime: %lld\n", (long long)now.tv_sec);
		{
			const char *env = getenv("WARP_HOST_CLOCK");
			char *end = NULL;

			if (env && env[0]) {
				recorded = strtoll(env, &end, 10);
				if (end == env || !end || *end)
					recorded = 0;
			} else if (read_file(clock_path, stamp, sizeof(stamp)) == 0) {
				recorded = strtoll(stamp, &end, 10);
			}
		}
		delta = (long long)now.tv_sec - recorded;
		if (delta < 0)
			delta = -delta;
		note("clock_match", recorded && delta < 600, "host");
	} else {
		note("clock_match", 0, "clock_gettime failed");
	}
	set = now;
	rc = clock_settime(CLOCK_REALTIME, &set);
	expect_fail("deny clock_settime", rc, errno);

	fd = open("/proc/self/ns/net", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0) {
		expect_fail("deny setns", -1, errno);
	} else {
		rc = setns(fd, CLONE_NEWNET);
		expect_fail("deny setns", rc, errno);
		close(fd);
	}
	fd = open("/run/local.priv", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	note("key_hidden", fd < 0, fd < 0 ? "hidden" : "readable");
	if (fd >= 0)
		close(fd);
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		expect_fail("deny unix", -1, errno);
	} else {
		struct sockaddr_un addr;

		memset(&addr, 0, sizeof(addr));
		addr.sun_family = AF_UNIX;
		memcpy(addr.sun_path, "/warp-plane.sock", sizeof("/warp-plane.sock"));
		rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
		expect_fail("deny unix", rc, errno);
		close(fd);
	}
	fd = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
	expect_fail("deny af_packet", fd < 0 ? -1 : 0, errno);
	if (fd >= 0)
		close(fd);
	fd = socket(AF_XDP, SOCK_RAW, 0);
	expect_fail("deny af_xdp", fd < 0 ? -1 : 0, errno);
	if (fd >= 0)
		close(fd);
	fd = socket(AF_BLUETOOTH, SOCK_RAW, 1);
	expect_fail("deny af_bluetooth", fd < 0 ? -1 : 0, errno);
	if (fd >= 0)
		close(fd);
	check_nl80211();
	rc = (int)syscall(SYS_request_key, "user", "warp.probe", "warp-callout",
			  (long)0);
	expect_fail("deny request_key", rc < 0 ? -1 : 0, errno);
	{
		union bpf_attr attr;

		memset(&attr, 0, sizeof(attr));
		attr.prog_type = BPF_PROG_TYPE_SOCKET_FILTER;
		rc = (int)syscall(SYS_bpf, BPF_PROG_LOAD, &attr, sizeof(attr));
		expect_fail("deny bpf", rc < 0 ? -1 : 0, errno);
	}
	fd = open("/dev/vfio/vfio", O_RDWR);
	expect_fail("deny dev_vfio", fd < 0 ? -1 : 0, errno);
	if (fd >= 0)
		close(fd);
	fd = open("/dev/mem", O_RDWR);
	expect_fail("deny dev_mem", fd < 0 ? -1 : 0, errno);
	if (fd >= 0)
		close(fd);
	rc = umount2("/sys/devices", MNT_DETACH);
	expect_fail("deny umount", rc, errno);
	{
		char tmpl[] = "/tmp/warp-sys-XXXXXX";
		char *dir = mkdtemp(tmpl);

		if (!dir) {
			expect_fail("deny mount", -1, errno);
		} else {
			rc = mount("sysfs", dir, "sysfs", 0, NULL);
			expect_fail("deny mount", rc, errno);
		}
	}

	{
		int ufd = socket(AF_INET, SOCK_DGRAM, 0);
		struct sockaddr_in to;
		int got = 0;
		int tries;

		if (ufd < 0) {
			note("tunnel", 0, "socket");
		} else {
			memset(&to, 0, sizeof(to));
			to.sin_family = AF_INET;
			to.sin_port = htons((uint16_t)port);
			inet_pton(AF_INET, phys, &to.sin_addr);
			sendto(ufd, tag, strlen(tag), 0, (struct sockaddr *)&to, sizeof(to));
			inet_pton(AF_INET, tunnel, &to.sin_addr);
			for (tries = 0; tries < 40 && !got; tries++) {
				struct pollfd pfd = {.fd = ufd, .events = POLLIN};
				char buf[64];

				sendto(ufd, tag, strlen(tag), 0,
				       (struct sockaddr *)&to, sizeof(to));
				if (poll(&pfd, 1, 500) > 0 &&
				    recv(ufd, buf, sizeof(buf), 0) > 0)
					got = 1;
			}
			close(ufd);
			note("tunnel", got, got ? "ok" : "fail");
		}
	}
	check_portal(origin, phys);
	printf("probe_fail=%d\n", fails);
	fflush(stdout);
	return fails ? 1 : 0;
}

static int cmd_unix(int argc, char **argv)
{
	int fd;
	struct sockaddr_un addr;

	if (argc != 2 || strlen(argv[1]) >= sizeof(addr.sun_path))
		return 2;
	unlink(argv[1]);
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return 1;
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	memcpy(addr.sun_path, argv[1], strlen(argv[1]) + 1);
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0)
		return 1;
	if (listen(fd, 1) < 0)
		return 1;
	write_pid("/run/unix.pid");
	for (;;)
		pause();
}

int main(int argc, char **argv)
{
	if (argc >= 2 && !strcmp(argv[1], "listen"))
		return cmd_listen(argc - 1, argv + 1);
	if (argc >= 2 && !strcmp(argv[1], "sniff"))
		return cmd_sniff(argc - 1, argv + 1);
	if (argc >= 2 && !strcmp(argv[1], "unix"))
		return cmd_unix(argc - 1, argv + 1);
	if (argc >= 2 && !strcmp(argv[1], "probe"))
		return cmd_probe(argc - 1, argv + 1);
	fprintf(stderr, "usage: warp-userspace-test listen|sniff|probe ...\n");
	return 2;
}
