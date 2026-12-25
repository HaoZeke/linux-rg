// SPDX-License-Identifier: 0BSD
/*
 * Guest probe for fs.inotify.restrict_unreadable.
 *
 *   inotify-restrict-test            Check the results.
 *   inotify-restrict-test --observe  Print the same counts and accept any. A
 *                                    kernel without the sysctl is run once.
 *
 * Runs as root. Root makes a directory of mode 0755 with files that differ in
 * owner, mode and ACL, and processes with other credentials watch it. Root then
 * reads, writes and chmods each file once, and every watcher says how many
 * events of each kind it got for each file.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/mount.h>
#include <linux/posix_acl.h>
#include <linux/posix_acl_xattr.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

#define SYSCTL "/proc/sys/fs/inotify/restrict_unreadable"
#define BASE "/tmp/inotify-restrict"
#define DIR_PLAIN BASE "/dir"
#define DIR_MAPPED BASE "/mapped"
#define USER 1000
#define GROUP 2000
#define DISK_USER 3000

enum { SECRET, PUBLIC, OWN, IN_GROUP, ACL_GRANT, ACL_DENY, DISK_OWN, NFILES };

static const struct {
	const char *name;
	uid_t uid;
	gid_t gid;
	mode_t mode;
} files[NFILES] = {
	[SECRET] = { "secret", 0, 0, 0600 },
	[PUBLIC] = { "public", 0, 0, 0644 },
	[OWN] = { "own", USER, USER, 0600 },
	[IN_GROUP] = { "group", 0, GROUP, 0640 },
	[ACL_GRANT] = { "acl-grant", 0, 0, 0600 },
	[ACL_DENY] = { "acl-deny", 0, 0, 0644 },
	[DISK_OWN] = { "disk-own", DISK_USER, DISK_USER, 0600 },
};

static const struct {
	const char *name;
	uint32_t mask;
	int want;
} kinds[] = {
	{ "open", IN_OPEN, 2 },
	{ "access", IN_ACCESS, 1 },
	{ "modify", IN_MODIFY, 1 },
	{ "attrib", IN_ATTRIB, 1 },
	{ "close_write", IN_CLOSE_WRITE, 1 },
	{ "close_nowrite", IN_CLOSE_NOWRITE, 1 },
};
#define NKINDS (sizeof(kinds) / sizeof(kinds[0]))

/* What a watcher counted. dirent is for a file that root makes and removes. */
struct counts {
	int file[NFILES][NKINDS];
	int dirent[4];
	int other;
};

enum identity { AS_ROOT, AS_USER, AS_USERNS_ROOT, ROOT_THEN_USER };

struct watcher {
	const char *name;
	enum identity identity;
	const char *dir;
	/* The files that it can read, which it also tries. */
	unsigned int readable;
	pid_t pid;
	int cmd;
	int result;
};

#define BIT(n) (1u << (n))
#define ALL (BIT(NFILES) - 1)
#define USER_CAN (BIT(PUBLIC) | BIT(OWN) | BIT(IN_GROUP) | BIT(ACL_GRANT))

static struct watcher watchers[] = {
	{ .name = "user", .identity = AS_USER, .dir = DIR_PLAIN, .readable = USER_CAN },
	{ .name = "root", .identity = AS_ROOT, .dir = DIR_PLAIN, .readable = ALL },
	/* Root of a user namespace that does not map the owner of the files. */
	{ .name = "userns-root", .identity = AS_USERNS_ROOT, .dir = DIR_PLAIN, .readable = USER_CAN },
	/* The credentials that count are those at inotify_add_watch(). */
	{ .name = "root-then-user", .identity = ROOT_THEN_USER, .dir = DIR_PLAIN, .readable = ALL },
	/*
	 * A mount that shows DISK_USER as USER and has no name for any other
	 * owner. The ACLs name the USER on disk, so here they are about nobody.
	 */
	{ .name = "user-idmapped", .identity = AS_USER, .dir = DIR_MAPPED,
	  .readable = BIT(PUBLIC) | BIT(ACL_DENY) | BIT(DISK_OWN) },
};
#define NWATCHERS (sizeof(watchers) / sizeof(watchers[0]))

static bool observe;
static int failures;

