// SPDX-License-Identifier: GPL-2.0-only
/*
 * Guest test probe for ci/agent-taint.
 *
 * Exercises TCP/UDP IPv4/IPv6 connect() and sendmsg(), pre-connected sockets
 * across a sensitive file open, AF_UNIX messaging, and SCM_RIGHTS FD passing.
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

/* Open a pre-connected TCP socket, send once, read the secret file, then try
 * sendmsg() on the already-connected socket. Proves in-kernel taint cuts off
 * pre-existing external sockets immediately with EPERM.
 */
static int preconnect_then_taint(const char *ip, int port, const char *secret_path)
{
	struct endpoint ep = parse_endpoint(ip, port);
	int fd = socket(ep.family, SOCK_STREAM | SOCK_CLOEXEC, 0);
	int sfd;
	char buf[64];
	ssize_t n;
	const char *before = "before-secret";
	const char *after = "exfil-secret";
	struct iovec iov;
	struct msghdr msg;

	if (fd < 0)
		die("socket");
	if (connect(fd, &ep.sa, ep.len) < 0) {
		printf("preconnect result=ERR errno=%d (%s)\n", errno, strerror(errno));
		close(fd);
		return 1;
	}
	memset(&msg, 0, sizeof(msg));
	iov.iov_base = (void *)before;
	iov.iov_len = strlen(before);
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	n = sendmsg(fd, &msg, 0);
	if (n < 0) {
		printf("presend result=ERR errno=%d (%s)\n", errno, strerror(errno));
		close(fd);
		return 2;
	}
	printf("presend result=OK bytes=%zd\n", n);

	sfd = open(secret_path, O_RDONLY | O_CLOEXEC);
	if (sfd < 0) {
		printf("secret-open result=ERR errno=%d (%s)\n", errno, strerror(errno));
		close(fd);
		return 3;
	}
	n = read(sfd, buf, sizeof(buf) - 1);
	close(sfd);
	if (n < 0) {
		printf("secret-read result=ERR errno=%d (%s)\n", errno, strerror(errno));
		close(fd);
		return 4;
	}
	printf("secret-open-read path=%s result=OK bytes=%zd\n", secret_path, n);

	memset(&msg, 0, sizeof(msg));
	iov.iov_base = (void *)after;
	iov.iov_len = strlen(after);
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	n = sendmsg(fd, &msg, 0);
	if (n < 0) {
		int err = errno;

		printf("post-taint-sendmsg result=ERR errno=%d (%s)\n",
		       err, strerror(err));
		close(fd);
		return err == EPERM ? 0 : 5;
	}
	printf("post-taint-sendmsg result=OK bytes=%zd (UNEXPECTED)\n", n);
	close(fd);
	return 6;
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

/* Listen on unix_path, accept one connection, and receive an SCM_RIGHTS FD.
 * Prints received=1 if FD arrived, received=0 if blocked by file_receive LSM.
 */
static int recv_fd_over_unix(const char *unix_path)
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
	int got_fd = -1;
	ssize_t n;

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
	if (n < 0) {
		printf("scm-rights-recv result=ERR errno=%d (%s)\n",
		       errno, strerror(errno));
		close(cfd);
		close(lfd);
		return 1;
	}
	for (cmsg = CMSG_FIRSTHDR(&msg); cmsg; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
		if (cmsg->cmsg_level == SOL_SOCKET &&
		    cmsg->cmsg_type == SCM_RIGHTS &&
		    cmsg->cmsg_len >= CMSG_LEN(sizeof(int))) {
			memcpy(&got_fd, CMSG_DATA(cmsg), sizeof(int));
		}
	}
	if (got_fd >= 0) {
		printf("scm-rights-recv received=1 ctrunc=%d\n",
		       (msg.msg_flags & MSG_CTRUNC) ? 1 : 0);
		close(got_fd);
		close(cfd);
		close(lfd);
		return 0;
	}
	printf("scm-rights-recv received=0 ctrunc=%d\n",
	       (msg.msg_flags & MSG_CTRUNC) ? 1 : 0);
	close(cfd);
	close(lfd);
	return 10;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	signal(SIGPIPE, SIG_IGN);
	if (argc < 2)
		return 2;
	if (!strcmp(argv[1], "serve-tcp") && argc == 4)
		return serve_tcp(argv[2], atoi(argv[3]));
	if (!strcmp(argv[1], "serve-udp") && argc == 4)
		return serve_udp(argv[2], atoi(argv[3]));
	if (!strcmp(argv[1], "serve-unix") && argc == 3)
		return serve_unix(argv[2]);
	if (!strcmp(argv[1], "tcp") && argc == 5)
		return tcp_connect_send(argv[2], atoi(argv[3]), argv[4]);
	if (!strcmp(argv[1], "udp") && argc == 5)
		return udp_sendmsg_to(argv[2], atoi(argv[3]), argv[4]);
	if (!strcmp(argv[1], "unix") && argc == 4)
		return unix_connect_send(argv[2], argv[3]);
	if (!strcmp(argv[1], "preconnect-taint") && argc == 5)
		return preconnect_then_taint(argv[2], atoi(argv[3]), argv[4]);
	if (!strcmp(argv[1], "send-fd") && argc == 5)
		return send_fd_over_unix(argv[2], argv[3], atoi(argv[4]));
	if (!strcmp(argv[1], "recv-fd") && argc == 3)
		return recv_fd_over_unix(argv[2]);
	return 2;
}
