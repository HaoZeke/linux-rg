/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Guest probe for patch 0089 (sched_ext idle tick accounting) and scx_rg_seat
 * (cgroup v2 cpu.weight and cpu.max enforcement).
 *
 * Uses separate child processes placed into cgroup v2 domain cgroups via
 * cgroup.procs, synchronized via MAP_SHARED anonymous memory.
 *
 * Subcommands:
 *   idle-acct <cgroup_dir> <cpu> <periods> <busy_ms> <period_ms>
 *     Runs one worker pinned to <cpu> inside <cgroup_dir> spinning for
 *     <busy_ms> of each <period_ms> while a lightweight housekeeping loop runs
 *     on CPU 0 (generating cross-CPU timer/reschedule activity).
 *     Compares cgroup cpu.stat usage_usec against the worker's own
 *     CLOCK_MONOTONIC busy measurement.
 *
 *   weight-bench <hi_dir> <lo_dir> <procs_per_group> <duration_ms>
 *     Runs competing CPU-bound workers in <hi_dir> and <lo_dir> and reports
 *     each cgroup's cpu.stat usage_usec delta and their hi/lo ratio.
 *
 *   quota-bench <cgroup_dir> <procs> <duration_ms>
 *     Runs <procs> CPU-bound workers in <cgroup_dir> and reports cpu.stat
 *     usage_usec, wall_usec, and effective CPU percent (100 * usage / wall).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static uint64_t mono_ns(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
		perror("clock_gettime");
		exit(1);
	}
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void sleep_ns(uint64_t ns)
{
	struct timespec req;

	req.tv_sec = (time_t)(ns / 1000000000ULL);
	req.tv_nsec = (long)(ns % 1000000000ULL);
	while (nanosleep(&req, &req) == -1 && errno == EINTR)
		;
}

static uint64_t read_usage_usec(const char *cg_dir)
{
	char path[512], buf[4096];
	int fd;
	ssize_t n;
	char *p;

	snprintf(path, sizeof(path), "%s/cpu.stat", cg_dir);
	fd = open(path, O_RDONLY);
	if (fd < 0) {
		perror(path);
		exit(1);
	}
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0) {
		fprintf(stderr, "empty read on %s\n", path);
		exit(1);
	}
	buf[n] = '\0';
	p = strstr(buf, "usage_usec ");
	if (!p) {
		fprintf(stderr, "usage_usec not found in %s\n", path);
		exit(1);
	}
	return strtoull(p + strlen("usage_usec "), NULL, 10);
}

