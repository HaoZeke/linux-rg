// SPDX-License-Identifier: GPL-2.0
/*
 * Guest workload probe for patch 0089 (sched_ext idle tick accounting).
 *
 * Subcommands:
 *   idle-acct <cgdir> <cpu> <periods> <busy_ms> <period_ms>
 *     Pins a worker to <cpu> inside a cpu.max-throttled cgroup while a
 *     housekeeper on CPU 0 keeps timekeeping active. Measures actual on-CPU
 *     spin time with CLOCK_MONOTONIC (excluding off-CPU throttle gaps > 1.5 ms)
 *     and compares cgroup cpu.stat usage_usec against real busy time.
 *   quota-bench <cgdir> <nprocs> <duration_ms>
 *     Runs busy workers inside a cpu.max-throttled cgroup and reports
 *     cpu.stat usage_usec / wall_usec percentage.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static volatile uint64_t g_sink;

static uint64_t mono_ns(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
		perror("clock_gettime(CLOCK_MONOTONIC)");
		exit(1);
	}
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void sleep_ns(uint64_t ns)
{
	struct timespec req, rem;

	req.tv_sec = (time_t)(ns / 1000000000ULL);
	req.tv_nsec = (long)(ns % 1000000000ULL);
	while (nanosleep(&req, &rem) != 0 && errno == EINTR)
		req = rem;
}

static void pin_to_cpu(int cpu)
{
	cpu_set_t set;

	CPU_ZERO(&set);
	CPU_SET(cpu, &set);
	if (sched_setaffinity(0, sizeof(set), &set) != 0) {
		perror("sched_setaffinity");
		_exit(1);
	}
}

static uint64_t read_usage_usec(const char *cgdir)
{
	char path[256];
	FILE *f;
	char key[64];
	unsigned long long val;

	snprintf(path, sizeof(path), "%s/cpu.stat", cgdir);
	f = fopen(path, "r");
	if (!f) {
		perror(path);
		exit(1);
	}
	while (fscanf(f, "%63s %llu", key, &val) == 2) {
		if (strcmp(key, "usage_usec") == 0) {
			fclose(f);
			return (uint64_t)val;
		}
	}
	fclose(f);
	fprintf(stderr, "usage_usec not found in %s\n", path);
	exit(1);
}

static void move_self_to_cgroup(const char *cgdir)
{
	char path[256];
	char buf[32];
	int fd, len;

	snprintf(path, sizeof(path), "%s/cgroup.procs", cgdir);
	fd = open(path, O_WRONLY);
	if (fd < 0) {
		perror(path);
		exit(1);
	}
	len = snprintf(buf, sizeof(buf), "%d\n", getpid());
	if (write(fd, buf, (size_t)len) != len) {
		perror("write cgroup.procs");
		close(fd);
		exit(1);
	}
	close(fd);
}

/*
 * Busy-spin until @target_busy_ns of genuine on-CPU time has elapsed.
 * Monotonic deltas > 1.5 ms indicate an off-CPU throttle/preemption gap and
 * are accumulated into @off_cpu_ns_out instead of busy time.
 */
static uint64_t spin_busy_ns(uint64_t target_busy_ns, uint64_t *off_cpu_ns_out)
{
	uint64_t busy = 0, off_cpu = 0;
	uint64_t prev = mono_ns();
	uint64_t acc = 0;

	while (busy < target_busy_ns) {
		for (int i = 0; i < 400; i++)
			acc += (uint64_t)i * 2654435761ULL;
		uint64_t now = mono_ns();
		uint64_t d = now - prev;

		prev = now;
		if (d <= 1500000ULL)
			busy += d;
		else
			off_cpu += d;
	}
	g_sink ^= acc;
	if (off_cpu_ns_out)
		*off_cpu_ns_out += off_cpu;
	return busy;
}

struct housekeep_args {
	atomic_int stop;
};

static void *housekeep_fn(void *arg)
{
	struct housekeep_args *hk = arg;

	pin_to_cpu(0);
	while (!atomic_load(&hk->stop)) {
		for (int i = 0; i < 2000; i++)
			g_sink += (uint64_t)i;
		sleep_ns(1000000ULL);
	}
	return NULL;
}

struct idle_shared {
	uint64_t measured_busy_ns;
	uint64_t measured_off_cpu_ns;
};

