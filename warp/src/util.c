#include "warp.h"

#include "../include/warp_uapi.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

const char *warp_prog = "warp";

static pid_t watched[8];
static int nwatched;

void watch_child(pid_t pid)
{
	if (pid > 0 && nwatched < (int)(sizeof(watched) / sizeof(watched[0])))
		watched[nwatched++] = pid;
}

void die(const char *fmt, ...)
{
	va_list ap;
	int i;

	for (i = 0; i < nwatched; i++) {
		if (watched[i] > 0)
			kill(watched[i], SIGKILL);
	}
	fprintf(stderr, "%s: ", warp_prog);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	exit(1);
}

void secret_wipe(void *p, size_t n)
{
	if (p && n)
		explicit_bzero(p, n);
}

void *xmalloc(size_t n)
{
	void *p;

	if (n == 0)
		n = 1;
	p = calloc(1, n);
	if (!p)
		die("out of memory");
	return p;
}

int parse_bounded(const char *text, unsigned long max, unsigned long *out)
{
	char *end = NULL;
	unsigned long value;

	if (!text || text[0] < '0' || text[0] > '9')
		return -EINVAL;
	errno = 0;
	value = strtoul(text, &end, 10);
	if (errno || end == text || !end || *end != '\0' || value > max)
		return -EINVAL;
	*out = value;
	return 0;
}