static void move_self_to_cgroup(const char *cg_dir)
{
	char path[512], pid_s[32];
	int fd, len;

	snprintf(path, sizeof(path), "%s/cgroup.procs", cg_dir);
	fd = open(path, O_WRONLY);
	if (fd < 0) {
		perror(path);
		_exit(1);
	}
	len = snprintf(pid_s, sizeof(pid_s), "%d\n", (int)getpid());
	if (write(fd, pid_s, (size_t)len) != len) {
		perror(path);
		close(fd);
		_exit(1);
	}
	close(fd);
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

static volatile uint64_t g_sink;

/*
 * Busy-spin until @target_busy_ns of actual on-CPU time has elapsed.
 * Deltas > 1.5 ms indicate an off-CPU preemption/throttle stretch and are
 * excluded from busy time while letting the worker complete its work.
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
	const char *cg_dir;
	int cpu, periods;
	uint64_t busy_ns, period_ns;
	uint64_t u0, u1, usage_usec, busy_usec, off_usec;
	double ratio;

	if (argc < 7) {
		fprintf(stderr,
			"usage: probe idle-acct <cg_dir> <cpu> <periods> <busy_ms> <period_ms>\n");
		return 2;
	}

	cg_dir = argv[2];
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
	u0 = read_usage_usec(cg_dir);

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
		move_self_to_cgroup(cg_dir);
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

	u1 = read_usage_usec(cg_dir);
	usage_usec = u1 - u0;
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
	atomic_int ready;
	atomic_int go;
	atomic_int stop;
};

static pid_t spawn_hog(const char *cg_dir, struct bench_shared *sh)
{
	pid_t pid = fork();

	if (pid < 0) {
		perror("fork");
		exit(1);
	}
	if (pid == 0) {
		uint64_t acc = 0;

		move_self_to_cgroup(cg_dir);
		atomic_fetch_add(&sh->ready, 1);
		while (!atomic_load(&sh->go))
			sched_yield();

		while (!atomic_load(&sh->stop)) {
			for (int i = 0; i < 4096; i++)
				acc += (uint64_t)i * 6364136223846793005ULL + 1ULL;
		}
		g_sink ^= acc;
		_exit(0);
	}
	return pid;
}

static int cmd_weight_bench(int argc, char **argv)
{
	const char *hi_dir, *lo_dir;
	int nprocs, dur_ms, i;
	struct bench_shared *sh;
	pid_t *pids;
	uint64_t hi0, hi1, lo0, lo1, hi_u, lo_u;
	double ratio;

	if (argc < 6) {
		fprintf(stderr,
			"usage: probe weight-bench <hi_dir> <lo_dir> <procs> <duration_ms>\n");
		return 2;
	}

	hi_dir = argv[2];
	lo_dir = argv[3];
	nprocs = atoi(argv[4]);
	dur_ms = atoi(argv[5]);
	if (nprocs <= 0 || nprocs > 64 || dur_ms <= 0) {
		fprintf(stderr, "invalid parameters\n");
		return 2;
	}

	sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE,
		  MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (sh == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	atomic_init(&sh->ready, 0);
	atomic_init(&sh->go, 0);
	atomic_init(&sh->stop, 0);

	pids = calloc((size_t)(nprocs * 2), sizeof(pid_t));
	for (i = 0; i < nprocs; i++) {
		pids[2 * i] = spawn_hog(hi_dir, sh);
		pids[2 * i + 1] = spawn_hog(lo_dir, sh);
	}

	while (atomic_load(&sh->ready) < nprocs * 2)
		sleep_ns(10000000ULL);
	sleep_ns(50000000ULL);

	hi0 = read_usage_usec(hi_dir);
	lo0 = read_usage_usec(lo_dir);
	atomic_store(&sh->go, 1);

	sleep_ns((uint64_t)dur_ms * 1000000ULL);

	atomic_store(&sh->stop, 1);
	hi1 = read_usage_usec(hi_dir);
	lo1 = read_usage_usec(lo_dir);

	for (i = 0; i < nprocs * 2; i++) {
		int st;

		while (waitpid(pids[i], &st, 0) < 0 && errno == EINTR)
			;
	}

	hi_u = hi1 - hi0;
	lo_u = lo1 - lo0;
	ratio = lo_u ? ((double)hi_u / (double)lo_u) : 0.0;

	printf("weight_bench procs=%d duration_ms=%d hi_usec=%llu lo_usec=%llu ratio=%.2f\n",
	       nprocs, dur_ms,
	       (unsigned long long)hi_u,
	       (unsigned long long)lo_u,
	       ratio);

	free(pids);
	munmap(sh, sizeof(*sh));
	return 0;
}

static int cmd_quota_bench(int argc, char **argv)
{
	const char *cg_dir;
	int nprocs, dur_ms, i;
	struct bench_shared *sh;
	pid_t *pids;
	uint64_t t0, t1, u0, u1, wall_usec, usage_usec;
	double cpu_pct;

	if (argc < 5) {
		fprintf(stderr,
			"usage: probe quota-bench <cg_dir> <procs> <duration_ms>\n");
		return 2;
	}

	cg_dir = argv[2];
	nprocs = atoi(argv[3]);
	dur_ms = atoi(argv[4]);
	if (nprocs <= 0 || nprocs > 64 || dur_ms <= 0) {
		fprintf(stderr, "invalid parameters\n");
		return 2;
	}

	sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE,
		  MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (sh == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	atomic_init(&sh->ready, 0);
	atomic_init(&sh->go, 0);
	atomic_init(&sh->stop, 0);

	pids = calloc((size_t)nprocs, sizeof(pid_t));
	for (i = 0; i < nprocs; i++)
		pids[i] = spawn_hog(cg_dir, sh);

	while (atomic_load(&sh->ready) < nprocs)
		sleep_ns(10000000ULL);
	sleep_ns(50000000ULL);

	t0 = mono_ns();
	u0 = read_usage_usec(cg_dir);
	atomic_store(&sh->go, 1);

	sleep_ns((uint64_t)dur_ms * 1000000ULL);

	atomic_store(&sh->stop, 1);
	u1 = read_usage_usec(cg_dir);
	t1 = mono_ns();

	for (i = 0; i < nprocs; i++) {
		int st;

		while (waitpid(pids[i], &st, 0) < 0 && errno == EINTR)
			;
	}

	wall_usec = (t1 - t0) / 1000ULL;
	usage_usec = u1 - u0;
	cpu_pct = wall_usec ? (100.0 * (double)usage_usec / (double)wall_usec) : 0.0;

	printf("quota_bench procs=%d wall_usec=%llu usage_usec=%llu cpu_pct=%.1f\n",
	       nprocs,
	       (unsigned long long)wall_usec,
	       (unsigned long long)usage_usec,
	       cpu_pct);

	free(pids);
	munmap(sh, sizeof(*sh));
	return 0;
}

static uint64_t proc_cpu_ns(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) != 0) {
		perror("clock_gettime(CPUTIME)");
		_exit(1);
	}
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

struct pinned_shared {
	atomic_int ready;
	atomic_int go;
	atomic_int stop;
	_Atomic uint64_t lo_cpu_ns;
	_Atomic uint64_t lo_max_gap_ns;
	_Atomic uint64_t lo_last_ns;
};

/*
 * B1 regression: 2 high-weight hogs pinned to <hi_cpu> while 1 low-weight hog
 * runs alone on <lo_cpu>. Verifies SCX_OPS_ENQ_LAST + cpumask-aware dispatch
 * never stalls the lone low-weight hog on <lo_cpu>.
 */
static int cmd_pinned_hog(int argc, char **argv)
{
	const char *hi_dir, *lo_dir;
	int hi_cpu, lo_cpu, dur_ms, i;
	struct pinned_shared *sh;
	pid_t pids[3];
	uint64_t t0, t1, wall_ns, lo_cpu_ns, max_gap_ns, last_ns;
	double lo_pct, max_stall_ms, lo_cpu_ms;

	if (argc < 7) {
		fprintf(stderr,
			"usage: probe pinned-hog <hi_dir> <lo_dir> <hi_cpu> <lo_cpu> <duration_ms>\n");
		return 2;
	}

	hi_dir = argv[2];
	lo_dir = argv[3];
	hi_cpu = atoi(argv[4]);
	lo_cpu = atoi(argv[5]);
	dur_ms = atoi(argv[6]);

	sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE,
		  MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (sh == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	memset(sh, 0, sizeof(*sh));

	for (i = 0; i < 3; i++) {
		pids[i] = fork();
		if (pids[i] < 0) {
			perror("fork");
			return 1;
		}
		if (pids[i] == 0) {
			uint64_t acc = 0;

			move_self_to_cgroup(i < 2 ? hi_dir : lo_dir);
			pin_to_cpu(i < 2 ? hi_cpu : lo_cpu);
			atomic_fetch_add(&sh->ready, 1);
			while (!atomic_load(&sh->go))
				sched_yield();

			if (i == 2) {
				uint64_t c0 = proc_cpu_ns();
				uint64_t prev = mono_ns();
				uint64_t maxg = 0;

				while (!atomic_load(&sh->stop)) {
					for (int k = 0; k < 4096; k++)
						acc += (uint64_t)k * 2654435761ULL;
					uint64_t now = mono_ns();
					uint64_t gap = now - prev;

					if (gap > maxg) {
						maxg = gap;
						atomic_store(&sh->lo_max_gap_ns, maxg);
					}
					prev = now;
					atomic_store(&sh->lo_last_ns, now);
					atomic_store(&sh->lo_cpu_ns, proc_cpu_ns() - c0);
				}
			} else {
				while (!atomic_load(&sh->stop)) {
					for (int k = 0; k < 4096; k++)
						acc += (uint64_t)k * 6364136223846793005ULL;
				}
			}
			g_sink ^= acc;
			_exit(0);
		}
	}

	while (atomic_load(&sh->ready) < 3)
		sleep_ns(10000000ULL);
	sleep_ns(50000000ULL);

	t0 = mono_ns();
	atomic_store(&sh->go, 1);
	sleep_ns((uint64_t)dur_ms * 1000000ULL);
	t1 = mono_ns();
	atomic_store(&sh->stop, 1);

	for (i = 0; i < 3; i++) {
		int st;

		while (waitpid(pids[i], &st, 0) < 0 && errno == EINTR)
			;
	}

	wall_ns = t1 - t0;
	lo_cpu_ns = atomic_load(&sh->lo_cpu_ns);
	max_gap_ns = atomic_load(&sh->lo_max_gap_ns);
	last_ns = atomic_load(&sh->lo_last_ns);
	if (last_ns > 0 && t1 > last_ns && t1 - last_ns > max_gap_ns)
		max_gap_ns = t1 - last_ns;
	lo_cpu_ms = (double)lo_cpu_ns / 1e6;
	lo_pct = wall_ns ? (100.0 * (double)lo_cpu_ns / (double)wall_ns) : 0.0;
	max_stall_ms = (double)max_gap_ns / 1e6;

	printf("pinned_hog dur_ms=%d lo_cpu_ms=%.1f lo_pct=%.1f max_stall_ms=%.1f\n",
	       dur_ms, lo_cpu_ms, lo_pct, max_stall_ms);

	munmap(sh, sizeof(*sh));
	return 0;
}

struct many_rec {
	_Atomic uint64_t cpu_ns;
	_Atomic uint64_t max_gap_ns;
	_Atomic uint64_t last_ns;
	_Atomic int ran;
};

struct many_shared {
	atomic_int ready;
	atomic_int go;
	atomic_int stop;
	struct many_rec rec[256];
};

/*
 * B2 regression: spawns 1 CPU-bound hog inside each of <n_cgrps> throttled
 * cgroups (<base_dir>/t_000 .. <base_dir>/t_<n-1>) simultaneously and checks
 * that zero cgroups starve or exceed a 5s stall window.
 */
static int cmd_many_throttled(int argc, char **argv)
{
	const char *base_dir;
	int n_cgrps, dur_ms, i;
	struct many_shared *sh;
	pid_t pids[256];
	uint64_t t0, t1, max_stall_ns = 0, min_cpu_ns = UINT64_MAX, total_cpu_ns = 0;
	int never_ran = 0, stalled_gt_5s = 0;

	if (argc < 5) {
		fprintf(stderr,
			"usage: probe many-throttled <base_dir> <n_cgrps> <duration_ms>\n");
		return 2;
	}

	base_dir = argv[2];
	n_cgrps = atoi(argv[3]);
	dur_ms = atoi(argv[4]);
	if (n_cgrps <= 0 || n_cgrps > 256 || dur_ms <= 0) {
		fprintf(stderr, "invalid parameters\n");
		return 2;
	}

	sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE,
		  MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (sh == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	memset(sh, 0, sizeof(*sh));

	for (i = 0; i < n_cgrps; i++) {
		pids[i] = fork();
		if (pids[i] < 0) {
			perror("fork");
			return 1;
		}
		if (pids[i] == 0) {
			char cg[512];
			uint64_t acc = 0, c0, prev, maxg = 0;

			snprintf(cg, sizeof(cg), "%s/t_%03d", base_dir, i);
			move_self_to_cgroup(cg);
			atomic_fetch_add(&sh->ready, 1);
			while (!atomic_load(&sh->go))
				sched_yield();

			c0 = proc_cpu_ns();
			prev = mono_ns();
			atomic_store(&sh->rec[i].ran, 1);
			atomic_store(&sh->rec[i].last_ns, prev);

			while (!atomic_load(&sh->stop)) {
				for (int k = 0; k < 2048; k++)
					acc += (uint64_t)k * 2654435761ULL;
				uint64_t now = mono_ns();
				uint64_t gap = now - prev;

				if (gap > maxg) {
					maxg = gap;
					atomic_store(&sh->rec[i].max_gap_ns, maxg);
				}
				prev = now;
				atomic_store(&sh->rec[i].last_ns, now);
				atomic_store(&sh->rec[i].cpu_ns, proc_cpu_ns() - c0);
			}
			g_sink ^= acc;
			_exit(0);
		}
	}

	while (atomic_load(&sh->ready) < n_cgrps)
		sleep_ns(10000000ULL);
	sleep_ns(50000000ULL);

	t0 = mono_ns();
	atomic_store(&sh->go, 1);
	sleep_ns((uint64_t)dur_ms * 1000000ULL);
	t1 = mono_ns();
	atomic_store(&sh->stop, 1);

	for (i = 0; i < n_cgrps; i++) {
		int st;

		while (waitpid(pids[i], &st, 0) < 0 && errno == EINTR)
			;
	}

	(void)t0;
	for (i = 0; i < n_cgrps; i++) {
		uint64_t cpu_ns = atomic_load(&sh->rec[i].cpu_ns);
		uint64_t gap = atomic_load(&sh->rec[i].max_gap_ns);
		uint64_t last = atomic_load(&sh->rec[i].last_ns);
		int ran = atomic_load(&sh->rec[i].ran);

		if (!ran) {
			never_ran++;
			gap = (uint64_t)dur_ms * 1000000ULL;
		} else if (t1 > last && t1 - last > gap) {
			gap = t1 - last;
		}
		if (gap > 5000000000ULL)
			stalled_gt_5s++;
		if (gap > max_stall_ns)
			max_stall_ns = gap;
		if (cpu_ns < min_cpu_ns)
			min_cpu_ns = cpu_ns;
		total_cpu_ns += cpu_ns;
	}

	printf("many_throttled n_cgrps=%d dur_ms=%d never_ran=%d stalled_gt_5s=%d max_stall_ms=%.1f min_cpu_ms=%.1f total_cpu_ms=%.1f\n",
	       n_cgrps, dur_ms, never_ran, stalled_gt_5s,
	       (double)max_stall_ns / 1e6,
	       (double)(min_cpu_ns == UINT64_MAX ? 0 : min_cpu_ns) / 1e6,
	       (double)total_cpu_ns / 1e6);

	munmap(sh, sizeof(*sh));
	return 0;
}

struct pinned_head_shared {
	atomic_int ready;
	atomic_int go;
	atomic_int stop;
	_Atomic uint64_t lo_cpu_ns[2];
	_Atomic uint64_t lo_max_gap_ns[2];
	_Atomic uint64_t lo_last_ns[2];
};

/*
 * R1 regression: 2 low-weight hogs share <lo_cpu> while every other online CPU
 * runs 2 pinned high-weight hogs. Verifies that an incompatible head task on
 * DSQ_WEIGHTED does not starve the waiting low-weight sibling on <lo_cpu>.
 */
static int cmd_pinned_head(int argc, char **argv)
{
	const char *hi_dir, *lo_dir;
	int lo_cpu, dur_ms, ncpus, total_procs = 0, idx = 0, c, j;
	struct pinned_head_shared *sh;
	pid_t pids[128];
	uint64_t t0, t1, max_gap_ns = 0, min_cpu_ns = UINT64_MAX;

	if (argc < 6) {
		fprintf(stderr,
			"usage: probe pinned-head <hi_dir> <lo_dir> <lo_cpu> <duration_ms>\n");
		return 2;
	}

	hi_dir = argv[2];
	lo_dir = argv[3];
	lo_cpu = atoi(argv[4]);
	dur_ms = atoi(argv[5]);
	ncpus = (int)sysconf(_SC_NPROCESSORS_ONLN);
	if (ncpus < 2)
		ncpus = 2;
	if (ncpus > 64)
		ncpus = 64;

	sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE,
		  MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (sh == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	memset(sh, 0, sizeof(*sh));

	for (c = 0; c < ncpus; c++) {
		int is_lo = (c == lo_cpu);

		for (j = 0; j < 2; j++) {
			pid_t pid = fork();

			if (pid < 0) {
				perror("fork");
				return 1;
			}
			if (pid == 0) {
				uint64_t acc = 0;

				move_self_to_cgroup(is_lo ? lo_dir : hi_dir);
				pin_to_cpu(c);
				atomic_fetch_add(&sh->ready, 1);
				while (!atomic_load(&sh->go))
					sched_yield();

				if (is_lo) {
					uint64_t c0 = proc_cpu_ns();
					uint64_t prev = mono_ns();
					uint64_t maxg = 0;

					atomic_store(&sh->lo_last_ns[j], prev);
					while (!atomic_load(&sh->stop)) {
						for (int k = 0; k < 4096; k++)
							acc += (uint64_t)k * 2654435761ULL;
						uint64_t now = mono_ns();
						uint64_t gap = now - prev;

						if (gap > maxg) {
							maxg = gap;
							atomic_store(&sh->lo_max_gap_ns[j], maxg);
						}
						prev = now;
						atomic_store(&sh->lo_last_ns[j], now);
						atomic_store(&sh->lo_cpu_ns[j], proc_cpu_ns() - c0);
					}
				} else {
					while (!atomic_load(&sh->stop)) {
						for (int k = 0; k < 4096; k++)
							acc += (uint64_t)k * 6364136223846793005ULL;
					}
				}
				g_sink ^= acc;
				_exit(0);
			}
			pids[idx++] = pid;
			total_procs++;
		}
	}

	while (atomic_load(&sh->ready) < total_procs)
		sleep_ns(10000000ULL);
	sleep_ns(50000000ULL);

	t0 = mono_ns();
	atomic_store(&sh->go, 1);
	sleep_ns((uint64_t)dur_ms * 1000000ULL);
	t1 = mono_ns();
	atomic_store(&sh->stop, 1);

	for (j = 0; j < total_procs; j++) {
		int st;

		while (waitpid(pids[j], &st, 0) < 0 && errno == EINTR)
			;
	}

	(void)t0;
	for (j = 0; j < 2; j++) {
		uint64_t cpu_ns = atomic_load(&sh->lo_cpu_ns[j]);
		uint64_t gap = atomic_load(&sh->lo_max_gap_ns[j]);
		uint64_t last = atomic_load(&sh->lo_last_ns[j]);

		if (!last)
			gap = (uint64_t)dur_ms * 1000000ULL;
		else if (t1 > last && t1 - last > gap)
			gap = t1 - last;
		if (gap > max_gap_ns)
			max_gap_ns = gap;
		if (cpu_ns < min_cpu_ns)
			min_cpu_ns = cpu_ns;
	}

	printf("pinned_head ncpus=%d dur_ms=%d min_lo_cpu_ms=%.1f max_stall_ms=%.1f\n",
	       ncpus, dur_ms,
	       (double)(min_cpu_ns == UINT64_MAX ? 0 : min_cpu_ns) / 1e6,
	       (double)max_gap_ns / 1e6);

	munmap(sh, sizeof(*sh));
	return 0;
}

static int write_cg_file(const char *dir, const char *file, const char *val)
{
	char path[512];
	int fd;
	ssize_t n;

	snprintf(path, sizeof(path), "%s/%s", dir, file);
	fd = open(path, O_WRONLY);
	if (fd < 0)
		return -1;
	n = write(fd, val, strlen(val));
	close(fd);
	return n == (ssize_t)strlen(val) ? 0 : -1;
}

struct churn_shared {
	_Atomic long cgroups;
	_Atomic long mkdir_err;
	_Atomic long stuck_rmdir;
	_Atomic uint64_t unpark_tick;
};

static pid_t spawn_churn_hog(const char *dir, _Atomic uint64_t *tick)
{
	pid_t pid = fork();

	if (pid < 0)
		return -1;
	if (pid == 0) {
		uint64_t acc = 0;

		move_self_to_cgroup(dir);
		for (;;) {
			for (int k = 0; k < 4096; k++)
				acc += (uint64_t)k * 2654435761ULL;
			g_sink ^= acc;
			if (tick)
				atomic_store(tick, mono_ns());
		}
	}
	return pid;
}

/*
 * R2 regression: concurrent cgroup create/limit/toggle/kill/rmdir churn while
 * tasks are throttled, plus active unpark latency check when lifting cpu.max
 * to "max" or a higher finite quota while a hog is parked on throttle_dsq.
 */
static int cmd_cgroup_churn(int argc, char **argv)
{
	const char *base_dir;
	int workers, dur_ms, j, k;
	struct churn_shared *sh;
	pid_t wpids[32];
	uint64_t end_ns;
	double unpark_ms[2] = { 0.0, 0.0 };
	const char *unpark_targets[2] = { "max 100000", "900000 1000000" };
	char udir[512];

	if (argc < 5) {
		fprintf(stderr,
			"usage: probe cgroup-churn <base_dir> <workers> <duration_ms>\n");
		return 2;
	}

	base_dir = argv[2];
	workers = atoi(argv[3]);
	dur_ms = atoi(argv[4]);
	if (workers <= 0 || workers > 32 || dur_ms <= 0) {
		fprintf(stderr, "invalid parameters\n");
		return 2;
	}

	sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE,
		  MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (sh == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	memset(sh, 0, sizeof(*sh));

	end_ns = mono_ns() + (uint64_t)dur_ms * 1000000ULL;
	for (j = 0; j < workers; j++) {
		wpids[j] = fork();
		if (wpids[j] < 0) {
			perror("fork");
			return 1;
		}
		if (wpids[j] == 0) {
			unsigned int seed = (unsigned int)(j + 1);
			char dir[512];
			long iter;

			for (iter = 0; mono_ns() < end_ns; iter++) {
				pid_t a, b;
				int m, q, tries = 0;

				snprintf(dir, sizeof(dir), "%s/c_%d_%ld", base_dir, j, iter);
				if (mkdir(dir, 0755) != 0) {
					atomic_fetch_add(&sh->mkdir_err, 1);
					continue;
				}
				write_cg_file(dir, "cpu.max", "1000 100000");
				a = spawn_churn_hog(dir, NULL);
				b = spawn_churn_hog(dir, NULL);
				m = (int)(rand_r(&seed) % 5);
				for (q = 0; q < m; q++) {
					sleep_ns((uint64_t)(rand_r(&seed) % 6000) * 1000ULL);
					write_cg_file(dir, "cpu.max",
						      (q & 1) ? "1000 50000" : "max 100000");
				}
				sleep_ns((uint64_t)(rand_r(&seed) % 4000) * 1000ULL);
				write_cg_file(dir, "cgroup.kill", "1");
				if (a > 0)
					kill(a, SIGKILL);
				if (b > 0)
					kill(b, SIGKILL);
				if (a > 0) {
					int st;

					while (waitpid(a, &st, 0) < 0 && errno == EINTR)
						;
				}
				if (b > 0) {
					int st;

					while (waitpid(b, &st, 0) < 0 && errno == EINTR)
						;
				}
				while (rmdir(dir) != 0 && tries < 2000) {
					tries++;
					sleep_ns(200000ULL);
				}
				if (tries >= 2000)
					atomic_fetch_add(&sh->stuck_rmdir, 1);
				atomic_fetch_add(&sh->cgroups, 1);
			}
			_exit(0);
		}
	}

	for (j = 0; j < workers; j++) {
		int st;

		while (waitpid(wpids[j], &st, 0) < 0 && errno == EINTR)
			;
	}

	/* Verify active unpark when lifting cpu.max while a hog is parked. */
	snprintf(udir, sizeof(udir), "%s/unpark", base_dir);
	if (mkdir(udir, 0755) == 0) {
		for (k = 0; k < 2; k++) {
			uint64_t max_wake_ns = 0;

			for (j = 0; j < 5; j++) {
				pid_t hp;
				uint64_t t_write, wake_ns;
				int st;

				write_cg_file(udir, "cpu.max", "1000 1000000");
				atomic_store(&sh->unpark_tick, 0);
				hp = spawn_churn_hog(udir, &sh->unpark_tick);
				sleep_ns(150000000ULL);
				t_write = mono_ns();
				write_cg_file(udir, "cpu.max", unpark_targets[k]);
				while (atomic_load(&sh->unpark_tick) < t_write &&
				       mono_ns() - t_write < 5000000000ULL)
					sleep_ns(500000ULL);
				wake_ns = mono_ns() - t_write;
				if (wake_ns > max_wake_ns)
					max_wake_ns = wake_ns;
				if (hp > 0) {
					kill(hp, SIGKILL);
					while (waitpid(hp, &st, 0) < 0 && errno == EINTR)
						;
				}
			}
			unpark_ms[k] = (double)max_wake_ns / 1e6;
		}
		rmdir(udir);
	}

	printf("cgroup_churn cgroups=%ld mkdir_err=%ld stuck_rmdir=%ld unpark_max_ms=%.1f unpark_raise_ms=%.1f\n",
	       atomic_load(&sh->cgroups),
	       atomic_load(&sh->mkdir_err),
	       atomic_load(&sh->stuck_rmdir),
	       unpark_ms[0],
	       unpark_ms[1]);

	munmap(sh, sizeof(*sh));
	return 0;
}

/*
 * R3 regression: one weight-100 hog and one weight-5 hog share <shared_cpu>
 * while every other online CPU runs 2 pinned hogs in <other_dir>. Verifies
 * that cpu.weight (~20:1) is preserved even when the DSQ_WEIGHTED head is
 * pinned to another CPU.
 */
static int cmd_pinned_weight(int argc, char **argv)
{
	const char *hi_dir, *lo_dir, *other_dir;
	int shared_cpu, dur_ms, ncpus, total_procs = 0, idx = 0, c, j;
	struct bench_shared *sh;
	pid_t pids[128];
	uint64_t hi0, hi1, lo0, lo1, d_hi, d_lo;
	double ratio;

	if (argc < 7) {
		fprintf(stderr,
			"usage: probe pinned-weight <hi_dir> <lo_dir> <other_dir> <shared_cpu> <duration_ms>\n");
		return 2;
	}

	hi_dir = argv[2];
	lo_dir = argv[3];
	other_dir = argv[4];
	shared_cpu = atoi(argv[5]);
	dur_ms = atoi(argv[6]);
	ncpus = (int)sysconf(_SC_NPROCESSORS_ONLN);
	if (ncpus < 2)
		ncpus = 2;
	if (ncpus > 64)
		ncpus = 64;

	sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE,
		  MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (sh == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	atomic_init(&sh->ready, 0);
	atomic_init(&sh->go, 0);
	atomic_init(&sh->stop, 0);

	for (c = 0; c < ncpus; c++) {
		for (j = 0; j < 2; j++) {
			const char *dir = (c == shared_cpu) ? (j == 0 ? hi_dir : lo_dir) : other_dir;
			pid_t pid = fork();

			if (pid < 0) {
				perror("fork");
				return 1;
			}
			if (pid == 0) {
				uint64_t acc = 0;

				move_self_to_cgroup(dir);
				pin_to_cpu(c);
				atomic_fetch_add(&sh->ready, 1);
				while (!atomic_load(&sh->go))
					sched_yield();
				while (!atomic_load(&sh->stop)) {
					for (int k = 0; k < 4096; k++)
						acc += (uint64_t)k * 2654435761ULL;
				}
				g_sink ^= acc;
				_exit(0);
			}
			pids[idx++] = pid;
			total_procs++;
		}
	}

	while (atomic_load(&sh->ready) < total_procs)
		sleep_ns(10000000ULL);
	sleep_ns(100000000ULL);

	hi0 = read_usage_usec(hi_dir);
	lo0 = read_usage_usec(lo_dir);
	atomic_store(&sh->go, 1);
	sleep_ns((uint64_t)dur_ms * 1000000ULL);
	hi1 = read_usage_usec(hi_dir);
	lo1 = read_usage_usec(lo_dir);
	atomic_store(&sh->stop, 1);

	for (j = 0; j < total_procs; j++) {
		int st;

		while (waitpid(pids[j], &st, 0) < 0 && errno == EINTR)
			;
	}

	d_hi = hi1 - hi0;
	d_lo = lo1 - lo0;
	ratio = d_lo ? (double)d_hi / (double)d_lo : 999.0;

	printf("pinned_weight ncpus=%d dur_ms=%d hi_usec=%llu lo_usec=%llu ratio=%.2f\n",
	       ncpus, dur_ms,
	       (unsigned long long)d_hi,
	       (unsigned long long)d_lo,
	       ratio);

	munmap(sh, sizeof(*sh));
	return 0;
}

static void pin_to_cpu_range(int first_cpu, int last_cpu)
{
	cpu_set_t set;
	int c;

	CPU_ZERO(&set);
	for (c = first_cpu; c <= last_cpu; c++)
		CPU_SET(c, &set);
	if (sched_setaffinity(0, sizeof(set), &set) != 0)
		perror("sched_setaffinity");
}

struct r4_shared {
	atomic_int go_warm;
	atomic_int go_burst;
	atomic_int stop;
	_Atomic uint64_t last_ns[96];
	_Atomic uint64_t max_gap_ns[96];
	_Atomic uint64_t cpu_ns[96];
};

/*
 * R4a regression (grow5): unpinned 3 weight-100 hogs + 1 weight-5 hog run
 * uncontended for <warm_ms> (e.g. 30 s), then 6 more weight-100 hogs join for
 * <burst_ms> (e.g. 40 s, total 70 s). Verifies the weight-5 hog does not
 * accumulate multi-second cvtime lead that starves it into watchdog ejection.
 */
static int cmd_delayed_burst(int argc, char **argv)
{
	const char *hi_dir, *lo_dir;
	int warm_ms, burst_ms, j;
	struct r4_shared *sh;
	pid_t pids[10];
	uint64_t t_burst, t_end, lo_gap, lo_last, lo_cpu_warm, lo_cpu_end;

	if (argc < 6) {
		fprintf(stderr,
			"usage: probe delayed-burst <hi_dir> <lo_dir> <warm_ms> <burst_ms>\n");
		return 2;
	}

	hi_dir = argv[2];
	lo_dir = argv[3];
	warm_ms = atoi(argv[4]);
	burst_ms = atoi(argv[5]);

	sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE,
		  MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (sh == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	memset(sh, 0, sizeof(*sh));

	/* Slot 0: weight-5 hog; Slots 1..3: initial weight-100 hogs; Slots 4..9: burst hogs. */
	for (j = 0; j < 10; j++) {
		pid_t pid = fork();

		if (pid < 0) {
			perror("fork");
			return 1;
		}
		if (pid == 0) {
			uint64_t acc = 0;

			move_self_to_cgroup(j == 0 ? lo_dir : hi_dir);
			if (j < 4) {
				while (!atomic_load(&sh->go_warm))
					sleep_ns(10000000ULL);
			} else {
				while (!atomic_load(&sh->go_burst))
					sleep_ns(20000000ULL);
			}

			if (j == 0) {
				uint64_t prev = mono_ns();
				uint64_t maxg = 0;

				atomic_store(&sh->last_ns[0], prev);
				while (!atomic_load(&sh->stop)) {
					for (int k = 0; k < 4096; k++)
						acc += (uint64_t)k * 2654435761ULL;
					uint64_t now = mono_ns();
					uint64_t gap = now - prev;

					if (gap > maxg) {
						maxg = gap;
						atomic_store(&sh->max_gap_ns[0], maxg);
					}
					prev = now;
					atomic_store(&sh->last_ns[0], now);
					atomic_store(&sh->cpu_ns[0], proc_cpu_ns());
				}
			} else {
				while (!atomic_load(&sh->stop)) {
					for (int k = 0; k < 4096; k++)
						acc += (uint64_t)k * 6364136223846793005ULL;
				}
			}
			g_sink ^= acc;
			_exit(0);
		}
		pids[j] = pid;
	}

	sleep_ns(100000000ULL);
	atomic_store(&sh->go_warm, 1);
	sleep_ns((uint64_t)warm_ms * 1000000ULL);

	lo_cpu_warm = atomic_load(&sh->cpu_ns[0]);
	t_burst = mono_ns();
	atomic_store(&sh->max_gap_ns[0], 0);
	atomic_store(&sh->go_burst, 1);
	sleep_ns((uint64_t)burst_ms * 1000000ULL);
	t_end = mono_ns();
	lo_cpu_end = atomic_load(&sh->cpu_ns[0]);
	atomic_store(&sh->stop, 1);

	for (j = 0; j < 10; j++) {
		int st;

		while (waitpid(pids[j], &st, 0) < 0 && errno == EINTR)
			;
	}

	lo_gap = atomic_load(&sh->max_gap_ns[0]);
	lo_last = atomic_load(&sh->last_ns[0]);
	if (!lo_last || lo_last < t_burst)
		lo_gap = (uint64_t)burst_ms * 1000000ULL;
	else if (t_end > lo_last && t_end - lo_last > lo_gap)
		lo_gap = t_end - lo_last;

	printf("delayed_burst warm_ms=%d burst_ms=%d lo_burst_cpu_ms=%.1f lo_max_stall_ms=%.1f\n",
	       warm_ms, burst_ms,
	       (double)(lo_cpu_end > lo_cpu_warm ? lo_cpu_end - lo_cpu_warm : 0) / 1e6,
	       (double)lo_gap / 1e6);

	munmap(sh, sizeof(*sh));
	return 0;
}

/*
 * R4b regression (cbs + disjoint->overlap): runs 4 weight-5 hogs on CPUs 0-1
 * while 40 weight-100 hogs spawn and run on CPUs 2-3 for <warm_ms>, then
 * widens 8 of the weight-100 hogs onto all CPUs 0-3 for <overlap_ms>.
 * Verifies zero root-fork starvation during disjoint execution and bounded
 * stall when previously disjoint cgroups overlap.
 */
static int cmd_disjoint_overlap(int argc, char **argv)
{
	const char *a_dir, *b_dir;
	int warm_ms, overlap_ms, ncpus, split, j;
	int n_b = 4, n_a = 40, total = 44;
	struct r4_shared *sh;
	pid_t pids[44];
	uint64_t t0, t_end, max_gap_ns = 0;
	int never_ran = 0;

	if (argc < 6) {
		fprintf(stderr,
			"usage: probe disjoint-overlap <a_dir> <b_dir> <warm_ms> <overlap_ms>\n");
		return 2;
	}

	a_dir = argv[2];
	b_dir = argv[3];
	warm_ms = atoi(argv[4]);
	overlap_ms = atoi(argv[5]);
	ncpus = (int)sysconf(_SC_NPROCESSORS_ONLN);
	if (ncpus < 2)
		ncpus = 2;
	split = ncpus / 2;

	sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE,
		  MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (sh == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	memset(sh, 0, sizeof(*sh));

	t0 = mono_ns();
	/* Start b (weight 5) first on CPUs 0..split-1 so it runs before a forks. */
	for (j = 0; j < n_b; j++) {
		pid_t pid = fork();

		if (pid < 0) {
			perror("fork");
			return 1;
		}
		if (pid == 0) {
			uint64_t acc = 0, prev, maxg = 0;

			move_self_to_cgroup(b_dir);
			pin_to_cpu_range(0, split - 1);
			prev = mono_ns();
			atomic_store(&sh->last_ns[j], prev);
			while (!atomic_load(&sh->stop)) {
				for (int k = 0; k < 4096; k++)
					acc += (uint64_t)k * 2654435761ULL;
				uint64_t now = mono_ns();
				uint64_t gap = now - prev;

				if (gap > maxg) {
					maxg = gap;
					atomic_store(&sh->max_gap_ns[j], maxg);
				}
				prev = now;
				atomic_store(&sh->last_ns[j], now);
			}
			g_sink ^= acc;
			_exit(0);
		}
		pids[j] = pid;
	}

	/* Give b 2 s head start, then fork 40 children in root that move into a. */
	sleep_ns(2000000000ULL);
	for (j = 0; j < n_a; j++) {
		int slot = n_b + j;
		pid_t pid = fork();

		if (pid < 0) {
			perror("fork");
			return 1;
		}
		if (pid == 0) {
			uint64_t acc = 0, prev, maxg = 0;
			int widened = 0;

			move_self_to_cgroup(a_dir);
			pin_to_cpu_range(split, ncpus - 1);
			prev = mono_ns();
			atomic_store(&sh->last_ns[slot], prev);
			while (!atomic_load(&sh->stop)) {
				if (!widened && j < 8 && atomic_load(&sh->go_burst)) {
					pin_to_cpu_range(0, ncpus - 1);
					widened = 1;
				}
				for (int k = 0; k < 4096; k++)
					acc += (uint64_t)k * 6364136223846793005ULL;
				uint64_t now = mono_ns();
				uint64_t gap = now - prev;

				if (gap > maxg) {
					maxg = gap;
					atomic_store(&sh->max_gap_ns[slot], maxg);
				}
				prev = now;
				atomic_store(&sh->last_ns[slot], now);
			}
			g_sink ^= acc;
			_exit(0);
		}
		pids[slot] = pid;
	}

	sleep_ns((uint64_t)warm_ms * 1000000ULL);
	atomic_store(&sh->go_burst, 1);
	sleep_ns((uint64_t)overlap_ms * 1000000ULL);
	t_end = mono_ns();
	atomic_store(&sh->stop, 1);

	for (j = 0; j < total; j++) {
		int st;

		while (waitpid(pids[j], &st, 0) < 0 && errno == EINTR)
			;
	}

	(void)t0;
	for (j = 0; j < total; j++) {
		uint64_t last = atomic_load(&sh->last_ns[j]);
		uint64_t gap = atomic_load(&sh->max_gap_ns[j]);

		if (!last) {
			never_ran++;
			gap = (uint64_t)(warm_ms + overlap_ms) * 1000000ULL;
		} else if (t_end > last && t_end - last > gap) {
			gap = t_end - last;
		}
		if (gap > max_gap_ns)
			max_gap_ns = gap;
	}

	printf("disjoint_overlap n_a=%d n_b=%d never_ran=%d max_stall_ms=%.1f\n",
	       n_a, n_b, never_ran, (double)max_gap_ns / 1e6);

	munmap(sh, sizeof(*sh));
	return 0;
}

/*
 * R5a regression (hvs): 3-cgroup pinned contention.
 * Heavy cgroup (weight 300) runs 1 hog on CPU 0 while hi (weight 100) and lo
 * (weight 20) each run 1 hog on CPU 1. Checks hi:lo ratio stays near 5:1
 * rather than collapsing toward 1.2:1 at the lead cap.
 */
static int cmd_three_cgroup_pinned(int argc, char **argv)
{
	const char *heavy_dir, *hi_dir, *lo_dir;
	int dur_ms, j;
	struct bench_shared *sh;
	pid_t pids[3];
	uint64_t hi0, lo0, hi1, lo1, d_hi, d_lo;
	double ratio;

	if (argc < 6) {
		fprintf(stderr,
			"usage: probe three-cgroup-pinned <heavy_dir> <hi_dir> <lo_dir> <dur_ms>\n");
		return 2;
	}
	heavy_dir = argv[2];
	hi_dir = argv[3];
	lo_dir = argv[4];
	dur_ms = atoi(argv[5]);

	sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE,
		  MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (sh == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	memset(sh, 0, sizeof(*sh));

	for (j = 0; j < 3; j++) {
		pid_t pid = fork();

		if (pid < 0) {
			perror("fork");
			return 1;
		}
		if (pid == 0) {
			uint64_t acc = 0;
			const char *dir = j == 0 ? heavy_dir :
					  (j == 1 ? hi_dir : lo_dir);

			move_self_to_cgroup(dir);
			pin_to_cpu(j == 0 ? 0 : 1);
			while (!atomic_load(&sh->go))
				;
			while (!atomic_load(&sh->stop)) {
				for (int k = 0; k < 4096; k++)
					acc += (uint64_t)k * 2654435761ULL;
			}
			g_sink ^= acc;
			_exit(0);
		}
		pids[j] = pid;
	}

	sleep_ns(150000000ULL);
	atomic_store(&sh->go, 1);
	sleep_ns(500000000ULL);

	hi0 = read_usage_usec(hi_dir);
	lo0 = read_usage_usec(lo_dir);
	sleep_ns((uint64_t)dur_ms * 1000000ULL);
	hi1 = read_usage_usec(hi_dir);
	lo1 = read_usage_usec(lo_dir);
	atomic_store(&sh->stop, 1);

	for (j = 0; j < 3; j++) {
		int st;

		while (waitpid(pids[j], &st, 0) < 0 && errno == EINTR)
			;
	}

	d_hi = hi1 > hi0 ? hi1 - hi0 : 0;
	d_lo = lo1 > lo0 ? lo1 - lo0 : 1;
	ratio = (double)d_hi / (double)d_lo;

	printf("three_cgroup_pinned dur_ms=%d hi_usec=%llu lo_usec=%llu ratio=%.2f\n",
	       dur_ms,
	       (unsigned long long)d_hi,
	       (unsigned long long)d_lo,
	       ratio);

	munmap(sh, sizeof(*sh));
	return 0;
}

/*
 * R5a regression (hvu): unpinned 3-cgroup contention.
 * Heavy cgroup (weight 1000) runs 3 unpinned hogs while hi (weight 100) and lo
 * (weight 50) each run 1 unpinned hog on 4 CPUs. Checks hi:lo ratio stays near
 * 2:1 rather than collapsing toward 1.1:1.
 */
static int cmd_three_cgroup_unpinned(int argc, char **argv)
{
	const char *heavy_dir, *hi_dir, *lo_dir;
	int dur_ms, j;
	struct bench_shared *sh;
	pid_t pids[5];
	uint64_t hi0, lo0, hi1, lo1, d_hi, d_lo;
	double ratio;

	if (argc < 6) {
		fprintf(stderr,
			"usage: probe three-cgroup-unpinned <heavy_dir> <hi_dir> <lo_dir> <dur_ms>\n");
		return 2;
	}
	heavy_dir = argv[2];
	hi_dir = argv[3];
	lo_dir = argv[4];
	dur_ms = atoi(argv[5]);

	sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE,
		  MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (sh == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	memset(sh, 0, sizeof(*sh));

	for (j = 0; j < 5; j++) {
		pid_t pid = fork();

		if (pid < 0) {
			perror("fork");
			return 1;
		}
		if (pid == 0) {
			uint64_t acc = 0;
			const char *dir = j < 3 ? heavy_dir :
					  (j == 3 ? hi_dir : lo_dir);

			move_self_to_cgroup(dir);
			while (!atomic_load(&sh->go))
				;
			while (!atomic_load(&sh->stop)) {
				for (int k = 0; k < 4096; k++)
					acc += (uint64_t)k * 6364136223846793005ULL;
			}
			g_sink ^= acc;
			_exit(0);
		}
		pids[j] = pid;
	}

	sleep_ns(150000000ULL);
	atomic_store(&sh->go, 1);
	sleep_ns(500000000ULL);

	hi0 = read_usage_usec(hi_dir);
	lo0 = read_usage_usec(lo_dir);
	sleep_ns((uint64_t)dur_ms * 1000000ULL);
	hi1 = read_usage_usec(hi_dir);
	lo1 = read_usage_usec(lo_dir);
	atomic_store(&sh->stop, 1);

	for (j = 0; j < 5; j++) {
		int st;

		while (waitpid(pids[j], &st, 0) < 0 && errno == EINTR)
			;
	}

	d_hi = hi1 > hi0 ? hi1 - hi0 : 0;
	d_lo = lo1 > lo0 ? lo1 - lo0 : 1;
	ratio = (double)d_hi / (double)d_lo;

	printf("three_cgroup_unpinned dur_ms=%d hi_usec=%llu lo_usec=%llu ratio=%.2f\n",
	       dur_ms,
	       (unsigned long long)d_hi,
	       (unsigned long long)d_lo,
	       ratio);

	munmap(sh, sizeof(*sh));
	return 0;
}

/*
 * R5b regression: weight-100 cgroup (4 hogs) vs weight-5 cgroup with many
 * busy tasks (e.g. 150 hogs), unpinned. Verifies tail rescue does not reset
 * cvtime for an actively running low-weight cgroup, keeping ratio near 19-20:1
 * with zero watchdog ejections.
 */
static int cmd_many_lo_tasks(int argc, char **argv)
{
	const char *hi_dir, *lo_dir;
	int n_lo, dur_ms, j, total;
	struct bench_shared *sh;
	pid_t pids[260];
	uint64_t hi0, lo0, hi1, lo1, d_hi, d_lo;
	double ratio;

	if (argc < 6) {
		fprintf(stderr,
			"usage: probe many-lo-tasks <hi_dir> <lo_dir> <n_lo> <dur_ms>\n");
		return 2;
	}
	hi_dir = argv[2];
	lo_dir = argv[3];
	n_lo = atoi(argv[4]);
	dur_ms = atoi(argv[5]);
	if (n_lo < 1 || n_lo > 250) {
		fprintf(stderr, "n_lo out of range: %d\n", n_lo);
		return 2;
	}
	total = 4 + n_lo;

	sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE,
		  MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (sh == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	memset(sh, 0, sizeof(*sh));

	for (j = 0; j < total; j++) {
		pid_t pid = fork();

		if (pid < 0) {
			perror("fork");
			return 1;
		}
		if (pid == 0) {
			uint64_t acc = 0;

			move_self_to_cgroup(j < 4 ? hi_dir : lo_dir);
			while (!atomic_load(&sh->go))
				sleep_ns(10000000ULL);
			while (!atomic_load(&sh->stop)) {
				for (int k = 0; k < 4096; k++)
					acc += (uint64_t)k * 2654435761ULL;
			}
			g_sink ^= acc;
			_exit(0);
		}
		pids[j] = pid;
	}

	sleep_ns(500000000ULL);
	atomic_store(&sh->go, 1);
	sleep_ns(1000000000ULL);

	hi0 = read_usage_usec(hi_dir);
	lo0 = read_usage_usec(lo_dir);
	sleep_ns((uint64_t)dur_ms * 1000000ULL);
	hi1 = read_usage_usec(hi_dir);
	lo1 = read_usage_usec(lo_dir);
	atomic_store(&sh->stop, 1);

	for (j = 0; j < total; j++) {
		int st;

		while (waitpid(pids[j], &st, 0) < 0 && errno == EINTR)
			;
	}

	d_hi = hi1 > hi0 ? hi1 - hi0 : 0;
	d_lo = lo1 > lo0 ? lo1 - lo0 : 1;
	ratio = (double)d_hi / (double)d_lo;

	printf("many_lo_tasks n_lo=%d dur_ms=%d hi_usec=%llu lo_usec=%llu ratio=%.2f\n",
	       n_lo, dur_ms,
	       (unsigned long long)d_hi,
	       (unsigned long long)d_lo,
	       ratio);

	munmap(sh, sizeof(*sh));
	return 0;
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr,
			"usage: probe <idle-acct|weight-bench|quota-bench|pinned-hog|many-throttled|pinned-head|cgroup-churn|pinned-weight|delayed-burst|disjoint-overlap|three-cgroup-pinned|three-cgroup-unpinned|many-lo-tasks> ...\n");
		return 2;
	}
	if (strcmp(argv[1], "idle-acct") == 0)
		return cmd_idle_acct(argc, argv);
	if (strcmp(argv[1], "weight-bench") == 0)
		return cmd_weight_bench(argc, argv);
	if (strcmp(argv[1], "quota-bench") == 0)
		return cmd_quota_bench(argc, argv);
	if (strcmp(argv[1], "pinned-hog") == 0)
		return cmd_pinned_hog(argc, argv);
	if (strcmp(argv[1], "many-throttled") == 0)
		return cmd_many_throttled(argc, argv);
	if (strcmp(argv[1], "pinned-head") == 0)
		return cmd_pinned_head(argc, argv);
	if (strcmp(argv[1], "cgroup-churn") == 0)
		return cmd_cgroup_churn(argc, argv);
	if (strcmp(argv[1], "pinned-weight") == 0)
		return cmd_pinned_weight(argc, argv);
	if (strcmp(argv[1], "delayed-burst") == 0)
		return cmd_delayed_burst(argc, argv);
	if (strcmp(argv[1], "disjoint-overlap") == 0)
		return cmd_disjoint_overlap(argc, argv);
	if (strcmp(argv[1], "three-cgroup-pinned") == 0)
		return cmd_three_cgroup_pinned(argc, argv);
	if (strcmp(argv[1], "three-cgroup-unpinned") == 0)
		return cmd_three_cgroup_unpinned(argc, argv);
	if (strcmp(argv[1], "many-lo-tasks") == 0)
		return cmd_many_lo_tasks(argc, argv);
	fprintf(stderr, "unknown subcommand: %s\n", argv[1]);
	return 2;
}
