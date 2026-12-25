// SPDX-License-Identifier: 0BSD
/*
 * Read-only FUSE passthrough for a server without privilege, and its misuse.
 *
 *   fuse-passthrough-test DIRECTORY
 *
 * Runs as root on a kernel with 0036-fuse-passthrough-unpriv-ro.patch and the
 * options that ci/boot.config names for it, with /proc and /sys mounted. It
 * mounts a tmpfs with the backing files and a FUSE file system below
 * DIRECTORY, and starts a libfuse3 server that has changed to user 1000 and has
 * no capability, as mount.fuse3 -o drop_privileges does. The name of a FUSE file
 * says which descriptor the server registers as its backing file when somebody
 * opens it. The server passes a refusal of the kernel on to that open. A second
 * server without passthrough has a backing file that tells who opens and reads
 * it. A third one gives the user another connection.
 *
 * It prints a line for each check and exits 1 when one of them failed.
 */
#define FUSE_USE_VERSION 318
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <fuse_kernel.h>
#include <fuse_lowlevel.h>
#include <grp.h>
#include <linux/landlock.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/sendfile.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define USER 1000
#define SIZE (5 * 4096 + 123)
#define DEFAULT_MAX 4096
#define UNPRIV_RO "/proc/sys/fs/fuse/passthrough_unpriv_ro"
#define MAX_BACKING "/proc/sys/fs/fuse/passthrough_unpriv_max_backing"
#define USER_MAX "/proc/sys/user/max_fuse_backing_files"

/* What the server registers for a FUSE file, by the name of that file. */
static const struct node {
	const char *name, *path;
	int flags;
} nodes[] = {
	{ "read", "data", O_RDONLY },
	{ "path", "data", O_PATH },
	{ "wronly", "data", O_WRONLY },
	{ "rdwr", "data", O_RDWR },
	{ "directory", ".", O_RDONLY },
	{ "fifo", "fifo", O_RDONLY | O_NONBLOCK },
	{ "one", "one", O_RDONLY },
	{ "two", "two", O_RDONLY },
	{ "three", "three", O_RDONLY },
	{ "four", "four", O_RDONLY },
	{ "program", "program", O_RDONLY },
	{ "null", "/dev/null", O_RDONLY },
	{ "proc", "/proc/self/maps", O_RDONLY },
	{ "inner", "../inner/plain", O_RDONLY },
	/* No path: a pipe, a memfd, an entry of root, and no passthrough. */
	{ .name = "pipe" }, { .name = "memfd" }, { .name = "given" },
	{ .name = "plain" },
};
#define NODES (sizeof(nodes) / sizeof(nodes[0]))

/* What the server and the short-lived children report. */
static struct {
	int reads, reads_of_user, given, result, count, stop;
	int plain_opens, plain_opens_of_user;
} *shared;

static char data[SIZE], back[256], front[256], inner[256], other[256], view[256];
static int device, inner_device, other_device, backing_dir, failed;
static off_t program_size;
static pid_t server, inner_server, other_server;

/* The server. */

static void node_attr(fuse_ino_t ino, struct stat *st)
{
	memset(st, 0, sizeof(*st));
	st->st_ino = ino;
	st->st_uid = st->st_gid = USER;
	st->st_nlink = 1;
	st->st_mode = ino == FUSE_ROOT_ID ? S_IFDIR | 0755 : S_IFREG | 0777;
	if (ino != FUSE_ROOT_ID)
		st->st_size = strcmp(nodes[ino - FUSE_ROOT_ID - 1].name, "program") ?
			      SIZE : program_size;
}

static void do_init(void *passthrough, struct fuse_conn_info *conn)
{
	if (!passthrough)
		return;
	if (!fuse_set_feature_flag(conn, FUSE_CAP_PASSTHROUGH))
		fprintf(stderr, "the kernel offers no passthrough\n");
	/* A backing file may be on one stacked file system, such as overlayfs. */
	conn->max_backing_stack_depth = 1;
}

static void do_lookup(fuse_req_t req, fuse_ino_t parent, const char *name)
{
	struct fuse_entry_param e = { .attr_timeout = 1, .entry_timeout = 1 };
	size_t i;

	(void)parent;
	for (i = 0; i < NODES && strcmp(name, nodes[i].name); i++)
		;
	if (i == NODES) {
		fuse_reply_err(req, ENOENT);
		return;
	}
	e.ino = FUSE_ROOT_ID + 1 + i;
	node_attr(e.ino, &e.attr);
	fuse_reply_entry(req, &e);
}

static void do_getattr(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi)
{
	struct stat st;

	(void)fi;
	node_attr(ino, &st);
	fuse_reply_attr(req, &st, 1);
}

