#include "warp.h"

#include "../include/warp_uapi.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

/* Linux 7.4 mm/secretmem.c accepts O_CLOEXEC and rejects the fcntl
 * value FD_CLOEXEC (1) with EINVAL. O_CLOEXEC is what sets FD_CLOEXEC
 * on the new descriptor. x86_64 numbers this syscall 447.
 */
#ifndef SYS_memfd_secret
#ifdef __x86_64__
#define SYS_memfd_secret 447
#else
#define SYS_memfd_secret -1
#endif
#endif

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

static size_t secret_map_len(size_t n)
{
	long page = sysconf(_SC_PAGESIZE);
	size_t ps, len;

	if (page < 4096)
		page = 4096;
	ps = (size_t)page;
	if (n == 0 || n > (SIZE_MAX - ps))
		return 0;
	len = (n + ps - 1) & ~(ps - 1);
	return len < n ? 0 : len;
}

static void secret_buf_clear(struct secret_buf *b)
{
	memset(b, 0, sizeof(*b));
	b->fd = -1;
}

int secret_buf_fallback(struct secret_buf *b, size_t n)
{
	size_t len = secret_map_len(n);
	void *p;

	if (!b || !len)
		return -EINVAL;
	p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED)
		return -errno;
	secret_buf_clear(b);
	b->p = p;
	b->n = n;
	b->map_len = len;
	b->fd = -1;
	b->backed = 0;
	return 0;
}

int secret_buf_create(struct secret_buf *b, size_t n)
{
	size_t len = secret_map_len(n);
	void *p;
	int fd, err = ENOSYS;

	if (!b || !len)
		return -EINVAL;
	secret_buf_clear(b);
	if (SYS_memfd_secret < 0)
		err = ENOSYS;
	else {
		fd = (int)syscall(SYS_memfd_secret, (unsigned int)O_CLOEXEC);
		if (fd >= 0) {
			if (ftruncate(fd, (off_t)len) < 0) {
				err = errno;
				close(fd);
			} else {
				p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
				if (p == MAP_FAILED) {
					err = errno;
					close(fd);
				} else if ((fcntl(fd, F_GETFD) & FD_CLOEXEC) == 0 &&
					   fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
					err = errno;
					munmap(p, len);
					close(fd);
				} else {
					b->p = p;
					b->n = n;
					b->map_len = len;
					b->fd = fd;
					b->backed = 1;
					b->fallback_errno = 0;
					return 0;
				}
			}
		} else {
			err = errno;
		}
	}
	/* ENOSYS: the call is missing or secretmem is off.
	 * EPERM: the caller may not create secret memory.
	 * ENFILE: Linux 7.4 returns this when too many secretmem users exist.
	 * ENOMEM: the kernel could not allocate the pages.
	 */
	if (err == ENOSYS || err == EPERM || err == ENFILE || err == ENOMEM) {
		int rc = secret_buf_fallback(b, n);

		if (rc == 0)
			b->fallback_errno = err;
		return rc;
	}
	return -err;
}

void secret_buf_free(struct secret_buf *b)
{
	if (!b || !b->p)
		return;
	secret_wipe(b->p, b->n);
	munmap(b->p, b->map_len);
	if (b->fd >= 0)
		close(b->fd);
	secret_buf_clear(b);
}

/* 0 when the kernel copied the bytes out. Secret pages fail this. */
static int secret_remote_read(unsigned char *p, size_t n)
{
	unsigned char buf[64];
	struct iovec local, remote;
	size_t take = n < sizeof(buf) ? n : sizeof(buf);
	ssize_t got;

	local.iov_base = buf;
	local.iov_len = take;
	remote.iov_base = p;
	remote.iov_len = take;
	got = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
	explicit_bzero(buf, sizeof(buf));
	return got < 0 ? -1 : 0;
}

static const char *secret_errname(int err)
{
	switch (err) {
	case ENOSYS:
		return "ENOSYS";
	case EPERM:
		return "EPERM";
	case ENFILE:
		return "ENFILE";
	case ENOMEM:
		return "ENOMEM";
	default:
		return "error";
	}
}

int secret_buf_selftest(void)
{
	struct secret_buf live, fall;
	int rc;

	memset(&live, 0, sizeof(live));
	memset(&fall, 0, sizeof(fall));
	live.fd = -1;
	fall.fd = -1;
	rc = secret_buf_create(&live, 32);
	if (rc < 0) {
		fprintf(stderr, "memfd_secret create failed: %s\n", strerror(-rc));
		return -1;
	}
	live.p[0] = 0xa5;
	if (live.p[0] != 0xa5) {
		secret_buf_free(&live);
		fprintf(stderr, "memfd_secret buffer was not writable\n");
		return -1;
	}
	if (live.backed) {
		if (live.fd < 0 || (fcntl(live.fd, F_GETFD) & FD_CLOEXEC) == 0) {
			secret_buf_free(&live);
			fprintf(stderr, "memfd_secret descriptor is not close-on-exec\n");
			return -1;
		}
		if (secret_remote_read(live.p, 32) == 0) {
			secret_buf_free(&live);
			fprintf(stderr, "memfd_secret pages were readable through the kernel\n");
			return -1;
		}
		puts("memfd_secret ok direct-map blocked");
	} else {
		printf("memfd_secret fallback %s\n", secret_errname(live.fallback_errno));
	}
	secret_buf_free(&live);

	rc = secret_buf_fallback(&fall, 32);
	if (rc < 0) {
		fprintf(stderr, "memfd_secret fallback failed: %s\n", strerror(-rc));
		return -1;
	}
	fall.p[0] = 0x3c;
	if (fall.backed || fall.p[0] != 0x3c || secret_remote_read(fall.p, 32) != 0) {
		secret_buf_free(&fall);
		fprintf(stderr, "memfd_secret fallback path was not ordinary memory\n");
		return -1;
	}
	secret_buf_free(&fall);
	puts("memfd_secret fallback path ok");
	return 0;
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
