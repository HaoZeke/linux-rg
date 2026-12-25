// SPDX-License-Identifier: GPL-2.0
/*
 * Read /proc and run ps as root while several threads of an unprivileged
 * program call landlock_restrict_self() with LANDLOCK_RESTRICT_SELF_TSYNC.
 *
 *   tsync-probe vfork SECONDS CALLERS IDLE
 *	One more thread sleeps in vfork() for SECONDS. It cannot take part in
 *	the call before its child exits, so the call lasts that long. ps and
 *	the readers of /proc/PID/stat and /proc/PID/cmdline must not.
 *   tsync-probe many CALLERS IDLE
 *	CALLERS threads call at the same time in a program with IDLE others.
 *   tsync-probe seccomp ROUNDS
 *	One thread calls seccomp() with SECCOMP_FILTER_FLAG_TSYNC and another
 *	one landlock_restrict_self(), ROUNDS times each.
 *
 * Each CALLER adds a layer to the domain, and a domain has at most 16.
 * A line that starts with FAIL is a result that must not be.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/filter.h>
#include <linux/landlock.h>
#include <linux/seccomp.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef LANDLOCK_RESTRICT_SELF_TSYNC
#define LANDLOCK_RESTRICT_SELF_TSYNC (1U << 3)
#endif

#define USER 1000
#define MAX_LAYERS 16
#define DENIED_FILE "/tmp/tsync-probe"
/* A program that hangs is killed after this many seconds. */
#define WATCHDOG_S 120

static const char *const proc_files[] = { "stat", "cmdline" };
#define READERS ((int)(sizeof(proc_files) / sizeof(proc_files[0])))

struct reader {
	long reads;
	long long longest_us;
};

/* Written by the program and by the readers, printed by the first process. */
static struct shared {
	atomic_int ready;	/* the threads of the program are there */
	atomic_int reading;	/* readers that read once */
	atomic_int in_vfork;
	atomic_int calling;
	atomic_int returned;	/* callers that are done */
	atomic_int failed;	/* callers that got an error */
	atomic_int error;
	atomic_int denied;	/* threads that the domain applies to */
	atomic_int stop;
	long long first_call_us;
	long long last_return_us;
	struct reader readers[2];
} *shared;

static int callers, idle, vfork_s, ruleset;
static pthread_barrier_t start, finish;
static int failures;

static void die(const char *what)
{
	printf("FAIL  %s: %s\n", what, strerror(errno));
	fflush(stdout);
	_exit(1);
}

static void check(bool good, const char *format, ...)
{
	va_list args;

	va_start(args, format);
	printf("%s", good ? "ok    " : "FAIL  ");
	vprintf(format, args);
	putchar('\n');
	va_end(args);
	failures += !good;
}

static long long now_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000LL + ts.tv_nsec / 1000;
}

static void sleep_ms(long ms)
{
	struct timespec ts = { ms / 1000, ms % 1000 * 1000000 };

	while (nanosleep(&ts, &ts) && errno == EINTR)
		;
}

static void wait_for(atomic_int *value, int wanted)
{
	while (atomic_load(value) < wanted)
		sleep_ms(1);
}

static int restrict_all_threads(void)
{
	return syscall(SYS_landlock_restrict_self, ruleset,
		       LANDLOCK_RESTRICT_SELF_TSYNC);
}

/* Every thread of the program ends here, and must be in the domain. */
static void finish_thread(void)
{
	int fd;

	pthread_barrier_wait(&finish);
	fd = open(DENIED_FILE, O_WRONLY | O_CLOEXEC);
	if (fd < 0 && errno == EACCES)
		atomic_fetch_add(&shared->denied, 1);
	pthread_barrier_wait(&finish);
}

static void *idle_thread(void *unused)
{
	(void)unused;
	finish_thread();
	return NULL;
}

static void *vfork_thread(void *unused)
{
	pid_t child;

	(void)unused;
	child = vfork();
	if (child == 0) {
		atomic_store(&shared->in_vfork, 1);
		sleep_ms(vfork_s * 1000L);
		_exit(0);
	}
	if (child < 0)
		die("vfork");
	waitpid(child, NULL, 0);
	finish_thread();
	return NULL;
}

