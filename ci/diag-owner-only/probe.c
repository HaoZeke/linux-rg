#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/capability.h>
#include <linux/inet_diag.h>
#include <linux/netlink.h>
#include <linux/sock_diag.h>
#include <netinet/in.h>
#include <sched.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define ROOT_TCP4_PORT  41100
#define ROOT_TCP6_PORT  41101
#define ROOT_UDP4_PORT  41102
#define ROOT_UDP6_PORT  41103

#define U1000_TCP4_PORT 42100
#define U1000_TCP6_PORT 42101
#define U1000_UDP4_PORT 42102
#define U1000_UDP6_PORT 42103

#define U2000_TCP4_PORT 43100

#define UNUSED_TCP4_PORT 44100
#define UNUSED_UDP4_PORT 44102

#define UID_A 1000
#define UID_B 2000

#define SYSCTL_PATH "/proc/sys/net/ipv4/diag_owner_only"

struct proc_counts {
	int root_port;
	int u1000_port;
	int u2000_port;
	int uid0_total;
	int rows_total;
};

struct diag_counts {
	int root_port;
	int u1000_port;
	int u2000_port;
	int uid0_total;
	int msgs_total;
};

struct probe_report {
	struct proc_counts proc_tcp;
	struct proc_counts proc_tcp6;
	struct proc_counts proc_udp;
	struct proc_counts proc_udp6;
	struct proc_counts proc_raw;
	struct diag_counts diag_tcp4;
	struct diag_counts diag_tcp6;
	struct diag_counts diag_udp4;
	struct diag_counts diag_udp6;
	struct diag_counts diag_raw4;
	struct diag_counts diag_compat_tcp4;
	int exact_root_tcp4;
	int exact_root_udp4;
	int exact_u1000_tcp4;
	int destroy_root_tcp4;
	int destroy_unused_tcp4;
	int destroy_root_udp4;
	int destroy_unused_udp4;
	int sysctl_write_errno;
	int diag_mcast_bind_errno;
	int ss_has_root;
	int ss_has_u1000;
	int ss_has_u2000;
	char ss_output[2048];
};

static int failures;

static void check(bool ok, const char *desc)
{
	if (ok) {
		printf("PASS %s\n", desc);
	} else {
		printf("FAIL %s\n", desc);
		failures++;
	}
	fflush(stdout);
}

static int parse_proc_line(const char *line, uint16_t *sport_out, uint32_t *uid_out)
{
	unsigned int sl, sport, dport, st, tr, retrnsmt, uid;
	unsigned long txq, rxq, tm_when;
	char laddr[64], raddr[64];
	int n;

	n = sscanf(line,
		   " %u: %63[0-9A-Fa-f]:%x %63[0-9A-Fa-f]:%x %x %lx:%lx %x:%lx %x %u",
		   &sl, laddr, &sport, raddr, &dport, &st,
		   &txq, &rxq, &tr, &tm_when, &retrnsmt, &uid);
	if (n < 12)
		return -1;
	*sport_out = (uint16_t)sport;
	*uid_out = uid;
	return 0;
}

static int scan_proc_file(const char *path, uint16_t root_port,
			  uint16_t u1000_port, uint16_t u2000_port,
			  struct proc_counts *out)
{
	FILE *f;
	char buf[512];
	int first = 1;

	memset(out, 0, sizeof(*out));
	f = fopen(path, "r");
	if (!f)
		return -errno;

	while (fgets(buf, sizeof(buf), f)) {
		uint16_t sport = 0;
		uint32_t uid = 0;

		if (first) {
			first = 0;
			continue;
		}
		if (parse_proc_line(buf, &sport, &uid) != 0)
			continue;
		out->rows_total++;
		if (uid == 0)
			out->uid0_total++;
		if (root_port && sport == root_port)
			out->root_port++;
		if (u1000_port && sport == u1000_port)
			out->u1000_port++;
		if (u2000_port && sport == u2000_port)
			out->u2000_port++;
	}
	fclose(f);
	return 0;
}

static int inet_diag_dump_query(uint8_t family, uint8_t proto,
				uint16_t root_port, uint16_t u1000_port,
				uint16_t u2000_port, struct diag_counts *out)
{
	struct {
		struct nlmsghdr nlh;
		struct inet_diag_req_v2 req;
	} msg;
	struct sockaddr_nl nladdr;
	unsigned char buf[16384];
	int fd, ret = 0;

	memset(out, 0, sizeof(*out));
	fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_SOCK_DIAG);
	if (fd < 0)
		return -errno;

	memset(&nladdr, 0, sizeof(nladdr));
	nladdr.nl_family = AF_NETLINK;

	memset(&msg, 0, sizeof(msg));
	msg.nlh.nlmsg_len = sizeof(msg);
	msg.nlh.nlmsg_type = SOCK_DIAG_BY_FAMILY;
	msg.nlh.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
	msg.nlh.nlmsg_seq = 1;
	msg.req.sdiag_family = family;
	msg.req.sdiag_protocol = proto;
	msg.req.idiag_states = ~0U;

	if (sendto(fd, &msg, sizeof(msg), 0,
		   (struct sockaddr *)&nladdr, sizeof(nladdr)) < 0) {
		ret = -errno;
		goto out;
	}

	for (;;) {
		ssize_t n = recv(fd, buf, sizeof(buf), 0);
		struct nlmsghdr *nlh;
		unsigned int rem;

		if (n < 0) {
			ret = -errno;
			goto out;
		}
		if (n == 0)
			break;
		rem = (unsigned int)n;
		for (nlh = (struct nlmsghdr *)buf; NLMSG_OK(nlh, rem);
		     nlh = NLMSG_NEXT(nlh, rem)) {
			if (nlh->nlmsg_type == NLMSG_DONE)
				goto out;
			if (nlh->nlmsg_type == NLMSG_ERROR) {
				struct nlmsgerr *err = NLMSG_DATA(nlh);

				ret = err->error;
				goto out;
			}
			if (nlh->nlmsg_type == SOCK_DIAG_BY_FAMILY &&
			    NLMSG_PAYLOAD(nlh, 0) >= sizeof(struct inet_diag_msg)) {
				struct inet_diag_msg *r = NLMSG_DATA(nlh);
				uint16_t sport = ntohs(r->id.idiag_sport);

				out->msgs_total++;
				if (r->idiag_uid == 0)
					out->uid0_total++;
				if (root_port && sport == root_port)
					out->root_port++;
				if (u1000_port && sport == u1000_port)
					out->u1000_port++;
				if (u2000_port && sport == u2000_port)
					out->u2000_port++;
			}
		}
	}

