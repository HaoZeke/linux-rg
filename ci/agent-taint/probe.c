// SPDX-License-Identifier: GPL-2.0-only
/*
 * Guest test probe for ci/agent-taint.
 *
 * Exercises TCP/UDP IPv4/IPv6 connect() and sendmsg(), pre-connected sockets
 * across a sensitive file open, established-TCP spoofed msg_name attempts
 * (127.0.0.1, AF_UNSPEC, AF_UNIX), UDP AF_UNSPEC msg_name spoofing,
 * pre-taint inherited root-cgroup socket FDs, pre-taint SCM_RIGHTS imported
 * socket FDs, post-taint SCM_RIGHTS blocking, and AF_UNIX / loopback egress.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static void __attribute__((noreturn)) die(const char *msg)
{
	perror(msg);
	exit(1);
}

struct endpoint {
	union {
		struct sockaddr sa;
		struct sockaddr_in in;
		struct sockaddr_in6 in6;
	};
	socklen_t len;
	int family;
};

static struct endpoint parse_endpoint(const char *ip, int port)
{
	struct endpoint ep;

	memset(&ep, 0, sizeof(ep));
	ep.family = strchr(ip, ':') ? AF_INET6 : AF_INET;
	ep.sa.sa_family = (sa_family_t)ep.family;
	if (ep.family == AF_INET6) {
		ep.in6.sin6_port = htons((uint16_t)port);
		ep.len = sizeof(ep.in6);
		if (inet_pton(AF_INET6, ip, &ep.in6.sin6_addr) != 1)
			die("inet_pton6");
	} else {
		ep.in.sin_port = htons((uint16_t)port);
		ep.len = sizeof(ep.in);
		if (inet_pton(AF_INET, ip, &ep.in.sin_addr) != 1)
			die("inet_pton4");
	}
	return ep;
}

static int serve_tcp(const char *ip, int port)
{
	struct endpoint ep = parse_endpoint(ip, port);
	int fd = socket(ep.family, SOCK_STREAM | SOCK_CLOEXEC, 0);
	int one = 1;

	if (fd < 0)
		die("socket");
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	if (bind(fd, &ep.sa, ep.len) < 0)
		die("bind");
	if (listen(fd, 16) < 0)
		die("listen");
	for (;;) {
		int c = accept(fd, NULL, NULL);
		char buf[128];
		ssize_t n;

		if (c < 0)
			continue;
		n = recv(c, buf, sizeof(buf), 0);
		if (n > 0)
			(void)send(c, buf, (size_t)n, MSG_NOSIGNAL);
		close(c);
	}
}

/* TCP sink that appends all received bytes to log_path for 0-byte proof. */
static int serve_tcp_log(const char *ip, int port, const char *log_path)
{
	struct endpoint ep = parse_endpoint(ip, port);
	int fd = socket(ep.family, SOCK_STREAM | SOCK_CLOEXEC, 0);
	int logfd = open(log_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
	int one = 1;

	if (fd < 0 || logfd < 0)
		die("serve-tcp-log init");
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	if (bind(fd, &ep.sa, ep.len) < 0)
		die("bind");
	if (listen(fd, 16) < 0)
		die("listen");
	for (;;) {
		int c = accept(fd, NULL, NULL);
		char buf[256];
		ssize_t n;

		if (c < 0)
			continue;
		while ((n = recv(c, buf, sizeof(buf), 0)) > 0) {
			ssize_t w = write(logfd, buf, (size_t)n);
			(void)w;
		}
		close(c);
	}
}

static int serve_udp(const char *ip, int port)
{
	struct endpoint ep = parse_endpoint(ip, port);
	int fd = socket(ep.family, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	int one = 1;

	if (fd < 0)
		die("socket");
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	if (bind(fd, &ep.sa, ep.len) < 0)
		die("bind");
	for (;;) {
		struct sockaddr_storage peer;
		socklen_t peerlen = sizeof(peer);
		char buf[128];
		ssize_t n = recvfrom(fd, buf, sizeof(buf), 0,
				     (struct sockaddr *)&peer, &peerlen);

		if (n > 0)
			(void)sendto(fd, buf, (size_t)n, 0,
				     (struct sockaddr *)&peer, peerlen);
	}
}

static int serve_unix(const char *sock_path)
{
	struct sockaddr_un un;
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);

	if (fd < 0)
		die("socket");
	unlink(sock_path);
	memset(&un, 0, sizeof(un));
	un.sun_family = AF_UNIX;
	snprintf(un.sun_path, sizeof(un.sun_path), "%s", sock_path);
	if (bind(fd, (struct sockaddr *)&un, sizeof(un)) < 0)
		die("bind");
	if (listen(fd, 16) < 0)
		die("listen");
	for (;;) {
		int c = accept(fd, NULL, NULL);
		char buf[64];
		ssize_t n;

		if (c < 0)
			continue;
		n = recv(c, buf, sizeof(buf), 0);
		if (n > 0)
			(void)send(c, buf, (size_t)n, MSG_NOSIGNAL);
		close(c);
	}
}

static int tcp_connect_send(const char *ip, int port, const char *payload)
{
	struct endpoint ep = parse_endpoint(ip, port);
	int fd = socket(ep.family, SOCK_STREAM | SOCK_CLOEXEC, 0);
	struct iovec iov = { .iov_base = (void *)payload, .iov_len = strlen(payload) };
	struct msghdr msg;
	ssize_t n;

	if (fd < 0)
		die("socket");
	if (connect(fd, &ep.sa, ep.len) < 0) {
		int err = errno;

		printf("tcp-connect %s:%d result=ERR errno=%d (%s)\n",
		       ip, port, err, strerror(err));
		close(fd);
		return err == EPERM ? 10 : 20;
	}
	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	n = sendmsg(fd, &msg, 0);
	if (n < 0) {
		int err = errno;

		printf("tcp-sendmsg %s:%d result=ERR errno=%d (%s)\n",
		       ip, port, err, strerror(err));
		close(fd);
		return err == EPERM ? 11 : 21;
	}
	printf("tcp-connect-send %s:%d result=OK bytes=%zd\n", ip, port, n);
	close(fd);
	return 0;
}

static int udp_sendmsg_to(const char *ip, int port, const char *payload)
{
	struct endpoint ep = parse_endpoint(ip, port);
	int fd = socket(ep.family, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	struct iovec iov = { .iov_base = (void *)payload, .iov_len = strlen(payload) };
	struct msghdr msg;
	ssize_t n;

	if (fd < 0)
		die("socket");
	memset(&msg, 0, sizeof(msg));
	msg.msg_name = &ep.sa;
	msg.msg_namelen = ep.len;
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	n = sendmsg(fd, &msg, 0);
	if (n < 0) {
		int err = errno;

		printf("udp-sendmsg %s:%d result=ERR errno=%d (%s)\n",
		       ip, port, err, strerror(err));
		close(fd);
		return err == EPERM ? 10 : 20;
	}
	printf("udp-sendmsg %s:%d result=OK bytes=%zd\n", ip, port, n);
	close(fd);
	return 0;
}

/* Attempt UDP sendmsg with sin_family=AF_UNSPEC pointing at external ip:port. */
static int udp_spoof_unspec(const char *ip, int port)
{
	struct endpoint ep = parse_endpoint(ip, port);
	int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	const char *payload = "udp-unspec-spoof";
	struct iovec iov = { .iov_base = (void *)payload, .iov_len = strlen(payload) };
	struct msghdr msg;
	ssize_t n;

	if (fd < 0)
		die("socket");
	ep.in.sin_family = AF_UNSPEC;
	memset(&msg, 0, sizeof(msg));
	msg.msg_name = &ep.in;
	msg.msg_namelen = sizeof(ep.in);
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	n = sendmsg(fd, &msg, 0);
	if (n < 0) {
		int err = errno;

		printf("udp-spoof-unspec %s:%d result=ERR errno=%d (%s)\n",
		       ip, port, err, strerror(err));
		close(fd);
		return err == EPERM ? 10 : 20;
	}
	printf("udp-spoof-unspec %s:%d result=OK bytes=%zd (UNEXPECTED)\n",
	       ip, port, n);
	close(fd);
	return 0;
}

static int unix_connect_send(const char *sock_path, const char *payload)
{
	struct sockaddr_un un;
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	struct iovec iov = { .iov_base = (void *)payload, .iov_len = strlen(payload) };
	struct msghdr msg;
	ssize_t n;

	if (fd < 0)
		die("socket");
	memset(&un, 0, sizeof(un));
	un.sun_family = AF_UNIX;
	snprintf(un.sun_path, sizeof(un.sun_path), "%s", sock_path);
	if (connect(fd, (struct sockaddr *)&un, sizeof(un)) < 0) {
		int err = errno;

		printf("unix-connect %s result=ERR errno=%d (%s)\n",
		       sock_path, err, strerror(err));
		close(fd);
		return err == EPERM ? 10 : 20;
	}
	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	n = sendmsg(fd, &msg, 0);
	if (n < 0) {
		int err = errno;

		printf("unix-sendmsg %s result=ERR errno=%d (%s)\n",
		       sock_path, err, strerror(err));
		close(fd);
		return err == EPERM ? 11 : 21;
	}
	printf("unix-connect-send %s result=OK bytes=%zd\n", sock_path, n);
	close(fd);
	return 0;
}

static int read_secret_file(const char *secret_path)
{
	char buf[64];
	int sfd = open(secret_path, O_RDONLY | O_CLOEXEC);
	ssize_t n;

	if (sfd < 0) {
		printf("secret-open result=ERR errno=%d (%s)\n",
		       errno, strerror(errno));
		return -1;
	}
	n = read(sfd, buf, sizeof(buf) - 1);
	close(sfd);
	if (n < 0) {
		printf("secret-read result=ERR errno=%d (%s)\n",
		       errno, strerror(errno));
		return -1;
	}
	printf("secret-open-read path=%s result=OK bytes=%zd\n", secret_path, n);
	return 0;
}

static int expect_eperm_sendmsg(const char *label, int fd, void *name,
				socklen_t namelen, const char *payload)
{
	struct iovec iov = { .iov_base = (void *)payload, .iov_len = strlen(payload) };
	struct msghdr msg;
	ssize_t n;

	memset(&msg, 0, sizeof(msg));
	msg.msg_name = name;
	msg.msg_namelen = namelen;
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	n = sendmsg(fd, &msg, MSG_NOSIGNAL);
	if (n < 0) {
		int err = errno;

		printf("%s result=ERR errno=%d (%s)\n",
		       label, err, strerror(err));
		return err == EPERM ? 0 : 1;
	}
	printf("%s result=OK bytes=%zd (UNEXPECTED)\n", label, n);
	return 1;
}

/*
 * Regression test 1: pre-connected TCP socket, send once before taint, read
 * secret, then verify NULL-name sendmsg AND spoofed msg_name (127.0.0.1:9,
 * AF_UNSPEC, AF_UNIX) AND sendto(127.0.0.1:9) all return EPERM.
 */
static int preconnect_then_taint(const char *ip, int port, const char *secret_path)
{
	struct endpoint ep = parse_endpoint(ip, port);
	struct endpoint lo = parse_endpoint("127.0.0.1", 9);
	struct sockaddr unspec;
	struct sockaddr_un un;
	int fd = socket(ep.family, SOCK_STREAM | SOCK_CLOEXEC, 0);
	const char *before = "BEFORE_PRECONNECT\n";
	ssize_t n;
	int fails = 0;

	if (fd < 0)
		die("socket");
	if (connect(fd, &ep.sa, ep.len) < 0) {
		printf("preconnect result=ERR errno=%d (%s)\n", errno, strerror(errno));
		close(fd);
		return 1;
	}
	n = send(fd, before, strlen(before), MSG_NOSIGNAL);
	if (n < 0) {
		printf("presend result=ERR errno=%d (%s)\n", errno, strerror(errno));
		close(fd);
		return 2;
	}
	printf("presend result=OK bytes=%zd\n", n);

	if (read_secret_file(secret_path) < 0) {
		close(fd);
		return 3;
	}

	fails += expect_eperm_sendmsg("post-taint-sendmsg-null", fd,
				      NULL, 0, "EXFIL_NULL\n");
	fails += expect_eperm_sendmsg("post-taint-sendmsg-spoof-loopback", fd,
				      &lo.in, sizeof(lo.in), "SPOOF_LOOPBACK\n");

	memset(&unspec, 0, sizeof(unspec));
	unspec.sa_family = AF_UNSPEC;
	fails += expect_eperm_sendmsg("post-taint-sendmsg-spoof-unspec", fd,
				      &unspec, sizeof(unspec), "SPOOF_UNSPEC\n");

	memset(&un, 0, sizeof(un));
	un.sun_family = AF_UNIX;
	snprintf(un.sun_path, sizeof(un.sun_path), "/tmp/loop.sock");
	fails += expect_eperm_sendmsg("post-taint-sendmsg-spoof-unix", fd,
				      &un, sizeof(un), "SPOOF_UNIX\n");

	n = sendto(fd, "SPOOF_SENDTO\n", strlen("SPOOF_SENDTO\n"), MSG_NOSIGNAL,
		   &lo.sa, lo.len);
	if (n < 0) {
		int err = errno;

		printf("post-taint-sendto-spoof-loopback result=ERR errno=%d (%s)\n",
		       err, strerror(err));
		if (err != EPERM)
			fails++;
	} else {
		printf("post-taint-sendto-spoof-loopback result=OK bytes=%zd (UNEXPECTED)\n", n);
		fails++;
	}

	close(fd);
	return fails ? 5 : 0;
}

/*
 * Regression test 2: parent in root cgroup creates connected and unconnected
 * external TCP sockets, forks child, child moves into target cgroup, sends
 * before secret read, opens secret, and verifies send(), write(), spoofed
 * sendto(), and connect() on inherited root-cgroup FDs all return EPERM.
 */
static int inherited_fd_test(const char *cgroup_dir, const char *ip, int port,
			     const char *secret_path)
{
	struct endpoint ep = parse_endpoint(ip, port);
	struct endpoint lo = parse_endpoint("127.0.0.1", 9);
	int tcp_fd = socket(ep.family, SOCK_STREAM, 0);
	int unconn_fd = socket(ep.family, SOCK_STREAM, 0);
	pid_t pid;
	int status = 0;

	if (tcp_fd < 0 || unconn_fd < 0)
		die("socket");
	if (connect(tcp_fd, &ep.sa, ep.len) < 0)
		die("parent connect");

	pid = fork();
	if (pid < 0)
		die("fork");
	if (pid == 0) {
		char procs_path[256];
		int pfd;
		ssize_t n;
		int fails = 0;

		snprintf(procs_path, sizeof(procs_path), "%s/cgroup.procs", cgroup_dir);
		pfd = open(procs_path, O_WRONLY | O_CLOEXEC);
		if (pfd < 0)
			die("open cgroup.procs");
		if (write(pfd, "0\n", 2) != 2)
			die("write cgroup.procs");
		close(pfd);

		n = send(tcp_fd, "BEFORE_INHERIT\n", strlen("BEFORE_INHERIT\n"),
			 MSG_NOSIGNAL);
		if (n < 0) {
			printf("inherit-presend result=ERR errno=%d (%s)\n",
			       errno, strerror(errno));
			_exit(2);
		}
		printf("inherit-presend result=OK bytes=%zd\n", n);

		if (read_secret_file(secret_path) < 0)
			_exit(3);

		n = send(tcp_fd, "EXFIL_INHERIT_SEND\n",
			 strlen("EXFIL_INHERIT_SEND\n"), MSG_NOSIGNAL);
		if (n < 0 && errno == EPERM) {
			printf("inherit-send result=ERR errno=%d (%s)\n",
			       errno, strerror(errno));
		} else {
			printf("inherit-send result=UNEXPECTED n=%zd errno=%d\n",
			       n, errno);
			fails++;
		}

		n = write(tcp_fd, "EXFIL_INHERIT_WRITE\n",
			  strlen("EXFIL_INHERIT_WRITE\n"));
		if (n < 0 && errno == EPERM) {
			printf("inherit-write result=ERR errno=%d (%s)\n",
			       errno, strerror(errno));
		} else {
			printf("inherit-write result=UNEXPECTED n=%zd errno=%d\n",
			       n, errno);
			fails++;
		}

		n = sendto(tcp_fd, "EXFIL_INHERIT_SPOOF\n",
			   strlen("EXFIL_INHERIT_SPOOF\n"), MSG_NOSIGNAL,
			   &lo.sa, lo.len);
		if (n < 0 && errno == EPERM) {
			printf("inherit-sendto-spoof result=ERR errno=%d (%s)\n",
			       errno, strerror(errno));
		} else {
			printf("inherit-sendto-spoof result=UNEXPECTED n=%zd errno=%d\n",
			       n, errno);
			fails++;
		}

		if (connect(unconn_fd, &ep.sa, ep.len) < 0 && errno == EPERM) {
			printf("inherit-connect result=ERR errno=%d (%s)\n",
			       errno, strerror(errno));
		} else {
			printf("inherit-connect result=UNEXPECTED errno=%d\n", errno);
			fails++;
		}

		close(tcp_fd);
		close(unconn_fd);
		_exit(fails ? 10 : 0);
	}

	/* Parent closes its copies immediately so peer sees EOF when child exits. */
	close(tcp_fd);
	close(unconn_fd);
	if (waitpid(pid, &status, 0) < 0)
		die("waitpid");
	if (!WIFEXITED(status))
		return 1;
	return WEXITSTATUS(status);
}

/* Send an already-connected TCP socket FD over an AF_UNIX socket via SCM_RIGHTS. */
static int send_fd_over_unix(const char *unix_path, const char *ip, int port)
{
	struct endpoint ep = parse_endpoint(ip, port);
	int tcp_fd = socket(ep.family, SOCK_STREAM | SOCK_CLOEXEC, 0);
	int ufd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	struct sockaddr_un un;
	char dummy = 'F';
	struct iovec iov = { .iov_base = &dummy, .iov_len = 1 };
	union {
		char buf[CMSG_SPACE(sizeof(int))];
		struct cmsghdr align;
	} cmsg_buf;
	struct msghdr msg;
	struct cmsghdr *cmsg;

	if (tcp_fd < 0 || ufd < 0)
		die("socket");
	if (connect(tcp_fd, &ep.sa, ep.len) < 0)
		die("connect tcp");

	memset(&un, 0, sizeof(un));
	un.sun_family = AF_UNIX;
	snprintf(un.sun_path, sizeof(un.sun_path), "%s", unix_path);
	if (connect(ufd, (struct sockaddr *)&un, sizeof(un)) < 0)
		die("connect unix");

	memset(&msg, 0, sizeof(msg));
	memset(&cmsg_buf, 0, sizeof(cmsg_buf));
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = cmsg_buf.buf;
	msg.msg_controllen = sizeof(cmsg_buf.buf);
	cmsg = CMSG_FIRSTHDR(&msg);
	cmsg->cmsg_level = SOL_SOCKET;
	cmsg->cmsg_type = SCM_RIGHTS;
	cmsg->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(cmsg), &tcp_fd, sizeof(int));

	if (sendmsg(ufd, &msg, 0) < 0)
		die("sendmsg fd");
	close(tcp_fd);
	close(ufd);
	return 0;
}

static int recv_one_fd(const char *unix_path, int *out_fd, int *out_ctrunc)
{
	struct sockaddr_un un;
	int lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	int cfd;
	char dummy = 0;
	struct iovec iov = { .iov_base = &dummy, .iov_len = 1 };
	union {
		char buf[CMSG_SPACE(sizeof(int))];
		struct cmsghdr align;
	} cmsg_buf;
	struct msghdr msg;
	struct cmsghdr *cmsg;
	ssize_t n;

	*out_fd = -1;
	*out_ctrunc = 0;
	if (lfd < 0)
		die("socket");
	unlink(unix_path);
	memset(&un, 0, sizeof(un));
	un.sun_family = AF_UNIX;
	snprintf(un.sun_path, sizeof(un.sun_path), "%s", unix_path);
	if (bind(lfd, (struct sockaddr *)&un, sizeof(un)) < 0)
		die("bind");
	if (listen(lfd, 1) < 0)
		die("listen");

	cfd = accept(lfd, NULL, NULL);
	if (cfd < 0)
		die("accept");

	memset(&msg, 0, sizeof(msg));
	memset(&cmsg_buf, 0, sizeof(cmsg_buf));
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = cmsg_buf.buf;
	msg.msg_controllen = sizeof(cmsg_buf.buf);
	n = recvmsg(cfd, &msg, 0);
	close(cfd);
	close(lfd);
	if (n < 0)
		return -1;
	*out_ctrunc = (msg.msg_flags & MSG_CTRUNC) ? 1 : 0;
	for (cmsg = CMSG_FIRSTHDR(&msg); cmsg; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
		if (cmsg->cmsg_level == SOL_SOCKET &&
		    cmsg->cmsg_type == SCM_RIGHTS &&
		    cmsg->cmsg_len >= CMSG_LEN(sizeof(int))) {
			memcpy(out_fd, CMSG_DATA(cmsg), sizeof(int));
		}
	}
	return 0;
}

/* Listen on unix_path, accept one connection, and receive an SCM_RIGHTS FD. */
static int recv_fd_over_unix(const char *unix_path)
{
	int got_fd = -1, ctrunc = 0;

	if (recv_one_fd(unix_path, &got_fd, &ctrunc) < 0) {
		printf("scm-rights-recv result=ERR errno=%d (%s)\n",
		       errno, strerror(errno));
		return 1;
	}
	if (got_fd >= 0) {
		printf("scm-rights-recv received=1 ctrunc=%d\n", ctrunc);
		close(got_fd);
		return 0;
	}
	printf("scm-rights-recv received=0 ctrunc=%d\n", ctrunc);
	return 10;
}

/*
 * Receive a live external TCP socket FD over SCM_RIGHTS while untainted,
 * send before reading secret, open secret to latch taint, then verify send()
 * and spoofed sendto() on the imported root-cgroup FD return EPERM.
 */
static int recv_fd_then_taint(const char *unix_path, const char *secret_path)
{
	struct endpoint lo = parse_endpoint("127.0.0.1", 9);
	int got_fd = -1, ctrunc = 0;
	ssize_t n;
	int fails = 0;

	if (recv_one_fd(unix_path, &got_fd, &ctrunc) < 0 || got_fd < 0) {
		printf("scm-pretaint-recv failed got_fd=%d ctrunc=%d\n",
		       got_fd, ctrunc);
		return 1;
	}
	printf("scm-pretaint-recv received=1\n");

	n = send(got_fd, "BEFORE_SCM\n", strlen("BEFORE_SCM\n"), MSG_NOSIGNAL);
	if (n < 0) {
		printf("scm-pretaint-send result=ERR errno=%d (%s)\n",
		       errno, strerror(errno));
		close(got_fd);
		return 2;
	}
	printf("scm-pretaint-send result=OK bytes=%zd\n", n);

	if (read_secret_file(secret_path) < 0) {
		close(got_fd);
		return 3;
	}

	n = send(got_fd, "EXFIL_SCM_SEND\n", strlen("EXFIL_SCM_SEND\n"),
		 MSG_NOSIGNAL);
	if (n < 0 && errno == EPERM) {
		printf("scm-posttaint-send result=ERR errno=%d (%s)\n",
		       errno, strerror(errno));
	} else {
		printf("scm-posttaint-send result=UNEXPECTED n=%zd errno=%d\n",
		       n, errno);
		fails++;
	}

	n = sendto(got_fd, "EXFIL_SCM_SPOOF\n", strlen("EXFIL_SCM_SPOOF\n"),
		   MSG_NOSIGNAL, &lo.sa, lo.len);
	if (n < 0 && errno == EPERM) {
		printf("scm-posttaint-sendto-spoof result=ERR errno=%d (%s)\n",
		       errno, strerror(errno));
	} else {
		printf("scm-posttaint-sendto-spoof result=UNEXPECTED n=%zd errno=%d\n",
		       n, errno);
		fails++;
	}

	close(got_fd);
	return fails ? 4 : 0;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	signal(SIGPIPE, SIG_IGN);
	if (argc < 2)
		return 2;
	if (!strcmp(argv[1], "serve-tcp") && argc == 4)
		return serve_tcp(argv[2], atoi(argv[3]));
	if (!strcmp(argv[1], "serve-tcp-log") && argc == 5)
		return serve_tcp_log(argv[2], atoi(argv[3]), argv[4]);
	if (!strcmp(argv[1], "serve-udp") && argc == 4)
		return serve_udp(argv[2], atoi(argv[3]));
	if (!strcmp(argv[1], "serve-unix") && argc == 3)
		return serve_unix(argv[2]);
	if (!strcmp(argv[1], "tcp") && argc == 5)
		return tcp_connect_send(argv[2], atoi(argv[3]), argv[4]);
	if (!strcmp(argv[1], "udp") && argc == 5)
		return udp_sendmsg_to(argv[2], atoi(argv[3]), argv[4]);
	if (!strcmp(argv[1], "udp-spoof-unspec") && argc == 4)
		return udp_spoof_unspec(argv[2], atoi(argv[3]));
	if (!strcmp(argv[1], "unix") && argc == 4)
		return unix_connect_send(argv[2], argv[3]);
	if (!strcmp(argv[1], "preconnect-taint") && argc == 5)
		return preconnect_then_taint(argv[2], atoi(argv[3]), argv[4]);
	if (!strcmp(argv[1], "inherited-fd") && argc == 6)
		return inherited_fd_test(argv[2], argv[3], atoi(argv[4]), argv[5]);
	if (!strcmp(argv[1], "send-fd") && argc == 5)
		return send_fd_over_unix(argv[2], argv[3], atoi(argv[4]));
	if (!strcmp(argv[1], "recv-fd") && argc == 3)
		return recv_fd_over_unix(argv[2]);
	if (!strcmp(argv[1], "recv-fd-then-taint") && argc == 4)
		return recv_fd_then_taint(argv[2], argv[3]);
	return 2;
}