static int open_backing(const struct node *node)
{
	char path[64];
	int fds[2], fd;

	if (node->path)
		return openat(backing_dir, node->path, node->flags);
	if (!strcmp(node->name, "pipe")) {
		if (pipe(fds))
			return -1;
		close(fds[1]);
		return fds[0];
	}
	/* A memfd is a regular file, on a mount that only the kernel sees. */
	fd = memfd_create("backing", 0);
	if (fd < 0)
		return -1;
	snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
	fds[0] = open(path, O_RDONLY);
	close(fd);
	return fds[0];
}

static void do_open(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi)
{
	const struct node *node = &nodes[ino - FUSE_ROOT_ID - 1];
	int fd, id;

	fi->fh = 0;
	if (!strcmp(node->name, "given")) {
		fi->backing_id = shared->given;
	} else if (!strcmp(node->name, "plain")) {
		shared->plain_opens++;
		shared->plain_opens_of_user += fuse_req_ctx(req)->uid == USER;
	} else {
		fd = open_backing(node);
		if (fd < 0) {
			perror(node->name);
			fuse_reply_err(req, ENXIO);
			return;
		}
		errno = 0;
		id = fuse_passthrough_open(req, fd);
		if (id <= 0) {
			id = errno;
			close(fd);
			fuse_reply_err(req, id);
			return;
		}
		/* From here on only the kernel holds the backing file. */
		close(fd);
		fi->fh = fi->backing_id = id;
	}
	fuse_reply_open(req, fi);
}

static void do_release(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi)
{
	(void)ino;
	if (fi->fh)
		fuse_passthrough_close(req, fi->fh);
	fuse_reply_err(req, 0);
}

static void do_read(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off,
		    struct fuse_file_info *fi)
{
	(void)ino, (void)size, (void)off, (void)fi;
	shared->reads++;
	shared->reads_of_user += fuse_req_ctx(req)->uid == USER;
	fuse_reply_buf(req, NULL, 0);
}

static const struct fuse_lowlevel_ops operations = {
	.init = do_init,
	.lookup = do_lookup,
	.getattr = do_getattr,
	.open = do_open,
	.release = do_release,
	.read = do_read,
};

/* libfuse logs a refused ioctl before the caller can look at errno. */
static void keep_errno(enum fuse_log_level level, const char *format, va_list ap)
{
	int saved = errno;

	(void)level;
	vprintf(format, ap);
	fflush(stdout);
	errno = saved;
}

static void drop_privileges(void)
{
	if (setgroups(0, NULL) || setresgid(USER, USER, USER) ||
	    setresuid(USER, USER, USER) ||
	    prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) ||
	    prctl(PR_SET_DUMPABLE, 0, 0, 0, 0)) {
		perror("cannot drop the privileges");
		_exit(1);
	}
}

/*
 * The server may execute no file, as one whose Landlock rules only let it read
 * its cache. Others can still execute what it serves.
 */
static void forbid_execution(void)
{
	const struct landlock_ruleset_attr rules = {
		.handled_access_fs = LANDLOCK_ACCESS_FS_EXECUTE,
	};
	int fd = syscall(SYS_landlock_create_ruleset, &rules, sizeof(rules), 0);

	if (fd < 0 || syscall(SYS_landlock_restrict_self, fd, 0)) {
		perror("landlock");
		_exit(1);
	}
	close(fd);
}

static int serve(int fuse, bool passthrough)
{
	char *argv[] = { "fuse-passthrough-test", NULL }, path[32];
	struct fuse_args args = FUSE_ARGS_INIT(1, argv);
	struct fuse_session *session;

	drop_privileges();
	forbid_execution();
	fuse_set_log_func(keep_errno);
	session = fuse_session_new(&args, &operations, sizeof(operations),
				   passthrough ? &passthrough : NULL);
	snprintf(path, sizeof(path), "/dev/fd/%d", fuse);
	if (!session || fuse_session_mount(session, path))
		return 1;
	return fuse_session_loop(session) != 0;
}

/* The checks. */

static void check(bool good, const char *format, ...)
{
	va_list ap;

	va_start(ap, format);
	printf("fuse: ");
	vprintf(format, ap);
	printf("%s\n", good ? "" : "   <- WRONG");
	fflush(stdout);
	va_end(ap);
	failed += !good;
}

static const char *result(int error)
{
	return error ? strerrorname_np(error) : "ok";
}

/* Writes a setting. Returns the error. */
static int set(const char *path, int value)
{
	char text[16];
	int fd = open(path, O_WRONLY), len, error = 0;

	if (fd < 0)
		return errno;
	len = snprintf(text, sizeof(text), "%d\n", value);
	if (write(fd, text, len) != len)
		error = errno;
	close(fd);
	return error;
}

static void check_set(const char *path, int value, int want)
{
	int error = set(path, value);

	check(error == want, "%s = %d: %s", strrchr(path, '/') + 1, value,
	      result(error));
}