static int cmd_idle_acct(int argc, char **argv)
{
	struct housekeep_args hk = { .stop = 0 };
	struct idle_shared *sh;
	pthread_t hk_tid;
	pid_t child;
	int status = 0;
	const char *cgdir;
	int cpu, periods;
	uint64_t busy_ns, period_ns;
	uint64_t u0, u1, usage_usec, busy_usec, off_usec;
	double ratio;

	if (argc < 7) {
		fprintf(stderr,
			"usage: probe idle-acct <cgdir> <cpu> <periods> <busy_ms> <period_ms>\n");
		return 2;
	}

	cgdir = argv[2];
	cpu = atoi(argv[3]);
	periods = atoi(argv[4]);
	busy_ns = (uint64_t)atoll(argv[5]) * 1000000ULL;
	period_ns = (uint64_t)atoll(argv[6]) * 1000000ULL;

	sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE,
		  MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (sh == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	memset(sh, 0, sizeof(*sh));

	pin_to_cpu(0);
	u0 = read_usage_usec(cgdir);

	if (pthread_create(&hk_tid, NULL, housekeep_fn, &hk) != 0) {
		perror("pthread_create housekeep");
		return 1;
	}

	child = fork();
	if (child < 0) {
		perror("fork");
		return 1;
	}
	if (child == 0) {
		uint64_t total_busy = 0, total_off = 0;

		pin_to_cpu(cpu);
		move_self_to_cgroup(cgdir);
		sleep_ns(20000000ULL);

		for (int p = 0; p < periods; p++) {
			uint64_t pstart = mono_ns();
			uint64_t b = spin_busy_ns(busy_ns, &total_off);
			uint64_t pend = mono_ns();

			total_busy += b;
			if (pend - pstart < period_ns)
				sleep_ns(period_ns - (pend - pstart));
		}

		sh->measured_busy_ns = total_busy;
		sh->measured_off_cpu_ns = total_off;
		_exit(0);
	}

	while (waitpid(child, &status, 0) < 0 && errno == EINTR)
		;
	atomic_store(&hk.stop, 1);
	pthread_join(hk_tid, NULL);

	u1 = read_usage_usec(cgdir);
	usage_usec = u1 > u0 ? u1 - u0 : 0;
	busy_usec = sh->measured_busy_ns / 1000ULL;
	off_usec = sh->measured_off_cpu_ns / 1000ULL;
	ratio = busy_usec ? ((double)usage_usec / (double)busy_usec) : 0.0;

	printf("idle_acct periods=%d usage_usec=%llu busy_usec=%llu off_cpu_usec=%llu ratio=%.3f\n",
	       periods,
	       (unsigned long long)usage_usec,
	       (unsigned long long)busy_usec,
	       (unsigned long long)off_usec,
	       ratio);

	munmap(sh, sizeof(*sh));
	return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : 1;
}

struct bench_shared {
	atomic_int go;
	atomic_int stop;
};

static int cmd_quota_bench(int argc, char **argv)
{
	const char *cgdir;
	int nprocs, dur_ms, i;
	struct bench_shared *sh;
	pid_t pids[64];
	uint64_t u0, u1, t0, t1, d_u, d_t;
	double pct;

	if (argc < 5) {
		fprintf(stderr,
			"usage: probe quota-bench <cgdir> <nprocs> <duration_ms>\n");
		return 2;
	}

	cgdir = argv[2];
	nprocs = atoi(argv[3]);
	dur_ms = atoi(argv[4]);
	if (nprocs < 1 || nprocs > 64) {
		fprintf(stderr, "nprocs must be in [1, 64]\n");
		return 2;
	}

	sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE,
		  MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (sh == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	atomic_init(&sh->go, 0);
	atomic_init(&sh->stop, 0);

	for (i = 0; i < nprocs; i++) {
		pid_t pid = fork();

		if (pid < 0) {
			perror("fork");
			return 1;
		}
		if (pid == 0) {
			uint64_t acc = 0;

			move_self_to_cgroup(cgdir);
			while (!atomic_load_explicit(&sh->go,
						     memory_order_acquire))
				sleep_ns(1000000ULL);
			while (!atomic_load_explicit(&sh->stop,
						     memory_order_relaxed)) {
				for (int k = 0; k < 4096; k++)
					acc += (uint64_t)k * 2654435761ULL;
			}
			g_sink ^= acc;
			_exit(0);
		}
		pids[i] = pid;
	}

	sleep_ns(50000000ULL);
	u0 = read_usage_usec(cgdir);
	t0 = mono_ns();
	atomic_store_explicit(&sh->go, 1, memory_order_release);

	sleep_ns((uint64_t)dur_ms * 1000000ULL);
	atomic_store_explicit(&sh->stop, 1, memory_order_release);

	for (i = 0; i < nprocs; i++) {
		int status;

		while (waitpid(pids[i], &status, 0) < 0 && errno == EINTR)
			;
	}

	t1 = mono_ns();
	u1 = read_usage_usec(cgdir);
	d_u = u1 > u0 ? u1 - u0 : 0;
	d_t = (t1 - t0) / 1000ULL;
	pct = d_t > 0 ? (100.0 * (double)d_u / (double)d_t) : 0.0;

	printf("quota_bench procs=%d wall_usec=%llu usage_usec=%llu cpu_pct=%.1f\n",
	       nprocs,
	       (unsigned long long)d_t,
	       (unsigned long long)d_u,
	       pct);

	munmap(sh, sizeof(*sh));
	return 0;
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: probe <idle-acct|quota-bench> ...\n");
		return 2;
	}
	if (strcmp(argv[1], "idle-acct") == 0)
		return cmd_idle_acct(argc, argv);
	if (strcmp(argv[1], "quota-bench") == 0)
		return cmd_quota_bench(argc, argv);
	fprintf(stderr, "unknown subcommand: %s\n", argv[1]);
	return 2;
}
