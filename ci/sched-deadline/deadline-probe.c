/* Two SCHED_DEADLINE checks for the 7.5 admission fixes.
 *
 * A throttled task is switched to SCHED_OTHER and back before its 0-lag
 * time, after its replenishment timer has fired. The parent then sends
 * SIGKILL and waits up to 2s. A task that was left off every runqueue
 * is still alive at the cap.
 *
 * A task takes 3.1s of runtime every 4s and leaves the class at once.
 * A second task asks for the same reservation. sched_rt_runtime_us is
 * lowered so that one such reservation fits on this machine and two do
 * not. The second call is made at once.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#ifndef SCHED_DEADLINE
#define SCHED_DEADLINE 6
#endif
#ifndef __NR_sched_setattr
#define __NR_sched_setattr 314
#endif

#define NSEC_PER_USEC 1000ULL
#define NSEC_PER_MSEC 1000000ULL
#define NSEC_PER_SEC 1000000000ULL

/* 10ms every 500ms. The 0-lag payback is overrun * period / runtime.
 * One millisecond never reaches userspace on a KASAN kernel. The period
 * is short so that, once the task is runnable again, a pending SIGKILL
 * is delivered at the next replenishment, inside 2s. */
#define LOST_RUNTIME (10ULL * NSEC_PER_MSEC)
#define LOST_PERIOD (500ULL * NSEC_PER_MSEC)

#define LONG_RUNTIME (3100ULL * NSEC_PER_MSEC)
#define LONG_PERIOD (4ULL * NSEC_PER_SEC)
#define RT_LIMIT "300000\n"

struct dl_attr {
	uint32_t size;
	uint32_t sched_policy;
	uint64_t sched_flags;
	int32_t sched_nice;
	uint32_t sched_priority;
	uint64_t sched_runtime;
	uint64_t sched_deadline;
	uint64_t sched_period;
	uint32_t sched_util_min;
	uint32_t sched_util_max;
};

struct shared {
	uint64_t stamp;
	uint64_t run_start;
	uint64_t gap_from;
	uint64_t runs;
};

static struct shared *sh;

static int throttled_alive = -1;
static long throttled_exit_ms = -1;
static long long throttled_overrun_ns = 1;
static int long_first = -1;
static int long_second = -1;
static long long long_delay_us = -1;
static int long_later = -1;
static long rt_runtime_us = -1;

static uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * NSEC_PER_SEC + (uint64_t)ts.tv_nsec;
}

static void sleep_ns(uint64_t ns)
{
	struct timespec ts = {
		.tv_sec = (time_t)(ns / NSEC_PER_SEC),
		.tv_nsec = (long)(ns % NSEC_PER_SEC),
	};

	while (nanosleep(&ts, &ts) && errno == EINTR)
		;
}

static void sleep_until(uint64_t t)
{
	struct timespec ts = {
		.tv_sec = (time_t)(t / NSEC_PER_SEC),
		.tv_nsec = (long)(t % NSEC_PER_SEC),
	};

	while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR)
		;
}

static int set_deadline(pid_t pid, uint64_t runtime, uint64_t period)
{
	struct dl_attr attr = {
		.size = sizeof(attr),
		.sched_policy = SCHED_DEADLINE,
		.sched_runtime = runtime,
		.sched_deadline = period,
		.sched_period = period,
	};

	if (syscall(__NR_sched_setattr, pid, &attr, 0) == 0)
		return 0;
	return -errno;
}

static int set_other(pid_t pid)
{
	struct sched_param sp = { .sched_priority = 0 };

	if (sched_setscheduler(pid, SCHED_OTHER, &sp) == 0)
		return 0;
	return -errno;
}

static pid_t fork_child(void)
{
	pid_t parent = getpid();
	pid_t pid = fork();

	if (pid == 0) {
		if (prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || getppid() != parent)
			_exit(1);
	}
	return pid;
}

