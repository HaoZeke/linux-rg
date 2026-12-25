// SPDX-License-Identifier: 0BSD
/*
 * Guest probe for the identifying-read boundary and a reversible Warp
 * session plane.
 *
 *   privacy-boundary-test            strict, for the boot guest
 *   privacy-boundary-test --observe  print the same lines, accept stock
 *   privacy-boundary-test --inside   already launched inside a session plane
 *   privacy-boundary-test --selftest compile-time smoke, no kernel calls
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/capability.h>
#include <linux/if_ether.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define SEAL_PATH "/sys/kernel/security/warp/seal"
#define DMI_UUID "/sys/class/dmi/id/product_uuid"
#define DMI_ASSET "/sys/class/dmi/id/chassis_asset_tag"
#define DMI_VENDOR "/sys/class/dmi/id/sys_vendor"
#define WIRELESS_PATH "/proc/net/wireless"
#define RESTRICT_PATH "/proc/sys/kernel/dmi_restrict"
#define NOBODY 65534

static int observe;
static int failures;

struct read_try {
	int open_err;
	int read_err;
	int nbytes;
};

static void reason(const char *msg)
{
	fprintf(stderr, "reason: %s\n", msg);
	failures++;
}

static void one_line(char *s)
{
	char *p;

	for (p = s; *p; p++) {
		if (*p == '\n' || *p == '\r') {
			*p = '\0';
			return;
		}
	}
}

static const char *errname(int err)
{
	if (err == 0)
		return "ok";
	if (err == EACCES)
		return "EACCES";
	if (err == EPERM)
		return "EPERM";
	if (err == ENOENT)
		return "ENOENT";
	if (err == EINVAL)
		return "EINVAL";
	if (err == EBUSY)
		return "EBUSY";
	return "ERR";
}

static int write_all(int fd, const char *buf, size_t len)
{
	size_t off = 0;

	while (off < len) {
		ssize_t n = write(fd, buf + off, len - off);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		off += (size_t)n;
	}
	return 0;
}

static int read_full(int fd, void *buf, size_t len)
{
	size_t off = 0;

	while (off < len) {
		ssize_t n = read(fd, (char *)buf + off, len - off);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (n == 0)
			return -1;
		off += (size_t)n;
	}
	return 0;
}

static void drop_sys_admin(void)
{
	struct __user_cap_header_struct hdr;
	struct __user_cap_data_struct data[2];
	unsigned int bit = CAP_TO_MASK(CAP_SYS_ADMIN);
	unsigned int idx = CAP_TO_INDEX(CAP_SYS_ADMIN);

	memset(&hdr, 0, sizeof(hdr));
	memset(data, 0, sizeof(data));
	hdr.version = _LINUX_CAPABILITY_VERSION_3;
	if (syscall(SYS_capget, &hdr, data) != 0)
		_exit(80);
	data[idx].effective &= ~bit;
	data[idx].permitted &= ~bit;
	data[idx].inheritable &= ~bit;
	if (syscall(SYS_capset, &hdr, data) != 0)
		_exit(81);
}

static void become(int drop_uid, int drop_admin)
{
	if (drop_admin)
		drop_sys_admin();
	if (drop_uid) {
		if (setgroups(0, NULL) != 0)
			_exit(82);
		if (setgid(NOBODY) != 0 || setuid(NOBODY) != 0)
			_exit(83);
	}
}

static struct read_try try_read_as(const char *path, int drop_uid, int drop_admin)
{
	int sp[2];
	pid_t pid;
	struct read_try got;
	char buf[64];

	memset(&got, 0, sizeof(got));
	if (!drop_uid && !drop_admin) {
		int fd = open(path, O_RDONLY);

		if (fd < 0) {
			got.open_err = errno;
			return got;
		}
		ssize_t n = read(fd, buf, sizeof(buf));

		if (n < 0)
			got.read_err = errno;
		else
			got.nbytes = (int)n;
		close(fd);
		return got;
	}

	if (pipe(sp) != 0) {
		got.open_err = errno;
		return got;
	}
	pid = fork();
	if (pid < 0) {
		got.open_err = errno;
		close(sp[0]);
		close(sp[1]);
		return got;
	}
	if (pid == 0) {
		int fd;
		ssize_t n;

		close(sp[0]);
		become(drop_uid, drop_admin);
		fd = open(path, O_RDONLY);
		if (fd < 0) {
			got.open_err = errno;
		} else {
			n = read(fd, buf, sizeof(buf));
			if (n < 0)
				got.read_err = errno;
			else
				got.nbytes = (int)n;
			close(fd);
		}
		if (write_all(sp[1], (const char *)&got, sizeof(got)) != 0)
			_exit(84);
		_exit(0);
	}
	close(sp[1]);
	if (read_full(sp[0], &got, sizeof(got)) != 0)
		got.open_err = EIO;
	close(sp[0]);
	waitpid(pid, NULL, 0);
	return got;
}

static int packet_socket(void)
{
	int fd = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));

	if (fd >= 0) {
		close(fd);
		return 0;
	}
	return errno;
}

static int read_text(const char *path, char *buf, size_t len)
{
	int fd = open(path, O_RDONLY);
	ssize_t n;

	if (fd < 0)
		return -errno;
	n = read(fd, buf, len - 1);
	close(fd);
	if (n < 0)
		return -errno;
	buf[n] = '\0';
	return 0;
}

static int write_text(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY);
	ssize_t n;
	size_t len = strlen(text);

	if (fd < 0)
		return -errno;
	n = write(fd, text, len);
	close(fd);
	if (n < 0)
		return -errno;
	return (size_t)n == len ? 0 : -EIO;
}

static void report_read(const char *name, const char *who, struct read_try t)
{
	printf("ok privacy %s %s open=%s read=%s bytes=%d\n",
	       name, who, errname(t.open_err),
	       t.open_err ? "na" : errname(t.read_err),
	       t.open_err ? 0 : t.nbytes);
}

static int allowed_read(struct read_try t)
{
	return t.open_err == 0 && t.read_err == 0 && t.nbytes > 0;
}

static mode_t file_mode(const char *path)
{
	struct stat st;

	if (stat(path, &st) != 0)
		return 0;
	return st.st_mode & 0777;
}

static void close_spare(int keep1, int keep2)
{
	int fd;

	for (fd = 3; fd < 64; fd++) {
		if (fd == keep1 || fd == keep2)
			continue;
		close(fd);
	}
}

static int run_inside(void)
{
	char buf[160];
	int pkt, st;
	pid_t pid;

	if (read_text(SEAL_PATH, buf, sizeof(buf)) != 0) {
		fprintf(stderr, "reason: inside cannot read seal: %s\n",
			strerror(errno));
		return 1;
	}
	if (strncmp(buf, "sealed id=", 10) != 0 ||
	    strstr(buf, "global=0") == NULL ||
	    strstr(buf, "session=1") == NULL) {
		fprintf(stderr, "reason: inside seal state: %s\n", buf);
		return 1;
	}
	pkt = packet_socket();
	pid = fork();
	if (pid < 0)
		return 1;
	if (pid == 0)
		_exit(packet_socket() == EPERM ? 0 : 1);
	if (waitpid(pid, &st, 0) < 0 || !WIFEXITED(st) || WEXITSTATUS(st) != 0)
		return 1;
	if (pkt != EPERM)
		return 1;
	printf("ok privacy warpctl-inside packet=EPERM global=0\n");
	return 0;
}

static int session_child(int c2p, int p2c)
{
	char buf[64];
	int fd, pkt, proc_err, st;
	pid_t pid;
	ssize_t n;

	close_spare(c2p, p2c);
	fd = open(SEAL_PATH, O_RDWR);
	if (fd < 0) {
		snprintf(buf, sizeof(buf), "fail open %d\n", errno);
		write_all(c2p, buf, strlen(buf));
		return 1;
	}
	n = write(fd, "session_seal\n", 13);
	if (n != 13) {
		int err = errno;

		close(fd);
		snprintf(buf, sizeof(buf), "fail seal %d\n", err);
		write_all(c2p, buf, strlen(buf));
		return 1;
	}
	close(fd);
	pkt = packet_socket();
	fd = open("/proc/1/status", O_RDONLY);
	proc_err = fd < 0 ? errno : 0;
	if (fd >= 0)
		close(fd);
	pid = fork();
	if (pid == 0)
		_exit(packet_socket() == EPERM ? 0 : 2);
	if (pid > 0)
		waitpid(pid, &st, 0);
	else
		st = 0;
	snprintf(buf, sizeof(buf), "ready %d %d %d\n", pkt, proc_err,
		 pid > 0 && WIFEXITED(st) ? WEXITSTATUS(st) : 9);
	if (write_all(c2p, buf, strlen(buf)) != 0)
		return 1;
	n = read(p2c, buf, sizeof(buf));
	if (n < 2 || buf[0] != 'g')
		return 1;
	return 0;
}

static void run_session(void)
{
	int c2p[2], p2c[2];
	pid_t pid, outside;
	char line[128], seal[160];
	int pkt_in = -1, proc_in = -1, child_st = -1;
	int outside_pkt, launched = 0;
	FILE *rp;
	char *tok;

	if (pipe(c2p) != 0 || pipe(p2c) != 0) {
		reason("session pipes failed");
		return;
	}
	pid = fork();
	if (pid < 0) {
		reason("session fork failed");
		return;
	}
	if (pid == 0)
		_exit(session_child(c2p[1], p2c[0]));
	close(c2p[1]);
	close(p2c[0]);
	rp = fdopen(c2p[0], "r");
	if (!rp || !fgets(line, sizeof(line), rp)) {
		reason("session child produced no status");
		close(p2c[1]);
		waitpid(pid, NULL, 0);
		return;
	}
	if (strncmp(line, "fail ", 5) == 0) {
		one_line(line);
		printf("ok privacy session launch=%s\n", line + 5);
		if (!observe)
			reason("session_seal was refused");
		close(p2c[1]);
		waitpid(pid, NULL, 0);
		fclose(rp);
		return;
	}
	tok = strtok(line, " \n");
	if (!tok || strcmp(tok, "ready") != 0) {
		reason("session child status was not ready");
		close(p2c[1]);
		waitpid(pid, NULL, 0);
		fclose(rp);
		return;
	}
	tok = strtok(NULL, " \n");
	if (tok)
		pkt_in = atoi(tok);
	tok = strtok(NULL, " \n");
	if (tok)
		proc_in = atoi(tok);
	tok = strtok(NULL, " \n");
	if (tok)
		child_st = atoi(tok);
	launched = 1;
	outside_pkt = packet_socket();
	if (read_text(SEAL_PATH, seal, sizeof(seal)) != 0)
		snprintf(seal, sizeof(seal), "missing");
	one_line(seal);
	outside = pid;
	printf("ok privacy session inside_packet=%s inside_proc1=%s child=%d\n",
	       errname(pkt_in), errname(proc_in), child_st);
	printf("ok privacy session outside_packet=%s seal=%s\n",
	       errname(outside_pkt), seal);
	if (!observe) {
		if (pkt_in != EPERM)
			reason("inside packet socket was not refused");
		if (proc_in != EPERM)
			reason("inside read of another task was not refused");
		if (child_st != 0)
			reason("a child of the session plane was not refused");
		if (outside_pkt != 0)
			reason("a process outside the plane could not open a packet socket");
		if (strncmp(seal, "unsealed ", 9) != 0 ||
		    strstr(seal, "global=0") == NULL ||
		    strstr(seal, "sessions=1") == NULL)
			reason("the host seal was not an unsealed session plane");
	}
	if (write_all(p2c[1], "go\n", 3) != 0)
		reason("could not release the session child");
	close(p2c[1]);
	fclose(rp);
	waitpid(outside, NULL, 0);

	if (!launched)
		return;
	{
		int i;

		for (i = 0; i < 100; i++) {
			if (read_text(SEAL_PATH, seal, sizeof(seal)) == 0 &&
			    strstr(seal, "sessions=0") != NULL) {
				one_line(seal);
				break;
			}
			usleep(50000);
		}
	}
	outside_pkt = packet_socket();
	one_line(seal);
	printf("ok privacy session released seal=%s outside_packet=%s\n",
	       seal, errname(outside_pkt));
	if (!observe) {
		if (strstr(seal, "global=0") == NULL ||
		    strstr(seal, "sessions=0") == NULL)
			reason("the session plane was not released");
		if (outside_pkt != 0)
			reason("packet sockets stayed refused after the plane exited");
	}
}

static void run_warpctl(const char *self)
{
	pid_t pid;
	int st;

	pid = fork();
	if (pid < 0) {
		reason("warpctl fork failed");
		return;
	}
	if (pid == 0) {
		execl("/bin/warpctl", "warpctl", "session", "--",
		      self, "--inside", (char *)NULL);
		fprintf(stderr, "reason: exec warpctl: %s\n", strerror(errno));
		_exit(127);
	}
	if (waitpid(pid, &st, 0) < 0 || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
		printf("ok privacy warpctl status=%d\n",
		       WIFEXITED(st) ? WEXITSTATUS(st) : -1);
		if (!observe)
			reason("warpctl session did not stay inside the plane");
		return;
	}
	printf("ok privacy warpctl session=enforced\n");
}

static void check_reads(void)
{
	struct read_try uuid_root, uuid_unpriv, uuid_nocap;
	struct read_try asset_unpriv, asset_root, vendor_unpriv;
	struct read_try wifi_unpriv, wifi_root;
	mode_t uuid_mode;
	char restrict_buf[32];
	int have_restrict;

	have_restrict = read_text(RESTRICT_PATH, restrict_buf, sizeof(restrict_buf));
	if (have_restrict != 0) {
		printf("ok privacy dmi_restrict=missing\n");
		if (!observe)
			reason("kernel.dmi_restrict is missing");
	} else {
		one_line(restrict_buf);
		printf("ok privacy dmi_restrict=%s\n", restrict_buf);
		if (!observe && strcmp(restrict_buf, "1") != 0)
			reason("kernel.dmi_restrict does not default to 1");
	}

	uuid_mode = file_mode(DMI_UUID);
	if (uuid_mode == 0) {
		/* QEMU's default tables often have no product UUID. The asset tag
		 * is the other identifying attribute, and the proof guest supplies
		 * a UUID of its own.
		 */
		printf("ok privacy product_uuid absent\n");
	} else {
		if (chmod(DMI_UUID, 0444) != 0) {
			printf("ok privacy product_uuid chmod=%s\n", strerror(errno));
			if (!observe)
				reason("could not make product_uuid world-readable");
		}
		uuid_unpriv = try_read_as(DMI_UUID, 1, 0);
		uuid_root = try_read_as(DMI_UUID, 0, 0);
		uuid_nocap = try_read_as(DMI_UUID, 0, 1);
		report_read("product_uuid", "unpriv", uuid_unpriv);
		report_read("product_uuid", "root", uuid_root);
		report_read("product_uuid", "nocap", uuid_nocap);
		if (!observe) {
			if (uuid_unpriv.open_err != 0 || uuid_unpriv.read_err != EACCES)
				reason("unprivileged product_uuid was not rejected at read");
			if (!allowed_read(uuid_root))
				reason("root could not read product_uuid");
			if (uuid_nocap.open_err != 0 || uuid_nocap.read_err != EACCES)
				reason("uid 0 without CAP_SYS_ADMIN was not rejected at read");
		}
		if (have_restrict == 0) {
			struct read_try opened;

			if (write_text(RESTRICT_PATH, "0\n") != 0) {
				if (!observe)
					reason("root could not clear kernel.dmi_restrict");
			} else {
				opened = try_read_as(DMI_UUID, 1, 0);
				report_read("product_uuid", "unpriv_off", opened);
				if (!observe && !allowed_read(opened))
					reason("clearing dmi_restrict still hid product_uuid");
			}
			if (write_text(RESTRICT_PATH, "1\n") != 0) {
				if (!observe)
					reason("root could not restore kernel.dmi_restrict");
			} else if (!observe) {
				opened = try_read_as(DMI_UUID, 1, 0);
				if (opened.open_err != 0 || opened.read_err != EACCES)
					reason("restored dmi_restrict did not hide product_uuid");
			}
		}
		chmod(DMI_UUID, uuid_mode);
	}

	if (file_mode(DMI_ASSET) == 0) {
		printf("ok privacy chassis_asset_tag absent\n");
		if (!observe && uuid_mode == 0)
			reason("no identifying DMI attribute was present");
	} else {
		asset_unpriv = try_read_as(DMI_ASSET, 1, 0);
		asset_root = try_read_as(DMI_ASSET, 0, 0);
		report_read("chassis_asset_tag", "unpriv", asset_unpriv);
		report_read("chassis_asset_tag", "root", asset_root);
		if (!observe) {
			if (asset_unpriv.open_err != 0 || asset_unpriv.read_err != EACCES)
				reason("unprivileged chassis_asset_tag was not rejected at read");
			if (!allowed_read(asset_root))
				reason("root could not read chassis_asset_tag");
		}
	}

	if (file_mode(DMI_VENDOR) == 0) {
		printf("ok privacy sys_vendor absent\n");
	} else {
		vendor_unpriv = try_read_as(DMI_VENDOR, 1, 0);
		report_read("sys_vendor", "unpriv", vendor_unpriv);
		if (!observe && !allowed_read(vendor_unpriv))
			reason("an identifying-read gate also hid sys_vendor");
	}

	if (file_mode(WIRELESS_PATH) == 0 && access(WIRELESS_PATH, F_OK) != 0) {
		printf("ok privacy wireless absent\n");
		if (!observe)
			reason("/proc/net/wireless is absent");
	} else {
		wifi_unpriv = try_read_as(WIRELESS_PATH, 1, 0);
		wifi_root = try_read_as(WIRELESS_PATH, 0, 0);
		report_read("wireless", "unpriv", wifi_unpriv);
		report_read("wireless", "root", wifi_root);
		if (!observe) {
			if (wifi_unpriv.open_err != 0 || wifi_unpriv.read_err != EACCES)
				reason("unprivileged /proc/net/wireless was not rejected at read");
			if (!allowed_read(wifi_root))
				reason("root could not read /proc/net/wireless");
		}
	}
}

int main(int argc, char **argv)
{
	if (argc == 2 && strcmp(argv[1], "--selftest") == 0) {
		printf("ok privacy selftest\n");
		return 0;
	}
	if (argc == 2 && strcmp(argv[1], "--inside") == 0)
		return run_inside();
	if (argc == 2 && strcmp(argv[1], "--observe") == 0)
		observe = 1;
	else if (argc != 1) {
		fprintf(stderr, "usage: privacy-boundary-test [--observe|--inside|--selftest]\n");
		return 2;
	}

	check_reads();
	run_session();
	run_warpctl(argv[0]);
	if (failures) {
		printf("ok privacy result=fail failures=%d\n", failures);
		return 1;
	}
	printf("ok privacy result=pass\n");
	return 0;
}