out:
	close(fd);
	return ret;
}

static int tcp_diag_compat_dump(uint16_t root_port, uint16_t u1000_port,
				uint16_t u2000_port, struct diag_counts *out)
{
	struct {
		struct nlmsghdr nlh;
		struct inet_diag_req req;
	} msg;
	struct sockaddr_nl nladdr;
	unsigned char buf[16384];
	int fd, ret = 0;

	memset(out, 0, sizeof(*out));
	fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_SOCK_DIAG);
	if (fd < 0)
		return -errno;

	memset(&nladdr, 0, sizeof(nladdr));
	nladdr.nl_family = AF_NETLINK;

	memset(&msg, 0, sizeof(msg));
	msg.nlh.nlmsg_len = sizeof(msg);
	msg.nlh.nlmsg_type = TCPDIAG_GETSOCK;
	msg.nlh.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
	msg.nlh.nlmsg_seq = 2;
	msg.req.idiag_family = AF_INET;
	msg.req.idiag_states = ~0U;

	if (sendto(fd, &msg, sizeof(msg), 0,
		   (struct sockaddr *)&nladdr, sizeof(nladdr)) < 0) {
		ret = -errno;
		goto out;
	}

	for (;;) {
		ssize_t n = recv(fd, buf, sizeof(buf), 0);
		struct nlmsghdr *nlh;
		unsigned int rem;

		if (n < 0) {
			ret = -errno;
			goto out;
		}
		if (n == 0)
			break;
		rem = (unsigned int)n;
		for (nlh = (struct nlmsghdr *)buf; NLMSG_OK(nlh, rem);
		     nlh = NLMSG_NEXT(nlh, rem)) {
			if (nlh->nlmsg_type == NLMSG_DONE)
				goto out;
			if (nlh->nlmsg_type == NLMSG_ERROR) {
				struct nlmsgerr *err = NLMSG_DATA(nlh);

				ret = err->error;
				goto out;
			}
			if (nlh->nlmsg_type == TCPDIAG_GETSOCK &&
			    NLMSG_PAYLOAD(nlh, 0) >= sizeof(struct inet_diag_msg)) {
				struct inet_diag_msg *r = NLMSG_DATA(nlh);
				uint16_t sport = ntohs(r->id.idiag_sport);

				out->msgs_total++;
				if (r->idiag_uid == 0)
					out->uid0_total++;
				if (root_port && sport == root_port)
					out->root_port++;
				if (u1000_port && sport == u1000_port)
					out->u1000_port++;
				if (u2000_port && sport == u2000_port)
					out->u2000_port++;
			}
		}
	}

out:
	close(fd);
	return ret;
}

static int inet_diag_exact_cmd(uint16_t cmd, uint8_t proto, uint16_t sport,
			       uint16_t dport)
{
	struct {
		struct nlmsghdr nlh;
		struct inet_diag_req_v2 req;
	} msg;
	struct sockaddr_nl nladdr;
	unsigned char buf[4096];
	int fd, ret = -EPROTO;

	fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_SOCK_DIAG);
	if (fd < 0)
		return -errno;

	memset(&nladdr, 0, sizeof(nladdr));
	nladdr.nl_family = AF_NETLINK;

	memset(&msg, 0, sizeof(msg));
	msg.nlh.nlmsg_len = sizeof(msg);
	msg.nlh.nlmsg_type = cmd;
	msg.nlh.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
	msg.nlh.nlmsg_seq = 5;
	msg.req.sdiag_family = AF_INET;
	msg.req.sdiag_protocol = proto;
	msg.req.id.idiag_src[0] = htonl(INADDR_LOOPBACK);
	msg.req.id.idiag_sport = htons(sport);
	if (dport) {
		msg.req.id.idiag_dst[0] = htonl(INADDR_LOOPBACK);
		msg.req.id.idiag_dport = htons(dport);
	}
	msg.req.id.idiag_cookie[0] = INET_DIAG_NOCOOKIE;
	msg.req.id.idiag_cookie[1] = INET_DIAG_NOCOOKIE;

	if (sendto(fd, &msg, sizeof(msg), 0,
		   (struct sockaddr *)&nladdr, sizeof(nladdr)) < 0) {
		ret = -errno;
		goto out;
	}

	ssize_t n = recv(fd, buf, sizeof(buf), 0);
	if (n < 0) {
		ret = -errno;
		goto out;
	}
	if ((size_t)n >= sizeof(struct nlmsghdr)) {
		struct nlmsghdr *nlh = (struct nlmsghdr *)buf;

		if (nlh->nlmsg_type == NLMSG_ERROR) {
			struct nlmsgerr *err = NLMSG_DATA(nlh);

			ret = err->error;
		} else if (nlh->nlmsg_type == SOCK_DIAG_BY_FAMILY) {
			ret = 0;
		}
	}