static void reap(pid_t pid)
{
	int status;

	if (pid <= 0)
		return;
	set_other(pid);
	if (kill(pid, SIGKILL) != 0 && errno != ESRCH)
		printf("kill %d: %s\n", pid, strerror(errno));
	while (waitpid(pid, &status, 0) < 0) {
		if (errno != EINTR)
			break;
	}
}

/* dl.runtime from /proc, negative when the task has overrun. 1 if unread. */
static long long dl_runtime_left(pid_t pid)
{
	char path[64], line[256];
	long long left = 1;
	FILE *f;

	snprintf(path, sizeof(path), "/proc/%d/sched", pid);
	f = fopen(path, "r");
	if (!f)
		return 1;
	while (fgets(line, sizeof(line), f)) {
		char *val = strchr(line, ':');

		if (strncmp(line, "dl.runtime", 10) == 0 && val) {
			left = atoll(val + 1);
			break;
		}
	}
	fclose(f);
	return left;
}

static void spinner(void)
{
	uint64_t last = now_ns();

	for (;;) {
		uint64_t t = now_ns();

		if (t - last > LOST_PERIOD / 2) {
			/* last is the sample before the stall, so before this resume. */
			__atomic_store_n(&sh->gap_from, last, __ATOMIC_RELAXED);
			__atomic_store_n(&sh->run_start, t, __ATOMIC_RELAXED);
			__atomic_fetch_add(&sh->runs, 1, __ATOMIC_RELEASE);
		}
		__atomic_store_n(&sh->stamp, t, __ATOMIC_RELEASE);
		last = t;
	}
}

/* 0 measured, 1 window miss, -1 setup failure.
 *
 * The deadline of the period just entered is about
 * gap_from + 2*period - runtime. gap_from is the last sample before
 * the stall. It can be a little early, or a little late, by the overrun
 * and any start delay, so that sum is a close estimate and can sit
 * slightly after the real deadline. r + period is later: r is read
 * after the period starts. Switching from that later figure lands past
 * the 0-lag time whenever the resume was slow, and the switch back is
 * then a fresh reservation.
 * After the switch back the clock is read again. A late switch is a
 * miss and the attempt is retried.
 */