static void *caller_thread(void *unused)
{
	(void)unused;
	pthread_barrier_wait(&start);
	if (restrict_all_threads()) {
		atomic_store(&shared->error, errno);
		atomic_fetch_add(&shared->failed, 1);
	}
	if (atomic_fetch_add(&shared->returned, 1) + 1 == callers) {
		shared->last_return_us = now_us();
		atomic_store(&shared->stop, 1);
	}
	finish_thread();
	return NULL;
}

static void start_thread(void *(*function)(void *))
{
	pthread_attr_t attr;
	pthread_t thread;

	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, 64 * 1024);
	errno = pthread_create(&thread, &attr, function, NULL);
	if (errno)
		die("pthread_create");
}

/* Give up root, and make the ruleset that every call adds as a layer. */
static void become_program(void)
{
	const struct landlock_ruleset_attr attr = {
		.handled_access_fs = LANDLOCK_ACCESS_FS_WRITE_FILE,
	};

	alarm(WATCHDOG_S);
	if (setgid(USER) || setuid(USER) ||
	    prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0))
		die("setuid");
	ruleset = syscall(SYS_landlock_create_ruleset, &attr, sizeof(attr), 0);
	if (ruleset < 0)
		die("landlock_create_ruleset");
}

static void program(void)
{
	int i;

	become_program();
	pthread_barrier_init(&start, NULL, callers + 1);
	pthread_barrier_init(&finish, NULL, 1 + callers + idle + !!vfork_s);
	for (i = 0; i < idle; i++)
		start_thread(idle_thread);
	for (i = 0; i < callers; i++)
		start_thread(caller_thread);
	atomic_store(&shared->ready, 1);
	wait_for(&shared->reading, READERS);
	if (vfork_s) {
		start_thread(vfork_thread);
		wait_for(&shared->in_vfork, 1);
	}
	shared->first_call_us = now_us();
	atomic_store(&shared->calling, 1);
	pthread_barrier_wait(&start);
	finish_thread();
	exit(0);
}

/* Read one file of the program again and again, and keep the longest time. */
static void reader(pid_t pid, int number)
{
	struct reader *result = &shared->readers[number];
	char path[64], buffer[4096];

	snprintf(path, sizeof(path), "/proc/%d/%s", pid, proc_files[number]);
	do {
		const long long begin = now_us();
		const int fd = open(path, O_RDONLY | O_CLOEXEC);
		long long took;

		if (fd < 0 || read(fd, buffer, sizeof(buffer)) <= 0)
			die(path);
		close(fd);
		took = now_us() - begin;
		if (took > result->longest_us)
			result->longest_us = took;
		if (!result->reads++)
			atomic_fetch_add(&shared->reading, 1);
		sleep_ms(2);
	} while (!atomic_load(&shared->stop));
	_exit(0);
}

/* Run "ps aux" as a user would, and return how long it took. */
static long long run_ps(void)
{
	const long long begin = now_us();
	const pid_t pid = fork();
	int status;

	if (pid == 0) {
		if (!freopen("/dev/null", "w", stdout))
			_exit(1);
		execl("/bin/ps", "ps", "aux", NULL);
		_exit(1);
	}
	if (pid < 0 || waitpid(pid, &status, 0) != pid || status) {
		errno = EIO;
		die("ps aux");
	}
	return now_us() - begin;
}