out:
	close(fd);
	return ret;
}

static int inet_diag_exact_tcp4(uint16_t listen_port)
{
	struct {
		struct nlmsghdr nlh;
		struct inet_diag_req_v2 req;
	} msg;
	struct sockaddr_nl nladdr;
	unsigned char buf[4096];
	int fd, ret = -EPROTO;

	fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_SOCK_DIAG);
	if (fd < 0)
		return -errno;

	memset(&nladdr, 0, sizeof(nladdr));
	nladdr.nl_family = AF_NETLINK;

	memset(&msg, 0, sizeof(msg));
	msg.nlh.nlmsg_len = sizeof(msg);
	msg.nlh.nlmsg_type = SOCK_DIAG_BY_FAMILY;
	msg.nlh.nlmsg_flags = NLM_F_REQUEST;
	msg.nlh.nlmsg_seq = 3;
	msg.req.sdiag_family = AF_INET;
	msg.req.sdiag_protocol = IPPROTO_TCP;
	msg.req.id.idiag_src[0] = htonl(INADDR_LOOPBACK);
	msg.req.id.idiag_sport = htons(listen_port);
	msg.req.id.idiag_dst[0] = htonl(INADDR_LOOPBACK);
	msg.req.id.idiag_dport = htons(12345);
	msg.req.id.idiag_cookie[0] = INET_DIAG_NOCOOKIE;
	msg.req.id.idiag_cookie[1] = INET_DIAG_NOCOOKIE;

	if (sendto(fd, &msg, sizeof(msg), 0,
		   (struct sockaddr *)&nladdr, sizeof(nladdr)) < 0) {
		ret = -errno;
		goto out;
	}

	ssize_t n = recv(fd, buf, sizeof(buf), 0);
	if (n < 0) {
		ret = -errno;
		goto out;
	}
	if ((size_t)n >= sizeof(struct nlmsghdr)) {
		struct nlmsghdr *nlh = (struct nlmsghdr *)buf;

		if (nlh->nlmsg_type == NLMSG_ERROR) {
			struct nlmsgerr *err = NLMSG_DATA(nlh);

			ret = err->error;
		} else if (nlh->nlmsg_type == SOCK_DIAG_BY_FAMILY) {
			ret = 0;
		}
	}

out:
	close(fd);
	return ret;
}

static int inet_diag_exact_udp4(uint16_t bound_port)
{
	struct {
		struct nlmsghdr nlh;
		struct inet_diag_req_v2 req;
	} msg;
	struct sockaddr_nl nladdr;
	unsigned char buf[4096];
	int fd, ret = -EPROTO;

	fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_SOCK_DIAG);
	if (fd < 0)
		return -errno;

	memset(&nladdr, 0, sizeof(nladdr));
	nladdr.nl_family = AF_NETLINK;

	memset(&msg, 0, sizeof(msg));
	msg.nlh.nlmsg_len = sizeof(msg);
	msg.nlh.nlmsg_type = SOCK_DIAG_BY_FAMILY;
	msg.nlh.nlmsg_flags = NLM_F_REQUEST;
	msg.nlh.nlmsg_seq = 4;
	msg.req.sdiag_family = AF_INET;
	msg.req.sdiag_protocol = IPPROTO_UDP;
	/* udp_diag_dump_one swaps src and dst when calling __udp4_lib_lookup. */
	msg.req.id.idiag_src[0] = htonl(INADDR_LOOPBACK);
	msg.req.id.idiag_sport = htons(12345);
	msg.req.id.idiag_dst[0] = htonl(INADDR_LOOPBACK);
	msg.req.id.idiag_dport = htons(bound_port);
	msg.req.id.idiag_cookie[0] = INET_DIAG_NOCOOKIE;
	msg.req.id.idiag_cookie[1] = INET_DIAG_NOCOOKIE;

	if (sendto(fd, &msg, sizeof(msg), 0,
		   (struct sockaddr *)&nladdr, sizeof(nladdr)) < 0) {
		ret = -errno;
		goto out;
	}

	ssize_t n = recv(fd, buf, sizeof(buf), 0);
	if (n < 0) {
		ret = -errno;
		goto out;
	}
	if ((size_t)n >= sizeof(struct nlmsghdr)) {
		struct nlmsghdr *nlh = (struct nlmsghdr *)buf;

		if (nlh->nlmsg_type == NLMSG_ERROR) {
			struct nlmsgerr *err = NLMSG_DATA(nlh);

			ret = err->error;
		} else if (nlh->nlmsg_type == SOCK_DIAG_BY_FAMILY) {
			ret = 0;
		}
	}

out:
	close(fd);
	return ret;
}

static int try_write_sysctl(const char *val)
{
	int fd = open(SYSCTL_PATH, O_WRONLY);
	ssize_t n;

	if (fd < 0)
		return errno;
	n = write(fd, val, strlen(val));
	if (n < 0) {
		int e = errno;

		close(fd);
		return e;
	}
	close(fd);
	return 0;
}

static int read_sysctl(int *val_out)
{
	FILE *f = fopen(SYSCTL_PATH, "r");

	if (!f)
		return -errno;
	if (fscanf(f, "%d", val_out) != 1) {
		fclose(f);
		return -EIO;
	}
	fclose(f);
	return 0;
}

