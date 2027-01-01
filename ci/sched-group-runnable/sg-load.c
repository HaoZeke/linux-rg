// SPDX-License-Identifier: GPL-2.0-only
/*
 * Loads for the guest of ci/sched-group-runnable, and a sampler that says
 * where the busy tasks run.
 *
 *   sg-load delayed ROUNDS SLEEPERS WATCH_CPU CGROUP_PROCS
 *   sg-load unequal SECONDS spread|small|large WATCH_CPU
 *
 * Only public interfaces are read: field 39 and nr_migrations of the busy
 * tasks, and h_nr_queued and h_nr_runnable of the root cfs_rq. The sampler
 * runs on WATCH_CPU, which isolcpus= keeps out of the scheduling domains.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAX_CPUS 32
#define MAX_TASKS 64
#define MAX_SLEEPERS 16
#define SAMPLE_US 20000
#define BURST_US 10000
#define WINDOW_US 250000
#define LOOK_US 5000
#define SLICE_NS 100000000ULL

static pid_t tasks[MAX_TASKS];
static int nr_tasks;

static void stop_all(void)
{
	while (nr_tasks > 0)
		kill(tasks[--nr_tasks], SIGKILL);
	while (wait(NULL) > 0)
		;
}

static void __attribute__((noreturn, format(printf, 1, 2)))
die(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	printf("FAIL  sg-load: ");
	vprintf(fmt, ap);
	printf(": %s\n", strerror(errno));
	va_end(ap);
	stop_all();
	exit(1);
}

static long long now_us(clockid_t clock)
{
	struct timespec ts;

	clock_gettime(clock, &ts);
	return ts.tv_sec * 1000000LL + ts.tv_nsec / 1000;
}

static void pin(pid_t pid, int first, int last)
{
	cpu_set_t set;
	int cpu;

	CPU_ZERO(&set);
	for (cpu = first; cpu <= last; cpu++)
		CPU_SET(cpu, &set);
	if (sched_setaffinity(pid, sizeof(set), &set))
		die("affinity of %d to %d-%d", pid, first, last);
}

/* The layout of the first version of struct sched_attr. */
struct attr {
	uint32_t size, policy;
	uint64_t flags;
	int32_t nice;
	uint32_t priority;
	uint64_t runtime, deadline, period;
};

static void set_slice(int nice)
{
	struct attr attr = {
		.size = sizeof(attr), .nice = nice, .runtime = SLICE_NS,
	};

	if (syscall(SYS_sched_setattr, 0, &attr, 0))
		die("slice at nice %d", nice);
}

static pid_t spawn(int cpu)
{
	pid_t pid;

	if (nr_tasks == MAX_TASKS)
		die("too many tasks");
	fflush(stdout);
	pid = fork();
	if (pid < 0)
		die("fork");
	if (pid) {
		tasks[nr_tasks++] = pid;
		return pid;
	}
	nr_tasks = 0;
	prctl(PR_SET_PDEATHSIG, SIGKILL);
	pin(0, cpu, cpu);
	return 0;
}

static void join(const char *cgroup)
{
	FILE *f = fopen(cgroup, "w");

	if (!f || fprintf(f, "0\n") < 0 || fclose(f))
		die("join %s", cgroup);
}

static pid_t start_busy(int cpu, const char *cgroup)
{
	pid_t pid = spawn(cpu);

	if (pid)
		return pid;
	if (cgroup) {
		join(cgroup);
		set_slice(0);
	}
	for (;;)
		;
}

/* Each byte in its pipe is one burst for the sleeper. */
static void start_sleeper(int cpu, const char *cgroup, int from)
{
	long long until;
	char byte;

	if (spawn(cpu))
		return;
	join(cgroup);
	set_slice(19);
	while (read(from, &byte, 1) == 1) {
		until = now_us(CLOCK_THREAD_CPUTIME_ID) + BURST_US;
		while (now_us(CLOCK_THREAD_CPUTIME_ID) < until)
			;
	}
	exit(1);
}