static int get(const char *path)
{
	FILE *f = fopen(path, "r");
	int value = -1;

	if (f) {
		if (fscanf(f, "%d", &value) != 1)
			value = -1;
		fclose(f);
	}
	return value;
}

/* Opens a FUSE file as root, and checks what the open returns. */
static int open_front(const char *name, int flags, int want, const char *what)
{
	char path[512];
	int fd, error;

	snprintf(path, sizeof(path), "%s/%s", front, name);
	fd = open(path, flags);
	error = fd < 0 ? errno : 0;
	check(error == want, "%s: %s", what, result(error));
	return fd;
}

struct fdinfo {
	int files, lines, ro;
	unsigned long long opens;
	/* The last entry. */
	int id;
	unsigned int major, minor;
	unsigned long long ino;
};

/* What the kernel says about the server's descriptor of /dev/fuse. */
static struct fdinfo fdinfo(bool show)
{
	struct fdinfo info = { .files = -1 };
	char path[64], line[256], mode[4];
	FILE *f;

	snprintf(path, sizeof(path), "/proc/%d/fdinfo/%d", server, device);
	f = fopen(path, "r");
	while (f && fgets(line, sizeof(line), f)) {
		if (show && !strncmp(line, "fuse_backing", 12))
			printf("fuse:   %s", line);
		sscanf(line, "fuse_backing_files: %d", &info.files);
		sscanf(line, "fuse_backing_opens: %llu", &info.opens);
		if (sscanf(line, "fuse_backing: %d %u:%u %llu %3s", &info.id,
			   &info.major, &info.minor, &info.ino, mode) == 5) {
			info.lines++;
			info.ro += !strcmp(mode, "ro");
		}
	}
	if (f)
		fclose(f);
	return info;
}

/* The server hears of a close some time after it. Waits for its answer. */
static void check_files(int want, const char *what)
{
	struct fdinfo info = fdinfo(false);
	int tries;

	for (tries = 0; tries < 500 && info.files != want; tries++) {
		usleep(10000);
		info = fdinfo(false);
	}
	check(info.files == want && info.lines == want,
	      "%s: fuse_backing_files %d, %d listed", what, info.files,
	      info.lines);
}

static int open_on(int fuse, int fd)
{
	struct fuse_backing_map map = { .fd = fd };
	int id = ioctl(fuse, FUSE_DEV_IOC_BACKING_OPEN, &map);

	return id > 0 ? id : -errno;
}

static int close_on(int fuse, int id)
{
	return ioctl(fuse, FUSE_DEV_IOC_BACKING_CLOSE, &id) ? -errno : 0;
}

static int backing_open(int fd)
{
	return open_on(device, fd);
}

static int backing_close(int id)
{
	return close_on(device, id);
}

static int other_open(int fd)
{
	return open_on(other_device, fd);
}

static int other_close(int id)
{
	return close_on(other_device, id);
}

/* In a namespace of its own a user has all capabilities, and may mount FUSE. */
static int namespace_open(int fd)
{
	return unshare(CLONE_NEWUSER) ? -errno : backing_open(fd);
}

static int register_all(int fd)
{
	int id;

	shared->count = 0;
	while ((id = backing_open(fd)) > 0)
		shared->count++;
	return id;
}

static int close_all(int last)
{
	int id, error = 0;

	for (id = last - shared->count + 1; id <= last && !error; id++)
		error = backing_close(id);
	return error;
}

/* Calls a function in a process with the privileges of the server. */
static int as_user(int (*function)(int), int argument)
{
	int status;
	pid_t pid = fork();

	if (pid < 0) {
		perror("fork");
		exit(1);
	}
	if (!pid) {
		drop_privileges();
		shared->result = function(argument);
		_exit(0);
	}
	waitpid(pid, &status, 0);
	return status ? -ECHILD : shared->result;
}

static int backing_file(const char *name, int flags)
{
	int fd = openat(backing_dir, name, flags, 0666);

	if (fd < 0) {
		perror(name);
		exit(1);
	}
	return fd;
}

/* As the user, an ioctl that has to fail or to succeed with @want 0. */
static int check_user(int (*function)(int), int argument, int want,
		      const char *what)
{
	int value = as_user(function, argument), error = value < 0 ? -value : 0;

	check(error == want, "%s: %s", what, result(error));
	return value;
}

/* Mounts FUSE on a directory and starts its server. Returns the process. */
static pid_t start(const char *path, int *fuse, bool passthrough)
{
	char options[128];
	pid_t pid;

	*fuse = open("/dev/fuse", O_RDWR);
	snprintf(options, sizeof(options),
		 "fd=%d,rootmode=40000,user_id=%d,group_id=%d,allow_other",
		 *fuse, USER, USER);
	if (*fuse < 0 || mount("test", path, "fuse.test",
			       MS_NOSUID | MS_NODEV, options)) {
		perror(path);
		exit(1);
	}
	fflush(stdout);
	pid = fork();
	if (pid < 0) {
		perror("fork");
		exit(1);
	}
	if (!pid)
		_exit(serve(*fuse, passthrough));
	return pid;
}