static int try_diag_mcast_bind(void)
{
	struct sockaddr_nl nladdr;
	int fd, ret = 0;

	fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_SOCK_DIAG);
	if (fd < 0)
		return errno;
	memset(&nladdr, 0, sizeof(nladdr));
	nladdr.nl_family = AF_NETLINK;
	nladdr.nl_groups = 1U << (SKNLGRP_INET_TCP_DESTROY - 1);
	if (bind(fd, (struct sockaddr *)&nladdr, sizeof(nladdr)) < 0)
		ret = errno;
	close(fd);
	return ret;
}

static void run_ss_check(struct probe_report *r)
{
	int pfd[2], status = 0;
	size_t off = 0;
	ssize_t n;
	pid_t pid;

	if (access("/bin/ss", X_OK) != 0)
		return;
	if (pipe(pfd) < 0)
		return;
	pid = fork();
	if (pid < 0) {
		close(pfd[0]);
		close(pfd[1]);
		return;
	}
	if (pid == 0) {
		char *const argv[] = { "/bin/ss", "-ltn", NULL };

		close(pfd[0]);
		dup2(pfd[1], STDOUT_FILENO);
		dup2(pfd[1], STDERR_FILENO);
		close(pfd[1]);
		execv("/bin/ss", argv);
		_exit(127);
	}
	close(pfd[1]);
	while (off + 1 < sizeof(r->ss_output)) {
		n = read(pfd[0], r->ss_output + off,
			 sizeof(r->ss_output) - 1 - off);
		if (n <= 0)
			break;
		off += (size_t)n;
	}
	r->ss_output[off] = '\0';
	close(pfd[0]);
	waitpid(pid, &status, 0);

	if (strstr(r->ss_output, ":41100 ") || strstr(r->ss_output, ":41100\t"))
		r->ss_has_root = 1;
	if (strstr(r->ss_output, ":42100 ") || strstr(r->ss_output, ":42100\t"))
		r->ss_has_u1000 = 1;
	if (strstr(r->ss_output, ":43100 ") || strstr(r->ss_output, ":43100\t"))
		r->ss_has_u2000 = 1;
}

static int bind_tcp4(uint16_t port)
{
	struct sockaddr_in sa;
	int fd, one = 1;

	fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0)
		return -errno;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	sa.sin_port = htons(port);
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0 ||
	    listen(fd, 4) < 0) {
		int e = -errno;

		close(fd);
		return e;
	}
	return fd;
}

static int bind_tcp6(uint16_t port)
{
	struct sockaddr_in6 sa;
	int fd, one = 1;

	fd = socket(AF_INET6, SOCK_STREAM, 0);
	if (fd < 0)
		return -errno;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one));
	memset(&sa, 0, sizeof(sa));
	sa.sin6_family = AF_INET6;
	sa.sin6_addr = in6addr_loopback;
	sa.sin6_port = htons(port);
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0 ||
	    listen(fd, 4) < 0) {
		int e = -errno;

		close(fd);
		return e;
	}
	return fd;
}

static int bind_udp4(uint16_t port)
{
	struct sockaddr_in sa;
	int fd;

	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0)
		return -errno;
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	sa.sin_port = htons(port);
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		int e = -errno;

		close(fd);
		return e;
	}
	return fd;
}

static int bind_udp6(uint16_t port)
{
	struct sockaddr_in6 sa;
	int fd, one = 1;

	fd = socket(AF_INET6, SOCK_DGRAM, 0);
	if (fd < 0)
		return -errno;
	setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one));
	memset(&sa, 0, sizeof(sa));
	sa.sin6_family = AF_INET6;
	sa.sin6_addr = in6addr_loopback;
	sa.sin6_port = htons(port);
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		int e = -errno;

		close(fd);
		return e;
	}
	return fd;
}

static pid_t spawn_holder(uid_t uid, uint16_t tcp4_port, uint16_t tcp6_port,
			  uint16_t udp4_port, uint16_t udp6_port, int *ctl_wr)
{
	int ready_pipe[2], ctl_pipe[2];
	char ch = 0;
	pid_t pid;

	if (pipe(ready_pipe) < 0 || pipe(ctl_pipe) < 0)
		return -1;
	pid = fork();
	if (pid < 0)
		return -1;
	if (pid == 0) {
		int fds[4] = { -1, -1, -1, -1 };

		close(ready_pipe[0]);
		close(ctl_pipe[1]);
		if (setresgid(uid, uid, uid) < 0 || setresuid(uid, uid, uid) < 0)
			_exit(10);
		if (tcp4_port) {
			fds[0] = bind_tcp4(tcp4_port);
			if (fds[0] < 0)
				_exit(11);
		}
		if (tcp6_port) {
			fds[1] = bind_tcp6(tcp6_port);
			if (fds[1] < 0)
				_exit(12);
		}
		if (udp4_port) {
			fds[2] = bind_udp4(udp4_port);
			if (fds[2] < 0)
				_exit(13);
		}
		if (udp6_port) {
			fds[3] = bind_udp6(udp6_port);
			if (fds[3] < 0)
				_exit(14);
		}
		if (write(ready_pipe[1], "R", 1) != 1)
			_exit(15);
		close(ready_pipe[1]);
		/* Stay alive until parent closes ctl_pipe[1]. */
		while (read(ctl_pipe[0], &ch, 1) > 0)
			;
		_exit(0);
	}
	close(ready_pipe[1]);
	close(ctl_pipe[0]);
	if (read(ready_pipe[0], &ch, 1) != 1 || ch != 'R') {
		close(ready_pipe[0]);
		close(ctl_pipe[1]);
		waitpid(pid, NULL, 0);
		return -1;
	}
	close(ready_pipe[0]);
	*ctl_wr = ctl_pipe[1];
	return pid;
}