int origin_ok(const char *origin)
{
	size_t i, n;

	if (!origin)
		return 0;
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

int fill_random(void *buf, size_t n)
{
	unsigned char *p = buf;
	size_t left = n;
	int fd;

	while (left) {
		ssize_t r = getrandom(p, left, 0);

		if (r < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		p += (size_t)r;
		left -= (size_t)r;
	}
	if (left == 0)
		return 0;
	fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	while (left) {
		ssize_t r = read(fd, p, left);

		if (r < 0) {
			int err = errno;

			if (err == EINTR)
				continue;
			close(fd);
			return -err;
		}
		if (r == 0) {
			close(fd);
			return -EIO;
		}
		p += (size_t)r;
		left -= (size_t)r;
	}
	close(fd);
	return 0;
}

static int nibble(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

int hex_parse(const char *text, unsigned char *out, size_t len)
{
	size_t i;

	if (!text)
		return -1;
	for (i = 0; i < len; i++) {
		int hi, lo;

		if (!text[i * 2] || !text[i * 2 + 1])
			return -1;
		hi = nibble(text[i * 2]);
		lo = nibble(text[i * 2 + 1]);
		if (hi < 0 || lo < 0)
			return -1;
		out[i] = (unsigned char)((hi << 4) | lo);
	}
	if (text[len * 2] != '\0' && text[len * 2] != '\n')
		return -1;
	return 0;
}

void hex_format(const unsigned char *in, size_t len, char *out)
{
	static const char hex[] = "0123456789abcdef";
	size_t i;

	for (i = 0; i < len; i++) {
		out[i * 2] = hex[in[i] >> 4];
		out[i * 2 + 1] = hex[in[i] & 0x0f];
	}
	out[len * 2] = '\0';
}

static ssize_t read_retry(int fd, void *buf, size_t n)
{
	for (;;) {
		ssize_t r = read(fd, buf, n);

		if (r < 0 && errno == EINTR)
			continue;
		return r;
	}
}

static ssize_t write_retry(int fd, const void *buf, size_t n)
{
	for (;;) {
		ssize_t w = write(fd, buf, n);

		if (w < 0 && errno == EINTR)
			continue;
		return w;
	}
}

int read_key_file(const char *path, unsigned char key[32])
{
	char buf[80];
	int fd, rc = 0;
	ssize_t n;

	fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return -errno;
	n = read_retry(fd, buf, sizeof(buf) - 1);
	if (n < 0)
		rc = errno;
	close(fd);
	if (n < 0) {
		secret_wipe(buf, sizeof(buf));
		return -rc;
	}
	if (n == (ssize_t)sizeof(buf) - 1) {
		secret_wipe(buf, sizeof(buf));
		return -E2BIG;
	}
	buf[n] = '\0';
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
		buf[--n] = '\0';
	rc = hex_parse(buf, key, 32) ? -EINVAL : 0;
	secret_wipe(buf, sizeof(buf));
	return rc;
}

static int write_private(const char *path, const char *text, size_t len)
{
	int fd, rc = 0;
	size_t off = 0;

	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd < 0)
		return -errno;
	if (fchmod(fd, 0600) < 0) {
		rc = -errno;
		goto out;
	}
	while (off < len) {
		ssize_t w = write_retry(fd, text + off, len - off);

		if (w < 0) {
			rc = -errno;
			goto out;
		}
		off += (size_t)w;
	}
out:
	close(fd);
	return rc;
}

int write_hex_file(const char *path, const unsigned char *key, size_t len)
{
	char text[160];
	int rc;

	if (len > 64 || len * 2 + 2 > sizeof(text))
		return -E2BIG;
	hex_format(key, len, text);
	text[len * 2] = '\n';
	text[len * 2 + 1] = '\0';
	rc = write_private(path, text, len * 2 + 1);
	secret_wipe(text, sizeof(text));
	return rc;
}

int write_text_file(const char *path, const char *text)
{
	size_t len = strlen(text);

	return write_private(path, text, len);
}

int read_text_file(const char *path, char *buf, size_t cap)
{
	int fd, rc = 0;
	ssize_t n;

	if (cap == 0)
		return -EINVAL;
	fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return -errno;
	n = read_retry(fd, buf, cap - 1);
	if (n < 0)
		rc = errno;
	close(fd);
	if (n < 0)
		return -rc;
	if ((size_t)n == cap - 1)
		return -E2BIG;
	buf[n] = '\0';
	return 0;
}

int run_cmd(char *const argv[])
{
	pid_t pid;
	int status;
	int i;

	pid = fork();
	if (pid < 0)
		return -errno;
	if (pid == 0) {
		execvp(argv[0], argv);
		fprintf(stderr, "%s: exec %s: %s\n", warp_prog, argv[0],
			strerror(errno));
		_exit(127);
	}
	for (;;) {
		if (waitpid(pid, &status, 0) < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		break;
	}
	if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
		return 0;
	fprintf(stderr, "%s: command failed:", warp_prog);
	for (i = 0; argv[i]; i++)
		fprintf(stderr, " %s", argv[i]);
	fputc('\n', stderr);
	if (WIFEXITED(status))
		return WEXITSTATUS(status) ? WEXITSTATUS(status) : -1;
	return -1;
}

int write_sysctl(const char *path, const char *value)
{
	int fd;
	size_t len, off;

	fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	len = strlen(value);
	off = 0;
	while (off < len) {
		ssize_t w = write_retry(fd, value + off, len - off);

		if (w < 0) {
			int err = errno;

			close(fd);
			return -err;
		}
		off += (size_t)w;
	}
	close(fd);
	return 0;
}

int write_full(int fd, const void *buf, size_t len)
{
	const char *p = buf;
	size_t off = 0;

	while (off < len) {
		ssize_t w = write_retry(fd, p + off, len - off);

		if (w < 0)
			return -errno;
		off += (size_t)w;
	}
	return 0;
}

int read_line_fd(int fd, char *buf, size_t cap, int timeout_ms)
{
	size_t n = 0;
	int first = 1;

	if (cap == 0)
		return -EINVAL;
	while (n + 1 < cap) {
		struct pollfd pfd;
		char c;
		ssize_t r;
		int w;

		pfd.fd = fd;
		pfd.events = POLLIN;
		w = poll(&pfd, 1, first ? timeout_ms : 1000);
		first = 0;
		if (w < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		if (w == 0)
			return -ETIMEDOUT;
		r = read_retry(fd, &c, 1);
		if (r < 0)
			return -errno;
		if (r == 0)
			return -EPIPE;
		if (c == '\n') {
			buf[n] = '\0';
			return 0;
		}
		buf[n++] = c;
	}
	return -E2BIG;
}
