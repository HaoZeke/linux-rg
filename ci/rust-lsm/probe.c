/*
 * What the guest of ci/rust-lsm needs and busybox does not have.
 *
 *   probe socket FAMILY TYPE PROTOCOL   opens a socket
 *   probe memfd PROGRAM ARG...          runs a copy of PROGRAM in a memfd
 *   probe memfd-path PROGRAM ARG...     the same through /proc/self/fd
 *   probe memfd-script                  runs a script in a memfd
 *   probe memfd-interpreter             runs a script in a file whose
 *                                       interpreter is in a memfd
 *   probe memfd-huge                    runs a script in a memfd of huge pages
 *   probe tmpfile PROGRAM ARG...        runs a copy of PROGRAM in a file
 *                                       without a name on a tmpfs
 *   probe write FILE TEXT               writes TEXT, with the escapes of
 *                                       printf, in one write()
 *   probe write-size FILE SIZE          writes SIZE bytes of empty lines
 *   probe write-fault FILE              writes from an address without memory
 *   probe drop CAPABILITY PROGRAM ARG...  runs PROGRAM without a capability
 *   probe lsm-ids                       lists the modules by number
 *   probe fuzz FILE ROUNDS SEED         writes random directives, and compares
 *                                       the result with a model of the policy
 *
 * Without an error it prints "ok", or runs the program. With one it prints the
 * call and the name of the error, and its exit status is 1.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef __NR_lsm_list_modules
#define __NR_lsm_list_modules 461
#endif

#define HUGE_SIZE (2UL << 20)

extern char **environ;

static int fail(const char *call)
{
	printf("%s: %s\n", call, strerrorname_np(errno));
	return 1;
}

static int ok(void)
{
	puts("ok");
	return 0;
}

static void die(const char *what)
{
	fail(what);
	exit(2);
}

static void copy(const char *from, int to)
{
	int fd = open(from, O_RDONLY);
	struct stat st;

	if (fd < 0 || fstat(fd, &st))
		die(from);
	while (st.st_size > 0) {
		ssize_t n = sendfile(to, fd, NULL, st.st_size);

		if (n <= 0)
			die("sendfile");
		st.st_size -= n;
	}
	close(fd);
}

static int new_memfd(unsigned int flags)
{
	int fd = memfd_create("probe", flags);

	if (fd < 0)
		die("memfd_create");
	return fd;
}

static int run_fd(int fd, char **argv)
{
	fflush(stdout);
	fexecve(fd, argv, environ);
	return fail("fexecve");
}

static int run_path(const char *path, char **argv)
{
	fflush(stdout);
	execve(path, argv, environ);
	return fail("execve");
}

static int run_script(int fd, const char *text)
{
	char *argv[] = { "script", NULL };

	if (write(fd, text, strlen(text)) != (ssize_t)strlen(text))
		die("write");
	return run_fd(fd, argv);
}

static int memfd_interpreter(void)
{
	const char *path = "/tmp/interpreted";
	char *argv[] = { "script", NULL };
	char line[64];
	int fd = new_memfd(0), file;

	copy("/proc/self/exe", fd);
	unlink(path);
	file = open(path, O_WRONLY | O_CREAT | O_EXCL, 0755);
	if (file < 0)
		die(path);
	snprintf(line, sizeof(line), "#!/proc/self/fd/%d interpreter\n", fd);
	if (write(file, line, strlen(line)) != (ssize_t)strlen(line))
		die("write");
	close(file);
	return run_path(path, argv);
}

static int memfd_huge(void)
{
	const char *text = "#!/bin/sh\necho ran from huge pages\nexit 0\n";
	char *argv[] = { "script", NULL };
	int fd = new_memfd(MFD_HUGETLB);
	char *map;

	if (ftruncate(fd, HUGE_SIZE))
		die("ftruncate");
	map = mmap(NULL, HUGE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (map == MAP_FAILED)
		die("mmap");
	strcpy(map, text);
	munmap(map, HUGE_SIZE);
	return run_fd(fd, argv);
}

static int tmpfile_exec(char **argv)
{
	int writer = open("/tmp", O_TMPFILE | O_RDWR, 0755), fd;
	char path[64];

	if (writer < 0)
		die("O_TMPFILE");
	copy(argv[0], writer);
	snprintf(path, sizeof(path), "/proc/self/fd/%d", writer);
	fd = open(path, O_RDONLY);
	if (fd < 0)
		die(path);
	/* A file that is open for writing does not run. */
	close(writer);
	return run_fd(fd, argv);
}

/* Resolves \n, \t, \0, \r, \xHH and \\ in place and returns the length. */
static size_t unescape(char *text)
{
	char *in = text, *out = text;
	unsigned int byte;

	while (*in) {
		if (*in != '\\') {
			*out++ = *in++;
			continue;
		}
		in++;
		switch (*in++) {
		case 'n': *out++ = '\n'; break;
		case 't': *out++ = '\t'; break;
		case 'r': *out++ = '\r'; break;
		case '0': *out++ = '\0'; break;
		case '\\': *out++ = '\\'; break;
		case 'x':
			if (sscanf(in, "%2x", &byte) != 1)
				exit(2);
			*out++ = byte;
			in += 2;
			break;
		default:
			exit(2);
		}
	}
	return out - text;
}