static int throttled_once(int attempt)
{
	uint64_t runs, r, gap, s, t, payback, deadline, earliest, latest, back, switched;
	long long left;
	pid_t pid;
	int err, alive, status;
	long exit_ms;

	memset(sh, 0, sizeof(*sh));
	pid = fork_child();
	if (pid < 0) {
		printf("throttled: fork: %s\n", strerror(errno));
		return -1;
	}
	if (pid == 0) {
		if (set_deadline(0, LOST_RUNTIME, LOST_PERIOD))
			_exit(2);
		spinner();
	}

	runs = __atomic_load_n(&sh->runs, __ATOMIC_ACQUIRE);
	t = now_ns();
	while (__atomic_load_n(&sh->runs, __ATOMIC_ACQUIRE) == runs) {
		uint64_t waited = now_ns() - t;

		if (waitpid(pid, &status, WNOHANG) == pid) {
			printf("throttled: child exited before a throttle\n");
			return -1;
		}
		if (waited > 3 * LOST_PERIOD) {
			printf("throttled: no resume within 3 periods policy=%d left=%lld stamp=%llu\n",
			       sched_getscheduler(pid), dl_runtime_left(pid),
			       (unsigned long long)__atomic_load_n(&sh->stamp, __ATOMIC_ACQUIRE));
			reap(pid);
			return -1;
		}
		sleep_ns(NSEC_PER_MSEC);
	}
	r = __atomic_load_n(&sh->run_start, __ATOMIC_RELAXED);
	gap = __atomic_load_n(&sh->gap_from, __ATOMIC_RELAXED);
	do {
		s = __atomic_load_n(&sh->stamp, __ATOMIC_ACQUIRE);
		sleep_ns(2 * NSEC_PER_MSEC);
	} while (__atomic_load_n(&sh->stamp, __ATOMIC_ACQUIRE) != s);

	left = dl_runtime_left(pid);
	err = set_other(pid);
	if (err) {
		printf("throttled: switch to OTHER: %s\n", strerror(-err));
		reap(pid);
		return -1;
	}

	payback = 0;
	if (left < 0)
		payback = (uint64_t)(-left) * (LOST_PERIOD / LOST_RUNTIME);
	/* Close estimate of this period's deadline. See the comment above. */
	deadline = gap + 2 * LOST_PERIOD - LOST_RUNTIME;
	earliest = deadline + NSEC_PER_MSEC;
	latest = (left < 0) ? deadline + payback : 0;
	if (gap == 0 || gap > r || left >= 0 || payback < 3 * NSEC_PER_MSEC ||
	    earliest + NSEC_PER_MSEC >= latest) {
		printf("throttled: attempt %d window miss overrun_ns=%lld payback_ns=%llu\n",
		       attempt, left, (unsigned long long)payback);
		reap(pid);
		return 1;
	}
	/* Early in the window, so the switch itself can still finish inside it. */
	back = earliest + (latest - earliest) / 4;
	if (now_ns() >= latest) {
		printf("throttled: attempt %d window miss already late\n", attempt);
		reap(pid);
		return 1;
	}
	sleep_until(back);
	if (now_ns() >= latest) {
		printf("throttled: attempt %d window miss woke late\n", attempt);
		reap(pid);
		return 1;
	}
	err = set_deadline(pid, LOST_RUNTIME, LOST_PERIOD);
	switched = now_ns();
	if (err) {
		printf("throttled: switch back: %s\n", strerror(-err));
		reap(pid);
		return -1;
	}
	if (switched >= latest) {
		printf("throttled: attempt %d window miss late_ns=%lld\n",
		       attempt, (long long)(switched - latest));
		reap(pid);
		return 1;
	}

	t = now_ns();
	if (kill(pid, SIGKILL) != 0) {
		printf("throttled: kill: %s\n", strerror(errno));
		reap(pid);
		return -1;
	}
	alive = 1;
	exit_ms = 2000;
	for (;;) {
		pid_t w = waitpid(pid, &status, WNOHANG);

		if (w == pid) {
			alive = 0;
			exit_ms = (long)((now_ns() - t) / NSEC_PER_MSEC);
			break;
		}
		if (now_ns() - t >= 2 * NSEC_PER_SEC)
			break;
		sleep_ns(NSEC_PER_MSEC);
	}
	printf("throttled: attempt %d overrun_ns=%lld payback_ns=%llu slack_ns=%lld alive=%d exit_ms=%ld\n",
	       attempt, left, (unsigned long long)payback,
	       (long long)(latest - switched), alive, exit_ms);
	throttled_alive = alive;
	throttled_exit_ms = exit_ms;
	throttled_overrun_ns = left;
	if (alive)
		reap(pid);
	return 0;
}

static int test_throttled(void)
{
	int attempt, rc;

	/* KVM overruns are often under 3 ms, so a run of misses is retried. */
	for (attempt = 1; attempt <= 30; attempt++) {
		rc = throttled_once(attempt);
		if (rc == 0)
			return 0;
		if (rc < 0)
			return -1;
	}
	printf("throttled: no attempt switched back inside the 0-lag window\n");
	return -1;
}

static int read_runtime(long *out)
{
	FILE *f = fopen("/proc/sys/kernel/sched_rt_runtime_us", "r");

	if (!f)
		return -errno;
	if (fscanf(f, "%ld", out) != 1) {
		fclose(f);
		return -EIO;
	}
	fclose(f);
	return 0;
}

static int write_text(const char *path, const char *text)
{
	size_t len = strlen(text);
	int fd = open(path, O_WRONLY);
	ssize_t n;

	if (fd < 0)
		return -errno;
	n = write(fd, text, len);
	close(fd);
	if (n != (ssize_t)len)
		return -EIO;
	return 0;
}

