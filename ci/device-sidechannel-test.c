// SPDX-License-Identifier: GPL-2.0-only
/*
 * What fs.device_sidechannel_restrict hides from another user.
 *
 *   device-sidechannel-test DIR        the whole test, as root. DIR is an empty
 *                                      directory on a tmpfs.
 *   device-sidechannel-test session N  user 1000 types into a pty for N seconds.
 *                                      Prints the path of the pty first.
 *   device-sidechannel-test as UID PROGRAM...
 *                                      runs a program as that user, without
 *                                      groups and capabilities.
 *   device-sidechannel-test --selftest checks the counting, on any machine.
 *
 * The kernel moves the atime and the mtime of a tty at most every 8 seconds,
 * so the typing lasts 20 seconds and crosses at least two of those steps.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/capability.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SWITCH "/proc/sys/fs/device_sidechannel_restrict"
#define TYPIST 1000
#define OTHER 1001
#define SECONDS 20
#define KEY_MS 200
#define OLD_ATIME 1000
#define OLD_MTIME 2000

static int failures;

static void reason(const char *fmt, ...)
{
	va_list args;

	va_start(args, fmt);
	printf("reason: ");
	vprintf(fmt, args);
	printf("\n");
	va_end(args);
	failures++;
}

static void die(const char *what)
{
	printf("reason: %s: %s\n", what, strerror(errno));
	exit(1);
}

static long long now_ms(void)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return now.tv_sec * 1000LL + now.tv_nsec / 1000000;
}

static void set_caps(unsigned int caps)
{
	struct __user_cap_header_struct header = {
		.version = _LINUX_CAPABILITY_VERSION_3,
	};
	struct __user_cap_data_struct data[2] = {
		{ .effective = caps, .permitted = caps },
	};

	if (syscall(SYS_capset, &header, data) != 0)
		die("capset");
}

static void become(uid_t uid)
{
	if (setgroups(0, NULL) != 0 || setresgid(uid, uid, uid) != 0 ||
	    setresuid(uid, uid, uid) != 0)
		die("change of the user");
}

/* The times one viewer saw. */
struct view {
	int samples;
	int atime_changes;
	int mtime_changes;
	int away_from_ctime;
	struct timespec atime, mtime;
};

static bool same(struct timespec a, struct timespec b)
{
	return a.tv_sec == b.tv_sec && a.tv_nsec == b.tv_nsec;
}

static void look(struct view *view, const struct stat *st)
{
	if (view->samples && !same(view->atime, st->st_atim))
		view->atime_changes++;
	if (view->samples && !same(view->mtime, st->st_mtim))
		view->mtime_changes++;
	if (!same(st->st_atim, st->st_ctim) || !same(st->st_mtim, st->st_ctim))
		view->away_from_ctime++;
	view->atime = st->st_atim;
	view->mtime = st->st_mtim;
	view->samples++;
}

/* A program in the pty: reads a line and answers it. */
static void answer(const char *path)
{
	char line[64];
	int fd = open(path, O_RDWR | O_NOCTTY);

	if (fd < 0)
		die("open of the pty");
	prctl(PR_SET_PDEATHSIG, SIGKILL);
	while (read(fd, line, sizeof(line)) > 0)
		if (write(fd, "ok\n", 3) != 3)
			break;
	exit(0);
}

/* Types for @seconds. Returns the number of keys. */
static int type_keys(int master, int seconds)
{
	long long end = now_ms() + seconds * 1000LL;
	char output[256];
	int keys = 0;

	while (now_ms() < end) {
		if (write(master, "k\n", 2) != 2)
			die("write to the pty");
		keys++;
		usleep(KEY_MS * 1000);
		while (read(master, output, sizeof(output)) > 0)
			;
	}
	return keys;
}

static int open_pty(char *path, size_t size)
{
	int master = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);

	if (master < 0 || grantpt(master) != 0 || unlockpt(master) != 0 ||
	    ptsname_r(master, path, size) != 0)
		die("a new pty");
	return master;
}

/* Runs as user 1000. Writes the path to @ready and types when @go closes. */
static void session(int seconds, int ready, int go)
{
	char path[64] = "", byte;
	int master, keys;
	pid_t pid;

	become(TYPIST);
	master = open_pty(path, sizeof(path));
	pid = fork();
	if (pid == 0) {
		close(master);
		answer(path);
	}
	usleep(200000);
	if (write(ready, path, sizeof(path)) != sizeof(path))
		die("the path of the pty");
	if (go >= 0 && read(go, &byte, 1) != 0)
		die("wait for the viewers");
	keys = type_keys(master, seconds);
	if (write(ready, &keys, sizeof(keys)) != sizeof(keys))
		die("the number of keys");
	kill(pid, SIGKILL);
	waitpid(pid, NULL, 0);
	exit(0);
}