static int keep_only_cap_net_admin(uid_t uid)
{
	struct __user_cap_header_struct hdr;
	struct __user_cap_data_struct data[2];

	if (prctl(PR_SET_KEEPCAPS, 1, 0, 0, 0) < 0)
		return -errno;
	if (setresgid(uid, uid, uid) < 0 || setresuid(uid, uid, uid) < 0)
		return -errno;
	memset(&hdr, 0, sizeof(hdr));
	memset(data, 0, sizeof(data));
	hdr.version = _LINUX_CAPABILITY_VERSION_3;
	data[0].effective = 1U << CAP_NET_ADMIN;
	data[0].permitted = 1U << CAP_NET_ADMIN;
	data[0].inheritable = 1U << CAP_NET_ADMIN;
	if (syscall(SYS_capset, &hdr, data) < 0)
		return -errno;
	if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, CAP_NET_ADMIN, 0, 0) < 0)
		return -errno;
	return 0;
}

static int run_probe_as(uid_t uid, bool keep_net_admin, struct probe_report *rep)
{
	int pfd[2], status = 0;
	pid_t pid;

	memset(rep, 0, sizeof(*rep));
	if (pipe(pfd) < 0)
		return -errno;
	pid = fork();
	if (pid < 0)
		return -errno;
	if (pid == 0) {
		struct probe_report r;

		close(pfd[0]);
		memset(&r, 0, sizeof(r));
		if (uid != 0) {
			if (keep_net_admin) {
				if (keep_only_cap_net_admin(uid) < 0)
					_exit(20);
			} else {
				if (setresgid(uid, uid, uid) < 0 ||
				    setresuid(uid, uid, uid) < 0)
					_exit(21);
			}
		}

		scan_proc_file("/proc/net/tcp", ROOT_TCP4_PORT, U1000_TCP4_PORT,
			       U2000_TCP4_PORT, &r.proc_tcp);
		scan_proc_file("/proc/net/tcp6", ROOT_TCP6_PORT, U1000_TCP6_PORT,
			       0, &r.proc_tcp6);
		scan_proc_file("/proc/net/udp", ROOT_UDP4_PORT, U1000_UDP4_PORT,
			       0, &r.proc_udp);
		scan_proc_file("/proc/net/udp6", ROOT_UDP6_PORT, U1000_UDP6_PORT,
			       0, &r.proc_udp6);
		scan_proc_file("/proc/net/raw", 0, 0, 0, &r.proc_raw);

		inet_diag_dump_query(AF_INET, IPPROTO_TCP, ROOT_TCP4_PORT,
				     U1000_TCP4_PORT, U2000_TCP4_PORT,
				     &r.diag_tcp4);
		inet_diag_dump_query(AF_INET6, IPPROTO_TCP, ROOT_TCP6_PORT,
				     U1000_TCP6_PORT, 0, &r.diag_tcp6);
		inet_diag_dump_query(AF_INET, IPPROTO_UDP, ROOT_UDP4_PORT,
				     U1000_UDP4_PORT, 0, &r.diag_udp4);
		inet_diag_dump_query(AF_INET6, IPPROTO_UDP, ROOT_UDP6_PORT,
				     U1000_UDP6_PORT, 0, &r.diag_udp6);
		inet_diag_dump_query(AF_INET, IPPROTO_RAW, 0, 0, 0,
				     &r.diag_raw4);
		tcp_diag_compat_dump(ROOT_TCP4_PORT, U1000_TCP4_PORT,
				     U2000_TCP4_PORT, &r.diag_compat_tcp4);

		r.exact_root_tcp4 = inet_diag_exact_tcp4(ROOT_TCP4_PORT);
		r.exact_root_udp4 = inet_diag_exact_udp4(ROOT_UDP4_PORT);
		r.exact_u1000_tcp4 = inet_diag_exact_tcp4(U1000_TCP4_PORT);
		r.destroy_unused_tcp4 = inet_diag_exact_cmd(SOCK_DESTROY,
							    IPPROTO_TCP,
							    UNUSED_TCP4_PORT,
							    12345);
		r.destroy_unused_udp4 = inet_diag_exact_cmd(SOCK_DESTROY,
							    IPPROTO_UDP,
							    UNUSED_UDP4_PORT,
							    0);
		run_ss_check(&r);
		if (uid != 0 && !keep_net_admin) {
			r.destroy_root_tcp4 = inet_diag_exact_cmd(SOCK_DESTROY,
								  IPPROTO_TCP,
								  ROOT_TCP4_PORT,
								  12345);
			r.destroy_root_udp4 = inet_diag_exact_cmd(SOCK_DESTROY,
								  IPPROTO_UDP,
								  ROOT_UDP4_PORT,
								  0);
			r.sysctl_write_errno = try_write_sysctl("1\n");
			r.diag_mcast_bind_errno = try_diag_mcast_bind();
		}

		if (write(pfd[1], &r, sizeof(r)) != (ssize_t)sizeof(r))
			_exit(22);
		close(pfd[1]);
		_exit(0);
	}
	close(pfd[1]);
	if (read(pfd[0], rep, sizeof(*rep)) != (ssize_t)sizeof(*rep)) {
		close(pfd[0]);
		waitpid(pid, &status, 0);
		return -EIO;
	}
	close(pfd[0]);
	waitpid(pid, &status, 0);
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
		return -ECHILD;
	return 0;
}

