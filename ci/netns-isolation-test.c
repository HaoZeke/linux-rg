// SPDX-License-Identifier: 0BSD
/*
 * Guest test for network-namespace isolation of:
 *   1. request_key("dns_resolver", ...) upcalls, per-task cache, and
 *      CAP_SYS_ADMIN-gated sysctl net_domain_upcall_init_net.
 *   2. Bluetooth AF_BLUETOOTH / BTPROTO_HCI, /dev/vhci controllers,
 *      mgmt index/info isolation, sysfs, debugfs, and /dev/rfkill.
 *
 * Subcommands:
 *   netns-isolation-test dns-server IP PORT LOGFILE
 *       Listen for UDP DNS queries on IP:PORT, record each QNAME in LOGFILE,
 *       and answer with a minimal valid DNS response.
 *   netns-isolation-test run [--observe] LOGFILE
 *       Execute the DNS request_key and Bluetooth vhci isolation probes.
 *       With --observe, report all probe results without failing early
 *       (for before/after comparison on unpatched kernels).
 *
 * When invoked via argv[0] ending in "/request-key", acts as the
 * /sbin/request-key upcall helper: describes the key, sends a real UDP DNS
 * query for its description to 198.51.100.2:53, and instantiates the key.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/capability.h>
#include <linux/keyctl.h>
#include <linux/rfkill.h>
#include <netinet/in.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define DNS_UNDERLAY_IP		"198.51.100.2"
#define DNS_UNDERLAY_PORT	53

#define AF_BLUETOOTH_VAL	31
#define BTPROTO_L2CAP_VAL	0
#define BTPROTO_HCI_VAL		1

#define HCI_DEV_NONE_VAL	0xffff
#define HCI_CHANNEL_RAW_VAL	0
#define HCI_CHANNEL_USER_VAL	1
#define HCI_CHANNEL_MONITOR_VAL	2
#define HCI_CHANNEL_CONTROL_VAL	3

#define HCI_COMMAND_PKT_VAL	0x01
#define HCI_EVENT_PKT_VAL	0x04
#define HCI_VENDOR_PKT_VAL	0xff
#define HCI_PRIMARY_OPCODE	0x00
#define HCI_QUIRK_RAW_OPCODE	0x80

#define HCIGETDEVLIST_IOCTL	_IOR('H', 210, int)
#define HCIGETDEVINFO_IOCTL	_IOR('H', 211, int)

#define HCI_MON_NEW_INDEX_VAL	0

#define MGMT_INDEX_NONE_VAL		0xffff
#define MGMT_OP_READ_INDEX_LIST_VAL	0x0003
#define MGMT_OP_READ_INFO_VAL		0x0004
#define MGMT_OP_SET_EXP_FEATURE_VAL	0x004a
#define MGMT_EV_CMD_COMPLETE_VAL	0x0001
#define MGMT_EV_CMD_STATUS_VAL		0x0002
#define MGMT_STATUS_SUCCESS_VAL		0x00
#define MGMT_STATUS_INVALID_INDEX_VAL	0x11
#define MGMT_STATUS_PERM_DENIED_VAL	0x14

struct bt_sockaddr_hci {
	sa_family_t hci_family;
	unsigned short hci_dev;
	unsigned short hci_channel;
};

struct bt_dev_req {
	uint16_t dev_id;
	uint32_t dev_opt;
};

struct bt_dev_list_req {
	uint16_t dev_num;
	struct bt_dev_req dev_req[32];
};

struct bt_dev_stats {
	uint32_t err_rx, err_tx, cmd_tx, evt_rx;
	uint32_t acl_tx, acl_rx, sco_tx, sco_rx;
	uint32_t byte_rx, byte_tx;
};

struct bt_dev_info {
	uint16_t dev_id;
	char name[8];
	uint8_t bdaddr[6];
	uint32_t flags;
	uint8_t type;
	uint8_t features[8];
	uint32_t pkt_type;
	uint32_t link_policy;
	uint32_t link_mode;
	uint16_t acl_mtu;
	uint16_t acl_pkts;
	uint16_t sco_mtu;
	uint16_t sco_pkts;
	struct bt_dev_stats stat;
};

struct bt_mon_hdr {
	uint16_t opcode;
	uint16_t index;
	uint16_t len;
} __attribute__((packed));

struct bt_mgmt_hdr {
	uint16_t opcode;
	uint16_t index;
	uint16_t len;
} __attribute__((packed));

struct bt_mgmt_ev_cmd_complete {
	uint16_t opcode;
	uint8_t status;
} __attribute__((packed));

struct bt_mgmt_ev_cmd_status {
	uint16_t opcode;
	uint8_t status;
} __attribute__((packed));

static volatile sig_atomic_t stop_server;

static void handle_term(int sig)
{
	(void)sig;
	stop_server = 1;
}

static long sys_add_key(const char *type, const char *desc,
			const void *payload, size_t plen, int32_t ringid)
{
	return syscall(__NR_add_key, type, desc, payload, plen, ringid);
}

static long sys_request_key(const char *type, const char *desc,
			    const char *callout, int32_t destringid)
{
	return syscall(__NR_request_key, type, desc, callout, destringid);
}

static long sys_keyctl(int cmd, unsigned long a2, unsigned long a3,
		       unsigned long a4, unsigned long a5)
{
	return syscall(__NR_keyctl, cmd, a2, a3, a4, a5);
}

static void write_pipe_exact(int fd, const void *buf, size_t len)
{
	const uint8_t *p = buf;

	while (len > 0) {
		ssize_t n = write(fd, p, len);

		if (n <= 0) {
			if (n < 0 && errno == EINTR)
				continue;
			break;
		}
		p += n;
		len -= (size_t)n;
	}
}

static bool read_pipe_exact(int fd, void *buf, size_t len)
{
	uint8_t *p = buf;

	while (len > 0) {
		ssize_t n = read(fd, p, len);

		if (n <= 0) {
			if (n < 0 && errno == EINTR)
				continue;
			return false;
		}
		p += n;
		len -= (size_t)n;
	}
	return true;
}

static size_t encode_dns_query(uint8_t *buf, size_t cap, const char *name)
{
	size_t pos = 12;
	const char *p = name;

	if (cap < 32)
		return 0;
	memset(buf, 0, 12);
	buf[0] = 0x12;
	buf[1] = 0x34;
	buf[2] = 0x01; /* RD */
	buf[5] = 0x01; /* QDCOUNT = 1 */

	while (*p) {
		const char *dot = strchr(p, '.');
		size_t len = dot ? (size_t)(dot - p) : strlen(p);

		if (len == 0 || len > 63 || pos + 1 + len + 5 > cap)
			return 0;
		buf[pos++] = (uint8_t)len;
		memcpy(buf + pos, p, len);
		pos += len;
		p = dot ? dot + 1 : p + len;
	}
	buf[pos++] = 0;
	buf[pos++] = 0;
	buf[pos++] = 1; /* QTYPE = A */
	buf[pos++] = 0;
	buf[pos++] = 1; /* QCLASS = IN */
	return pos;
}

static bool decode_dns_qname(const uint8_t *pkt, size_t len,
			     char *out, size_t out_cap)
{
	size_t pos = 12, opos = 0;

	if (len < 17 || out_cap < 2)
		return false;
	while (pos < len) {
		uint8_t llen = pkt[pos++];

		if (llen == 0)
			break;
		if (llen > 63 || pos + llen > len)
			return false;
		if (opos && opos + 1 < out_cap)
			out[opos++] = '.';
		if (opos + llen >= out_cap)
			return false;
		memcpy(out + opos, pkt + pos, llen);
		opos += llen;
		pos += llen;
	}
	out[opos] = '\0';
	return opos > 0;
}

