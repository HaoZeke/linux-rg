/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Three-port ephemeral range. Hold 40000 and 40001, prove that 40002
 * still accepts an explicit bind, then bind a third TCP socket to port 0.
 *
 * bindodd.kernel on the command line is old or new. The result line is
 * the observation. EADDRINUSE from the port 0 bind is not a setup
 * failure: the host decides which kernel that result belongs to.
 */
#define _GNU_SOURCE

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static void fail(const char *what)
{
	printf("FAIL  %s: %s\n", what, strerror(errno));
	fflush(stdout);
}

static int kernel_kind(char *dst, size_t n)
{
	FILE *fp;
	char buf[4096];
	char *p;

	fp = fopen("/proc/cmdline", "r");
	if (!fp || !fgets(buf, sizeof(buf), fp)) {
		if (fp)
			fclose(fp);
		return -1;
	}
	fclose(fp);
	p = strstr(buf, "bindodd.kernel=");
	if (!p)
		return -1;
	p += strlen("bindodd.kernel=");
	if (strncmp(p, "old", 3) == 0) {
		snprintf(dst, n, "old");
		return 0;
	}
	if (strncmp(p, "new", 3) == 0) {
		snprintf(dst, n, "new");
		return 0;
	}
	return -1;
}

static int read_range(int *lo, int *hi)
{
	FILE *fp;
	int n;

	fp = fopen("/proc/sys/net/ipv4/ip_local_port_range", "r");
	if (!fp)
		return -1;
	n = fscanf(fp, "%d %d", lo, hi);
	fclose(fp);
	return n == 2 ? 0 : -1;
}

static int read_autobind(int *out)
{
	FILE *fp;
	int n;

	fp = fopen("/proc/sys/net/ipv4/ip_autobind_reuse", "r");
	if (!fp)
		return -1;
	n = fscanf(fp, "%d", out);
	fclose(fp);
	return n == 1 ? 0 : -1;
}

static int bind_port(int family, unsigned short port)
{
	int fd;
	int one = 1;
	int saved;
	struct sockaddr_in in4;
	struct sockaddr_in6 in6;
	const struct sockaddr *addr;
	socklen_t len;

	fd = socket(family, SOCK_STREAM, IPPROTO_TCP);
	if (fd < 0)
		return -1;
	if (family == AF_INET6 &&
	    setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one)) != 0) {
		saved = errno;
		close(fd);
		errno = saved;
		return -1;
	}
	if (family == AF_INET) {
		memset(&in4, 0, sizeof(in4));
		in4.sin_family = AF_INET;
		in4.sin_port = htons(port);
		in4.sin_addr.s_addr = htonl(INADDR_ANY);
		addr = (const struct sockaddr *)&in4;
		len = sizeof(in4);
	} else {
		memset(&in6, 0, sizeof(in6));
		in6.sin6_family = AF_INET6;
		in6.sin6_port = htons(port);
		in6.sin6_addr = in6addr_any;
		addr = (const struct sockaddr *)&in6;
		len = sizeof(in6);
	}
	if (bind(fd, addr, len) != 0) {
		saved = errno;
		close(fd);
		errno = saved;
		return -1;
	}
	return fd;
}

static int local_port(int fd)
{
	struct sockaddr_storage ss;
	socklen_t len = sizeof(ss);

	if (getsockname(fd, (struct sockaddr *)&ss, &len) != 0)
		return -1;
	if (ss.ss_family == AF_INET)
		return ntohs(((struct sockaddr_in *)&ss)->sin_port);
	if (ss.ss_family == AF_INET6)
		return ntohs(((struct sockaddr_in6 *)&ss)->sin6_port);
	return -1;
}

static int one_family(const char *kind, int version, int lo, int hi)
{
	int family = version == 4 ? AF_INET : AF_INET6;
	int hold_a = -1;
	int hold_b = -1;
	int expfd = -1;
	int autofd = -1;
	int hold0 = -1;
	int hold1 = -1;
	int explicit_ret = -1;
	int explicit_errno = 0;
	int bind0 = -1;
	int bind0_errno = 0;
	int port = 0;
	int bad = 0;

	hold_a = bind_port(family, 40000);
	if (hold_a < 0) {
		fail("bind 40000");
		bad = 1;
	} else {
		hold0 = 0;
	}
	hold_b = bind_port(family, 40001);
	if (hold_b < 0) {
		fail("bind 40001");
		bad = 1;
	} else {
		hold1 = 0;
	}
	expfd = bind_port(family, 40002);
	if (expfd < 0) {
		explicit_errno = errno;
		fail("explicit bind 40002");
		bad = 1;
	} else {
		explicit_ret = 0;
		close(expfd);
		expfd = -1;
	}
	autofd = bind_port(family, 0);
	if (autofd < 0) {
		bind0_errno = errno;
	} else {
		bind0 = 0;
		port = local_port(autofd);
		if (port < 0) {
			fail("getsockname");
			bad = 1;
			port = 0;
		}
		close(autofd);
		autofd = -1;
	}
	if (hold_a >= 0)
		close(hold_a);
	if (hold_b >= 0)
		close(hold_b);

	printf("tcp-bind-odd-port: result kernel=%s family=%d range_lo=%d range_hi=%d hold0=%d hold1=%d explicit=%d explicit_errno=%d bind0=%d bind0_errno=%d port=%d\n",
	       kind, version, lo, hi, hold0, hold1, explicit_ret, explicit_errno,
	       bind0, bind0_errno, port);
	fflush(stdout);
	return bad;
}

int main(void)
{
	char kind[8];
	int lo = -1;
	int hi = -1;
	int autobind = -1;
	int bad = 0;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (kernel_kind(kind, sizeof(kind)) != 0) {
		printf("FAIL  bindodd.kernel is missing from the command line\n");
		return 1;
	}
	if (read_range(&lo, &hi) != 0) {
		fail("read ip_local_port_range");
		return 1;
	}
	if (read_autobind(&autobind) != 0) {
		fail("read ip_autobind_reuse");
		return 1;
	}
	printf("tcp-bind-odd-port: autobind=%d\n", autobind);
	fflush(stdout);
	bad |= one_family(kind, 4, lo, hi);
	bad |= one_family(kind, 6, lo, hi);
	return bad ? 1 : 0;
}