static void print_summary(const char *tag, const struct probe_report *r)
{
	printf("SUMMARY %s proc_tcp(root=%d u1000=%d u2000=%d uid0=%d) "
	       "proc_tcp6(root=%d u1000=%d uid0=%d) "
	       "proc_udp(root=%d u1000=%d uid0=%d) "
	       "proc_udp6(root=%d u1000=%d uid0=%d) "
	       "proc_raw(uid0=%d)\n",
	       tag,
	       r->proc_tcp.root_port, r->proc_tcp.u1000_port,
	       r->proc_tcp.u2000_port, r->proc_tcp.uid0_total,
	       r->proc_tcp6.root_port, r->proc_tcp6.u1000_port,
	       r->proc_tcp6.uid0_total,
	       r->proc_udp.root_port, r->proc_udp.u1000_port,
	       r->proc_udp.uid0_total,
	       r->proc_udp6.root_port, r->proc_udp6.u1000_port,
	       r->proc_udp6.uid0_total,
	       r->proc_raw.uid0_total);
	printf("SUMMARY %s diag_tcp4(root=%d u1000=%d u2000=%d uid0=%d) "
	       "diag_tcp6(root=%d u1000=%d uid0=%d) "
	       "diag_udp4(root=%d u1000=%d uid0=%d) "
	       "diag_udp6(root=%d u1000=%d uid0=%d) "
	       "diag_raw4(uid0=%d) compat_tcp4(root=%d u1000=%d u2000=%d) "
	       "exact(root_tcp4=%d root_udp4=%d u1000_tcp4=%d)\n",
	       tag,
	       r->diag_tcp4.root_port, r->diag_tcp4.u1000_port,
	       r->diag_tcp4.u2000_port, r->diag_tcp4.uid0_total,
	       r->diag_tcp6.root_port, r->diag_tcp6.u1000_port,
	       r->diag_tcp6.uid0_total,
	       r->diag_udp4.root_port, r->diag_udp4.u1000_port,
	       r->diag_udp4.uid0_total,
	       r->diag_udp6.root_port, r->diag_udp6.u1000_port,
	       r->diag_udp6.uid0_total,
	       r->diag_raw4.uid0_total,
	       r->diag_compat_tcp4.root_port, r->diag_compat_tcp4.u1000_port,
	       r->diag_compat_tcp4.u2000_port,
	       r->exact_root_tcp4, r->exact_root_udp4, r->exact_u1000_tcp4);
	printf("SUMMARY %s destroy(root_tcp4=%d unused_tcp4=%d root_udp4=%d unused_udp4=%d)\n",
	       tag, r->destroy_root_tcp4, r->destroy_unused_tcp4,
	       r->destroy_root_udp4, r->destroy_unused_udp4);
	printf("SUMMARY %s ss_ltn(root=%d u1000=%d u2000=%d)\n",
	       tag, r->ss_has_root, r->ss_has_u1000, r->ss_has_u2000);
	if (r->ss_output[0] != '\0')
		printf("SS_OUTPUT %s:\n%s", tag, r->ss_output);
	fflush(stdout);
}

static int check_fresh_netns_default_zero(void)
{
	int pfd[2], status = 0, val = -1;
	pid_t pid;

	if (pipe(pfd) < 0)
		return -errno;
	pid = fork();
	if (pid < 0)
		return -errno;
	if (pid == 0) {
		int v = -1;

		close(pfd[0]);
		if (unshare(CLONE_NEWNET) < 0)
			_exit(30);
		if (read_sysctl(&v) < 0)
			_exit(31);
		if (write(pfd[1], &v, sizeof(v)) != (ssize_t)sizeof(v))
			_exit(32);
		close(pfd[1]);
		_exit(0);
	}
	close(pfd[1]);
	if (read(pfd[0], &val, sizeof(val)) != (ssize_t)sizeof(val))
		val = -1;
	close(pfd[0]);
	waitpid(pid, &status, 0);
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
		return -1;
	return val;
}

static int run_selftest(void)
{
	const char *sample =
		"   0: 0100007F:A08C 00000000:0000 0A 00000000:00000000 "
		"00:00000000 00000000     0        0 12345 1 0 100 0 0 10 0\n";
	uint16_t sport = 0;
	uint32_t uid = 999;

	if (parse_proc_line(sample, &sport, &uid) != 0) {
		fprintf(stderr, "parse_proc_line failed\n");
		return 1;
	}
	if (sport != ROOT_TCP4_PORT || uid != 0) {
		fprintf(stderr, "unexpected parse result: sport=%u uid=%u\n",
			sport, uid);
		return 1;
	}
	printf("ok diag-owner-only selftest\n");
	return 0;
}