/* This program is also the one that is executed from the FUSE file. */
static void copy_program(void)
{
	int from = open("/proc/self/exe", O_RDONLY), to;
	ssize_t size;

	to = openat(backing_dir, "program", O_CREAT | O_WRONLY, 0777);
	while ((size = sendfile(to, from, NULL, 1 << 20)) > 0)
		program_size += size;
	if (size < 0 || !program_size) {
		perror("cannot copy the program");
		exit(1);
	}
	close(from);
	close(to);
}

static void prepare(const char *directory)
{
	static const char *const names[] = { "data", "one", "two", "three", "four" };
	size_t i;
	int fd;

	umask(0);
	snprintf(back, sizeof(back), "%s/back", directory);
	snprintf(front, sizeof(front), "%s/front", directory);
	snprintf(inner, sizeof(inner), "%s/inner", directory);
	snprintf(other, sizeof(other), "%s/other", directory);
	snprintf(view, sizeof(view), "%s/view", directory);
	mkdir(directory, 0755);
	mkdir(back, 0755);
	mkdir(front, 0755);
	mkdir(inner, 0755);
	mkdir(other, 0755);
	mkdir(view, 0755);
	if (mount("tmpfs", back, "tmpfs", 0, "mode=755")) {
		perror(back);
		exit(1);
	}
	for (i = 0; i < SIZE; i++)
		data[i] = i * 31 + i / 4096;
	backing_dir = open(back, O_RDONLY | O_DIRECTORY);
	for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		fd = backing_file(names[i], O_CREAT | O_WRONLY);
		if (write(fd, data, SIZE) != SIZE)
			exit(1);
		close(fd);
	}
	mkfifoat(backing_dir, "fifo", 0666);
	copy_program();

	shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE,
		      MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	inner_server = start(inner, &inner_device, false);
	other_server = start(other, &other_device, true);
	server = start(front, &device, true);
}

/* The server is what it claims to be: user 1000 with no capability. */
static void check_server(void)
{
	char path[64], line[256];
	unsigned long long value, caps = 0;
	struct stat st;
	int uid = -1;
	FILE *f;

	/* The first request for an attribute waits until the server has started. */
	check(!stat(front, &st) && !stat(inner, &st) && !stat(other, &st),
	      "the servers have started");
	snprintf(path, sizeof(path), "/proc/%d/status", server);
	f = fopen(path, "r");
	while (f && fgets(line, sizeof(line), f)) {
		sscanf(line, "Uid: %d", &uid);
		if (sscanf(line, "CapPrm: %llx", &value) == 1 ||
		    sscanf(line, "CapEff: %llx", &value) == 1)
			caps |= value;
	}
	if (f)
		fclose(f);
	check(uid == USER && !caps, "the server has uid %d, capabilities %llx",
	      uid, caps);
}

static void check_sysctls(void)
{
	int value = get(UNPRIV_RO);

	check(!value, "passthrough_unpriv_ro is %d by default", value);
	value = get(MAX_BACKING);
	check(value == DEFAULT_MAX, "passthrough_unpriv_max_backing is %d by default",
	      value);
	value = get(USER_MAX);
	check(value >= DEFAULT_MAX, "max_fuse_backing_files is %d by default", value);
	check_set(UNPRIV_RO, 2, EINVAL);
	check_set(UNPRIV_RO, -1, EINVAL);
	check_set(MAX_BACKING, 0, EINVAL);
	check_set(MAX_BACKING, -1, EINVAL);
	check_set(MAX_BACKING, 65536, EINVAL);
	check_set(MAX_BACKING, 65535, 0);
	check_set(MAX_BACKING, DEFAULT_MAX, 0);
}

/*
 * With the setting at 0 and nothing to give back, every ioctl gets EPERM as in
 * a kernel without the patch, and says nothing about the id. Since Linux 7.4 an
 * open looks at the descriptor first, also in that kernel, so one that is not
 * open gets EBADF.
 */
static void check_off(void)
{
	int fd = backing_file("data", O_RDONLY);

	open_front("read", O_RDONLY, EPERM, "read-only backing file");
	check_user(backing_open, -1, EBADF, "no backing file at all");
	check_user(backing_close, -1, EPERM, "close of id -1");
	check_user(backing_close, 0, EPERM, "close of id 0");
	check_user(backing_close, 1, EPERM, "close of id 1, which does not exist");
	check_files(0, "nothing registered");
	close(fd);
}