enum viewer { OTHER_USER, ROOT, TTY_CONFIG, VIEWERS };
static const char *const viewer_name[VIEWERS] = {
	"other-user", "root", "cap-sys-tty-config",
};

static void view_pty(enum viewer who, const char *path, int stop, int out)
{
	struct pollfd until = { .fd = stop, .events = POLLIN };
	struct view view = { 0 };
	struct stat st;

	if (who == OTHER_USER)
		become(OTHER);
	else if (who == TTY_CONFIG)
		set_caps(1u << CAP_SYS_TTY_CONFIG);
	do {
		if (stat(path, &st) != 0)
			die("stat of the pty");
		look(&view, &st);
	} while (poll(&until, 1, 20) == 0);
	if (write(out, &view, sizeof(view)) != sizeof(view))
		die("the result of a viewer");
	exit(0);
}

/* @value is what the switch holds, or -1 when the kernel has none. */
static void typing(int value, bool hidden)
{
	int ready[2], go[2], stop[2], out[VIEWERS][2], keys = 0, status, i;
	char path[64], shown[16] = "missing";
	struct view view;
	struct stat st;
	bool leak;

	if (value >= 0)
		snprintf(shown, sizeof(shown), "%d", value);
	if (pipe(ready) != 0 || pipe(go) != 0 || pipe(stop) != 0)
		die("pipe");
	if (fork() == 0) {
		close(go[1]);
		close(stop[1]);
		session(SECONDS, ready[1], go[0]);
	}
	if (read(ready[0], path, sizeof(path)) != sizeof(path))
		die("no pty");
	if (stat(path, &st) != 0)
		die("stat of the pty");
	printf("ok sidechannel pty restrict=%s mode=%04o uid=%u\n", shown,
	       st.st_mode & 07777, st.st_uid);
	if (st.st_uid != TYPIST || (st.st_mode & 07))
		reason("the pty is not a private one of the user who types");
	for (i = 0; i < VIEWERS; i++) {
		if (pipe(out[i]) != 0)
			die("pipe");
		if (fork() == 0) {
			close(go[1]);
			close(stop[1]);
			view_pty(i, path, stop[0], out[i][1]);
		}
		close(out[i][1]);
	}
	usleep(500000);
	close(go[0]);
	close(go[1]);
	if (read(ready[0], &keys, sizeof(keys)) != sizeof(keys))
		die("no typing");
	close(stop[0]);
	close(stop[1]);
	for (i = 0; i < VIEWERS; i++) {
		if (read(out[i][0], &view, sizeof(view)) != sizeof(view))
			die("no result of a viewer");
		close(out[i][0]);
		printf("ok sidechannel typing restrict=%s viewer=%s keys=%d samples=%d atime_changes=%d mtime_changes=%d away_from_ctime=%d\n",
		       shown, viewer_name[i], keys, view.samples,
		       view.atime_changes, view.mtime_changes,
		       view.away_from_ctime);
		leak = view.atime_changes || view.mtime_changes || view.away_from_ctime;
		if (i == OTHER_USER && hidden && leak)
			reason("another user sees the times of the pty");
		if ((i != OTHER_USER || !hidden) &&
		    (!view.atime_changes || !view.mtime_changes))
			reason("%s does not see the times of the pty", viewer_name[i]);
	}
	while (wait(&status) > 0)
		if (status)
			reason("a process of the typing test failed");
	close(ready[0]);
	close(ready[1]);
}

struct node {
	const char *name;
	mode_t mode;
	unsigned int major, minor;
	bool device;
};
static const struct node nodes[] = {
	{ "char", S_IFCHR | 0600, 1, 3, true },
	{ "char-open", S_IFCHR | 0666, 1, 3, true },
	{ "block", S_IFBLK | 0600, 7, 0, true },
	{ "fifo", S_IFIFO | 0600, 0, 0, false },
	{ "file", S_IFREG | 0600, 0, 0, false },
};
#define NODES (sizeof(nodes) / sizeof(nodes[0]))