static int write_once(const char *path, const void *data, size_t size)
{
	int fd = open(path, O_WRONLY), saved;
	ssize_t n;

	if (fd < 0)
		return fail("open");
	n = write(fd, data, size);
	saved = errno;
	close(fd);
	errno = saved;
	if (n < 0)
		return fail("write");
	if ((size_t)n != size) {
		printf("write: %zd of %zu bytes\n", n, size);
		return 1;
	}
	return ok();
}

static int lsm_ids(void)
{
	uint64_t ids[32];
	uint32_t size = sizeof(ids);
	long n = syscall(__NR_lsm_list_modules, ids, &size, 0);

	if (n < 0)
		return fail("lsm_list_modules");
	for (long i = 0; i < n; i++)
		printf("%s%llu", i ? " " : "", (unsigned long long)ids[i]);
	putchar('\n');
	return 0;
}

/*
 * The model of the policy. It is C and shares no code with the module.
 */
struct model {
	bool family[AF_MAX];
	bool memfd;
};

/* Reads one line. Returns whether it is right. */
static bool model_line(struct model *m, const char *line, size_t size)
{
	char word[2][32];
	unsigned long value = 0;
	int words = 0;
	size_t i = 0;

	for (;;) {
		size_t start;

		while (i < size && (line[i] == ' ' || line[i] == '\t'))
			i++;
		if (i == size)
			break;
		if (!words && line[i] == '#')
			return true;
		start = i;
		while (i < size && line[i] != ' ' && line[i] != '\t')
			i++;
		if (words == 2 || i - start >= sizeof(word[0]) ||
		    memchr(line + start, 0, i - start))
			return false;
		memcpy(word[words], line + start, i - start);
		word[words++][i - start] = 0;
	}
	if (!words)
		return true;
	if (words != 2)
		return false;

	if (strspn(word[1], "0123456789") != strlen(word[1]) ||
	    strlen(word[1]) > 9 || (word[1][0] == '0' && word[1][1]))
		return false;
	value = strtoul(word[1], NULL, 10);

	if (!strcmp(word[0], "deny_memfd_exec") && value <= 1) {
		m->memfd = value;
		return true;
	}
	if (value < 1 || value >= AF_MAX)
		return false;
	if (!strcmp(word[0], "deny_socket_family"))
		m->family[value] = true;
	else if (!strcmp(word[0], "allow_socket_family"))
		m->family[value] = false;
	else
		return false;
	return true;
}

static bool model_write(struct model *m, const char *data, size_t size)
{
	struct model new = *m;
	const char *end = data + size;

	while (data < end) {
		const char *stop = memchr(data, '\n', end - data);

		if (!stop)
			stop = end;
		if (!model_line(&new, data, stop - data))
			return false;
		data = stop + 1;
	}
	*m = new;
	return true;
}

static size_t model_text(const struct model *m, char *text)
{
	char *p = text;

	for (int i = 0; i < AF_MAX; i++)
		if (m->family[i])
			p += sprintf(p, "deny_socket_family %d\n", i);
	p += sprintf(p, "deny_memfd_exec %d\n", m->memfd);
	return p - text;
}

static unsigned int pick(unsigned int n)
{
	return random() % n;
}

/*
 * Right lines, and some damage in one text of three. "lock 1" does not occur,
 * because the run would end with it.
 */
static size_t random_text(char *text)
{
	static const char *const names[] = {
		"deny_socket_family", "allow_socket_family", "deny_memfd_exec",
	};
	static const char *const odd[] = {
		"", "\n", "# text\n", "  \t\n", "deny_memfd_exec\t \t1  \n",
		"\tallow_socket_family 1\n",
	};
	static const char *const wrong[] = {
		"lock 0\n", "lock\n", "lock 2\n", "deny_socket_family 0\n",
		"deny_socket_family 46\n", "deny_socket_family -1\n",
		"deny_socket_family 029\n", "deny_socket_family +29\n",
		"deny_socket_family 0x1d\n", "deny_socket_family 4294967325\n",
		"deny_socket_family 18446744073709551645\n",
		"deny_memfd_exec 2\n", "deny_memfd_exec 1 1\n",
		"deny_memfd_exec=1\n", "DENY_MEMFD_EXEC 1\n", "deny\n", "1 1\n",
	};
	int lines = pick(8);
	char *p = text;

	for (int i = 0; i < lines; i++) {
		unsigned int name = pick(3);

		if (!pick(6))
			p += sprintf(p, "%s", odd[pick(6)]);
		p += sprintf(p, "%s %u\n", names[name],
			     name == 2 ? pick(2) : 1 + pick(AF_MAX - 1));
	}
	if (!pick(3)) {
		switch (pick(4)) {
		case 0:
			p += sprintf(p, "%s", wrong[pick(17)]);
			break;
		case 1:
			for (int i = pick(200); i >= 0; i--)
				*p++ = random();
			break;
		default:
			for (int i = pick(4); p > text && i >= 0; i--)
				text[pick(p - text)] = random();
			break;
		}
	}
	if (p > text && !pick(4))
		p--;
	return p - text;
}