static int observe(void)
{
	const int threads = 1 + callers + idle + !!vfork_s;
	long long quiet_us, ps_us, call_us;
	int i, status;
	pid_t pid;

	quiet_us = run_ps();
	pid = fork();
	if (pid == 0)
		program();
	if (pid < 0)
		die("fork");
	wait_for(&shared->ready, 1);
	for (i = 0; i < READERS; i++)
		if (fork() == 0)
			reader(pid, i);
	wait_for(&shared->calling, 1);
	if (vfork_s)
		sleep_ms(200);
	ps_us = run_ps();
	if (waitpid(pid, &status, 0) != pid)
		die("waitpid");
	/* A program that was killed did not stop its readers. */
	atomic_store(&shared->stop, 1);
	while (wait(NULL) > 0)
		;

	call_us = shared->last_return_us - shared->first_call_us;
	printf("      the calls of %d threads took    %9.1f ms\n", callers,
	       call_us / 1000.0);
	for (i = 0; i < READERS; i++)
		printf("      /proc/PID/%-8s longest read %9.1f ms  (%ld reads)\n",
		       proc_files[i], shared->readers[i].longest_us / 1000.0,
		       shared->readers[i].reads);
	printf("      ps aux during the calls        %9.1f ms  (%.1f ms before them)\n",
	       ps_us / 1000.0, quiet_us / 1000.0);

	check(WIFEXITED(status) && !WEXITSTATUS(status),
	      "the program ended by itself");
	check(shared->returned == callers && !shared->failed,
	      "%d of %d calls returned 0%s%s",
	      shared->returned - shared->failed, callers,
	      shared->failed ? ", an error is " : "",
	      shared->failed ? strerror(shared->error) : "");
	check(shared->denied == threads,
	      "the domain applies to %d of %d threads", shared->denied, threads);
	if (vfork_s) {
		const long long limit_us = vfork_s * 1000000LL / 4;

		check(call_us > limit_us * 2,
		      "the calls waited for the thread in vfork()");
		for (i = 0; i < READERS; i++)
			check(shared->readers[i].longest_us < limit_us,
			      "a read of /proc/PID/%s does not wait for the calls",
			      proc_files[i]);
		/* ps alone takes seconds on a kernel with KASAN. */
		check(ps_us - quiet_us < limit_us,
		      "ps does not wait for the calls");
	}
	return !!failures;
}

static void *seccomp_thread(void *rounds)
{
	struct sock_filter allow = BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW);
	const struct sock_fprog filter = { .len = 1, .filter = &allow };
	int i;

	for (i = 0; i < *(int *)rounds; i++)
		if (syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER,
			    SECCOMP_FILTER_FLAG_TSYNC, &filter))
			die("seccomp");
	return NULL;
}

static int beside_seccomp(int rounds)
{
	const pid_t pid = fork();
	int i, status;

	if (pid == 0) {
		pthread_t thread;

		become_program();
		errno = pthread_create(&thread, NULL, seccomp_thread, &rounds);
		if (errno)
			die("pthread_create");
		for (i = 0; i < rounds; i++)
			if (restrict_all_threads())
				die("landlock_restrict_self");
		pthread_join(thread, NULL);
		exit(0);
	}
	if (pid < 0 || waitpid(pid, &status, 0) != pid)
		die("fork");
	check(!status, "%d calls of each kind returned 0", rounds);
	return !!failures;
}

int main(int argc, char **argv)
{
	const char *mode = argc > 1 ? argv[1] : "";
	int fd;

	setvbuf(stdout, NULL, _IOLBF, 0);
	shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE,
		      MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	fd = open(DENIED_FILE, O_WRONLY | O_CREAT | O_CLOEXEC, 0666);
	if (shared == MAP_FAILED || fd < 0 || fchmod(fd, 0666))
		die("setup");
	close(fd);

	if (!strcmp(mode, "vfork") && argc == 5) {
		vfork_s = atoi(argv[2]);
		callers = atoi(argv[3]);
		idle = atoi(argv[4]);
	} else if (!strcmp(mode, "many") && argc == 4) {
		callers = atoi(argv[2]);
		idle = atoi(argv[3]);
	} else if (!strcmp(mode, "seccomp") && argc == 3) {
		callers = atoi(argv[2]);
	}
	if (callers < 1 || callers > MAX_LAYERS) {
		fprintf(stderr, "usage: tsync-probe vfork SECONDS CALLERS IDLE | many CALLERS IDLE | seccomp ROUNDS\n");
		return 2;
	}
	if (!strcmp(mode, "seccomp"))
		return beside_seccomp(callers);
	return observe();
}
