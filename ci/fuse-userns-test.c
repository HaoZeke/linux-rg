// SPDX-License-Identifier: 0BSD
/*
 * FUSE mounts from a user namespace under fs.fuse.userns_mounts_disabled.
 *
 *   fuse-userns-test DIRECTORY
 *
 * Runs as root on a kernel with 0073-fuse-userns-mounts-disabled-sysctl.patch,
 * with /proc and /dev mounted. User 1000 enters a user and a mount namespace of
 * its own, where it is root, and mounts FUSE on DIRECTORY with mount(2) and with
 * fsopen(2), or opens /dev/cuse. Nobody serves these mounts, because a mount is
 * complete before the server answers.
 *
 * The last state is 2, which holds until the next boot, so the program runs once
 * in a guest. It prints a line for each check and exits 1 when one of them
 * failed.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <sched.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define USER 1000
#define SYSCTL "/proc/sys/fs/fuse/userns_mounts_disabled"
#define PARAMETER "/sys/module/fuse/parameters/userns_mounts_disabled"
/* Exit status of a child that did not get as far as what it had to try. */
#define SETUP 255

enum who { ROOT, ROOT_IN_USERNS, USER_IN_USERNS };

static const char *directory;
static int failed;

static void check(int got, int want, const char *state, const char *what)
{
	bool good = got == want;

	printf("%s fuse-userns: %s: %s: %s", good ? "ok" : "FAIL", state, what,
	       got == SETUP ? "no namespace" : got ? strerror(got) : "accepted");
	if (!good)
		printf(", expected %s", want ? strerror(want) : "accepted");
	putchar('\n');
	failed |= !good;
}

/* These return 0 or an errno. */

static int put(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC), error = 0;

	if (fd < 0)
		return errno;
	if (write(fd, text, strlen(text)) < 0)
		error = errno;
	close(fd);
	return error;
}

static int get(const char *path)
{
	FILE *file = fopen(path, "re");
	int value = -1;

	if (!file)
		return -1;
	if (fscanf(file, "%d", &value) != 1)
		value = -1;
	fclose(file);
	return value;
}

static int write_sysctl(const char *text)
{
	return put(SYSCTL, text);
}

/* Leaves the connection in *fuse, or closes it when fuse is NULL. */
static int old_mount(int *fuse)
{
	int fd = open("/dev/fuse", O_RDWR | O_CLOEXEC), error = 0;
	char options[96];

	if (fd < 0)
		return errno;
	snprintf(options, sizeof(options),
		 "fd=%d,rootmode=40000,user_id=0,group_id=0", fd);
	if (mount("test", directory, "fuse", 0, options))
		error = errno;
	if (fuse && !error)
		*fuse = fd;
	else
		close(fd);
	return error;
}

static int old_mount_once(const char *unused)
{
	(void)unused;
	return old_mount(NULL);
}

/* fsopen() itself succeeds in every state. Creating the superblock is refused. */
static int new_mount(const char *unused)
{
	int fd = open("/dev/fuse", O_RDWR | O_CLOEXEC), context, tree;
	char number[16];

	(void)unused;
	if (fd < 0)
		return errno;
	context = fsopen("fuse", FSOPEN_CLOEXEC);
	if (context < 0)
		return SETUP;
	snprintf(number, sizeof(number), "%d", fd);
	if (fsconfig(context, FSCONFIG_SET_STRING, "fd", number, 0) ||
	    fsconfig(context, FSCONFIG_SET_STRING, "rootmode", "40000", 0) ||
	    fsconfig(context, FSCONFIG_SET_STRING, "user_id", "0", 0) ||
	    fsconfig(context, FSCONFIG_SET_STRING, "group_id", "0", 0))
		return SETUP;
	if (fsconfig(context, FSCONFIG_CMD_CREATE, NULL, NULL, 0))
		return errno;
	tree = fsmount(context, FSMOUNT_CLOEXEC, 0);
	return tree < 0 ? errno : 0;
}

static int open_cuse(const char *unused)
{
	int fd = open("/dev/cuse", O_RDWR | O_CLOEXEC);

	(void)unused;
	return fd < 0 ? errno : 0;
}

static bool enter(enum who who)
{
	char uids[32], gids[32];
	int id = who == USER_IN_USERNS ? USER : 0;

	if (id && (setgroups(0, NULL) || setresgid(id, id, id) ||
		   setresuid(id, id, id)))
		return false;
	/* The change of the user made /proc/self belong to root. */
	if (prctl(PR_SET_DUMPABLE, 1))
		return false;
	if (unshare(CLONE_NEWNS | (who == ROOT ? 0 : CLONE_NEWUSER)))
		return false;
	if (who != ROOT) {
		snprintf(uids, sizeof(uids), "0 %d 1", id);
		snprintf(gids, sizeof(gids), "0 %d 1", id);
		if (put("/proc/self/setgroups", "deny") ||
		    put("/proc/self/uid_map", uids) ||
		    put("/proc/self/gid_map", gids))
			return false;
	}
	return !mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL);
}