int main(int argc, char **argv)
{
	int root_tcp4, root_tcp6, root_udp4, root_udp6, root_raw4;
	int ctl_a = -1, ctl_b = -1;
	pid_t pid_a, pid_b;
	struct probe_report r;
	bool is_before = false;
	int val = -1;

	if (argc == 2 && strcmp(argv[1], "--selftest") == 0)
		return run_selftest();

	if (argc != 3 || strcmp(argv[1], "--mode") != 0 ||
	    (strcmp(argv[2], "before") != 0 && strcmp(argv[2], "after") != 0)) {
		fprintf(stderr, "usage: %s --selftest | --mode before|after\n",
			argv[0]);
		return 2;
	}
	is_before = (strcmp(argv[2], "before") == 0);

	root_tcp4 = bind_tcp4(ROOT_TCP4_PORT);
	root_tcp6 = bind_tcp6(ROOT_TCP6_PORT);
	root_udp4 = bind_udp4(ROOT_UDP4_PORT);
	root_udp6 = bind_udp6(ROOT_UDP6_PORT);
	root_raw4 = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
	check(root_tcp4 >= 0 && root_tcp6 >= 0 && root_udp4 >= 0 &&
	      root_udp6 >= 0 && root_raw4 >= 0,
	      "root bound tcp4/tcp6/udp4/udp6/raw4 sockets");

	pid_a = spawn_holder(UID_A, U1000_TCP4_PORT, U1000_TCP6_PORT,
			     U1000_UDP4_PORT, U1000_UDP6_PORT, &ctl_a);
	pid_b = spawn_holder(UID_B, U2000_TCP4_PORT, 0, 0, 0, &ctl_b);
	check(pid_a > 0 && pid_b > 0, "unprivileged uid 1000 and uid 2000 bound sockets");

	if (is_before) {
		check(read_sysctl(&val) == -ENOENT,
		      "before: net.ipv4.diag_owner_only sysctl is absent");

		check(run_probe_as(UID_A, false, &r) == 0,
		      "before: uid 1000 probe ran");
		print_summary("before_uid1000", &r);

		check(r.proc_tcp.root_port == 1 && r.proc_tcp.uid0_total >= 1 &&
		      r.proc_tcp.u1000_port == 1 && r.proc_tcp.u2000_port == 1,
		      "before: uid 1000 sees root and uid 2000 sockets in /proc/net/tcp");
		check(r.proc_tcp6.root_port == 1 && r.proc_tcp6.u1000_port == 1 &&
		      r.proc_udp.root_port == 1 && r.proc_udp.u1000_port == 1 &&
		      r.proc_udp6.root_port == 1 && r.proc_udp6.u1000_port == 1 &&
		      r.proc_raw.uid0_total >= 1,
		      "before: uid 1000 sees root sockets in /proc/net/{tcp6,udp,udp6,raw}");
		check(r.diag_tcp4.root_port == 1 && r.diag_tcp4.uid0_total >= 1 &&
		      r.diag_tcp4.u1000_port == 1 && r.diag_tcp4.u2000_port == 1 &&
		      r.diag_tcp6.root_port == 1 && r.diag_udp4.root_port == 1 &&
		      r.diag_udp6.root_port == 1 && r.diag_raw4.uid0_total >= 1 &&
		      r.diag_compat_tcp4.root_port == 1,
		      "before: uid 1000 sees root and uid 2000 sockets via inet_diag dump");
		check(r.exact_root_tcp4 == 0 && r.exact_root_udp4 == 0 &&
		      r.exact_u1000_tcp4 == 0,
		      "before: uid 1000 sees root sockets via inet_diag exact lookup");
		check(r.destroy_root_tcp4 == -EPERM && r.destroy_unused_tcp4 == -ENOENT &&
		      r.destroy_root_udp4 == -EPERM && r.destroy_unused_udp4 == -ENOENT,
		      "before: unprivileged SOCK_DESTROY distinguishes root socket (-EPERM) from unused port (-ENOENT)");
		check(r.ss_has_root == 1 && r.ss_has_u1000 == 1 && r.ss_has_u2000 == 1,
		      "before: uid 1000 ss -ltn sees root and uid 2000 listeners");
	} else {
		/* 1. Default state: sysctl == 0 */
		check(read_sysctl(&val) == 0 && val == 0,
		      "after(default=0): net.ipv4.diag_owner_only defaults to 0");

		check(run_probe_as(UID_A, false, &r) == 0,
		      "after(default=0): uid 1000 probe ran");
		print_summary("after_default0_uid1000", &r);

		check(r.sysctl_write_errno == EACCES || r.sysctl_write_errno == EPERM,
		      "after(default=0): unprivileged write to sysctl is denied");
		check(r.proc_tcp.root_port == 1 && r.proc_tcp.u1000_port == 1 &&
		      r.proc_tcp.u2000_port == 1 && r.diag_tcp4.root_port == 1 &&
		      r.diag_tcp6.root_port == 1 && r.diag_udp4.root_port == 1 &&
		      r.diag_udp6.root_port == 1 && r.diag_raw4.uid0_total >= 1 &&
		      r.destroy_root_tcp4 == -EPERM && r.destroy_unused_tcp4 == -ENOENT &&
		      r.destroy_root_udp4 == -EPERM && r.destroy_unused_udp4 == -ENOENT &&
		      r.ss_has_root == 1 && r.ss_has_u1000 == 1 && r.ss_has_u2000 == 1,
		      "after(default=0): uid 1000 still sees stock behavior when sysctl is 0");

		/* 2. Enabled state: sysctl = 1 */
		check(try_write_sysctl("1\n") == 0 && read_sysctl(&val) == 0 && val == 1,
		      "after(enabled=1): root enabled net.ipv4.diag_owner_only=1");

		check(check_fresh_netns_default_zero() == 0,
		      "after(enabled=1): fresh netns starts with diag_owner_only=0");

		check(run_probe_as(UID_A, false, &r) == 0,
		      "after(enabled=1): uid 1000 probe ran");
		print_summary("after_enabled1_uid1000", &r);

		check(r.proc_tcp.root_port == 0 && r.proc_tcp.uid0_total == 0 &&
		      r.proc_tcp.u2000_port == 0 && r.proc_tcp.u1000_port == 1,
		      "after(enabled=1): uid 1000 /proc/net/tcp sees 0 root/uid2000 sockets and keeps own");
		check(r.proc_tcp6.root_port == 0 && r.proc_tcp6.uid0_total == 0 &&
		      r.proc_tcp6.u1000_port == 1 &&
		      r.proc_udp.root_port == 0 && r.proc_udp.uid0_total == 0 &&
		      r.proc_udp.u1000_port == 1 &&
		      r.proc_udp6.root_port == 0 && r.proc_udp6.uid0_total == 0 &&
		      r.proc_udp6.u1000_port == 1 &&
		      r.proc_raw.uid0_total == 0,
		      "after(enabled=1): uid 1000 /proc/net/{tcp6,udp,udp6,raw} sees 0 root sockets and keeps own");
		check(r.diag_tcp4.root_port == 0 && r.diag_tcp4.uid0_total == 0 &&
		      r.diag_tcp4.u2000_port == 0 && r.diag_tcp4.u1000_port == 1 &&
		      r.diag_tcp6.root_port == 0 && r.diag_tcp6.uid0_total == 0 &&
		      r.diag_tcp6.u1000_port == 1 &&
		      r.diag_udp4.root_port == 0 && r.diag_udp4.uid0_total == 0 &&
		      r.diag_udp4.u1000_port == 1 &&
		      r.diag_udp6.root_port == 0 && r.diag_udp6.uid0_total == 0 &&
		      r.diag_udp6.u1000_port == 1 &&
		      r.diag_raw4.uid0_total == 0 &&
		      r.diag_compat_tcp4.root_port == 0 &&
		      r.diag_compat_tcp4.u2000_port == 0 &&
		      r.diag_compat_tcp4.u1000_port == 1,
		      "after(enabled=1): uid 1000 inet_diag dumps see 0 root/uid2000 sockets and keep own");
		check(r.exact_root_tcp4 == -ENOENT && r.exact_root_udp4 == -ENOENT &&
		      r.exact_u1000_tcp4 == 0,
		      "after(enabled=1): uid 1000 inet_diag exact lookup hides root sockets (ENOENT) and keeps own");
		check(r.destroy_root_tcp4 == -EPERM && r.destroy_unused_tcp4 == -EPERM &&
		      r.destroy_root_udp4 == -EPERM && r.destroy_unused_udp4 == -EPERM,
		      "after(enabled=1): unprivileged SOCK_DESTROY returns EPERM uniformly on hidden and unused ports");
		check(r.ss_has_root == 0 && r.ss_has_u2000 == 0 && r.ss_has_u1000 == 1,
		      "after(enabled=1): uid 1000 ss -ltn hides root and uid 2000 listeners and keeps own");
		check(r.diag_mcast_bind_errno == EPERM,
		      "after(enabled=1): unprivileged diag destroy multicast bind returns EPERM");

		/* Root with CAP_NET_ADMIN sees everything */
		check(run_probe_as(0, false, &r) == 0,
		      "after(enabled=1): root probe ran");
		print_summary("after_enabled1_root", &r);
		check(r.proc_tcp.root_port == 1 && r.proc_tcp.u1000_port == 1 &&
		      r.proc_tcp.u2000_port == 1 && r.diag_tcp4.root_port == 1 &&
		      r.diag_tcp4.u1000_port == 1 && r.diag_tcp4.u2000_port == 1 &&
		      r.diag_tcp6.root_port == 1 && r.diag_udp4.root_port == 1 &&
		      r.diag_udp6.root_port == 1 && r.diag_raw4.uid0_total >= 1 &&
		      r.exact_root_tcp4 == 0 && r.exact_root_udp4 == 0 &&
		      r.destroy_unused_tcp4 == -ENOENT && r.destroy_unused_udp4 == -ENOENT &&
		      r.ss_has_root == 1 && r.ss_has_u1000 == 1 && r.ss_has_u2000 == 1,
		      "after(enabled=1): root sees all sockets via /proc/net, inet_diag, and ss -ltn");

		/* Non-root uid 1000 WITH CAP_NET_ADMIN sees everything */
		check(run_probe_as(UID_A, true, &r) == 0,
		      "after(enabled=1): uid 1000 + CAP_NET_ADMIN probe ran");
		print_summary("after_enabled1_uid1000_cap_net_admin", &r);
		check(r.proc_tcp.root_port == 1 && r.proc_tcp.u2000_port == 1 &&
		      r.diag_tcp4.root_port == 1 && r.diag_tcp4.u2000_port == 1 &&
		      r.exact_root_tcp4 == 0 && r.destroy_unused_tcp4 == -ENOENT &&
		      r.destroy_unused_udp4 == -ENOENT && r.ss_has_root == 1,
		      "after(enabled=1): non-root with CAP_NET_ADMIN sees all sockets");

		/* 3. Re-disabled state: sysctl = 0 */
		check(try_write_sysctl("0\n") == 0 && read_sysctl(&val) == 0 && val == 0,
		      "after(re-disabled=0): root set net.ipv4.diag_owner_only=0");
		check(run_probe_as(UID_A, false, &r) == 0,
		      "after(re-disabled=0): uid 1000 probe ran");
		print_summary("after_redisabled0_uid1000", &r);
		check(r.proc_tcp.root_port == 1 && r.diag_tcp4.root_port == 1 &&
		      r.exact_root_tcp4 == 0 && r.destroy_root_tcp4 == -EPERM &&
		      r.destroy_unused_tcp4 == -ENOENT && r.ss_has_root == 1,
		      "after(re-disabled=0): uid 1000 sees root sockets again");
	}

	if (ctl_a >= 0)
		close(ctl_a);
	if (ctl_b >= 0)
		close(ctl_b);
	if (pid_a > 0)
		waitpid(pid_a, NULL, 0);
	if (pid_b > 0)
		waitpid(pid_b, NULL, 0);
	if (root_tcp4 >= 0)
		close(root_tcp4);
	if (root_tcp6 >= 0)
		close(root_tcp6);
	if (root_udp4 >= 0)
		close(root_udp4);
	if (root_udp6 >= 0)
		close(root_udp6);
	if (root_raw4 >= 0)
		close(root_raw4);

	printf("diag-owner-only probe: %d checks failed\n", failures);
	fflush(stdout);
	return failures ? 1 : 0;
}
