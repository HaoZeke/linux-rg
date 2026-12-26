// SPDX-License-Identifier: GPL-2.0-only
/*
 * How long do the wakeups of an interactive chain wait for a CPU, while capped
 * background tasks run?
 *
 *   wakeup-bench LABEL SECONDS ECPUS
 *
 * Four background threads with uclamp_max=256 compute for 1.4 ms of every
 * 8.3 ms. A chain of four threads runs every 16 ms: each computes for 0.4 ms and
 * wakes the next. The two sit in a cgroup each, as systemd has it for programs
 * of a desktop: the weights of BORE do not reach from one to the other. ECPUS is
 * a mask of the E-cores, in hexadecimal.
 *
 * The numbers come from the sched_wakeup and sched_switch trace events:
 *   queue_wait  from the wakeup of a chain thread until it runs
 *   idle_hit    wakeups of a chain thread on a CPU that ran its idle task
 *   *_ecore     wakeups on an E-core
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define TRACEFS		"/sys/kernel/tracing/"
#define CGROUPS		"/sys/fs/cgroup/"
#define CPUS		8
#define CHAIN		4
#define BACKGROUND	4
#define THREADS		(CHAIN + BACKGROUND)
#define USEC		1000LL
#define MSEC		1000000LL
#define SEC		1000000000LL

#define SCHED_FLAG_KEEP_ALL		0x18
#define SCHED_FLAG_UTIL_CLAMP_MAX	0x40

struct sched_attr_uclamp {
	uint32_t size, policy;
	uint64_t flags;
	int32_t nice;
	uint32_t priority;
	uint64_t runtime, deadline, period;
	uint32_t util_min, util_max;
};

static int doorbell[CHAIN];
static pid_t tids[THREADS];
static pthread_barrier_t ready;
static volatile int stop;

static void die(const char *what)
{
	printf("he: FAIL %s: %s\n", what, strerror(errno));
	exit(1);
}

static long long now(clockid_t clock)
{
	struct timespec ts;

	clock_gettime(clock, &ts);
	return ts.tv_sec * SEC + ts.tv_nsec;
}

static void compute(long long ns)
{
	long long end = now(CLOCK_THREAD_CPUTIME_ID) + ns;

	while (now(CLOCK_THREAD_CPUTIME_ID) < end)
		;
}

static void sleep_until(long long when)
{
	struct timespec ts = { when / SEC, when % SEC };

	while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR)
		;
}

static void write_file(const char *dir, const char *file, const char *text)
{
	char path[128];
	int fd;

	snprintf(path, sizeof(path), "%s%s", dir, file);
	fd = open(path, O_WRONLY | O_TRUNC);
	if (fd < 0 || write(fd, text, strlen(text)) != (ssize_t)strlen(text))
		die(path);
	close(fd);
}

static void enter(int id, const char *name)
{
	char text[32];

	snprintf(text, sizeof(text), "%s/cgroup.threads", name);
	write_file(CGROUPS, text, "0");
	snprintf(text, 16, "%s-%d", name, id);
	pthread_setname_np(pthread_self(), text);
	tids[id] = syscall(SYS_gettid);
	pthread_barrier_wait(&ready);
}

static void *background(void *arg)
{
	struct sched_attr_uclamp attr = {
		.size = sizeof(attr),
		.flags = SCHED_FLAG_KEEP_ALL | SCHED_FLAG_UTIL_CLAMP_MAX,
		.util_max = 256,
	};
	int id = (int)(intptr_t)arg;
	long long next;

	if (syscall(SYS_sched_setattr, 0, &attr, 0))
		die("sched_setattr");
	enter(id, "background");
	next = now(CLOCK_MONOTONIC) + id * 2 * MSEC;
	while (!stop) {
		sleep_until(next);
		compute(1400 * USEC);
		next += 8300 * USEC;
	}
	return NULL;
}

static void *chain(void *arg)
{
	int id = (int)(intptr_t)arg;
	long long next;
	uint64_t one = 1;

	enter(id, "chain");
	next = now(CLOCK_MONOTONIC);
	while (!stop) {
		if (id) {
			if (read(doorbell[id], &one, sizeof(one)) != sizeof(one))
				die("read");
		} else {
			next += 16 * MSEC;
			sleep_until(next);
		}
		compute(400 * USEC);
		one = 1;
		if (id + 1 < CHAIN && write(doorbell[id + 1], &one, sizeof(one)) != sizeof(one))
			die("write");
	}
	/* The rest of the chain has to see the stop as well. */
	if (id + 1 < CHAIN && write(doorbell[id + 1], &one, sizeof(one)) != sizeof(one))
		die("write");
	return NULL;
}

