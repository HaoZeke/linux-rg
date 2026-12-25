// SPDX-License-Identifier: 0BSD
/*
 * Reads the state of another process and compares each result.
 *
 *   read-scope-test target FILE [any]
 *       Writes its process ID to FILE and waits. With "any" it first allows
 *       every tracer with PR_SET_PTRACER.
 *   read-scope-test read PID WHAT=WANT...
 *       Reads the process PID, or itself when PID is "self".
 *   read-scope-test child WHAT=WANT...
 *       Forks a child that forks another one, and reads the second.
 *   read-scope-test write FILE VALUE WANT
 *       Drops CAP_SYS_PTRACE and writes VALUE to FILE.
 *
 * WANT is ok or the name of an error. The addresses in stat have no error, so
 * for stat it is ok or hidden.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/capability.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;

static void die(const char *what)
{
	perror(what);
	exit(2);
}

/* Opens the file and reads its start. Returns 0 or an error. */
static int read_file(pid_t pid, const char *name, char *text, size_t size)
{
	char path[64];
	ssize_t length;
	int fd, error;

	snprintf(path, sizeof(path), "/proc/%d/%s", pid, name);
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return errno;
	/* pagemap only takes a multiple of 8 bytes. */
	length = read(fd, text, (size - 1) & ~7UL);
	error = length < 0 ? errno : 0;
	close(fd);
	text[length < 0 ? 0 : length] = 0;
	return error;
}

static int read_link(pid_t pid, const char *name, char *text, size_t size)
{
	char path[64];
	ssize_t length;

	snprintf(path, sizeof(path), "/proc/%d/%s", pid, name);
	length = readlink(path, text, size - 1);
	if (length < 0)
		return errno;
	text[length] = 0;
	return 0;
}

/* Field 26 is the start of the code. The kernel writes 1 when it hides it. */
static const char *read_stat(pid_t pid, char *text, size_t size)
{
	unsigned long address = 0;
	char *field;
	int error = read_file(pid, "stat", text, size), number;

	if (error)
		return strerrorname_np(error);
	field = strrchr(text, ')');
	for (number = 2; field && number < 26; number++)
		field = strchr(field + 1, ' ');
	if (!field)
		return "short";
	address = strtoul(field, NULL, 10);
	snprintf(text, size, "code starts at %#lx", address);
	return address > 1 ? "ok" : "hidden";
}

static const char *look(pid_t pid, const char *what, char *text, size_t size)
{
	int error;

	text[0] = 0;
	if (!strcmp(what, "stat"))
		return read_stat(pid, text, size);
	if (!strcmp(what, "robust_list")) {
		void *head;
		size_t length;

		error = syscall(SYS_get_robust_list, pid, &head, &length) ? errno : 0;
	} else if (!strcmp(what, "exe") || !strcmp(what, "cwd") ||
		   !strcmp(what, "ns/mnt")) {
		error = read_link(pid, what, text, size);
	} else {
		error = read_file(pid, what, text, size);
		text[strcspn(text, "\n")] = 0;
		/* These are not text. */
		if (!strcmp(what, "pagemap") || !strcmp(what, "mem"))
			text[0] = 0;
		/* Nothing is mapped at address 0, so an open that works ends here. */
		if (!strcmp(what, "mem") && error == EIO)
			error = 0;
	}
	return error ? strerrorname_np(error) : "ok";
}

static void check(const char *who, pid_t pid, char **arguments)
{
	for (; *arguments; arguments++) {
		char what[32], text[4096];
		const char *want = strchr(*arguments, '='), *got;
		int good;

		if (!want || want - *arguments >= (long)sizeof(what))
			die("WHAT=WANT");
		snprintf(what, sizeof(what), "%.*s", (int)(want - *arguments),
			 *arguments);
		want++;
		got = look(pid, what, text, sizeof(text));
		good = !strcmp(got, want);
		failures += !good;
		printf("%s  uid %d reads %-11s of %s: %s%s%.90s", good ? "ok  " : "FAIL",
		       getuid(), what, who, got, text[0] ? ", " : "", text);
		if (!good)
			printf(", wanted %s", want);
		putchar('\n');
	}
}

static void be_target(const char *path, int any)
{
	FILE *file;

	if (any && prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0))
		die("PR_SET_PTRACER");
	file = fopen(path, "w");
	if (!file)
		die(path);
	fprintf(file, "%d\n", getpid());
	if (fclose(file))
		die(path);
	for (;;)
		pause();
}

static void check_grandchild(char **arguments)
{
	int ready[2], done[2], status;
	pid_t child, grandchild;
	char byte;

	if (pipe(ready) || pipe(done))
		die("pipe");
	fflush(stdout);
	child = fork();
	if (child < 0)
		die("fork");
	if (!child) {
		close(done[1]);
		grandchild = fork();
		if (grandchild < 0)
			die("fork");
		if (!grandchild)
			_exit(read(done[0], &byte, 1) != 0);
		if (write(ready[1], &grandchild, sizeof(grandchild)) !=
		    sizeof(grandchild))
			die("write");
		_exit(waitpid(grandchild, &status, 0) != grandchild || status);
	}
	if (read(ready[0], &grandchild, sizeof(grandchild)) != sizeof(grandchild))
		die("read");
	check("a grandchild", grandchild, arguments);
	close(done[1]);
	if (waitpid(child, &status, 0) != child || status)
		die("the child failed");
}

static void write_without_capability(const char *path, const char *value,
				     const char *want)
{
	struct __user_cap_header_struct header = {
		.version = _LINUX_CAPABILITY_VERSION_3,
	};
	struct __user_cap_data_struct data[2];
	const char *got = "ok";
	int fd;

	if (syscall(SYS_capget, &header, data))
		die("capget");
	data[CAP_TO_INDEX(CAP_SYS_PTRACE)].effective &= ~CAP_TO_MASK(CAP_SYS_PTRACE);
	if (syscall(SYS_capset, &header, data))
		die("capset");
	fd = open(path, O_WRONLY);
	if (fd < 0 || write(fd, value, strlen(value)) < 0)
		got = strerrorname_np(errno);
	failures += !!strcmp(got, want);
	printf("%s  root without CAP_SYS_PTRACE writes %s: %s\n",
	       strcmp(got, want) ? "FAIL" : "ok  ", value, got);
}

int main(int argc, char **argv)
{
	if (argc > 2 && !strcmp(argv[1], "target")) {
		be_target(argv[2], argc > 3 && !strcmp(argv[3], "any"));
	} else if (argc > 3 && !strcmp(argv[1], "read")) {
		int self = !strcmp(argv[2], "self");

		check(self ? "itself" : "another process",
		      self ? getpid() : atoi(argv[2]), argv + 3);
	} else if (argc > 2 && !strcmp(argv[1], "child")) {
		check_grandchild(argv + 2);
	} else if (argc == 5 && !strcmp(argv[1], "write")) {
		write_without_capability(argv[2], argv[3], argv[4]);
	} else {
		fprintf(stderr, "see the top of read-scope-test.c\n");
		return 2;
	}
	return failures != 0;
}