static void make_nodes(void)
{
	const struct timespec old[2] = {
		{ .tv_sec = OLD_ATIME, .tv_nsec = 5 },
		{ .tv_sec = OLD_MTIME, .tv_nsec = 7 },
	};
	size_t i;

	for (i = 0; i < NODES; i++) {
		unlink(nodes[i].name);
		if (mknod(nodes[i].name, nodes[i].mode,
			  makedev(nodes[i].major, nodes[i].minor)) != 0 ||
		    chmod(nodes[i].name, nodes[i].mode & 07777) != 0 ||
		    utimensat(AT_FDCWD, nodes[i].name, old, 0) != 0)
			die(nodes[i].name);
	}
}

static bool is_time(struct statx_timestamp got, long long sec, unsigned int nsec)
{
	return got.tv_sec == sec && got.tv_nsec == nsec;
}

/* Every way to ask for the times, on nodes with an old atime and mtime. */
static int ask(bool hidden)
{
	struct statx full, part;
	struct stat st;
	int wrong = 0, fd;
	bool ok, hide;
	size_t i;

	for (i = 0; i < NODES; i++) {
		hide = hidden && nodes[i].device;
		/* The first question asks for no ctime, so nothing fills it. */
		if (statx(AT_FDCWD, nodes[i].name, 0, STATX_ATIME, &part) != 0 ||
		    statx(AT_FDCWD, nodes[i].name, 0, STATX_BASIC_STATS, &full) != 0)
			die("statx");
		ok = hide ? is_time(part.stx_atime, full.stx_ctime.tv_sec,
				    full.stx_ctime.tv_nsec) :
			    is_time(part.stx_atime, OLD_ATIME, 5);
		if (hide)
			ok = ok && is_time(full.stx_atime, full.stx_ctime.tv_sec,
					   full.stx_ctime.tv_nsec) &&
			     is_time(full.stx_mtime, full.stx_ctime.tv_sec,
				     full.stx_ctime.tv_nsec);
		else
			ok = ok && is_time(full.stx_atime, OLD_ATIME, 5) &&
			     is_time(full.stx_mtime, OLD_MTIME, 7);
		if (full.stx_ctime.tv_sec <= OLD_MTIME)
			ok = false;
		if (statx(AT_FDCWD, nodes[i].name, 0, STATX_MTIME, &part) != 0)
			die("statx");
		ok = ok && (hide ? is_time(part.stx_mtime, full.stx_ctime.tv_sec,
					   full.stx_ctime.tv_nsec) :
				   is_time(part.stx_mtime, OLD_MTIME, 7));
		fd = open(nodes[i].name, O_PATH);
		if (fd < 0 || fstat(fd, &st) != 0)
			die("fstat");
		close(fd);
		ok = ok && (hide ? same(st.st_atim, st.st_ctim) &&
					   same(st.st_mtim, st.st_ctim) :
				   st.st_atim.tv_sec == OLD_ATIME &&
					   st.st_mtim.tv_sec == OLD_MTIME);
		if (!ok) {
			printf("reason: the times of %s are wrong for uid %u\n",
			       nodes[i].name, getuid());
			wrong++;
		}
	}
	return wrong;
}

static void node_times(const char *shown, bool hidden)
{
	int status;
	pid_t pid;

	if (ask(false))
		failures++;
	fflush(stdout);
	pid = fork();
	if (pid == 0) {
		become(OTHER);
		status = ask(hidden);
		fflush(stdout);
		_exit(status ? 1 : 0);
	}
	waitpid(pid, &status, 0);
	if (status)
		failures++;
	printf("ok sidechannel nodes restrict=%s other-user=%s\n", shown,
	       status ? "wrong" : hidden ? "hidden" : "real");
}

/* How many events of @mask a watch on @name gets for an open and a write. */
static int events_of(const char *name, unsigned int mask)
{
	struct inotify_event event;
	int watch = inotify_init1(IN_NONBLOCK), found = 0, fd;

	if (watch < 0 || inotify_add_watch(watch, name, mask) < 0)
		die("watch on a node");
	fd = open(name, O_WRONLY);
	if (fd < 0 || write(fd, "x", 1) != 1)
		die("write to a node");
	close(fd);
	/* A watch on the file itself sends no name after the event. */
	while (read(watch, &event, sizeof(event)) == sizeof(event))
		found++;
	close(watch);
	return found;
}

/* A device that everyone may use sends no event for a write. */
static void node_events(const char *shown, bool hidden)
{
	int write_open = events_of("char-open", IN_MODIFY);
	int open_open = events_of("char-open", IN_OPEN);
	int write_private = events_of("char", IN_MODIFY);
	int write_file = events_of("file", IN_MODIFY);

	printf("ok sidechannel events restrict=%s mode-0666-write=%d mode-0666-open=%d mode-0600-write=%d file-write=%d\n",
	       shown, write_open, open_open, write_private, write_file);
	if (write_open != (hidden ? 0 : 1))
		reason("a device sent %d events for one write", write_open);
	if (open_open != 1 || write_private != 1 || write_file != 1)
		reason("an event that has nothing to hide is missing");
}