/* What no longer goes once a FUSE file is open for reading. */
static void check_no_write(int fd, void *map)
{
	int error;

	error = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) ==
		MAP_FAILED ? errno : 0;
	check(error == EACCES, "mmap() for writing: %s", result(error));
	error = mprotect(map, SIZE, PROT_READ | PROT_WRITE) ? errno : 0;
	check(error == EACCES, "mprotect() for writing: %s", result(error));
	error = write(fd, "x", 1) < 0 ? errno : 0;
	check(error == EBADF, "write(): %s", result(error));
	error = ftruncate(fd, 0) ? errno : 0;
	check(error == EINVAL, "ftruncate(): %s", result(error));
	error = fallocate(fd, 0, 0, 2 * SIZE) ? errno : 0;
	check(error == EBADF, "fallocate(): %s", result(error));
}

static void check_splice(int fd)
{
	char buf[4096];
	loff_t offset = 4096;
	int pipes[2];

	if (pipe(pipes)) {
		perror("pipe");
		exit(1);
	}
	check(splice(fd, &offset, pipes[1], NULL, sizeof(buf), 0) == sizeof(buf) &&
	      read(pipes[0], buf, sizeof(buf)) == sizeof(buf) &&
	      !memcmp(buf, data + 4096, sizeof(buf)),
	      "splice() moves the backing file");
	close(pipes[0]);
	close(pipes[1]);
}

static void check_read(void)
{
	static char buf[SIZE + 1];
	struct fdinfo info;
	struct stat st;
	char *map;
	int fd;

	fd = open_front("read", O_RDONLY, 0, "read-only backing file");
	if (fd < 0)
		return;
	check(read(fd, buf, sizeof(buf)) == SIZE && !memcmp(buf, data, SIZE),
	      "read() returns the backing file");
	map = mmap(NULL, SIZE, PROT_READ, MAP_SHARED, fd, 0);
	check(map != MAP_FAILED && !memcmp(map, data, SIZE),
	      "mmap() shows the backing file");
	check_splice(fd);
	check_no_write(fd, map);
	check(!shared->reads, "the server got %d read requests", shared->reads);

	info = fdinfo(true);
	fstatat(backing_dir, "data", &st, 0);
	check(info.files == 1 && info.lines == 1 && info.ro == 1 &&
	      info.major == major(st.st_dev) && info.minor == minor(st.st_dev) &&
	      info.ino == st.st_ino, "fdinfo names the backing file, read-only");

	/* A setting that changes meanwhile does not keep the file open. */
	check_set(UNPRIV_RO, 0, 0);
	open_front("one", O_RDONLY, EPERM, "another backing file with the setting at 0");
	if (map != MAP_FAILED)
		munmap(map, SIZE);
	close(fd);
	check_files(0, "closed with the setting at 0");
	check_set(UNPRIV_RO, 1, 0);
}

/*
 * execve() opens a file with a flag that makes security modules check for
 * execution, or skip a check that they made for the path before. The kernel must
 * open the backing file for reading like any other. The server may not execute
 * it, so with the flag this open fails.
 */
static void check_execute(void)
{
	char path[512], *argv[] = { path, NULL };
	int status = -1, reads = shared->reads;
	pid_t pid;

	snprintf(path, sizeof(path), "%s/program", front);
	shared->result = 0;
	pid = fork();
	if (!pid) {
		/* Without an argument the program prints its usage and returns 2. */
		dup2(open("/dev/null", O_WRONLY), STDERR_FILENO);
		execv(path, argv);
		shared->result = errno;
		_exit(1);
	}
	if (pid > 0)
		waitpid(pid, &status, 0);
	check(!shared->result && WIFEXITED(status) && WEXITSTATUS(status) == 2,
	      "execve() of a FUSE file: %s", result(shared->result));
	check(shared->reads == reads, "the server got %d read requests for it",
	      shared->reads - reads);
	check_files(0, "the program has ended");
}

/*
 * O_NOATIME is for the owner of a file, and the server says who owns the FUSE
 * file. It must not hide a read from the backing file.
 */
static void check_atime(void)
{
	const struct timespec old[2] = { { .tv_sec = 1 }, { .tv_sec = 1 } };
	struct stat st;
	char byte;
	int fd;

	if (utimensat(backing_dir, "data", old, 0)) {
		perror("utimensat");
		exit(1);
	}
	fd = open_front("read", O_RDONLY | O_NOATIME, 0, "FUSE open with O_NOATIME");
	if (fd < 0)
		return;
	check(read(fd, &byte, 1) == 1 && !fstatat(backing_dir, "data", &st, 0) &&
	      st.st_atime > 1, "the backing file has a new access time");
	close(fd);
	check_files(0, "closed");
}