static void die(const char *what)
{
	fprintf(stderr, "reason: inotify: %s: %s\n", what, strerror(errno));
	exit(1);
}

static void wrong(const char *format, ...)
{
	va_list args;

	if (observe)
		return;
	va_start(args, format);
	fprintf(stderr, "reason: inotify: ");
	vfprintf(stderr, format, args);
	fputc('\n', stderr);
	va_end(args);
	failures++;
}

static void write_file(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);

	if (fd < 0 || write(fd, text, strlen(text)) != (ssize_t)strlen(text))
		die(path);
	close(fd);
}

static int sysctl_set(const char *value)
{
	int fd = open(SYSCTL, O_WRONLY | O_CLOEXEC);
	int err = 0;

	if (fd < 0)
		return -errno;
	if (write(fd, value, strlen(value)) < 0)
		err = -errno;
	close(fd);
	return err;
}

static void drop(uid_t uid)
{
	gid_t groups[] = { GROUP };

	if (setgroups(1, groups) || setresgid(uid, uid, uid) || setresuid(uid, uid, uid))
		die("setresuid");
}

/* Lets USER in a new user namespace be its root. */
static void become_userns_root(void)
{
	char map[64];

	drop(USER);
	if (unshare(CLONE_NEWUSER))
		die("unshare");
	/* Without this the files of /proc/self belong to root after setresuid(). */
	if (prctl(PR_SET_DUMPABLE, 1))
		die("prctl");
	snprintf(map, sizeof(map), "0 %d 1\n", USER);
	write_file("/proc/self/uid_map", map);
}

static void tally(const struct inotify_event *event, struct counts *counts)
{
	static const uint32_t dirent[] = { IN_CREATE, IN_MOVED_FROM, IN_MOVED_TO, IN_DELETE };
	size_t i, k;

	for (i = 0; i < 4; i++) {
		if (event->mask & dirent[i]) {
			counts->dirent[i]++;
			return;
		}
	}
	for (i = 0; event->len && i < NFILES; i++) {
		if (strcmp(event->name, files[i].name))
			continue;
		for (k = 0; k < NKINDS; k++)
			if (event->mask & kinds[k].mask)
				counts->file[i][k]++;
		return;
	}
	/* The file that root made has these events until it is gone. */
	if (!event->len || strncmp(event->name, "fresh", 5))
		counts->other++;
}

static void drain(int fd, struct counts *counts)
{
	char buf[16384] __attribute__((aligned(__alignof__(struct inotify_event))));
	const struct inotify_event *event;
	ssize_t len;
	char *at;

	memset(counts, 0, sizeof(*counts));
	while ((len = read(fd, buf, sizeof(buf))) > 0) {
		for (at = buf; at < buf + len; at += sizeof(*event) + event->len) {
			event = (const struct inotify_event *)at;
			tally(event, counts);
		}
	}
	if (len < 0 && errno != EAGAIN)
		die("read of events");
}

static int add_watch(const char *path, uint32_t mask)
{
	int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);

	if (fd < 0)
		die("inotify_init1");
	if (inotify_add_watch(fd, path, mask) < 0)
		die("inotify_add_watch");
	return fd;
}

/* Which files open(2) lets this process read, as a bit mask. */
static unsigned int try_files(const char *dir)
{
	unsigned int readable = 0;
	char path[128];
	int i, fd;

	for (i = 0; i < NFILES; i++) {
		snprintf(path, sizeof(path), "%s/%s", dir, files[i].name);
		fd = open(path, O_RDONLY | O_CLOEXEC);
		if (fd >= 0) {
			readable |= BIT(i);
			close(fd);
		} else if (errno != EACCES) {
			die(path);
		}
	}
	return readable;
}

static void watch(const struct watcher *w, int cmd, int result)
{
	unsigned int readable;
	struct counts counts;
	char byte;
	int fd;

	if (w->identity == AS_USER)
		drop(USER);
	else if (w->identity == AS_USERNS_ROOT)
		become_userns_root();
	readable = try_files(w->dir);
	fd = add_watch(w->dir, IN_ALL_EVENTS | IN_ONLYDIR);
	if (w->identity == ROOT_THEN_USER)
		drop(USER);
	if (write(result, &readable, sizeof(readable)) != sizeof(readable))
		die("write of a watcher");
	while (read(cmd, &byte, 1) == 1) {
		drain(fd, &counts);
		if (write(result, &counts, sizeof(counts)) != sizeof(counts))
			die("write of a watcher");
	}
	exit(0);
}