static void show(const char *what, const char *data, size_t size)
{
	printf("%s: ", what);
	for (size_t i = 0; i < size; i++)
		printf(isprint((unsigned char)data[i]) ? "%c" : "\\x%02x",
		       (unsigned char)data[i]);
	putchar('\n');
}

static int fuzz(const char *path, long rounds, unsigned int seed)
{
	static char text[4096], want[4096], got[4096];
	struct model model = { 0 };
	long accepted = 0, refused = 0;
	int fd = open(path, O_RDWR);
	pid_t child;
	int status;

	if (fd < 0)
		return fail("open");
	srandom(seed);

	/* Another CPU asks the policy all the time. */
	child = fork();
	if (!child) {
		prctl(PR_SET_PDEATHSIG, SIGKILL);
		if (setuid(65534))
			_exit(2);
		for (;;) {
			int s = socket(AF_CAN, SOCK_RAW, 1);

			if (s < 0 && errno != EPERM)
				_exit(3);
			close(s);
		}
	}

	for (long i = 0; i < rounds; i++) {
		size_t size = random_text(text), want_size;
		ssize_t n, got_size;
		bool right;

		right = model_write(&model, text, size);
		errno = 0;
		n = write(fd, text, size);
		want_size = model_text(&model, want);
		got_size = pread(fd, got, sizeof(got), 0);
		if ((right ? n != (ssize_t)size : n != -1 || errno != EINVAL) ||
		    got_size != (ssize_t)want_size ||
		    memcmp(got, want, want_size)) {
			printf("round %ld: write returned %zd, the model says %s\n",
			       i, n, right ? "right" : "EINVAL");
			show("text", text, size);
			show("policy", got, got_size > 0 ? got_size : 0);
			show("model", want, want_size);
			return 1;
		}
		if (right)
			accepted++;
		else
			refused++;
	}
	kill(child, SIGKILL);
	waitpid(child, &status, 0);
	if (!WIFSIGNALED(status)) {
		printf("the sockets ended with %d\n", WEXITSTATUS(status));
		return 1;
	}
	printf("%ld writes accepted, %ld refused with EINVAL, no difference from the model\n",
	       accepted, refused);
	return 0;
}

int main(int argc, char **argv)
{
	const char *mode = argc > 1 ? argv[1] : "";

	if (!strcmp(mode, "socket") && argc == 5) {
		if (socket(atoi(argv[2]), atoi(argv[3]), atoi(argv[4])) < 0)
			return fail("socket");
		return ok();
	}
	if (!strcmp(mode, "memfd") && argc > 2) {
		int fd = new_memfd(MFD_CLOEXEC);

		copy(argv[2], fd);
		return run_fd(fd, argv + 2);
	}
	if (!strcmp(mode, "memfd-path") && argc > 2) {
		int fd = new_memfd(0);
		char path[64];

		copy(argv[2], fd);
		snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
		return run_path(path, argv + 2);
	}
	if (!strcmp(mode, "memfd-script"))
		return run_script(new_memfd(0), "#!/bin/sh\necho ran a script\n");
	if (!strcmp(mode, "memfd-interpreter"))
		return memfd_interpreter();
	if (!strcmp(mode, "interpreter")) {
		printf("ran as the interpreter of %s\n", argv[2]);
		return 0;
	}
	if (!strcmp(mode, "memfd-huge"))
		return memfd_huge();
	if (!strcmp(mode, "tmpfile") && argc > 2)
		return tmpfile_exec(argv + 2);
	if (!strcmp(mode, "write") && argc == 4) {
		size_t size = unescape(argv[3]);

		return write_once(argv[2], argv[3], size);
	}
	if (!strcmp(mode, "write-size") && argc == 4) {
		size_t size = strtoul(argv[3], NULL, 10);
		char *text = malloc(size);

		if (!text)
			die("malloc");
		memset(text, '\n', size);
		return write_once(argv[2], text, size);
	}
	if (!strcmp(mode, "write-fault") && argc == 3)
		return write_once(argv[2], (void *)16, 16);
	if (!strcmp(mode, "drop") && argc > 3) {
		if (prctl(PR_CAPBSET_DROP, atoi(argv[2])))
			die("PR_CAPBSET_DROP");
		execvp(argv[3], argv + 3);
		die(argv[3]);
	}
	if (!strcmp(mode, "lsm-ids"))
		return lsm_ids();
	if (!strcmp(mode, "fuzz") && argc == 5)
		return fuzz(argv[2], atol(argv[3]), atoi(argv[4]));
	fputs("probe: unknown arguments\n", stderr);
	return 2;
}