/* The server registers a good descriptor, and the FUSE file is opened wrong. */
static void check_wrong_front(void)
{
	static const struct {
		int flags;
		const char *what;
	} wrong[] = {
		{ O_WRONLY, "FUSE open with O_WRONLY" },
		{ O_RDWR, "FUSE open with O_RDWR" },
		{ O_RDONLY | O_TRUNC, "FUSE open with O_RDONLY | O_TRUNC" },
		{ O_RDONLY | O_APPEND, "FUSE open with O_RDONLY | O_APPEND" },
		{ O_WRONLY | O_APPEND, "FUSE open with O_WRONLY | O_APPEND" },
		{ O_ACCMODE, "FUSE open for neither reading nor writing" },
	};
	const unsigned int count = sizeof(wrong) / sizeof(wrong[0]);
	unsigned long long opens = fdinfo(false).opens;
	struct stat st;
	unsigned int i;

	for (i = 0; i < count; i++)
		open_front("read", wrong[i].flags, EPERM, wrong[i].what);
	opens = fdinfo(false).opens - opens;
	check(opens == count, "%llu of these backing files were registered", opens);
	fstatat(backing_dir, "data", &st, 0);
	check(st.st_size == SIZE, "the backing file still has %lld bytes",
	      (long long)st.st_size);
}

static void check_wrong_backing(void)
{
	unsigned long long opens = fdinfo(false).opens;
	int fd;

	open_front("path", O_RDONLY, EBADF, "O_PATH backing file");
	open_front("wronly", O_RDONLY, EPERM, "O_WRONLY backing file");
	open_front("rdwr", O_RDONLY, EPERM, "O_RDWR backing file");
	open_front("rdwr", O_RDWR, EPERM, "O_RDWR backing file, FUSE open with O_RDWR");
	open_front("directory", O_RDONLY, EISDIR, "directory as backing file");
	open_front("fifo", O_RDONLY, EINVAL, "FIFO as backing file");
	open_front("pipe", O_RDONLY, EINVAL, "pipe as backing file");
	open_front("memfd", O_RDONLY, EINVAL, "memfd as backing file");
	open_front("null", O_RDONLY, EINVAL, "device as backing file");
	open_front("proc", O_RDONLY, EINVAL, "file of /proc as backing file");
	opens = fdinfo(false).opens - opens;
	check(!opens, "%llu of these backing files were registered", opens);

	/* A file of the same FUSE file system would be its own backing file. */
	fd = open_front("plain", O_RDONLY, 0, "FUSE file without passthrough");
	check_user(backing_open, fd, ELOOP, "FUSE file as backing file");
	close(fd);
}

/* Mounts a file system, and has the user register a file that root opened. */
static void check_mounted(const char *type, const char *options,
			  const char *name, int want)
{
	char path[512], what[64];
	int fd, id;

	snprintf(path, sizeof(path), "%s/%s", view, name);
	snprintf(what, sizeof(what), "backing file %s of %s", name, type);
	if (mount(type, view, type, 0, options)) {
		check(false, "mount %s: %s", type, result(errno));
		return;
	}
	fd = open(path, O_RDONLY);
	if (fd < 0) {
		check(false, "open %s of %s: %s", name, type, result(errno));
	} else {
		id = check_user(other_open, fd, want, what);
		if (id > 0)
			check_user(other_close, id, 0, "closed");
		close(fd);
	}
	/* RCU releases the file some time after the last close. */
	for (id = 0; id < 500 && umount(view); id++)
		usleep(10000);
	check(id < 500, "unmount %s: %s", type, result(id < 500 ? 0 : errno));
}

/*
 * Files that show the state of the kernel, also through overlayfs. A file of a
 * tmpfs through overlayfs is fine.
 */
static void check_virtual(void)
{
	char options[600];

	check_mounted("proc", NULL, "version", EINVAL);
	check_mounted("sysfs", NULL, "kernel/notes", EINVAL);
	check_mounted("cgroup2", NULL, "cgroup.controllers", EINVAL);
	check_mounted("debugfs", NULL, "sched/features", EINVAL);
	check_mounted("tracefs", NULL, "README", EINVAL);
	check_mounted("securityfs", NULL, "lsm", EINVAL);
	snprintf(options, sizeof(options), "lowerdir=/sys/kernel:%s", back);
	check_mounted("overlay", options, "notes", EINVAL);
	check_mounted("overlay", options, "data", 0);
}

/*
 * Root opens and reads the FUSE file, and with it the backing file. A backing
 * file that asks for the user finds the server there, not root.
 */
static void check_credentials(void)
{
	int fd = open_front("inner", O_RDONLY, 0, "backing file of another server");
	int reads = shared->reads, reads_of_user = shared->reads_of_user;
	char byte;

	check(shared->plain_opens == 2 && shared->plain_opens_of_user == 2,
	      "%d of its %d opens are by the user of the server",
	      shared->plain_opens_of_user, shared->plain_opens);
	/* That server answers with the end of the file. */
	check(!pread(fd, &byte, 1, 0), "read() asks that server");
	reads = shared->reads - reads;
	reads_of_user = shared->reads_of_user - reads_of_user;
	check(reads && reads_of_user == reads,
	      "%d of its %d reads are by the user of the server", reads_of_user,
	      reads);
	close(fd);
	check_files(0, "closed");
}