static void start(struct watcher *w)
{
	int cmd[2], result[2];
	unsigned int readable;
	int i;

	if (pipe2(cmd, O_CLOEXEC) || pipe2(result, O_CLOEXEC))
		die("pipe2");
	w->pid = fork();
	if (w->pid < 0)
		die("fork");
	if (!w->pid) {
		/* A watcher ends when nobody else has the other end of its pipe. */
		for (const struct watcher *other = watchers; other < w; other++)
			close(other->cmd);
		close(cmd[1]);
		close(result[0]);
		watch(w, cmd[0], result[1]);
	}
	close(cmd[0]);
	close(result[1]);
	w->cmd = cmd[1];
	w->result = result[0];
	if (read(w->result, &readable, sizeof(readable)) != sizeof(readable)) {
		fprintf(stderr, "reason: inotify: watcher %s did not start\n", w->name);
		exit(1);
	}
	printf("inotify: watcher=%s can read", w->name);
	for (i = 0; i < NFILES; i++)
		if (readable & BIT(i))
			printf(" %s", files[i].name);
	putchar('\n');
	/* The test itself is wrong when open(2) does not agree with the table. */
	if (readable != w->readable) {
		fprintf(stderr, "reason: inotify: %s can read other files\n", w->name);
		exit(1);
	}
}

static void collect(const struct watcher *w, struct counts *counts)
{
	if (write(w->cmd, "", 1) != 1 ||
	    read(w->result, counts, sizeof(*counts)) != sizeof(*counts))
		die("a watcher ended");
}

static void set_acl(const char *path, uid_t uid, int user, int group)
{
	struct {
		struct posix_acl_xattr_header header;
		struct posix_acl_xattr_entry entries[5];
	} acl = {
		.header.a_version = POSIX_ACL_XATTR_VERSION,
		.entries = {
			{ ACL_USER_OBJ, ACL_READ | ACL_WRITE, ACL_UNDEFINED_ID },
			{ ACL_USER, user, uid },
			{ ACL_GROUP_OBJ, group, ACL_UNDEFINED_ID },
			{ ACL_MASK, ACL_READ, ACL_UNDEFINED_ID },
			{ ACL_OTHER, group, ACL_UNDEFINED_ID },
		},
	};

	if (setxattr(path, "system.posix_acl_access", &acl, sizeof(acl), 0))
		die("setxattr");
}

static void path_of(char *path, size_t size, const char *name)
{
	snprintf(path, size, DIR_PLAIN "/%s", name);
}

static void make_files(void)
{
	char path[128];
	int i, fd;

	if (mkdir(BASE, 0755) || mount("tmpfs", BASE, "tmpfs", 0, "mode=0755"))
		die(BASE);
	if (mkdir(DIR_PLAIN, 0755) || mkdir(DIR_MAPPED, 0755))
		die(DIR_PLAIN);
	for (i = 0; i < NFILES; i++) {
		path_of(path, sizeof(path), files[i].name);
		fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
		if (fd < 0 || write(fd, "text\n", 5) != 5 ||
		    fchown(fd, files[i].uid, files[i].gid) || fchmod(fd, files[i].mode))
			die(path);
		close(fd);
	}
	path_of(path, sizeof(path), files[ACL_GRANT].name);
	set_acl(path, USER, ACL_READ, 0);
	path_of(path, sizeof(path), files[ACL_DENY].name);
	set_acl(path, USER, 0, ACL_READ);
}