/* Returns the errno of the write, or 0. */
static int put(const char *value)
{
	int fd = open(SWITCH, O_WRONLY), err = 0;

	if (fd < 0)
		return errno;
	if (write(fd, value, strlen(value)) < 0)
		err = errno;
	close(fd);
	return err;
}

static int get(void)
{
	char buf[8] = "";
	int fd = open(SWITCH, O_RDONLY);

	if (fd < 0)
		return -1;
	if (read(fd, buf, sizeof(buf) - 1) <= 0)
		die(SWITCH);
	close(fd);
	return atoi(buf);
}

static int put_as(uid_t uid, const char *value)
{
	int status;
	pid_t pid = fork();

	if (pid == 0) {
		if (uid)
			become(uid);
		else
			set_caps(0);
		_exit(put(value));
	}
	waitpid(pid, &status, 0);
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static int run(const char *dir)
{
	int value = get(), user, nocap, range;

	if (geteuid() != 0 || chmod(dir, 0755) != 0 || chdir(dir) != 0)
		die(dir);
	if (value < 0) {
		printf("ok sidechannel switch=missing\n");
		reason("fs.device_sidechannel_restrict is missing");
		make_nodes();
		node_times("missing", false);
		node_events("missing", false);
		typing(-1, false);
	} else {
		user = put_as(OTHER, "0");
		nocap = put_as(0, "0");
		range = put("2");
		printf("ok sidechannel switch=%d user-write=%s nocap-write=%s write-2=%s\n",
		       value, strerror(user), strerror(nocap), strerror(range));
		if (value != 1)
			reason("fs.device_sidechannel_restrict is not 1 at boot");
		if (user != EACCES || nocap != EPERM || range != EINVAL || get() != value)
			reason("a write that has to fail did not");
		for (value = 1; value >= 0; value--) {
			const char *shown = value ? "1" : "0";

			if (put(shown) != 0)
				die(SWITCH);
			make_nodes();
			node_times(shown, value);
			node_events(shown, value);
			typing(value, value);
		}
		if (put("1") != 0)
			die(SWITCH);
	}
	printf("ok sidechannel result=%s\n", failures ? "fail" : "pass");
	return failures ? 1 : 0;
}

static int show_session(int seconds)
{
	int ready[2], keys, status;
	char path[64];
	pid_t pid;

	if (pipe(ready) != 0)
		die("pipe");
	pid = fork();
	if (pid == 0)
		session(seconds, ready[1], -1);
	close(ready[1]);
	if (read(ready[0], path, sizeof(path)) != sizeof(path))
		die("no pty");
	printf("%s\n", path);
	fflush(stdout);
	if (read(ready[0], &keys, sizeof(keys)) != sizeof(keys))
		die("no typing");
	waitpid(pid, &status, 0);
	return status ? 1 : 0;
}

static int selftest(void)
{
	struct view view = { 0 };
	struct stat st = { 0 };

	st.st_atim.tv_sec = st.st_mtim.tv_sec = st.st_ctim.tv_sec = 5;
	look(&view, &st);
	look(&view, &st);
	if (view.atime_changes || view.mtime_changes || view.away_from_ctime)
		reason("equal times count as a change");
	st.st_atim.tv_sec = 13;
	look(&view, &st);
	st.st_mtim.tv_nsec = 1;
	look(&view, &st);
	if (view.samples != 4 || view.atime_changes != 1 ||
	    view.mtime_changes != 1 || view.away_from_ctime != 2)
		reason("a change is not counted");
	if (!failures)
		printf("ok sidechannel selftest\n");
	return failures ? 1 : 0;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc == 2 && !strcmp(argv[1], "--selftest"))
		return selftest();
	if (argc == 3 && !strcmp(argv[1], "session"))
		return show_session(atoi(argv[2]));
	if (argc >= 4 && !strcmp(argv[1], "as")) {
		become(atoi(argv[2]));
		execvp(argv[3], argv + 3);
		die(argv[3]);
	}
	if (argc == 2 && argv[1][0] != '-')
		return run(argv[1]);
	fprintf(stderr, "usage: device-sidechannel-test DIR | session SECONDS | as UID PROGRAM... | --selftest\n");
	return 2;
}