static void check_limit(void)
{
	int fd = backing_file("data", O_RDONLY), one, two, three, four, id;
	char byte;

	check_set(MAX_BACKING, 3, 0);
	one = open_front("one", O_RDONLY, 0, "backing file 1 of 3");
	two = open_front("two", O_RDONLY, 0, "backing file 2 of 3");
	three = open_front("three", O_RDONLY, 0, "backing file 3 of 3");
	open_front("four", O_RDONLY, EMFILE, "backing file 4 of 3");
	id = backing_open(fd);
	check(id > 0 && !backing_close(id), "root registers one more");
	close(three);
	check_files(2, "one closed");
	four = open_front("four", O_RDONLY, 0, "backing file 3 of 3");

	/* A lower limit takes no file away, and counts those that are there. */
	check_set(MAX_BACKING, 1, 0);
	check(pread(one, &byte, 1, 1) == 1 && byte == data[1],
	      "a file above the new limit can still be read");
	close(four);
	close(two);
	check_files(1, "two closed");
	open_front("two", O_RDONLY, EMFILE, "backing file 2 of 1");
	close(one);
	check_files(0, "all closed");
	two = open_front("two", O_RDONLY, 0, "backing file 1 of 1");
	close(two);
	check_files(0, "closed");
	check_set(MAX_BACKING, DEFAULT_MAX, 0);
	close(fd);
}

/*
 * The limit of the user counts over all connections and user namespaces, until
 * the kernel has let go of the file.
 */
static void check_user_limit(void)
{
	int fd = backing_file("data", O_RDONLY), rdwr = backing_file("data", O_RDWR);
	int before = get(USER_MAX), one, two, id, front_fd, tries;

	check_set(USER_MAX, 2, 0);
	one = check_user(backing_open, fd, 0, "backing file 1 of 2 of the user");
	two = check_user(other_open, fd, 0, "backing file 2 of 2, other connection");
	check_user(backing_open, fd, EMFILE, "backing file 3 of 2");
	check_user(other_open, fd, EMFILE, "backing file 3 of 2, other connection");
	check_user(namespace_open, fd, EMFILE, "backing file 3 of 2, user namespace");
	id = backing_open(fd);
	check(id > 0 && !backing_close(id), "root registers one more");
	check_user(other_close, two, 0, "one closed");
	check_user(namespace_open, rdwr, EPERM, "writable file, user namespace");
	two = check_user(namespace_open, fd, 0, "backing file 2 of 2, user namespace");
	check_user(backing_open, fd, EMFILE, "backing file 3 of 2");
	check_user(backing_close, one, 0, "closed");
	check_user(backing_close, two, 0, "closed");

	/* The id is gone, but the open FUSE file still reads from its file. */
	check_set(USER_MAX, 1, 0);
	front_fd = open_front("one", O_RDONLY, 0, "backing file 1 of 1");
	check_user(backing_close, fdinfo(false).id, 0, "its id closed");
	check_files(0, "no id left");
	check_user(backing_open, fd, EMFILE, "backing file 2 of 1");
	close(front_fd);
	for (tries = 0; tries < 500; tries++) {
		id = as_user(backing_open, fd);
		if (id != -EMFILE)
			break;
		usleep(10000);
	}
	check(id > 0, "backing file 1 of 1 after the FUSE file is closed: %s",
	      result(id > 0 ? 0 : -id));
	check_user(backing_close, id, 0, "closed");
	check_set(USER_MAX, before, 0);
	close(rdwr);
	close(fd);
}

static int churn(int fd)
{
	int id;

	while (!shared->stop) {
		id = backing_open(fd);
		if (id < 0 || backing_close(id))
			return -errno;
		shared->count++;
	}
	return 0;
}

static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

/*
 * A server that opens and closes in a loop always has a next id. A reader of
 * fdinfo that follows the ids would never end and need ever more memory.
 */
static void check_churn(void)
{
	int fd = backing_file("data", O_RDONLY), reads = 0, most = 0, status = -1;
	double end = now() + 3;
	struct fdinfo info;
	pid_t pid;

	shared->count = shared->stop = 0;
	pid = fork();
	if (!pid) {
		drop_privileges();
		_exit(churn(fd) != 0);
	}
	while (now() < end) {
		info = fdinfo(false);
		if (info.lines - info.files > most)
			most = info.lines - info.files;
		reads++;
	}
	shared->stop = 1;
	if (pid > 0)
		waitpid(pid, &status, 0);
	check(!status && shared->count > 0, "a server opens and closes all the time");
	check(reads && !most, "fdinfo lists at most %d more than it counts", most);
	check_files(0, "the loop has ended");
	close(fd);
}

