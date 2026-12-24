// SPDX-License-Identifier: 0BSD
/*
 * Read-only FUSE passthrough for a server without privilege, and its misuse.
 *
 *   fuse-passthrough-test DIRECTORY
 *
 * Runs as root on a kernel with 0036-fuse-passthrough-unpriv-ro.patch. It
 * mounts a tmpfs with the backing files and a FUSE file system below
 * DIRECTORY, and starts a libfuse3 server that has changed to user 1000 and has
 * no capability, as mount.fuse3 -o drop_privileges does. The name of a FUSE file
 * says which descriptor the server registers as its backing file when somebody
 * opens it. The server passes a refusal of the kernel on to that open. A second
 * server without passthrough has a backing file that tells who opens it.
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
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

#define USER 1000
#define SIZE (5 * 4096 + 123)
#define DEFAULT_MAX 4096
#define UNPRIV_RO "/proc/sys/fs/fuse/passthrough_unpriv_ro"
#define MAX_BACKING "/proc/sys/fs/fuse/passthrough_unpriv_max_backing"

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
	{ "proc", "/proc/self/maps", O_RDONLY },
	{ "inner", "../inner/plain", O_RDONLY },
	/* No path: a pipe, a memfd, an entry of root, and no passthrough. */
	{ .name = "pipe" }, { .name = "memfd" }, { .name = "given" },
	{ .name = "plain" },
};
#define NODES (sizeof(nodes) / sizeof(nodes[0]))

/* What the server and the short-lived children report. */
static struct {
	int reads, given, result, count, plain_opens, plain_opens_of_user;
} *shared;

static char data[SIZE], back[256], front[256], inner[256];
static int device, inner_device, backing_dir, failed;
static pid_t server, inner_server;

/* The server. */

static void node_attr(fuse_ino_t ino, struct stat *st)
{
	memset(st, 0, sizeof(*st));
	st->st_ino = ino;
	st->st_uid = st->st_gid = USER;
	st->st_nlink = 1;
	st->st_mode = ino == FUSE_ROOT_ID ? S_IFDIR | 0755 : S_IFREG | 0666;
	st->st_size = ino == FUSE_ROOT_ID ? 0 : SIZE;
}