static int thread_of(int pid)
{
	for (int i = 0; i < THREADS; i++) {
		if (tids[i] == pid)
			return i;
	}
	return -1;
}

static int ascending(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;

	return (x > y) - (x < y);
}

static void report(const char *label, unsigned long ecpus)
{
	static char line[1024];
	double woken[THREADS] = { 0 }, *wait = NULL;
	long wakeups[2] = { 0 }, on_ecore[2] = { 0 }, idle_hit = 0, waits = 0;
	int idle[CPUS];
	FILE *trace = fopen(TRACEFS "trace", "r");

	if (!trace)
		die("trace");
	memset(idle, -1, sizeof(idle));
	while (fgets(line, sizeof(line), trace)) {
		char *event = strstr(line, ": sched_"), *field;
		int cpu, thread;
		double ts;

		if (strstr(line, "LOST"))
			die("the trace buffer was too small");
		field = strchr(line, '[');
		if (!event || !field || sscanf(field, "[%d]", &cpu) != 1)
			continue;
		*event = '\0';
		field = strrchr(line, ' ');
		if (!field || sscanf(field, "%lf", &ts) != 1)
			continue;
		event += 2;

		if (!strncmp(event, "sched_switch:", 13)) {
			field = strstr(event, "next_pid=");
			if (!field || cpu >= CPUS)
				continue;
			idle[cpu] = !atoi(field + 9);
			thread = thread_of(atoi(field + 9));
			if (thread < 0 || !woken[thread])
				continue;
			if (thread < CHAIN) {
				wait = realloc(wait, (waits + 1) * sizeof(*wait));
				if (!wait)
					die("realloc");
				wait[waits++] = (ts - woken[thread]) * 1e6;
			}
			woken[thread] = 0;
		} else if (!strncmp(event, "sched_wakeup:", 13)) {
			field = strstr(event, " pid=");
			thread = field ? thread_of(atoi(field + 5)) : -1;
			field = strstr(event, "target_cpu=");
			if (thread < 0 || !field)
				continue;
			cpu = atoi(field + 11);
			if (cpu >= CPUS || idle[cpu] < 0)
				continue;
			woken[thread] = ts;
			wakeups[thread >= CHAIN]++;
			on_ecore[thread >= CHAIN] += ecpus >> cpu & 1;
			if (thread < CHAIN)
				idle_hit += idle[cpu];
		}
	}
	fclose(trace);
	if (!waits || !wakeups[1]) {
		errno = ENODATA;
		die("no wakeups in the trace");
	}
	qsort(wait, waits, sizeof(*wait), ascending);
	printf("he: bench %s wakeups %ld queue_wait_us p50 %.0f p90 %.0f p99 %.0f max %.0f idle_hit_pct %.1f chain_ecore_pct %.1f background_ecore_pct %.1f\n",
	       label, waits, wait[waits / 2], wait[waits * 90 / 100],
	       wait[waits * 99 / 100], wait[waits - 1],
	       100.0 * idle_hit / wakeups[0], 100.0 * on_ecore[0] / wakeups[0],
	       100.0 * on_ecore[1] / wakeups[1]);
}

int main(int argc, char **argv)
{
	pthread_t threads[THREADS];

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc != 4) {
		fprintf(stderr, "usage: wakeup-bench LABEL SECONDS ECPUS\n");
		return 2;
	}
	pthread_barrier_init(&ready, NULL, THREADS + 1);
	for (int i = 0; i < CHAIN; i++) {
		doorbell[i] = eventfd(0, 0);
		if (doorbell[i] < 0)
			die("eventfd");
	}
	for (intptr_t i = 0; i < THREADS; i++) {
		if (pthread_create(&threads[i], NULL, i < CHAIN ? chain : background, (void *)i))
			die("pthread_create");
	}
	pthread_barrier_wait(&ready);

	/* The utilization signals settle first. */
	sleep(1);
	write_file(TRACEFS, "tracing_on", "0");
	write_file(TRACEFS, "trace", "\n");
	write_file(TRACEFS, "trace_clock", "mono");
	write_file(TRACEFS, "buffer_size_kb", "8192");
	write_file(TRACEFS, "events/sched/sched_wakeup/enable", "1");
	write_file(TRACEFS, "events/sched/sched_switch/enable", "1");
	write_file(TRACEFS, "tracing_on", "1");
	sleep(atoi(argv[2]));
	write_file(TRACEFS, "tracing_on", "0");
	stop = 1;
	for (int i = 0; i < THREADS; i++)
		pthread_join(threads[i], NULL);
	report(argv[1], strtoul(argv[3], NULL, 16));
	return 0;
}
