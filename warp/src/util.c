#include "warp.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

const char *warp_prog = "warp";

void die(const char *fmt, ...)
{
	va_list ap;

	fprintf(stderr, "%s: ", warp_prog);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	exit(1);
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

int read_key_file(const char *path, unsigned char key[32])
{
	char buf[80];
	int fd;
	ssize_t n;

	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n < 0)
		return -errno;
	buf[n] = '\0';
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
		buf[--n] = '\0';
	if (hex_parse(buf, key, 32))
		return -EINVAL;
	return 0;
}

int write_hex_file(const char *path, const unsigned char *key, size_t len)
{
	char text[160];
	int fd;
	ssize_t n, off;

	if (len * 2 + 2 > sizeof(text))
		return -E2BIG;
	hex_format(key, len, text);
	strcat(text, "\n");
	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0)
		return -errno;
	off = 0;
	n = (ssize_t)strlen(text);
	while (off < n) {
		ssize_t w = write(fd, text + off, (size_t)(n - off));

		if (w < 0) {
			int err = errno;

			close(fd);
			return -err;
		}
		off += w;
	}
	close(fd);
	return 0;
}

int write_text_file(const char *path, const char *text)
{
	int fd;
	size_t len, off;

	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0)
		return -errno;
	len = strlen(text);
	off = 0;
	while (off < len) {
		ssize_t w = write(fd, text + off, len - off);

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

int read_text_file(const char *path, char *buf, size_t cap)
{
	int fd;
	ssize_t n;

	if (cap == 0)
		return -EINVAL;
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	n = read(fd, buf, cap - 1);
	close(fd);
	if (n < 0)
		return -errno;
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
	if (waitpid(pid, &status, 0) < 0)
		return -errno;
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
		ssize_t w = write(fd, value + off, len - off);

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
		ssize_t w = write(fd, p + off, len - off);

		if (w < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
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
		r = read(fd, &c, 1);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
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