static int test_long_period(void)
{
	int pipefd[2], err, status;
	pid_t holder, asker;
	char went = 0;
	uint64_t t0, dt;

	err = write_text("/proc/sys/kernel/sched_rt_runtime_us", RT_LIMIT);
	if (err) {
		printf("long: sched_rt_runtime_us: %s\n", strerror(-err));
		return -1;
	}
	if (read_runtime(&rt_runtime_us) || rt_runtime_us != 300000) {
		printf("long: runtime reads %ld\n", rt_runtime_us);
		return -1;
	}
	if (pipe(pipefd) != 0) {
		printf("long: pipe: %s\n", strerror(errno));
		return -1;
	}

	holder = fork_child();
	if (holder < 0) {
		printf("long: fork: %s\n", strerror(errno));
		return -1;
	}
	if (holder == 0) {
		close(pipefd[0]);
		err = set_deadline(0, LONG_RUNTIME, LONG_PERIOD);
		if (!err)
			err = set_other(0);
		went = err ? '0' : '1';
		if (write(pipefd[1], &went, 1) != 1)
			_exit(3);
		for (;;)
			pause();
	}
	close(pipefd[1]);

	asker = fork_child();
	if (asker < 0) {
		printf("long: fork asker: %s\n", strerror(errno));
		reap(holder);
		return -1;
	}
	if (asker == 0) {
		for (;;)
			pause();
	}

	if (read(pipefd[0], &went, 1) != 1) {
		printf("long: holder did not report\n");
		reap(holder);
		reap(asker);
		return -1;
	}
	close(pipefd[0]);
	if (went != '1') {
		printf("long: first reservation was refused\n");
		long_first = 1;
		reap(holder);
		reap(asker);
		return -1;
	}
	long_first = 0;

	t0 = now_ns();
	err = set_deadline(asker, LONG_RUNTIME, LONG_PERIOD);
	dt = now_ns() - t0;
	long_second = err ? -err : 0;
	long_delay_us = (long long)(dt / NSEC_PER_USEC);
	printf("long: second=%d delay_us=%lld\n", long_second, long_delay_us);

	if (err == -EBUSY) {
		sleep_ns(8 * NSEC_PER_SEC);
		err = set_deadline(asker, LONG_RUNTIME, LONG_PERIOD);
		long_later = err ? -err : 0;
		printf("long: later=%d\n", long_later);
	}

	set_other(holder);
	set_other(asker);
	reap(holder);
	reap(asker);
	while (waitpid(-1, &status, WNOHANG) > 0)
		;
	return 0;
}

int main(void)
{
	int rc;

	setbuf(stdout, NULL);
	printf("deadline-probe: %ld processors\n", sysconf(_SC_NPROCESSORS_ONLN));
	sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE,
		  MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (sh == MAP_FAILED) {
		printf("FAIL mmap: %s\n", strerror(errno));
		return 1;
	}

	rc = test_throttled();
	if (rc)
		printf("FAIL throttled setup\n");
	if (test_long_period())
		printf("FAIL long period setup\n");

	printf("RESULT throttled_alive=%d\n", throttled_alive);
	printf("RESULT throttled_exit_ms=%ld\n", throttled_exit_ms);
	printf("RESULT throttled_overrun_ns=%lld\n", throttled_overrun_ns);
	printf("RESULT long_first=%d\n", long_first);
	printf("RESULT long_second=%d\n", long_second);
	printf("RESULT long_delay_us=%lld\n", long_delay_us);
	printf("RESULT long_later=%d\n", long_later);
	printf("RESULT rt_runtime_us=%ld\n", rt_runtime_us);
	fflush(stdout);
	if (tcdrain(STDOUT_FILENO) && errno != ENOTTY && errno != EINVAL)
		printf("tcdrain: %s\n", strerror(errno));
	if (rc)
		return 1;
	if (long_first != 0 || long_second < 0)
		return 1;
	return 0;
}