/* Mounts DIR_PLAIN on DIR_MAPPED with DISK_USER on disk as USER. */
static void make_mapped(void)
{
	struct mount_attr attr = { .attr_set = MOUNT_ATTR_IDMAP };
	char path[64], map[64];
	int ready[2], tree, ns;
	pid_t pid;
	char byte;

	if (pipe2(ready, O_CLOEXEC))
		die("pipe2");
	pid = fork();
	if (pid < 0)
		die("fork");
	if (!pid) {
		if (unshare(CLONE_NEWUSER) || write(ready[1], "", 1) != 1)
			_exit(1);
		pause();
		_exit(0);
	}
	if (read(ready[0], &byte, 1) != 1)
		die("user namespace");
	snprintf(map, sizeof(map), "%d %d 1\n", DISK_USER, USER);
	snprintf(path, sizeof(path), "/proc/%d/uid_map", pid);
	write_file(path, map);
	snprintf(path, sizeof(path), "/proc/%d/gid_map", pid);
	write_file(path, map);
	snprintf(path, sizeof(path), "/proc/%d/ns/user", pid);
	ns = open(path, O_RDONLY | O_CLOEXEC);
	tree = syscall(SYS_open_tree, AT_FDCWD, DIR_PLAIN, OPEN_TREE_CLONE | O_CLOEXEC);
	if (ns < 0 || tree < 0)
		die("open_tree");
	attr.userns_fd = ns;
	if (syscall(SYS_mount_setattr, tree, "", AT_EMPTY_PATH, &attr, sizeof(attr)))
		die("mount_setattr");
	if (syscall(SYS_move_mount, tree, "", AT_FDCWD, DIR_MAPPED, MOVE_MOUNT_F_EMPTY_PATH))
		die("move_mount");
	close(ns);
	close(tree);
	close(ready[0]);
	close(ready[1]);
	kill(pid, SIGKILL);
	waitpid(pid, NULL, 0);
}

static void touch(const char *name)
{
	char path[128], byte;
	struct stat st;
	int fd;

	path_of(path, sizeof(path), name);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0 || read(fd, &byte, 1) != 1)
		die(path);
	close(fd);
	fd = open(path, O_WRONLY | O_APPEND | O_CLOEXEC);
	if (fd < 0 || write(fd, "x", 1) != 1)
		die(path);
	close(fd);
	if (stat(path, &st) || chmod(path, st.st_mode & 07777))
		die(path);
}