static int cpu_of(pid_t pid)
{
	char path[64], buf[1024], *p;
	int fd, field;
	ssize_t n;

	snprintf(path, sizeof(path), "/proc/%d/stat", pid);
	fd = open(path, O_RDONLY);
	if (fd < 0)
		die("open %s", path);
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		die("read %s", path);
	buf[n] = '\0';
	p = strrchr(buf, ')');
	/* Field 2 ends at the last ')'. The CPU is field 39. */
	for (field = 2; p && field < 39; field++)
		p = strchr(p + 1, ' ');
	if (!p)
		die("short %s", path);
	return atoi(p + 1);
}

static long migrations(pid_t pid)
{
	char path[64], line[256];
	long value = -1;
	FILE *f;

	snprintf(path, sizeof(path), "/proc/%d/sched", pid);
	f = fopen(path, "r");
	if (!f)
		die("open %s", path);
	while (fgets(line, sizeof(line), f))
		if (strstr(line, "nr_migrations") == line ||
		    strstr(line, "se.nr_migrations") == line)
			value = atol(strchr(line, ':') + 1);
	fclose(f);
	if (value < 0)
		die("no nr_migrations in %s", path);
	return value;
}

/*
 * Fair tasks that CPU 0 keeps queued only for a delayed dequeue, and those
 * that can run. The root cfs_rq is the last one printed for a CPU. Its path
 * is not used, for the kernel leaves it out when two readers meet.
 */
static int delayed(int *runnable)
{
	int cpu = -1, queued = -1, value;
	char line[256];
	FILE *f;

	f = fopen("/sys/kernel/debug/sched/debug", "r");
	if (!f)
		die("open the scheduler debug file");
	while (fgets(line, sizeof(line), f)) {
		if (sscanf(line, "cfs_rq[%d]", &cpu) == 1 || cpu)
			continue;
		if (sscanf(line, " .h_nr_runnable : %d", &value) == 1)
			*runnable = value;
		else if (sscanf(line, " .h_nr_queued : %d", &value) == 1)
			queued = value;
	}
	fclose(f);
	if (queued < 0)
		die("no run queue of CPU 0");
	return queued - *runnable;
}

static void sleep_until(long long us)
{
	struct timespec ts = {
		.tv_sec = us / 1000000,
		.tv_nsec = us % 1000000 * 1000,
	};

	while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR)
		;
}

/*
 * Two groups of two CPUs, 0-1 and 2-3, with a busy task on CPUs 0 and 2. In
 * each round the sleepers run one burst on CPU 0 and block. A nice 19 task
 * gains vruntime about 68 times as fast as a nice 0 task, so after its burst
 * it is not eligible and the kernel delays its dequeue. The 100 ms slice lets
 * a burst pass without a preemption, and so the delay outlasts the window.
 *
 * The busy tasks are free to move only after all sleepers are delayed. Each
 * has a CPU of its own then, and no move can give it more.
 */