static int run_request_key_helper(int argc, char **argv)
{
	int32_t key_id;
	char desc[512];
	char *host;
	uint8_t qbuf[512], rbuf[512];
	size_t qlen;
	int fd;
	struct sockaddr_in dst;
	struct pollfd pfd;
	static const char addr[] = "198.51.100.99";

	if (argc < 3)
		return 1;
	key_id = (int32_t)strtol(argv[2], NULL, 10);
	if (sys_keyctl(KEYCTL_ASSUME_AUTHORITY, (unsigned long)key_id, 0, 0, 0) < 0)
		return 1;

	memset(desc, 0, sizeof(desc));
	if (sys_keyctl(KEYCTL_DESCRIBE, (unsigned long)key_id,
		       (unsigned long)desc, sizeof(desc) - 1, 0) < 0)
		return 1;

	host = strrchr(desc, ';');
	if (!host || !host[1])
		return 1;
	host++;

	qlen = encode_dns_query(qbuf, sizeof(qbuf), host);
	if (qlen == 0)
		return 1;

	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd >= 0) {
		memset(&dst, 0, sizeof(dst));
		dst.sin_family = AF_INET;
		dst.sin_port = htons(DNS_UNDERLAY_PORT);
		if (inet_pton(AF_INET, DNS_UNDERLAY_IP, &dst.sin_addr) == 1) {
			(void)sendto(fd, qbuf, qlen, 0,
				     (struct sockaddr *)&dst, sizeof(dst));
			pfd.fd = fd;
			pfd.events = POLLIN;
			if (poll(&pfd, 1, 200) > 0)
				(void)recv(fd, rbuf, sizeof(rbuf), 0);
		}
		close(fd);
	}

	if (sys_keyctl(KEYCTL_INSTANTIATE, (unsigned long)key_id,
		       (unsigned long)addr, sizeof(addr), 0) < 0)
		return 1;
	return 0;
}

static int run_dns_server(const char *ip, int port, const char *logfile)
{
	int fd, one = 1;
	struct sockaddr_in sa, peer;
	socklen_t plen;
	uint8_t buf[512];
	char qname[256], ready_path[512];
	FILE *logf, *rf;
	struct pollfd pfd;

	signal(SIGTERM, handle_term);
	signal(SIGINT, handle_term);

	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0) {
		perror("dns-server socket");
		return 1;
	}
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons((uint16_t)port);
	if (inet_pton(AF_INET, ip, &sa.sin_addr) != 1 ||
	    bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		perror("dns-server bind");
		close(fd);
		return 1;
	}

	logf = fopen(logfile, "a");
	if (!logf) {
		perror("dns-server log");
		close(fd);
		return 1;
	}
	setvbuf(logf, NULL, _IOLBF, 0);

	snprintf(ready_path, sizeof(ready_path), "%s.ready", logfile);
	rf = fopen(ready_path, "w");
	if (rf) {
		fputs("ready\n", rf);
		fclose(rf);
	}

	pfd.fd = fd;
	pfd.events = POLLIN;
	while (!stop_server) {
		ssize_t n;

		if (poll(&pfd, 1, 100) <= 0)
			continue;
		plen = sizeof(peer);
		n = recvfrom(fd, buf, sizeof(buf), 0,
			     (struct sockaddr *)&peer, &plen);
		if (n < 12)
			continue;
		if (decode_dns_qname(buf, (size_t)n, qname, sizeof(qname)))
			fprintf(logf, "%s\n", qname);
		buf[2] |= 0x80; /* QR = response */
		buf[3] = 0x80;
		(void)sendto(fd, buf, (size_t)n, 0,
			     (struct sockaddr *)&peer, plen);
	}

	fclose(logf);
	close(fd);
	return 0;
}

static int count_log_matches(const char *logfile, const char *qname)
{
	FILE *f = fopen(logfile, "r");
	char line[256];
	int count = 0;

	if (!f)
		return 0;
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		if (strcmp(line, qname) == 0)
			count++;
	}
	fclose(f);
	return count;
}

struct rk_result {
	long serial;
	int err;
	char payload[64];
};

static struct rk_result probe_request_key(bool isolated_netns,
					  const char *name,
					  const char *pre_add_payload)
{
	struct rk_result res;
	int pfd[2];
	pid_t pid;

	memset(&res, 0, sizeof(res));
	res.serial = -1;
	res.err = EIO;

	if (pipe(pfd) < 0)
		return res;

	pid = fork();
	if (pid < 0) {
		close(pfd[0]);
		close(pfd[1]);
		return res;
	}
	if (pid == 0) {
		struct rk_result child;
		long k;

		close(pfd[0]);
		memset(&child, 0, sizeof(child));
		if (isolated_netns && unshare(CLONE_NEWNET) < 0) {
			child.serial = -1;
			child.err = errno;
			write_pipe_exact(pfd[1], &child, sizeof(child));
			_exit(0);
		}
		if (pre_add_payload) {
			k = sys_add_key("dns_resolver", name, pre_add_payload,
					strlen(pre_add_payload) + 1,
					KEY_SPEC_PROCESS_KEYRING);
			if (k < 0) {
				child.serial = -1;
				child.err = errno;
				write_pipe_exact(pfd[1], &child, sizeof(child));
				_exit(0);
			}
		}
		errno = 0;
		k = sys_request_key("dns_resolver", name, "",
				    KEY_SPEC_PROCESS_KEYRING);
		child.serial = k;
		child.err = (k < 0) ? errno : 0;
		if (k >= 0) {
			long r = sys_keyctl(KEYCTL_READ, (unsigned long)k,
					    (unsigned long)child.payload,
					    sizeof(child.payload) - 1, 0);
			if (r >= 0 && (size_t)r < sizeof(child.payload))
				child.payload[r] = '\0';
		}
		write_pipe_exact(pfd[1], &child, sizeof(child));
		close(pfd[1]);
		_exit(0);
	}

	close(pfd[1]);
	(void)read_pipe_exact(pfd[0], &res, sizeof(res));
	close(pfd[0]);
	(void)waitpid(pid, NULL, 0);
	return res;
}

/*
 * Resolve a dns_resolver key in init_net (populating current->cached_requested_key),
 * then switch the SAME task into a fresh netns and re-request the same name.
 */
struct same_task_cache_res {
	long before_serial;
	long after_serial;
	int after_err;
};

static struct same_task_cache_res probe_same_task_setns_cache(const char *name)
{
	struct same_task_cache_res res = { -1, -1, EIO };
	int pfd[2];
	pid_t pid;

	if (pipe(pfd) < 0)
		return res;

	pid = fork();
	if (pid < 0) {
		close(pfd[0]);
		close(pfd[1]);
		return res;
	}
	if (pid == 0) {
		struct same_task_cache_res c = { -1, -1, EIO };

		close(pfd[0]);
		c.before_serial = sys_request_key("dns_resolver", name, "",
						  KEY_SPEC_PROCESS_KEYRING);
		if (c.before_serial >= 0 && unshare(CLONE_NEWNET) == 0) {
			errno = 0;
			c.after_serial = sys_request_key("dns_resolver", name, "",
							 KEY_SPEC_PROCESS_KEYRING);
			c.after_err = (c.after_serial < 0) ? errno : 0;
		} else {
			c.after_err = errno;
		}
		write_pipe_exact(pfd[1], &c, sizeof(c));
		close(pfd[1]);
		_exit(0);
	}

	close(pfd[1]);
	(void)read_pipe_exact(pfd[0], &res, sizeof(res));
	close(pfd[0]);
	(void)waitpid(pid, NULL, 0);
	return res;
}

static int read_int_file(const char *path, int *val)
{
	char buf[32];
	int fd = open(path, O_RDONLY);
	ssize_t n;

	if (fd < 0)
		return -errno;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return -EIO;
	buf[n] = '\0';
	*val = atoi(buf);
	return 0;
}

static int write_str_file(const char *path, const char *s)
{
	int fd = open(path, O_WRONLY);
	ssize_t n;

	if (fd < 0)
		return -errno;
	n = write(fd, s, strlen(s));
	if (n < 0) {
		int e = errno;

		close(fd);
		return -e;
	}
	close(fd);
	return 0;
}

/*
 * Verify capability-less global euid 0 cannot write the sysctl (must get EPERM).
 */
static int probe_capless_euid0_sysctl_write(const char *path)
{
	int pfd[2];
	pid_t pid;
	int err = EIO;

	if (pipe(pfd) < 0)
		return EIO;

	pid = fork();
	if (pid < 0) {
		close(pfd[0]);
		close(pfd[1]);
		return EIO;
	}
	if (pid == 0) {
		struct __user_cap_header_struct hdr = {
			.version = _LINUX_CAPABILITY_VERSION_3,
			.pid = 0,
		};
		struct __user_cap_data_struct data[2];
		int rc = EIO;

		close(pfd[0]);
		memset(data, 0, sizeof(data));
		if (geteuid() == 0 && syscall(__NR_capset, &hdr, data) == 0) {
			int w = write_str_file(path, "1\n");

			rc = (w < 0) ? -w : 0;
		}
		write_pipe_exact(pfd[1], &rc, sizeof(rc));
		close(pfd[1]);
		_exit(0);
	}

	close(pfd[1]);
	(void)read_pipe_exact(pfd[0], &err, sizeof(err));
	close(pfd[0]);
	(void)waitpid(pid, NULL, 0);
	return err;
}