static void do_init(void *passthrough, struct fuse_conn_info *conn)
{
	if (!passthrough)
		return;
	if (!fuse_set_feature_flag(conn, FUSE_CAP_PASSTHROUGH))
		fprintf(stderr, "the kernel offers no passthrough\n");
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

static int serve(int fuse, bool passthrough)
{
	char *argv[] = { "fuse-passthrough-test", NULL }, path[32];
	struct fuse_args args = FUSE_ARGS_INIT(1, argv);
	struct fuse_session *session;

	drop_privileges();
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
	int files, opens, lines, ro;
	/* The last entry. */
	int id;
	unsigned int major, minor;
	unsigned long long ino;
};

/* What the kernel says about the server's descriptor of /dev/fuse. */
static struct fdinfo fdinfo(bool show)
{
	struct fdinfo info = { .files = -1, .opens = -1 };
	char path[64], line[256], mode[4];
	FILE *f;

	snprintf(path, sizeof(path), "/proc/%d/fdinfo/%d", server, device);
	f = fopen(path, "r");
	while (f && fgets(line, sizeof(line), f)) {
		if (show && !strncmp(line, "fuse_backing", 12))
			printf("fuse:   %s", line);
		sscanf(line, "fuse_backing_files: %d", &info.files);
		sscanf(line, "fuse_backing_opens: %d", &info.opens);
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

static int backing_open(int fd)
{
	struct fuse_backing_map map = { .fd = fd };
	int id = ioctl(device, FUSE_DEV_IOC_BACKING_OPEN, &map);

	return id > 0 ? id : -errno;
}

static int backing_close(int id)
{
	return ioctl(device, FUSE_DEV_IOC_BACKING_CLOSE, &id) ? -errno : 0;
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
	if (!pid)
		_exit(serve(*fuse, passthrough));
	return pid;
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
	mkdir(directory, 0755);
	mkdir(back, 0755);
	mkdir(front, 0755);
	mkdir(inner, 0755);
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

	shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE,
		      MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	inner_server = start(inner, &inner_device, false);
	server = start(front, &device, true);
}

/* The server is what it claims to be: user 1000 with no capability. */
static void check_server(void)
{
	char path[64], line[256];
	unsigned long long value, caps = 0;
	int uid = -1;
	FILE *f;

	/* The first access waits until the server has started. */
	access(front, F_OK);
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
	check_set(UNPRIV_RO, 2, EINVAL);
	check_set(MAX_BACKING, 0, EINVAL);
	check_set(MAX_BACKING, 65536, EINVAL);
	check_set(MAX_BACKING, 65535, 0);
	check_set(MAX_BACKING, DEFAULT_MAX, 0);
}

static void check_read(void)
{
	static char buf[SIZE + 1];
	struct fdinfo info;
	struct stat st;
	char *map;
	int fd, error;

	fd = open_front("read", O_RDONLY, 0, "read-only backing file");
	if (fd < 0)
		return;
	check(read(fd, buf, sizeof(buf)) == SIZE && !memcmp(buf, data, SIZE),
	      "read() returns the backing file");
	map = mmap(NULL, SIZE, PROT_READ, MAP_SHARED, fd, 0);
	check(map != MAP_FAILED && !memcmp(map, data, SIZE),
	      "mmap() shows the backing file");
	error = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) ==
		MAP_FAILED ? errno : 0;
	check(error == EACCES, "mmap() for writing: %s", result(error));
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
 * O_NOATIME is for the owner of a file, and the server says who owns the FUSE
 * file. It must not hide a read from the backing file.
 */
static void check_atime(void)
{
	const struct timespec old[2] = { { .tv_sec = 1 }, { .tv_sec = 1 } };
	struct stat st;
	char byte;
	int fd;

	utimensat(backing_dir, "data", old, 0);
	fd = open_front("read", O_RDONLY | O_NOATIME, 0, "FUSE open with O_NOATIME");
	check(read(fd, &byte, 1) == 1 && !fstatat(backing_dir, "data", &st, 0) &&
	      st.st_atime > 1, "the backing file has a new access time");
	close(fd);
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
	const int count = sizeof(wrong) / sizeof(wrong[0]);
	struct stat st;
	int i, opens = fdinfo(false).opens;

	for (i = 0; i < count; i++)
		open_front("read", wrong[i].flags, EPERM, wrong[i].what);
	opens = fdinfo(false).opens - opens;
	check(opens == count, "%d of these backing files were registered", opens);
	fstatat(backing_dir, "data", &st, 0);
	check(st.st_size == SIZE, "the backing file still has %lld bytes",
	      (long long)st.st_size);
}

static void check_wrong_backing(void)
{
	int fd, error, opens = fdinfo(false).opens;

	open_front("path", O_RDONLY, EBADF, "O_PATH backing file");
	open_front("wronly", O_RDONLY, EPERM, "O_WRONLY backing file");
	open_front("rdwr", O_RDONLY, EPERM, "O_RDWR backing file");
	open_front("rdwr", O_RDWR, EPERM, "O_RDWR backing file, FUSE open with O_RDWR");
	open_front("directory", O_RDONLY, EISDIR, "directory as backing file");
	open_front("fifo", O_RDONLY, EINVAL, "FIFO as backing file");
	open_front("pipe", O_RDONLY, EINVAL, "pipe as backing file");
	open_front("memfd", O_RDONLY, EINVAL, "memfd as backing file");
	open_front("proc", O_RDONLY, ELOOP, "file of /proc as backing file");
	opens = fdinfo(false).opens - opens;
	check(!opens, "%d of these backing files were registered", opens);

	/* A file of the same FUSE file system would be its own backing file. */
	fd = open_front("plain", O_RDONLY, 0, "FUSE file without passthrough");
	error = as_user(backing_open, fd);
	check(error == -ELOOP, "FUSE file as backing file: %s",
	      result(error < 0 ? -error : 0));
	close(fd);
}

/*
 * Root opens the FUSE file, and that opens the backing file again. A backing
 * file that asks for the user finds the server there, not root.
 */
static void check_credentials(void)
{
	int fd = open_front("inner", O_RDONLY, 0, "backing file of another server");

	check(shared->plain_opens == 2 && shared->plain_opens_of_user == 2,
	      "%d of its %d opens are by the user of the server",
	      shared->plain_opens_of_user, shared->plain_opens);
	close(fd);
	check_files(0, "closed");
}

static void check_limit(void)
{
	int one, two, three, four;

	check_set(MAX_BACKING, 3, 0);
	one = open_front("one", O_RDONLY, 0, "backing file 1 of 3");
	two = open_front("two", O_RDONLY, 0, "backing file 2 of 3");
	three = open_front("three", O_RDONLY, 0, "backing file 3 of 3");
	open_front("four", O_RDONLY, EMFILE, "backing file 4 of 3");
	close(three);
	check_files(2, "one closed");
	four = open_front("four", O_RDONLY, 0, "backing file 3 of 3");
	close(one);
	close(two);
	close(four);
	check_files(0, "all closed");
	check_set(MAX_BACKING, DEFAULT_MAX, 0);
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
	error = -as_user(backing_close, info.id);
	check(error == ENOENT, "closed twice: %s", result(error));
	check_set(UNPRIV_RO, 1, 0);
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
	check_set(UNPRIV_RO, 1, 0);
	error = -as_user(backing_close, shared->given);
	check(error == EPERM, "the server closes the entry of root: %s",
	      result(error));
	front_fd = open_front("given", O_RDWR, 0, "FUSE open with O_RDWR");
	check(pwrite(front_fd, "x", 1, 0) == 1 && pread(fd, &byte, 1, 0) == 1 &&
	      byte == 'x', "write() reaches the backing file");
	close(front_fd);
	error = -backing_close(shared->given);
	check(!error, "root closes it: %s", result(error));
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
	error = umount(back) ? errno : 0;
	check(error == EBUSY, "unmount what the kernel holds: %s", result(error));
	close(device);
	close(inner_device);
	if (umount(front) || umount(inner))
		check(false, "unmount FUSE: %s", result(errno));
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
	open_front("read", O_RDONLY, EPERM, "read-only backing file");
	check_files(0, "nothing registered");
	check_set(UNPRIV_RO, 1, 0);
	check_read();
	check_atime();
	check_credentials();
	check_wrong_front();
	check_wrong_backing();
	check_files(0, "after the refusals");
	check_limit();
	check_many();
	check_privileged();
	check_end();
	set(UNPRIV_RO, 0);
	printf("fuse: %d checks failed\n", failed);
	return failed != 0;
}