static void run_delayed(int rounds, int sleepers, int watch, const char *cgroup)
{
	int go[MAX_SLEEPERS][2], i, round, runnable, n, moved = 0, held = 0;
	long long at, end, start, took = 0;
	int again = 0;
	pid_t busy[2];
	char byte = 0;

	pin(0, watch, watch);
	if (sleepers > MAX_SLEEPERS)
		die("too many sleepers");
	for (i = 0; i < 2; i++)
		busy[i] = start_busy(2 * i, cgroup);
	for (i = 0; i < sleepers; i++) {
		if (pipe(go[i]))
			die("pipe");
		start_sleeper(0, cgroup, go[i][0]);
	}
	sleep(1);
	for (round = 0; round < rounds; round++) {
		/* An idle CPU 0 ends the delays of the last round. */
		pin(busy[0], 1, 1);
		pin(busy[1], 2, 2);
		usleep(500000);
		pin(busy[0], 0, 0);
		usleep(100000);
		for (i = 0; i < sleepers; i++)
			if (write(go[i][1], &byte, 1) != 1)
				die("write to the sleepers");
		end = now_us(CLOCK_MONOTONIC) + 2000000;
		do {
			usleep(LOOK_US);
			n = delayed(&runnable);
		} while ((n != sleepers || runnable != 1) &&
			 now_us(CLOCK_MONOTONIC) < end);
		if (n != sleepers || runnable != 1) {
			if (++again > rounds)
				die("%d of %d sleepers delayed, %d tasks can run",
				    n, sleepers, runnable);
			round--;
			continue;
		}

		start = now_us(CLOCK_MONOTONIC);
		for (i = 0; i < 2; i++)
			pin(busy[i], 0, 3);
		for (at = start; at < start + WINDOW_US; at += LOOK_US) {
			sleep_until(at);
			for (i = 0; i < 2 && cpu_of(busy[i]) == 2 * i; i++)
				;
			if (i < 2)
				break;
		}
		if (at < start + WINDOW_US) {
			moved++;
			took += now_us(CLOCK_MONOTONIC) - start;
		} else {
			held += delayed(&runnable) == sleepers;
		}
	}
	stop_all();
	printf("sched-group: delayed sleepers=%d rounds=%d window_ms=%d moved=%d first_move_ms=%lld still_delayed=%d set_up_again=%d\n",
	       sleepers, rounds, WINDOW_US / 1000, moved,
	       moved ? took / moved / 1000 : 0, held, again);
}

/*
 * CPUs 0-3 are a group of two cores and 4-11 a group of four, two threads
 * each, numbered core by core. Six busy tasks fit one to a core.
 */
static void run_unequal(int seconds, const char *from, int watch)
{
	static const int small[6] = { 0, 1, 2, 3, 0, 2 };
	long long at, end;
	long samples = 0, level = 0, in_small = 0, shared = 0, moved = 0;
	int i, c, last = 0, per_core[6], first;
	pid_t busy[6];

	pin(0, watch, watch);
	for (i = 0; i < 6; i++) {
		if (!strcmp(from, "spread"))
			first = 2 * i;
		else if (!strcmp(from, "small"))
			first = small[i];
		else if (!strcmp(from, "large"))
			first = 4 + i;
		else
			die("start %s", from);
		busy[i] = start_busy(first, NULL);
	}
	sleep(2);
	for (i = 0; i < 6; i++) {
		moved -= migrations(busy[i]);
		pin(busy[i], 0, 11);
	}
	at = now_us(CLOCK_MONOTONIC);
	end = at + seconds * 1000000LL;
	for (; at < end; at += SAMPLE_US) {
		sleep_until(at);
		memset(per_core, 0, sizeof(per_core));
		for (i = 0; i < 6; i++) {
			c = cpu_of(busy[i]);
			if (c > 11)
				die("a busy task runs on CPU %d", c);
			per_core[c / 2]++;
		}
		last = per_core[0] + per_core[1];
		samples++;
		in_small += last;
		level += last == 2;
		for (c = 0; c < 6; c++)
			shared += per_core[c] > 1;
	}
	for (i = 0; i < 6; i++)
		moved += migrations(busy[i]);
	stop_all();
	printf("sched-group: unequal start=%s seconds=%d samples=%ld small_avg=%ld.%02ld small_last=%d level_pct=%ld.%ld shared_cores_avg=%ld.%02ld moves=%ld\n",
	       from, seconds, samples, in_small / samples,
	       in_small * 100 / samples % 100, last, level * 100 / samples,
	       level * 1000 / samples % 10, shared / samples,
	       shared * 100 / samples % 100, moved);
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc == 6 && !strcmp(argv[1], "delayed"))
		run_delayed(atoi(argv[2]), atoi(argv[3]), atoi(argv[4]), argv[5]);
	else if (argc == 5 && !strcmp(argv[1], "unequal"))
		run_unequal(atoi(argv[2]), argv[3], atoi(argv[4]));
	else
		die("usage");
	return 0;
}