static void use_files(void)
{
	int i, fd;

	for (i = 0; i < NFILES; i++)
		touch(files[i].name);
	fd = open(DIR_PLAIN "/fresh", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (fd < 0)
		die("fresh");
	close(fd);
	if (rename(DIR_PLAIN "/fresh", DIR_PLAIN "/fresh2") || unlink(DIR_PLAIN "/fresh2"))
		die("fresh");
}

static void check_round(const char *value, bool restricted)
{
	struct counts counts;
	size_t w, i, k;

	for (w = 0; w < NWATCHERS; w++)
		collect(&watchers[w], &counts);
	use_files();
	for (w = 0; w < NWATCHERS; w++) {
		collect(&watchers[w], &counts);
		for (i = 0; i < NFILES; i++) {
			bool shown = !restricted || watchers[w].readable & BIT(i);

			printf("inotify: restrict=%s watcher=%s file=%s", value,
			       watchers[w].name, files[i].name);
			for (k = 0; k < NKINDS; k++)
				printf(" %s=%d", kinds[k].name, counts.file[i][k]);
			putchar('\n');
			for (k = 0; k < NKINDS; k++) {
				int want = shown ? kinds[k].want : 0;

				if (counts.file[i][k] != want)
					wrong("restrict=%s: %s got %d %s events for %s, not %d",
					      value, watchers[w].name, counts.file[i][k],
					      kinds[k].name, files[i].name, want);
			}
		}
		printf("inotify: restrict=%s watcher=%s create=%d moved_from=%d moved_to=%d delete=%d other=%d\n",
		       value, watchers[w].name, counts.dirent[0], counts.dirent[1],
		       counts.dirent[2], counts.dirent[3], counts.other);
		for (i = 0; i < 4; i++)
			if (counts.dirent[i] != 1)
				wrong("restrict=%s: %s missed a change of the directory",
				      value, watchers[w].name);
		if (counts.other)
			wrong("restrict=%s: %s got an unexpected event", value,
			      watchers[w].name);
	}
	fflush(stdout);
}

/* An event that is held back does not use up a watch for one event. */
static void check_oneshot(void)
{
	struct counts counts;
	int fd;

	if (seteuid(USER))
		die("seteuid");
	fd = add_watch(DIR_PLAIN, IN_OPEN | IN_ONESHOT);
	if (seteuid(0))
		die("seteuid");
	touch(files[SECRET].name);
	touch(files[PUBLIC].name);
	drain(fd, &counts);
	close(fd);
	printf("inotify: oneshot secret=%d public=%d\n", counts.file[SECRET][0],
	       counts.file[PUBLIC][0]);
	if (counts.file[SECRET][0] != 0 || counts.file[PUBLIC][0] != 1)
		wrong("a watch for one event went wrong");
}

/* Any user can watch, but only root changes the setting, and only to 0 or 1. */
static void check_setting(void)
{
	struct stat st;
	int above, below, user;

	if (stat(SYSCTL, &st))
		die(SYSCTL);
	above = sysctl_set("2");
	below = sysctl_set("-1");
	if (seteuid(USER))
		die("seteuid");
	user = sysctl_set("0");
	if (seteuid(0))
		die("seteuid");
	printf("inotify: setting mode=%o above=%d below=%d user=%d\n",
	       st.st_mode & 07777, above, below, user);
	if ((st.st_mode & 07777) != 0644 || above != -EINVAL || below != -EINVAL ||
	    user != -EACCES)
		wrong("the setting takes what it has to refuse");
}

/*
 * Watches come and go with the last reference to their credentials, while
 * other processes send events to them. KASAN and lockdep judge the result.
 */
static void churn(int seconds)
{
	time_t end = time(NULL) + seconds;
	unsigned long rounds = 0;
	pid_t busy[2], pid;
	int i, status;

	for (i = 0; i < 2; i++) {
		busy[i] = fork();
		if (busy[i] < 0)
			die("fork");
		if (!busy[i])
			for (;;)
				touch(files[i ? ACL_GRANT : SECRET].name);
	}
	while (time(NULL) < end) {
		pid = fork();
		if (pid < 0)
			die("fork");
		if (!pid) {
			drop(USER + rounds % 7);
			for (i = 0; i < 8; i++)
				close(add_watch(i % 2 ? DIR_MAPPED : DIR_PLAIN, IN_ALL_EVENTS));
			/* The exit drops the last watch and the credentials. */
			add_watch(DIR_PLAIN, IN_ALL_EVENTS);
			_exit(0);
		}
		if (waitpid(pid, &status, 0) != pid || status)
			wrong("a process with a short watch failed");
		rounds++;
	}
	for (i = 0; i < 2; i++) {
		if (waitpid(busy[i], &status, WNOHANG))
			wrong("a process that sends events ended");
		kill(busy[i], SIGKILL);
		waitpid(busy[i], NULL, 0);
	}
	printf("inotify: churn rounds=%lu\n", rounds);
}

int main(int argc, char **argv)
{
	size_t w;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc == 2 && !strcmp(argv[1], "--observe")) {
		observe = true;
	} else if (argc != 1) {
		fprintf(stderr, "usage: inotify-restrict-test [--observe]\n");
		return 2;
	}
	umask(022);
	make_files();
	make_mapped();
	for (w = 0; w < NWATCHERS; w++)
		start(&watchers[w]);

	if (access(SYSCTL, F_OK)) {
		printf("inotify: there is no %s\n", SYSCTL);
		wrong("the kernel has no fs.inotify.restrict_unreadable");
		check_round("absent", false);
	} else {
		/* The same watches see each change of the setting. */
		if (sysctl_set("0"))
			die(SYSCTL);
		check_round("0", false);
		if (sysctl_set("1"))
			die(SYSCTL);
		check_round("1", true);
		check_oneshot();
		check_setting();
		churn(5);
		if (sysctl_set("0"))
			die(SYSCTL);
		check_round("0", false);
	}
	for (w = 0; w < NWATCHERS; w++) {
		close(watchers[w].cmd);
		waitpid(watchers[w].pid, NULL, 0);
	}
	umount2(DIR_MAPPED, MNT_DETACH);
	umount2(BASE, MNT_DETACH);
	rmdir(BASE);
	if (failures)
		return 1;
	printf("ok inotify probe\n");
	return 0;
}