static int create_vhci_opcode(uint8_t opcode, int *out_fd, uint16_t *out_id)
{
	uint8_t cmd[2] = { HCI_VENDOR_PKT_VAL, opcode };
	uint8_t rsp[8];
	struct pollfd pfd;
	ssize_t n;
	int fd;

	fd = open("/dev/vhci", O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return -errno;

	if (write(fd, cmd, sizeof(cmd)) != (ssize_t)sizeof(cmd)) {
		int e = errno;

		close(fd);
		return -e;
	}

	pfd.fd = fd;
	pfd.events = POLLIN;
	if (poll(&pfd, 1, 2000) <= 0) {
		close(fd);
		return -ETIMEDOUT;
	}

	n = read(fd, rsp, sizeof(rsp));
	if (n < 4 || rsp[0] != HCI_VENDOR_PKT_VAL) {
		close(fd);
		return -EIO;
	}

	*out_fd = fd;
	*out_id = (uint16_t)(rsp[2] | ((uint16_t)rsp[3] << 8));
	return 0;
}

/*
 * Minimal HCI command responder so a primary (non-raw) vhci completes
 * hci_power_on / HCI_SETUP and registers as a real mgmt controller.
 */
static void send_hci_cc(int fd, uint16_t opcode, const uint8_t *payload,
			size_t plen)
{
	uint8_t ev[260];

	if (plen > 250)
		return;
	ev[0] = HCI_EVENT_PKT_VAL;
	ev[1] = 0x0e; /* Command Complete */
	ev[2] = (uint8_t)(3 + plen);
	ev[3] = 0x01; /* Num HCI Command Packets */
	ev[4] = (uint8_t)(opcode & 0xff);
	ev[5] = (uint8_t)(opcode >> 8);
	if (plen)
		memcpy(ev + 6, payload, plen);
	write_pipe_exact(fd, ev, 6 + plen);
}

static pid_t start_vhci_emulator(int vhci_fd, uint8_t addr_last_byte)
{
	pid_t pid = fork();

	if (pid != 0)
		return pid;

	signal(SIGTERM, handle_term);
	signal(SIGINT, handle_term);

	struct pollfd pfd = { .fd = vhci_fd, .events = POLLIN };
	uint8_t buf[512];

	while (!stop_server) {
		ssize_t n;
		uint16_t opcode;
		uint8_t rsp[250];

		if (poll(&pfd, 1, 50) <= 0)
			continue;
		n = read(vhci_fd, buf, sizeof(buf));
		if (n < 4 || buf[0] != HCI_COMMAND_PKT_VAL)
			continue;
		opcode = (uint16_t)(buf[1] | ((uint16_t)buf[2] << 8));
		memset(rsp, 0, sizeof(rsp));

		switch (opcode) {
		case 0x1001: /* Read Local Version Information */
			rsp[0] = 0x00;
			rsp[1] = 0x09; /* HCI 5.0 */
			rsp[4] = 0x09; /* LMP 5.0 */
			send_hci_cc(vhci_fd, opcode, rsp, 9);
			break;
		case 0x1002: /* Read Local Supported Commands */
			send_hci_cc(vhci_fd, opcode, rsp, 65);
			break;
		case 0x1003: /* Read Local Supported Features */
			send_hci_cc(vhci_fd, opcode, rsp, 9);
			break;
		case 0x1005: /* Read Buffer Size */
			rsp[1] = 0xfd;
			rsp[2] = 0x03; /* ACL MTU = 1021 */
			rsp[4] = 0x08; /* ACL max pkts = 8 */
			send_hci_cc(vhci_fd, opcode, rsp, 8);
			break;
		case 0x1009: /* Read BD_ADDR */
			rsp[1] = addr_last_byte;
			rsp[2] = 0x05;
			rsp[3] = 0x04;
			rsp[4] = 0x03;
			rsp[5] = 0x02;
			rsp[6] = 0x01;
			send_hci_cc(vhci_fd, opcode, rsp, 7);
			break;
		case 0x0c14: /* Read Local Name */
			memcpy(rsp + 1, "vhci-test", 9);
			send_hci_cc(vhci_fd, opcode, rsp, 249);
			break;
		case 0x0c23: /* Read Class of Device */
			send_hci_cc(vhci_fd, opcode, rsp, 4);
			break;
		case 0x0c25: /* Read Voice Setting */
		case 0x0c18: /* Read Page Timeout */
		case 0x0c12: /* Delete Stored Link Key */
		case 0x080e: /* Read Default Link Policy Settings */
			send_hci_cc(vhci_fd, opcode, rsp, 3);
			break;
		case 0x0c38: /* Read Number of Supported IAC */
			rsp[1] = 0x01;
			send_hci_cc(vhci_fd, opcode, rsp, 2);
			break;
		case 0x0c39: /* Read Current IAC LAP */
			rsp[1] = 0x01;
			rsp[2] = 0x33;
			rsp[3] = 0x8b;
			rsp[4] = 0x9e;
			send_hci_cc(vhci_fd, opcode, rsp, 5);
			break;
		case 0x0c1b: /* Read Page Scan Activity */
		case 0x0c0d: /* Read Stored Link Key */
			send_hci_cc(vhci_fd, opcode, rsp, 5);
			break;
		case 0x0c46: /* Read Page Scan Type */
			send_hci_cc(vhci_fd, opcode, rsp, 2);
			break;
		default:
			send_hci_cc(vhci_fd, opcode, rsp, 1);
			break;
		}
	}
	_exit(0);
}

static int create_netns_fd(int *out_nsfd, pid_t *out_pid)
{
	int pfd[2];
	pid_t pid;
	char ch = 0, path[64];

	if (pipe(pfd) < 0)
		return -errno;

	pid = fork();
	if (pid < 0) {
		int e = errno;

		close(pfd[0]);
		close(pfd[1]);
		return -e;
	}
	if (pid == 0) {
		close(pfd[0]);
		if (unshare(CLONE_NEWNET) < 0)
			_exit(1);
		ch = '1';
		write_pipe_exact(pfd[1], &ch, 1);
		close(pfd[1]);
		for (;;)
			pause();
	}

	close(pfd[1]);
	if (read(pfd[0], &ch, 1) != 1) {
		close(pfd[0]);
		kill(pid, SIGKILL);
		waitpid(pid, NULL, 0);
		return -EIO;
	}
	close(pfd[0]);

	snprintf(path, sizeof(path), "/proc/%d/ns/net", (int)pid);
	*out_nsfd = open(path, O_RDONLY | O_CLOEXEC);
	if (*out_nsfd < 0) {
		int e = errno;

		kill(pid, SIGKILL);
		waitpid(pid, NULL, 0);
		return -e;
	}
	*out_pid = pid;
	return 0;
}

static int mgmt_exchange(int sk, uint16_t opcode, uint16_t index,
			 const void *payload, uint16_t plen,
			 uint8_t *out_status, uint8_t *out_body,
			 size_t *out_blen)
{
	uint8_t tx[64], rx[512];
	struct bt_mgmt_hdr *hdr = (struct bt_mgmt_hdr *)tx;
	struct pollfd pfd;
	ssize_t n;

	if (sizeof(*hdr) + plen > sizeof(tx))
		return -EINVAL;
	hdr->opcode = opcode;
	hdr->index = index;
	hdr->len = plen;
	if (plen)
		memcpy(tx + sizeof(*hdr), payload, plen);

	if (write(sk, tx, sizeof(*hdr) + plen) < 0)
		return -errno;

	pfd.fd = sk;
	pfd.events = POLLIN;
	for (int tries = 0; tries < 16; tries++) {
		struct bt_mgmt_hdr *rh;

		if (poll(&pfd, 1, 500) <= 0)
			return -ETIMEDOUT;
		n = read(sk, rx, sizeof(rx));
		if (n < (ssize_t)sizeof(*rh))
			return -EIO;
		rh = (struct bt_mgmt_hdr *)rx;
		if (rh->opcode == MGMT_EV_CMD_COMPLETE_VAL &&
		    n >= (ssize_t)(sizeof(*rh) + sizeof(struct bt_mgmt_ev_cmd_complete))) {
			struct bt_mgmt_ev_cmd_complete *cc =
				(struct bt_mgmt_ev_cmd_complete *)(rx + sizeof(*rh));
			if (cc->opcode == opcode) {
				size_t body_off = sizeof(*rh) + sizeof(*cc);
				size_t blen = (size_t)n - body_off;

				*out_status = cc->status;
				if (out_body && out_blen) {
					if (blen > *out_blen)
						blen = *out_blen;
					memcpy(out_body, rx + body_off, blen);
					*out_blen = blen;
				}
				return 0;
			}
		} else if (rh->opcode == MGMT_EV_CMD_STATUS_VAL &&
			   n >= (ssize_t)(sizeof(*rh) + sizeof(struct bt_mgmt_ev_cmd_status))) {
			struct bt_mgmt_ev_cmd_status *cs =
				(struct bt_mgmt_ev_cmd_status *)(rx + sizeof(*rh));
			if (cs->opcode == opcode) {
				*out_status = cs->status;
				if (out_blen)
					*out_blen = 0;
				return 0;
			}
		}
	}
	return -ETIMEDOUT;
}

static bool wait_for_mgmt_index(int nsfd, uint16_t dev_id)
{
	int pfd[2];
	pid_t pid;
	int ready = 0;

	if (pipe(pfd) < 0)
		return false;

	pid = fork();
	if (pid < 0) {
		close(pfd[0]);
		close(pfd[1]);
		return false;
	}
	if (pid == 0) {
		int csk;
		struct bt_sockaddr_hci sa;
		int ok = 0;

		close(pfd[0]);
		if (nsfd >= 0 && setns(nsfd, CLONE_NEWNET) < 0) {
			write_pipe_exact(pfd[1], &ok, sizeof(ok));
			_exit(0);
		}
		csk = socket(AF_BLUETOOTH_VAL, SOCK_RAW, BTPROTO_HCI_VAL);
		if (csk >= 0) {
			memset(&sa, 0, sizeof(sa));
			sa.hci_family = AF_BLUETOOTH_VAL;
			sa.hci_dev = HCI_DEV_NONE_VAL;
			sa.hci_channel = HCI_CHANNEL_CONTROL_VAL;
			if (bind(csk, (struct sockaddr *)&sa, sizeof(sa)) == 0) {
				for (int i = 0; i < 60; i++) {
					uint8_t status = 0xff, body[64];
					size_t blen = sizeof(body);

					if (mgmt_exchange(csk, MGMT_OP_READ_INDEX_LIST_VAL,
							  MGMT_INDEX_NONE_VAL, NULL, 0,
							  &status, body, &blen) == 0 &&
					    status == MGMT_STATUS_SUCCESS_VAL &&
					    blen >= 2) {
						uint16_t cnt = body[0] | (body[1] << 8);

						for (uint16_t j = 0; j < cnt && (size_t)(2 + 2 * j + 2) <= blen; j++) {
							uint16_t id = body[2 + 2 * j] |
								      (body[2 + 2 * j + 1] << 8);
							if (id == dev_id) {
								ok = 1;
								break;
							}
						}
					}
					if (ok)
						break;
					usleep(50000);
				}
			}
			close(csk);
		}
		write_pipe_exact(pfd[1], &ok, sizeof(ok));
		close(pfd[1]);
		_exit(0);
	}

	close(pfd[1]);
	(void)read_pipe_exact(pfd[0], &ready, sizeof(ready));
	close(pfd[0]);
	(void)waitpid(pid, NULL, 0);
	return ready != 0;
}

struct global_if_res {
	int debugfs_mounted;
	int debugfs_has_init_mgmt;
	int debugfs_has_ns1_mgmt;
	int debugfs_has_init_raw;
	int debugfs_has_ns1_raw;
	int debugfs_root_stray;
	int rfkill_has_init_mgmt;
	int rfkill_has_ns1_mgmt;
	int rfkill_has_init_raw;
	int rfkill_has_ns1_raw;
	int rfkill_dev_events;
};

static struct global_if_res probe_debugfs_and_rfkill(uint16_t init_mgmt,
						     uint16_t ns1_mgmt,
						     uint16_t init_raw,
						     uint16_t ns1_raw)
{
	struct global_if_res res;
	int pfd[2];
	pid_t pid;

	memset(&res, 0, sizeof(res));
	if (pipe(pfd) < 0)
		return res;

	pid = fork();
	if (pid < 0) {
		close(pfd[0]);
		close(pfd[1]);
		return res;
	}
	if (pid == 0) {
		struct global_if_res r;
		char mntdir[64], p[128];
		struct stat st;
		DIR *d;

		close(pfd[0]);
		memset(&r, 0, sizeof(r));

		/* Mount debugfs in a private mount namespace */
		snprintf(mntdir, sizeof(mntdir), "/tmp/bt-dbg-%d", (int)getpid());
		if (unshare(CLONE_NEWNS) == 0 && mkdir(mntdir, 0755) == 0) {
			if (mount("debugfs", mntdir, "debugfs", 0, NULL) == 0) {
				r.debugfs_mounted = 1;
				snprintf(p, sizeof(p), "%s/bluetooth/hci%u", mntdir, init_mgmt);
				if (stat(p, &st) == 0)
					r.debugfs_has_init_mgmt = 1;
				snprintf(p, sizeof(p), "%s/bluetooth/hci%u", mntdir, ns1_mgmt);
				if (stat(p, &st) == 0)
					r.debugfs_has_ns1_mgmt = 1;
				snprintf(p, sizeof(p), "%s/bluetooth/hci%u", mntdir, init_raw);
				if (stat(p, &st) == 0)
					r.debugfs_has_init_raw = 1;
				snprintf(p, sizeof(p), "%s/bluetooth/hci%u", mntdir, ns1_raw);
				if (stat(p, &st) == 0)
					r.debugfs_has_ns1_raw = 1;

				/* Verify no stray Bluetooth files leaked to debugfs root */
				static const char *const stray[] = {
					"features", "dut_mode", "inquiry_cache",
					"identity", "force_suspend",
				};
				for (size_t i = 0; i < sizeof(stray) / sizeof(stray[0]); i++) {
					snprintf(p, sizeof(p), "%s/%s", mntdir, stray[i]);
					if (stat(p, &st) == 0)
						r.debugfs_root_stray++;
				}
				umount2(mntdir, MNT_DETACH);
			}
			rmdir(mntdir);
		}

		/* Check /sys/class/rfkill/rfkill* names */
		char n_im[16], n_nm[16], n_ir[16], n_nr[16];

		snprintf(n_im, sizeof(n_im), "hci%u", init_mgmt);
		snprintf(n_nm, sizeof(n_nm), "hci%u", ns1_mgmt);
		snprintf(n_ir, sizeof(n_ir), "hci%u", init_raw);
		snprintf(n_nr, sizeof(n_nr), "hci%u", ns1_raw);

		d = opendir("/sys/class/rfkill");
		if (d) {
			struct dirent *de;

			while ((de = readdir(d)) != NULL) {
				char npath[300], name[64];
				int nfd;
				ssize_t n;

				if (strncmp(de->d_name, "rfkill", 6) != 0)
					continue;
				snprintf(npath, sizeof(npath),
					 "/sys/class/rfkill/%s/name", de->d_name);
				nfd = open(npath, O_RDONLY);
				if (nfd < 0)
					continue;
				n = read(nfd, name, sizeof(name) - 1);
				close(nfd);
				if (n <= 0)
					continue;
				name[n] = '\0';
				name[strcspn(name, "\r\n")] = '\0';
				if (strcmp(name, n_im) == 0)
					r.rfkill_has_init_mgmt = 1;
				if (strcmp(name, n_nm) == 0)
					r.rfkill_has_ns1_mgmt = 1;
				if (strcmp(name, n_ir) == 0)
					r.rfkill_has_init_raw = 1;
				if (strcmp(name, n_nr) == 0)
					r.rfkill_has_ns1_raw = 1;
			}
			closedir(d);
		}

		/* Also read initial events from /dev/rfkill */
		int rfd = open("/dev/rfkill", O_RDONLY | O_NONBLOCK);

		if (rfd >= 0) {
			struct rfkill_event ev;

			while (read(rfd, &ev, sizeof(ev)) >= (ssize_t)RFKILL_EVENT_SIZE_V1) {
				if (ev.type == RFKILL_TYPE_BLUETOOTH)
					r.rfkill_dev_events++;
			}
			close(rfd);
		}

		write_pipe_exact(pfd[1], &r, sizeof(r));
		close(pfd[1]);
		_exit(0);
	}

	close(pfd[1]);
	(void)read_pipe_exact(pfd[0], &res, sizeof(res));
	close(pfd[0]);
	(void)waitpid(pid, NULL, 0);
	return res;
}

struct bt_probe_res {
	int hci_sock_err;
	int l2cap_sock_err;
	int dev_count;
	int sees_init_raw;
	int sees_ns1_raw;
	int sees_init_mgmt;
	int sees_ns1_mgmt;
	int info_init_err;
	int info_ns1_err;
	int bind_init_err;
	int bind_ns1_err;
	int mon_sees_init;
	int mon_sees_ns1;
	int mon_count;
	int mgmt_idx_count;
	int mgmt_sees_init;
	int mgmt_sees_ns1;
	int mgmt_init_status;
	int mgmt_ns1_status;
	int mgmt_exp_status;
	int sysfs_sees_init;
	int sysfs_sees_ns1;
	int sysfs_count;
	int user_roundtrip_ok;
	int init_vhci_rx_leak;
};

static struct bt_probe_res probe_bt_in_netns(int nsfd,
					     uint16_t init_mgmt,
					     uint16_t ns1_mgmt,
					     uint16_t init_raw,
					     uint16_t ns1_raw,
					     bool test_user_rt,
					     int ns1_raw_fd,
					     int init_raw_fd)
{
	struct bt_probe_res res;
	int pfd[2];
	pid_t pid;

	memset(&res, 0, sizeof(res));
	res.hci_sock_err = EIO;
	res.mgmt_idx_count = -1;
	res.mgmt_init_status = -1;
	res.mgmt_ns1_status = -1;
	res.mgmt_exp_status = -1;

	if (pipe(pfd) < 0)
		return res;

	pid = fork();
	if (pid < 0) {
		close(pfd[0]);
		close(pfd[1]);
		return res;
	}
	if (pid == 0) {
		struct bt_probe_res r;
		int sk, l2sk, msk, csk;
		struct bt_dev_list_req dl;
		struct bt_dev_info di;
		struct bt_sockaddr_hci sa;
		char mntdir[64];

		close(pfd[0]);
		memset(&r, 0, sizeof(r));
		r.mgmt_idx_count = -1;
		r.mgmt_init_status = -1;
		r.mgmt_ns1_status = -1;
		r.mgmt_exp_status = -1;

		if (nsfd >= 0 && setns(nsfd, CLONE_NEWNET) < 0) {
			r.hci_sock_err = errno;
			write_pipe_exact(pfd[1], &r, sizeof(r));
			_exit(0);
		}

		/* Check sysfs /sys/class/bluetooth in a private mount ns */
		snprintf(mntdir, sizeof(mntdir), "/tmp/bt-sys-%d", (int)getpid());
		if (unshare(CLONE_NEWNS) == 0 && mkdir(mntdir, 0755) == 0) {
			if (mount("sysfs", mntdir, "sysfs", 0, NULL) == 0) {
				char btdir[96], n_im[16], n_nm[16], n_ir[16], n_nr[16];
				DIR *d;

				snprintf(btdir, sizeof(btdir), "%s/class/bluetooth", mntdir);
				snprintf(n_im, sizeof(n_im), "hci%u", init_mgmt);
				snprintf(n_nm, sizeof(n_nm), "hci%u", ns1_mgmt);
				snprintf(n_ir, sizeof(n_ir), "hci%u", init_raw);
				snprintf(n_nr, sizeof(n_nr), "hci%u", ns1_raw);
				d = opendir(btdir);
				if (d) {
					struct dirent *de;

					while ((de = readdir(d)) != NULL) {
						if (de->d_name[0] == '.')
							continue;
						r.sysfs_count++;
						if (strcmp(de->d_name, n_im) == 0 ||
						    strcmp(de->d_name, n_ir) == 0)
							r.sysfs_sees_init = 1;
						if (strcmp(de->d_name, n_nm) == 0 ||
						    strcmp(de->d_name, n_nr) == 0)
							r.sysfs_sees_ns1 = 1;
					}
					closedir(d);
				}
				umount2(mntdir, MNT_DETACH);
			}
			rmdir(mntdir);
		}

		errno = 0;
		l2sk = socket(AF_BLUETOOTH_VAL, SOCK_SEQPACKET, BTPROTO_L2CAP_VAL);
		r.l2cap_sock_err = (l2sk < 0) ? errno : 0;
		if (l2sk >= 0)
			close(l2sk);

		errno = 0;
		sk = socket(AF_BLUETOOTH_VAL, SOCK_RAW, BTPROTO_HCI_VAL);
		r.hci_sock_err = (sk < 0) ? errno : 0;
		if (sk < 0) {
			write_pipe_exact(pfd[1], &r, sizeof(r));
			close(pfd[1]);
			_exit(0);
		}

		/* HCIGETDEVLIST */
		memset(&dl, 0, sizeof(dl));
		dl.dev_num = 32;
		if (ioctl(sk, HCIGETDEVLIST_IOCTL, &dl) == 0) {
			r.dev_count = dl.dev_num;
			for (uint16_t i = 0; i < dl.dev_num; i++) {
				uint16_t id = dl.dev_req[i].dev_id;

				if (id == init_raw)
					r.sees_init_raw = 1;
				if (id == ns1_raw)
					r.sees_ns1_raw = 1;
				if (id == init_mgmt)
					r.sees_init_mgmt = 1;
				if (id == ns1_mgmt)
					r.sees_ns1_mgmt = 1;
			}
		}

		/* HCIGETDEVINFO for init_raw and ns1_raw */
		memset(&di, 0, sizeof(di));
		di.dev_id = init_raw;
		errno = 0;
		r.info_init_err = (ioctl(sk, HCIGETDEVINFO_IOCTL, &di) < 0) ? errno : 0;

		memset(&di, 0, sizeof(di));
		di.dev_id = ns1_raw;
		errno = 0;
		r.info_ns1_err = (ioctl(sk, HCIGETDEVINFO_IOCTL, &di) < 0) ? errno : 0;

		/* bind(HCI_CHANNEL_RAW) for init_raw and ns1_raw */
		{
			int bsk = socket(AF_BLUETOOTH_VAL, SOCK_RAW, BTPROTO_HCI_VAL);

			if (bsk >= 0) {
				memset(&sa, 0, sizeof(sa));
				sa.hci_family = AF_BLUETOOTH_VAL;
				sa.hci_dev = init_raw;
				sa.hci_channel = HCI_CHANNEL_RAW_VAL;
				errno = 0;
				r.bind_init_err = (bind(bsk, (struct sockaddr *)&sa,
							sizeof(sa)) < 0) ? errno : 0;
				close(bsk);
			}
		}
		{
			int bsk = socket(AF_BLUETOOTH_VAL, SOCK_RAW, BTPROTO_HCI_VAL);

			if (bsk >= 0) {
				memset(&sa, 0, sizeof(sa));
				sa.hci_family = AF_BLUETOOTH_VAL;
				sa.hci_dev = ns1_raw;
				sa.hci_channel = HCI_CHANNEL_RAW_VAL;
				errno = 0;
				r.bind_ns1_err = (bind(bsk, (struct sockaddr *)&sa,
						       sizeof(sa)) < 0) ? errno : 0;
				close(bsk);
			}
		}

		/* HCI_CHANNEL_MONITOR replay */
		msk = socket(AF_BLUETOOTH_VAL, SOCK_RAW, BTPROTO_HCI_VAL);
		if (msk >= 0) {
			memset(&sa, 0, sizeof(sa));
			sa.hci_family = AF_BLUETOOTH_VAL;
			sa.hci_dev = HCI_DEV_NONE_VAL;
			sa.hci_channel = HCI_CHANNEL_MONITOR_VAL;
			if (bind(msk, (struct sockaddr *)&sa, sizeof(sa)) == 0) {
				struct pollfd mp = { .fd = msk, .events = POLLIN };
				uint8_t mbuf[256];

				while (poll(&mp, 1, 50) > 0) {
					ssize_t n = read(msk, mbuf, sizeof(mbuf));
					struct bt_mon_hdr *mh;

					if (n < (ssize_t)sizeof(*mh))
						break;
					mh = (struct bt_mon_hdr *)mbuf;
					if (mh->opcode == HCI_MON_NEW_INDEX_VAL) {
						r.mon_count++;
						if (mh->index == init_mgmt || mh->index == init_raw)
							r.mon_sees_init = 1;
						if (mh->index == ns1_mgmt || mh->index == ns1_raw)
							r.mon_sees_ns1 = 1;
					}
				}
			}
			close(msk);
		}

		/* HCI_CHANNEL_CONTROL (mgmt) on configured primary vhci devices */
		csk = socket(AF_BLUETOOTH_VAL, SOCK_RAW, BTPROTO_HCI_VAL);
		if (csk >= 0) {
			memset(&sa, 0, sizeof(sa));
			sa.hci_family = AF_BLUETOOTH_VAL;
			sa.hci_dev = HCI_DEV_NONE_VAL;
			sa.hci_channel = HCI_CHANNEL_CONTROL_VAL;
			if (bind(csk, (struct sockaddr *)&sa, sizeof(sa)) == 0) {
				uint8_t status = 0xff, body[64];
				size_t blen = sizeof(body);

				if (mgmt_exchange(csk, MGMT_OP_READ_INDEX_LIST_VAL,
						  MGMT_INDEX_NONE_VAL, NULL, 0,
						  &status, body, &blen) == 0 &&
				    status == MGMT_STATUS_SUCCESS_VAL &&
				    blen >= 2) {
					uint16_t cnt = body[0] | (body[1] << 8);

					r.mgmt_idx_count = cnt;
					for (uint16_t j = 0; j < cnt && (size_t)(2 + 2 * j + 2) <= blen; j++) {
						uint16_t id = body[2 + 2 * j] |
							      (body[2 + 2 * j + 1] << 8);
						if (id == init_mgmt)
							r.mgmt_sees_init = 1;
						if (id == ns1_mgmt)
							r.mgmt_sees_ns1 = 1;
					}
				}

				status = 0xff;
				if (mgmt_exchange(csk, MGMT_OP_READ_INFO_VAL,
						  init_mgmt, NULL, 0,
						  &status, NULL, NULL) == 0) {
					r.mgmt_init_status = status;
				}

				status = 0xff;
				if (mgmt_exchange(csk, MGMT_OP_READ_INFO_VAL,
						  ns1_mgmt, NULL, 0,
						  &status, NULL, NULL) == 0) {
					r.mgmt_ns1_status = status;
				}

				uint8_t exp_cp[17];

				memset(exp_cp, 0, sizeof(exp_cp));
				status = 0xff;
				if (mgmt_exchange(csk, MGMT_OP_SET_EXP_FEATURE_VAL,
						  MGMT_INDEX_NONE_VAL, exp_cp,
						  sizeof(exp_cp), &status,
						  NULL, NULL) == 0) {
					r.mgmt_exp_status = status;
				}
			}
			close(csk);
		}

		/* HCI_CHANNEL_USER packet round-trip on ns1's raw vhci */
		if (test_user_rt && ns1_raw_fd >= 0 && init_raw_fd >= 0) {
			int usk = socket(AF_BLUETOOTH_VAL, SOCK_RAW, BTPROTO_HCI_VAL);

			if (usk >= 0) {
				memset(&sa, 0, sizeof(sa));
				sa.hci_family = AF_BLUETOOTH_VAL;
				sa.hci_dev = ns1_raw;
				sa.hci_channel = HCI_CHANNEL_USER_VAL;
				if (bind(usk, (struct sockaddr *)&sa, sizeof(sa)) == 0) {
					static const uint8_t hci_reset[4] = {
						0x01, 0x03, 0x0c, 0x00
					};
					static const uint8_t hci_cc[7] = {
						0x04, 0x0e, 0x04, 0x01,
						0x03, 0x0c, 0x00
					};
					uint8_t rx[32];
					struct pollfd vp = {
						.fd = ns1_raw_fd,
						.events = POLLIN
					};
					struct pollfd ip = {
						.fd = init_raw_fd,
						.events = POLLIN
					};
					struct pollfd up = {
						.fd = usk,
						.events = POLLIN
					};

					if (write(usk, hci_reset, sizeof(hci_reset)) ==
					    (ssize_t)sizeof(hci_reset) &&
					    poll(&vp, 1, 1000) > 0) {
						ssize_t vn = read(ns1_raw_fd, rx, sizeof(rx));

						if (poll(&ip, 1, 50) > 0)
							r.init_vhci_rx_leak = 1;
						if (vn == (ssize_t)sizeof(hci_reset) &&
						    memcmp(rx, hci_reset, sizeof(hci_reset)) == 0 &&
						    write(ns1_raw_fd, hci_cc, sizeof(hci_cc)) ==
						    (ssize_t)sizeof(hci_cc) &&
						    poll(&up, 1, 1000) > 0) {
							ssize_t un = read(usk, rx, sizeof(rx));

							if (un == (ssize_t)sizeof(hci_cc) &&
							    memcmp(rx, hci_cc, sizeof(hci_cc)) == 0)
								r.user_roundtrip_ok = 1;
						}
					}
				}
				close(usk);
			}
		}

		close(sk);
		write_pipe_exact(pfd[1], &r, sizeof(r));
		close(pfd[1]);
		_exit(0);
	}

	close(pfd[1]);
	(void)read_pipe_exact(pfd[0], &res, sizeof(res));
	close(pfd[0]);
	(void)waitpid(pid, NULL, 0);
	return res;
}

static int run_tests(bool observe, const char *logfile)
{
	int fail = 0;
	const char *sysctl_path =
		"/proc/sys/kernel/keys/net_domain_upcall_init_net";
	struct rk_result r1, r2, r3, r4, r5, r6;
	struct same_task_cache_res stc;
	int w1, w2, w3_before, w3_after, w4, w5, w6, wstc;
	int sc_def = -1, sc_inv_rejected = 0, sc_capless_err = -1, sc_after_capless = -1;

	/* ---- Part 1: request_key("dns_resolver", ...) ---- */
	r1 = probe_request_key(false, "init-ok.example", NULL);
	w1 = count_log_matches(logfile, "init-ok.example");
	printf("netns: dns init_net rc=%s payload=%s wire_packets=%d\n",
	       r1.serial >= 0 ? "ok" : strerror(r1.err),
	       r1.payload[0] ? r1.payload : "-", w1);
	if (!observe && (r1.serial < 0 || strcmp(r1.payload, "198.51.100.99") != 0 || w1 != 1)) {
		fprintf(stderr, "reason: init_net dns_resolver request_key failed\n");
		fail = 1;
	}

	r2 = probe_request_key(true, "leak-iso.example", NULL);
	w2 = count_log_matches(logfile, "leak-iso.example");
	printf("netns: dns isolated_netns rc=%s err=%d wire_packets=%d\n",
	       r2.serial >= 0 ? "ok" : strerror(r2.err), r2.err, w2);
	if (!observe && (r2.serial >= 0 || r2.err != ENOKEY || w2 != 0)) {
		fprintf(stderr, "reason: isolated netns dns_resolver leaked (%d packets)\n", w2);
		fail = 1;
	}

	w3_before = count_log_matches(logfile, "init-ok.example");
	r3 = probe_request_key(true, "init-ok.example", NULL);
	w3_after = count_log_matches(logfile, "init-ok.example");
	printf("netns: dns isolated_cross_domain rc=%s err=%d wire_delta=%d\n",
	       r3.serial >= 0 ? "ok" : strerror(r3.err), r3.err,
	       w3_after - w3_before);
	if (!observe && (r3.serial >= 0 || r3.err != ENOKEY || w3_after != w3_before)) {
		fprintf(stderr, "reason: isolated netns cross-domain lookup leaked\n");
		fail = 1;
	}

	/* Same-task per-task cache isolation across unshare(CLONE_NEWNET) */
	stc = probe_same_task_setns_cache("same-task-cache.example");
	wstc = count_log_matches(logfile, "same-task-cache.example");
	printf("netns: dns same_task_netns_cache before_ok=%d after_ok=%d after_err=%d wire_packets=%d\n",
	       stc.before_serial >= 0 ? 1 : 0, stc.after_serial >= 0 ? 1 : 0,
	       stc.after_err, wstc);
	if (!observe && (stc.before_serial < 0 || stc.after_serial >= 0 ||
			 stc.after_err != ENOKEY || wstc != 1)) {
		fprintf(stderr, "reason: same-task cached_requested_key bypassed netns isolation\n");
		fail = 1;
	}

	r4 = probe_request_key(true, "local-cached.example", "192.0.2.42");
	w4 = count_log_matches(logfile, "local-cached.example");
	printf("netns: dns isolated_local_cached rc=%s payload=%s wire_packets=%d\n",
	       r4.serial >= 0 ? "ok" : strerror(r4.err),
	       r4.payload[0] ? r4.payload : "-", w4);
	if (!observe && (r4.serial < 0 || strcmp(r4.payload, "192.0.2.42") != 0 || w4 != 0)) {
		fprintf(stderr, "reason: isolated netns local cached dns_resolver failed\n");
		fail = 1;
	}

	if (read_int_file(sysctl_path, &sc_def) == 0) {
		sc_capless_err = probe_capless_euid0_sysctl_write(sysctl_path);
		(void)read_int_file(sysctl_path, &sc_after_capless);
		if (write_str_file(sysctl_path, "2\n") < 0)
			sc_inv_rejected = 1;
		(void)write_str_file(sysctl_path, "1\n");
		r5 = probe_request_key(true, "optin-iso.example", NULL);
		w5 = count_log_matches(logfile, "optin-iso.example");
		(void)write_str_file(sysctl_path, "0\n");
		r6 = probe_request_key(true, "post-reset-iso.example", NULL);
		w6 = count_log_matches(logfile, "post-reset-iso.example");
		printf("netns: dns sysctl default=%d capless_euid0_err=%d capless_val=%d invalid_rejected=%d optin_wire=%d restored_wire=%d\n",
		       sc_def, sc_capless_err, sc_after_capless, sc_inv_rejected, w5, w6);
		if (!observe && (sc_def != 0 || sc_capless_err != EPERM ||
				 sc_after_capless != 0 || !sc_inv_rejected ||
				 r5.serial < 0 || w5 != 1 ||
				 r6.serial >= 0 || r6.err != ENOKEY || w6 != 0)) {
			fprintf(stderr, "reason: dns sysctl net_domain_upcall_init_net check failed\n");
			fail = 1;
		}
	} else {
		printf("netns: dns sysctl present=0\n");
		if (!observe) {
			fprintf(stderr, "reason: missing %s\n", sysctl_path);
			fail = 1;
		}
	}

	/* ---- Part 2: Bluetooth AF_BLUETOOTH / hci_vhci ---- */
	int vhci_init_mgmt_fd = -1, vhci_ns1_mgmt_fd = -1;
	int vhci_init_raw_fd = -1, vhci_ns1_raw_fd = -1;
	uint16_t dev_init_mgmt = 0xffff, dev_ns1_mgmt = 0xffff;
	uint16_t dev_init_raw = 0xffff, dev_ns1_raw = 0xffff;
	pid_t emu_init_pid = -1, emu_ns1_pid = -1;
	int ns1_fd = -1, ns2_fd = -1;
	pid_t ns1_pid = -1, ns2_pid = -1;
	int init_nsfd = open("/proc/self/ns/net", O_RDONLY | O_CLOEXEC);

	if (init_nsfd < 0 ||
	    create_vhci_opcode(HCI_PRIMARY_OPCODE, &vhci_init_mgmt_fd, &dev_init_mgmt) < 0 ||
	    create_vhci_opcode(HCI_QUIRK_RAW_OPCODE, &vhci_init_raw_fd, &dev_init_raw) < 0 ||
	    create_netns_fd(&ns1_fd, &ns1_pid) < 0 ||
	    create_netns_fd(&ns2_fd, &ns2_pid) < 0) {
		fprintf(stderr, "reason: failed to set up init vhci/netns fixtures\n");
		fail = 1;
		goto bt_cleanup;
	}
	emu_init_pid = start_vhci_emulator(vhci_init_mgmt_fd, 0xaa);

	/* Open primary + raw /dev/vhci from inside ns1, then return to init_net */
	if (setns(ns1_fd, CLONE_NEWNET) < 0 ||
	    create_vhci_opcode(HCI_PRIMARY_OPCODE, &vhci_ns1_mgmt_fd, &dev_ns1_mgmt) < 0 ||
	    create_vhci_opcode(HCI_QUIRK_RAW_OPCODE, &vhci_ns1_raw_fd, &dev_ns1_raw) < 0 ||
	    setns(init_nsfd, CLONE_NEWNET) < 0) {
		fprintf(stderr, "reason: failed to create vhci inside ns1\n");
		fail = 1;
		goto bt_cleanup;
	}
	emu_ns1_pid = start_vhci_emulator(vhci_ns1_mgmt_fd, 0xbb);

	/* Wait for both primary vhci devices to complete hci_power_on / mgmt setup */
	bool init_mgmt_ready = wait_for_mgmt_index(-1, dev_init_mgmt);
	bool ns1_mgmt_ready = wait_for_mgmt_index(ns1_fd, dev_ns1_mgmt);

	printf("netns: bt created init_mgmt=hci%u(ready=%d) init_raw=hci%u ns1_mgmt=hci%u(ready=%d) ns1_raw=hci%u\n",
	       dev_init_mgmt, init_mgmt_ready ? 1 : 0, dev_init_raw,
	       dev_ns1_mgmt, ns1_mgmt_ready ? 1 : 0, dev_ns1_raw);
	if (!observe && (!init_mgmt_ready || !ns1_mgmt_ready)) {
		fprintf(stderr, "reason: primary vhci controllers did not complete mgmt setup\n");
		fail = 1;
	}

	/* Probe global debugfs & rfkill exposure (F-01, F-02) */
	struct global_if_res gif = probe_debugfs_and_rfkill(dev_init_mgmt, dev_ns1_mgmt,
							    dev_init_raw, dev_ns1_raw);
	printf("netns: bt global_if debugfs_mnt=%d dbg_init_mgmt=%d dbg_ns1_mgmt=%d dbg_init_raw=%d dbg_ns1_raw=%d dbg_stray=%d rfkill_init_mgmt=%d rfkill_ns1_mgmt=%d rfkill_init_raw=%d rfkill_ns1_raw=%d rfkill_ev=%d\n",
	       gif.debugfs_mounted, gif.debugfs_has_init_mgmt, gif.debugfs_has_ns1_mgmt,
	       gif.debugfs_has_init_raw, gif.debugfs_has_ns1_raw, gif.debugfs_root_stray,
	       gif.rfkill_has_init_mgmt, gif.rfkill_has_ns1_mgmt,
	       gif.rfkill_has_init_raw, gif.rfkill_has_ns1_raw, gif.rfkill_dev_events);
	if (!observe && (!gif.debugfs_mounted || !gif.debugfs_has_init_mgmt ||
			 !gif.debugfs_has_init_raw || gif.debugfs_has_ns1_mgmt ||
			 gif.debugfs_has_ns1_raw || gif.debugfs_root_stray != 0 ||
			 !gif.rfkill_has_init_mgmt || !gif.rfkill_has_init_raw ||
			 gif.rfkill_has_ns1_mgmt || gif.rfkill_has_ns1_raw)) {
		fprintf(stderr, "reason: global debugfs or rfkill leaked non-init_net vhci\n");
		fail = 1;
	}

	struct bt_probe_res b_init = probe_bt_in_netns(-1, dev_init_mgmt, dev_ns1_mgmt,
						       dev_init_raw, dev_ns1_raw,
						       false, -1, -1);
	struct bt_probe_res b_ns1 = probe_bt_in_netns(ns1_fd, dev_init_mgmt, dev_ns1_mgmt,
						      dev_init_raw, dev_ns1_raw,
						      true, vhci_ns1_raw_fd,
						      vhci_init_raw_fd);
	struct bt_probe_res b_ns2 = probe_bt_in_netns(ns2_fd, dev_init_mgmt, dev_ns1_mgmt,
						      dev_init_raw, dev_ns1_raw,
						      false, -1, -1);

	printf("netns: bt init_net hci_err=%d l2cap_err=%d devs=%d sees_init=%d sees_ns1=%d info_ns1_err=%d bind_ns1_err=%d mon_devs=%d mon_ns1=%d mgmt_idx=%d mgmt_init=%d mgmt_ns1=%d mgmt_init_st=0x%x mgmt_ns1_st=0x%x sysfs=%d sysfs_ns1=%d\n",
	       b_init.hci_sock_err, b_init.l2cap_sock_err, b_init.dev_count,
	       (b_init.sees_init_mgmt && b_init.sees_init_raw) ? 1 : 0,
	       (b_init.sees_ns1_mgmt || b_init.sees_ns1_raw) ? 1 : 0,
	       b_init.info_ns1_err, b_init.bind_ns1_err,
	       b_init.mon_count, b_init.mon_sees_ns1,
	       b_init.mgmt_idx_count, b_init.mgmt_sees_init, b_init.mgmt_sees_ns1,
	       b_init.mgmt_init_status, b_init.mgmt_ns1_status,
	       b_init.sysfs_count, b_init.sysfs_sees_ns1);

	printf("netns: bt ns1 hci_err=%d l2cap_err=%d devs=%d sees_init=%d sees_ns1=%d info_init_err=%d info_ns1_err=%d bind_init_err=%d bind_ns1_err=%d mon_devs=%d mon_init=%d mon_ns1=%d mgmt_idx=%d mgmt_init=%d mgmt_ns1=%d mgmt_init_st=0x%x mgmt_ns1_st=0x%x mgmt_exp_st=0x%x sysfs=%d sysfs_init=%d sysfs_ns1=%d user_rt=%d init_leak=%d\n",
	       b_ns1.hci_sock_err, b_ns1.l2cap_sock_err, b_ns1.dev_count,
	       (b_ns1.sees_init_mgmt || b_ns1.sees_init_raw) ? 1 : 0,
	       (b_ns1.sees_ns1_mgmt && b_ns1.sees_ns1_raw) ? 1 : 0,
	       b_ns1.info_init_err, b_ns1.info_ns1_err,
	       b_ns1.bind_init_err, b_ns1.bind_ns1_err,
	       b_ns1.mon_count, b_ns1.mon_sees_init, b_ns1.mon_sees_ns1,
	       b_ns1.mgmt_idx_count, b_ns1.mgmt_sees_init, b_ns1.mgmt_sees_ns1,
	       b_ns1.mgmt_init_status, b_ns1.mgmt_ns1_status,
	       b_ns1.mgmt_exp_status, b_ns1.sysfs_count,
	       b_ns1.sysfs_sees_init, b_ns1.sysfs_sees_ns1,
	       b_ns1.user_roundtrip_ok, b_ns1.init_vhci_rx_leak);

	printf("netns: bt ns2 hci_err=%d l2cap_err=%d devs=%d sees_init=%d sees_ns1=%d info_init_err=%d info_ns1_err=%d bind_init_err=%d bind_ns1_err=%d mon_devs=%d mgmt_idx=%d mgmt_init_st=0x%x mgmt_ns1_st=0x%x sysfs=%d\n",
	       b_ns2.hci_sock_err, b_ns2.l2cap_sock_err, b_ns2.dev_count,
	       (b_ns2.sees_init_mgmt || b_ns2.sees_init_raw) ? 1 : 0,
	       (b_ns2.sees_ns1_mgmt || b_ns2.sees_ns1_raw) ? 1 : 0,
	       b_ns2.info_init_err, b_ns2.info_ns1_err,
	       b_ns2.bind_init_err, b_ns2.bind_ns1_err,
	       b_ns2.mon_count, b_ns2.mgmt_idx_count,
	       b_ns2.mgmt_init_status, b_ns2.mgmt_ns1_status, b_ns2.sysfs_count);

	if (!observe) {
		if (b_init.hci_sock_err != 0 || b_init.l2cap_sock_err != 0 ||
		    b_init.dev_count != 2 || !b_init.sees_init_mgmt || !b_init.sees_init_raw ||
		    b_init.sees_ns1_mgmt || b_init.sees_ns1_raw ||
		    b_init.info_ns1_err != ENODEV || b_init.bind_ns1_err != ENODEV ||
		    b_init.mon_count != 2 || b_init.mon_sees_ns1 ||
		    b_init.mgmt_idx_count != 1 || !b_init.mgmt_sees_init || b_init.mgmt_sees_ns1 ||
		    b_init.mgmt_init_status != MGMT_STATUS_SUCCESS_VAL ||
		    b_init.mgmt_ns1_status != MGMT_STATUS_INVALID_INDEX_VAL ||
		    b_init.sysfs_count != 2 || b_init.sysfs_sees_ns1) {
			fprintf(stderr, "reason: init_net Bluetooth isolation check failed\n");
			fail = 1;
		}
		if (b_ns1.hci_sock_err != 0 || b_ns1.l2cap_sock_err != EAFNOSUPPORT ||
		    b_ns1.dev_count != 2 || b_ns1.sees_init_mgmt || b_ns1.sees_init_raw ||
		    !b_ns1.sees_ns1_mgmt || !b_ns1.sees_ns1_raw ||
		    b_ns1.info_init_err != ENODEV || b_ns1.info_ns1_err != 0 ||
		    b_ns1.bind_init_err != ENODEV || b_ns1.bind_ns1_err != 0 ||
		    b_ns1.mon_count != 2 || b_ns1.mon_sees_init || !b_ns1.mon_sees_ns1 ||
		    b_ns1.mgmt_idx_count != 1 || b_ns1.mgmt_sees_init || !b_ns1.mgmt_sees_ns1 ||
		    b_ns1.mgmt_init_status != MGMT_STATUS_INVALID_INDEX_VAL ||
		    b_ns1.mgmt_ns1_status != MGMT_STATUS_SUCCESS_VAL ||
		    b_ns1.mgmt_exp_status != MGMT_STATUS_PERM_DENIED_VAL ||
		    b_ns1.sysfs_count != 2 || b_ns1.sysfs_sees_init || !b_ns1.sysfs_sees_ns1 ||
		    !b_ns1.user_roundtrip_ok || b_ns1.init_vhci_rx_leak) {
			fprintf(stderr, "reason: ns1 Bluetooth vhci isolation check failed\n");
			fail = 1;
		}
		if (b_ns2.hci_sock_err != 0 || b_ns2.l2cap_sock_err != EAFNOSUPPORT ||
		    b_ns2.dev_count != 0 || b_ns2.sees_init_mgmt || b_ns2.sees_init_raw ||
		    b_ns2.sees_ns1_mgmt || b_ns2.sees_ns1_raw ||
		    b_ns2.info_init_err != ENODEV || b_ns2.info_ns1_err != ENODEV ||
		    b_ns2.bind_init_err != ENODEV || b_ns2.bind_ns1_err != ENODEV ||
		    b_ns2.mon_count != 0 || b_ns2.mgmt_idx_count != 0 ||
		    b_ns2.mgmt_init_status != MGMT_STATUS_INVALID_INDEX_VAL ||
		    b_ns2.mgmt_ns1_status != MGMT_STATUS_INVALID_INDEX_VAL ||
		    b_ns2.sysfs_count != 0) {
			fprintf(stderr, "reason: ns2 empty netns Bluetooth isolation check failed\n");
			fail = 1;
		}
	}

bt_cleanup:
	if (emu_init_pid > 0) {
		kill(emu_init_pid, SIGTERM);
		waitpid(emu_init_pid, NULL, 0);
	}
	if (emu_ns1_pid > 0) {
		kill(emu_ns1_pid, SIGTERM);
		waitpid(emu_ns1_pid, NULL, 0);
	}
	if (vhci_ns1_raw_fd >= 0)
		close(vhci_ns1_raw_fd);
	if (vhci_ns1_mgmt_fd >= 0)
		close(vhci_ns1_mgmt_fd);
	if (vhci_init_raw_fd >= 0)
		close(vhci_init_raw_fd);
	if (vhci_init_mgmt_fd >= 0)
		close(vhci_init_mgmt_fd);
	if (ns1_fd >= 0)
		close(ns1_fd);
	if (ns2_fd >= 0)
		close(ns2_fd);
	if (init_nsfd >= 0)
		close(init_nsfd);
	if (ns1_pid > 0) {
		kill(ns1_pid, SIGKILL);
		waitpid(ns1_pid, NULL, 0);
	}
	if (ns2_pid > 0) {
		kill(ns2_pid, SIGKILL);
		waitpid(ns2_pid, NULL, 0);
	}
	return fail;
}

int main(int argc, char **argv)
{
	const char *base = strrchr(argv[0], '/');

	base = base ? base + 1 : argv[0];
	if (strcmp(base, "request-key") == 0)
		return run_request_key_helper(argc, argv);

	if (argc == 5 && strcmp(argv[1], "dns-server") == 0)
		return run_dns_server(argv[2], atoi(argv[3]), argv[4]);

	if (argc == 3 && strcmp(argv[1], "run") == 0)
		return run_tests(false, argv[2]);

	if (argc == 4 && strcmp(argv[1], "run") == 0 &&
	    strcmp(argv[2], "--observe") == 0)
		return run_tests(true, argv[3]);

	fprintf(stderr, "usage: %s dns-server IP PORT LOG | run [--observe] LOG\n",
		argv[0]);
	return 2;
}