/* As many entries as the default allows. fdinfo has to print all of them. */
static void check_many(void)
{
	int fd = backing_file("data", O_RDONLY), error;
	struct fdinfo info;

	error = -as_user(register_all, fd);
	check(error == EMFILE && shared->count == DEFAULT_MAX,
	      "%d backing files, then %s", shared->count, result(error));
	check_files(shared->count, "fdinfo with all of them");
	info = fdinfo(false);
	check(info.ro == shared->count, "%d of them are read-only", info.ro);
	check_set(UNPRIV_RO, 0, 0);
	error = -as_user(close_all, info.id);
	check(!error, "closed again with the setting at 0: %s", result(error));
	check_files(0, "all closed");
	check_user(backing_close, info.id, EPERM, "closed twice");
	check_set(UNPRIV_RO, 1, 0);
	check_user(backing_close, info.id, EPERM, "closed twice with the setting at 1");
	check_user(backing_close, 0, EINVAL, "close of id 0");
	close(fd);
}

/* What a server with CAP_SYS_ADMIN could do before, it still can. */
static void check_privileged(void)
{
	int fd = backing_file("data", O_RDWR), front_fd, error;
	struct fdinfo info;
	char byte = 0;

	check_set(UNPRIV_RO, 0, 0);
	shared->given = backing_open(fd);
	check(shared->given > 0, "root registers a writable backing file: %s",
	      result(shared->given > 0 ? 0 : -shared->given));
	info = fdinfo(true);
	check(info.lines == 1 && !info.ro, "fdinfo names it, writable");
	/* The answer does not tell which ids root has. */
	check_user(backing_close, shared->given, EPERM, "the user closes it");
	check_user(backing_close, shared->given + 1, EPERM, "the user closes the next id");
	check_set(UNPRIV_RO, 1, 0);
	check_user(backing_close, shared->given, EPERM, "the user closes it");
	check_user(backing_close, shared->given + 1, EPERM, "the user closes the next id");
	front_fd = open_front("given", O_RDWR, 0, "FUSE open with O_RDWR");
	check(pwrite(front_fd, "x", 1, 0) == 1 && pread(fd, &byte, 1, 0) == 1 &&
	      byte == 'x', "write() reaches the backing file");
	close(front_fd);
	error = -backing_close(shared->given);
	check(!error, "root closes it: %s", result(error));
	error = -backing_close(shared->given);
	check(error == ENOENT, "root closes it twice: %s", result(error));
	error = -backing_close(0);
	check(error == EINVAL, "root closes id 0: %s", result(error));
	check_files(0, "root closed it");
	close(fd);
}

/*
 * A server can die with files registered. While the kernel holds one, their file
 * system does not unmount. They are released with the connection, which ends
 * with the last descriptor of /dev/fuse and the mount.
 */
static void check_end(void)
{
	int fd = backing_file("data", O_RDONLY), status, tries, error;

	check(as_user(backing_open, fd) > 0 && as_user(backing_open, fd) > 0,
	      "two backing files are left registered");
	check_files(2, "before the server dies");
	close(fd);
	close(backing_dir);
	kill(server, SIGKILL);
	waitpid(server, &status, 0);
	kill(inner_server, SIGKILL);
	waitpid(inner_server, &status, 0);
	kill(other_server, SIGKILL);
	waitpid(other_server, &status, 0);
	error = umount(back) ? errno : 0;
	check(error == EBUSY, "unmount what the kernel holds: %s", result(error));
	close(device);
	close(inner_device);
	close(other_device);
	check(!umount(front), "unmount the FUSE file system");
	check(!umount(inner), "unmount that of the second server");
	check(!umount(other), "unmount that of the third server");
	for (tries = 0; tries < 500 && umount(back); tries++)
		usleep(10000);
	check(tries < 500, "unmount the backing files after the server died: %s",
	      result(tries < 500 ? 0 : errno));
}

int main(int argc, char **argv)
{
	if (argc != 2) {
		fprintf(stderr, "usage: fuse-passthrough-test DIRECTORY\n");
		return 2;
	}
	/* A request that nobody answers would block the test for ever. */
	alarm(300);
	prepare(argv[1]);
	check_server();
	check_sysctls();
	check_off();
	check_set(UNPRIV_RO, 1, 0);
	check_read();
	check_execute();
	check_atime();
	check_credentials();
	check_wrong_front();
	check_wrong_backing();
	check_virtual();
	check_files(0, "after the refusals");
	check_limit();
	check_user_limit();
	check_churn();
	check_many();
	check_privileged();
	check_end();
	set(UNPRIV_RO, 0);
	printf("fuse: %d checks failed\n", failed);
	return failed != 0;
}