static int as(enum who who, int (*function)(const char *), const char *argument)
{
	int status;
	pid_t pid;

	fflush(stdout);
	pid = fork();
	if (!pid)
		_exit(enter(who) ? function(argument) : SETUP);
	if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status))
		return SETUP;
	return WEXITSTATUS(status);
}

/* What each way to start a server gives in the current state. */
static void check_state(const char *state, int want)
{
	check(as(USER_IN_USERNS, old_mount_once, NULL), want, state,
	      "mount() by user 1000 in a user namespace");
	check(as(USER_IN_USERNS, new_mount, NULL), want, state,
	      "fsconfig() by user 1000 in a user namespace");
	check(as(USER_IN_USERNS, open_cuse, NULL), want, state,
	      "/dev/cuse by user 1000 in a user namespace");
	check(as(ROOT_IN_USERNS, old_mount_once, NULL), want, state,
	      "mount() by root in a user namespace");
	check(as(ROOT, old_mount_once, NULL), 0, state,
	      "mount() by root in the initial user namespace");
	check(as(ROOT, new_mount, NULL), 0, state,
	      "fsconfig() by root in the initial user namespace");
	check(as(ROOT, open_cuse, NULL), 0, state,
	      "/dev/cuse by root in the initial user namespace");
}

/*
 * A mount from before the change keeps its connection: the kernel still has the
 * first request for the server. A connection that was cut has an error instead.
 */
static void check_existing(void)
{
	int ready[2], go[2], status = 0, fuse = -1, error;
	char byte = 0;
	pid_t pid;

	if (pipe(ready) || pipe(go)) {
		perror("pipe");
		exit(1);
	}
	fflush(stdout);
	pid = fork();
	if (!pid) {
		static char request[1 << 17];

		close(ready[0]);
		close(go[1]);
		error = enter(USER_IN_USERNS) ? old_mount(&fuse) : SETUP;
		if (error)
			_exit(error);
		if (write(ready[1], &byte, 1) != 1 || read(go[0], &byte, 1) != 1)
			_exit(SETUP);
		_exit(read(fuse, request, sizeof(request)) > 0 ? 0 : errno);
	}
	close(ready[1]);
	close(go[0]);
	/* Without a byte the mount failed, and the exit status says how. */
	if (read(ready[0], &byte, 1) == 1) {
		error = write_sysctl("1");
		if (error || write(go[1], &byte, 1) != 1)
			status = SETUP;
	}
	close(ready[0]);
	close(go[1]);
	if (!status && waitpid(pid, &status, 0) == pid)
		status = WIFEXITED(status) ? WEXITSTATUS(status) : SETUP;
	check(status, 0, "0 to 1", "the server of an existing mount goes on");
}

int main(int argc, char **argv)
{
	if (argc != 2) {
		fprintf(stderr, "usage: fuse-userns-test DIRECTORY\n");
		return 2;
	}
	directory = argv[1];
	if (mkdir(directory, 0755) && errno != EEXIST) {
		perror(directory);
		return 1;
	}
	/* As a container manager does that hands the device to a container. */
	if (chmod("/dev/cuse", 0666) || chmod("/dev/fuse", 0666)) {
		perror("a device of FUSE");
		return 1;
	}

	check(get(SYSCTL) == 0 ? 0 : EINVAL, 0, "boot", "the sysctl is 0");
	check(get(PARAMETER) == 0 ? 0 : EINVAL, 0, "boot", "the parameter is 0");
	check_state("0", 0);

	check(write_sysctl("3"), EINVAL, "0", "write 3");
	check(write_sysctl("-1"), EINVAL, "0", "write -1");
	check(as(USER_IN_USERNS, write_sysctl, "0"), EACCES, "0",
	      "write 0 by user 1000 in a user namespace");
	check(as(ROOT_IN_USERNS, write_sysctl, "0"), EPERM, "0",
	      "write 0 by root in a user namespace");

	check_existing();
	check(get(SYSCTL) == 1 ? 0 : EINVAL, 0, "1", "the sysctl is 1");
	check_state("1", EPERM);

	check(write_sysctl("0"), 0, "1", "write 0");
	check(as(USER_IN_USERNS, old_mount_once, NULL), 0, "0",
	      "mount() by user 1000 in a user namespace");

	check(write_sysctl("2"), 0, "0", "write 2");
	check_state("2", EPERM);
	check(write_sysctl("0"), EPERM, "2", "write 0");
	check(write_sysctl("1"), EPERM, "2", "write 1");
	check(write_sysctl("2"), 0, "2", "write 2");
	check(get(SYSCTL) == 2 ? 0 : EINVAL, 0, "2", "the sysctl is 2");

	chmod("/dev/cuse", 0600);
	return failed;
}
