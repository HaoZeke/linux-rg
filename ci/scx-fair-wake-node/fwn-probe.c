// SPDX-License-Identifier: GPL-2.0
/*
 * Loads the scheduler of fwn_probe.bpf.c and measures one of three things.
 *
 *   fwn-probe pelt CPU ROUNDS   fair load that is left on CPU after the switch,
 *                               and how far the PELT clock falls behind
 *   fwn-probe wake CPU COUNT    CPU-selected flag of wakeups that CPU 0 sends
 *   fwn-probe idle CPU COUNT    nodes that a search for the idle CPU looks at
 *   fwn-probe churn ROUNDS      load and unload under a load of wakeups
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include <scx/common.h>
#include "fwn_probe.h"
#include "fwn_probe.skel.h"

#define CHURN_PAIRS	8
#define SLEEPERS	400
#define HOG_STEP	10
/* SCX_EXIT_UNREG: user space unloaded it */
#define EXIT_UNREG	64
#define NSEC		1000000000LL
#define MSEC		1000000LL

static struct fwn_probe *skel;

static void die(const char *what)
{
	printf("FAIL: %s: %s\n", what, strerror(errno));
	exit(1);
}

static long long now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * NSEC + ts.tv_nsec;
}

static void nap(long long ns)
{
	struct timespec ts = { ns / NSEC, ns % NSEC };

	while (nanosleep(&ts, &ts) && errno == EINTR)
		;
}

static void pin(int cpu)
{
	cpu_set_t set;

	CPU_ZERO(&set);
	CPU_SET(cpu, &set);
	if (sched_setaffinity(0, sizeof(set), &set))
		die("sched_setaffinity");
}

static pid_t child(void)
{
	pid_t pid = fork();

	if (pid < 0)
		die("fork");
	if (!pid)
		prctl(PR_SET_PDEATHSIG, SIGKILL);
	return pid;
}

static void run(struct bpf_program *prog)
{
	LIBBPF_OPTS(bpf_test_run_opts, opts);

	if (bpf_prog_test_run_opts(bpf_program__fd(prog), &opts) || opts.retval)
		die(bpf_program__name(prog));
}

static struct bpf_link *attach(void)
{
	struct bpf_link *link = bpf_map__attach_struct_ops(skel->maps.fwn_ops);

	if (!link)
		die("attach the scheduler");
	return link;
}

static void detach(struct bpf_link *link)
{
	bpf_link__destroy(link);
	if (skel->data->uei.kind != EXIT_UNREG) {
		printf("FAIL: the kernel removed the scheduler: %s %s\n",
		       skel->data->uei.reason, skel->data->uei.msg);
		exit(1);
	}
	skel->data->uei.kind = 0;
}

/* init makes a cgroup for each CPU that cmd_pelt() uses. */
static void join_group(int cpu)
{
	char path[64];
	int fd;

	snprintf(path, sizeof(path), "/sys/fs/cgroup/cpu%d/cgroup.procs", cpu);
	fd = open(path, O_WRONLY);
	if (fd < 0 || write(fd, "0", 1) != 1)
		die(path);
	close(fd);
}

/* 40 ms of work in each 100 ms, with real-time priority. */
static void real_time_load(int cpu, int seconds)
{
	struct sched_param param = { .sched_priority = 10 };
	struct rq_snap first, last;
	long long begin, next;
	double wall, pelt;
	int status;
	pid_t pid;

	/* only now, because it also makes the load of the hog decay at its exit */
	if (system("insmod /freqscale.ko"))
		die("insmod");
	pid = child();
	if (pid) {
		waitpid(pid, &status, 0);
		if (status)
			die("real-time load");
		if (system("rmmod freqscale"))
			die("rmmod");
		return;
	}
	join_group(cpu);
	pin(cpu);
	if (sched_setscheduler(0, SCHED_FIFO, &param))
		die("SCHED_FIFO");
	nap(100 * MSEC);
	skel->bss->snap_cpu = cpu;
	run(skel->progs.take_snap);
	memcpy(&first, &skel->bss->snap, sizeof(first));
	begin = next = now();
	while (next < begin + seconds * NSEC) {
		while (now() < next + 40 * MSEC)
			;
		next += 100 * MSEC;
		if (next > now())
			nap(next - now());
	}
	run(skel->progs.take_snap);
	memcpy(&last, &skel->bss->snap, sizeof(last));
	wall = (last.clock_task - first.clock_task) / 1e6;
	pelt = ((last.clock_pelt - last.lost_idle_time) -
		(first.clock_pelt - first.lost_idle_time)) / 1e6;
	printf("  pelt clock: %.1f ms while the task clock ran %.1f ms, lost %.1f ms (%.1f%%), fair util_avg still %llu\n",
	       pelt, wall, (last.lost_idle_time - first.lost_idle_time) / 1e6,
	       100.0 * (last.lost_idle_time - first.lost_idle_time) / 1e6 / wall,
	       (unsigned long long)last.cfs_util_avg);
	fflush(stdout);
	_exit(0);
}

/*
 * It is alone in its cgroup, because the switch of another task of the same
 * runqueue would also remove its load. It shares the memory of the parent, so
 * it has little to tear down and is gone at once.
 */
static int hog(void *cpu)
{
	join_group(*(int *)cpu);
	pin(*(int *)cpu);
	while (!*(volatile bool *)&skel->bss->hog_die)
		;
	syscall(SYS_exit, 0);
	return 0;
}

static unsigned long long fair_util(int cpu)
{
	skel->bss->snap_cpu = cpu;
	run(skel->progs.take_snap);
	return skel->bss->snap.cfs_util_avg;
}

/*
 * A task of a cgroup keeps CPU busy and exits while the kernel switches the
 * tasks to sched_ext. The hog has to be gone just before its turn. The trigger
 * goes there by the timing of the hog alone, not by the load.
 */
static void cmd_pelt(int cpu, int rounds)
{
	int i, round, valid = 0, stale = 0, timed[2] = { 0, 0 };
	struct bpf_link *exit_link, *link;
	unsigned long long busy, after;
	long long total, at, step = HOG_STEP;
	static char stack[65536] __attribute__((aligned(16)));
	bool left;
	pid_t pid;

	exit_link = bpf_program__attach(skel->progs.hog_exit);
	if (!exit_link)
		die("attach hog_exit");
	/* They are switched before the hog, like the threads of a desktop. */
	for (i = 0; i < SLEEPERS; i++)
		if (!child())
			for (;;)
				pause();

	skel->bss->hog_at = ~0ULL;
	skel->bss->armed = true;
	detach(attach());
	skel->bss->armed = false;
	total = skel->bss->visits;
	at = total - 12 * HOG_STEP;

	for (round = 1; round <= rounds; round++) {
		skel->bss->hog_die = false;
		skel->bss->hog_switched = false;
		skel->bss->hog_exit_ns = 0;
		skel->bss->visits = 0;
		skel->bss->hog_at = at;
		pid = clone(hog, stack + sizeof(stack),
			    CLONE_VM | CLONE_FS | CLONE_FILES | SIGCHLD, &cpu);
		if (pid < 0)
			die("clone");
		skel->bss->hog_pid = pid;
		nap(1500 * MSEC);
		busy = fair_util(cpu);
		skel->bss->armed = true;
		link = attach();
		skel->bss->armed = false;
		after = fair_util(cpu);
		skel->bss->hog_die = true;
		if (skel->bss->hog_switched) {
			printf("round %d: the hog was still alive when its turn came, not counted\n", round);
			at = at > step ? at - step : 1;
			step *= 2;
		} else {
			valid++;
			left = after > 100;
			stale += left;
			printf("round %d: hog exits %.1f ms before the last task is switched, fair util_avg %llu with the hog, %llu after the switch\n",
			       round, (double)(s64)(skel->bss->last_visit_ns -
						    skel->bss->hog_exit_ns) / 1e6,
			       busy, after);
			step = HOG_STEP;
			at = at + step < total ? at + step : total - 1;
			if (timed[left] < 3) {
				real_time_load(cpu, 3);
				timed[left]++;
			}
		}
		fflush(stdout);
		detach(link);
		waitpid(pid, NULL, 0);
	}
	bpf_link__destroy(exit_link);
	printf("pelt: rounds=%d stale=%d\n", valid, stale);
}

static void report(const char *name, const u64 *count)
{
	printf("  %-46s flag set %6llu, clear %6llu\n", name,
	       (unsigned long long)count[1], (unsigned long long)count[0]);
}

static void unpin(void)
{
	cpu_set_t set;
	int cpu;

	CPU_ZERO(&set);
	for (cpu = 0; cpu < libbpf_num_possible_cpus(); cpu++)
		CPU_SET(cpu, &set);
	if (sched_setaffinity(0, sizeof(set), &set))
		die("sched_setaffinity");
}

/* CPU 0 sends one byte at a time and waits for the answer. */
static void wake_round(const char *name, int target, int count)
{
	int there[2], back[2], i;
	char byte = 0;
	pid_t pid;

	if (pipe(there) || pipe(back))
		die("pipe");
	pid = child();
	if (!pid) {
		/* with one CPU to choose from, the kernel asks nobody */
		unpin();
		close(there[1]);
		while (read(there[0], &byte, 1) == 1)
			if (write(back[1], &byte, 1) != 1)
				break;
		_exit(0);
	}
	close(there[0]);
	nap(50 * MSEC);
	memset(skel->bss->wake_direct, 0, sizeof(skel->bss->wake_direct));
	memset(skel->bss->wake_queued, 0, sizeof(skel->bss->wake_queued));
	memset(skel->bss->wake_early, 0, sizeof(skel->bss->wake_early));
	skel->bss->wake_target = target;
	skel->bss->wakee_pid = pid;
	for (i = 0; i < count; i++) {
		if (write(there[1], &byte, 1) != 1)
			die("write");
		if (read(back[0], &byte, 1) != 1)
			die("read");
	}
	close(there[1]);
	waitpid(pid, NULL, 0);
	skel->bss->wakee_pid = 0;
	close(back[0]);
	close(back[1]);
	printf("%s:\n", name);
	report("select_cpu ran, enqueued by the waker", skel->bss->wake_direct);
	report("select_cpu ran, enqueued through the wakelist", skel->bss->wake_queued);
	report("select_cpu did not run", skel->bss->wake_early);
}

static void cmd_wake(int cpu, int count)
{
	struct bpf_link *link = attach();
	u64 set, clear, early;

	pin(0);
	wake_round("wakeups to the CPU of the waker", 0, count);
	wake_round("wakeups to another CPU", cpu, count);
	set = skel->bss->wake_queued[1];
	clear = skel->bss->wake_queued[0];
	early = skel->bss->wake_early[1];
	detach(link);
	printf("wake: queued=%llu flagged=%llu early_flagged=%llu\n",
	       (unsigned long long)(set + clear), (unsigned long long)set,
	       (unsigned long long)early);
}

static void cmd_idle(int cpu, int count)
{
	struct bpf_link *link = attach(), *trace;
	int i, hits = 0, node;

	pin(0);
	run(skel->progs.find_masks);
	skel->bss->pick_pid = getpid();
	skel->bss->pick_allowed = cpu;
	trace = bpf_program__attach(skel->progs.look_at_node);
	if (!trace)
		die("attach look_at_node");
	for (i = 0; i < count; i++) {
		nap(2 * MSEC);
		run(skel->progs.pick);
		if (skel->bss->pick_cpu == cpu)
			hits++;
	}
	bpf_link__destroy(trace);
	detach(link);
	printf("idle: searches=%d found_cpu%d=%d", count, cpu, hits);
	for (node = 0; node < 4; node++)
		if (skel->bss->node_mask[node])
			printf(" node%d_visits=%llu", node,
			       (unsigned long long)skel->bss->node_visits[node]);
	printf("\n");
}

static void cmd_churn(int rounds)
{
	pid_t pids[2 * CHURN_PAIRS];
	int i, round;

	for (i = 0; i < CHURN_PAIRS; i++) {
		int a[2], b[2], side;

		if (pipe(a) || pipe(b))
			die("pipe");
		for (side = 0; side < 2; side++) {
			char byte = 0;

			pids[2 * i + side] = child();
			if (pids[2 * i + side])
				continue;
			if (side && write(b[1], &byte, 1) != 1)
				_exit(1);
			for (;;)
				if (read(side ? a[0] : b[0], &byte, 1) != 1 ||
				    write(side ? b[1] : a[1], &byte, 1) != 1)
					_exit(1);
		}
	}
	for (round = 0; round < rounds; round++) {
		struct bpf_link *link = attach();

		nap(200 * MSEC);
		detach(link);
		nap(50 * MSEC);
	}
	for (i = 0; i < 2 * CHURN_PAIRS; i++) {
		kill(pids[i], SIGKILL);
		waitpid(pids[i], NULL, 0);
	}
	printf("churn: %d times loaded and unloaded\n", rounds);
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc < 3)
		return 2;
	skel = SCX_OPS_OPEN(fwn_ops, fwn_probe);
	SCX_OPS_LOAD(skel, fwn_ops, fwn_probe, uei);
	if (!strcmp(argv[1], "pelt") && argc == 4)
		cmd_pelt(atoi(argv[2]), atoi(argv[3]));
	else if (!strcmp(argv[1], "wake") && argc == 4)
		cmd_wake(atoi(argv[2]), atoi(argv[3]));
	else if (!strcmp(argv[1], "idle") && argc == 4)
		cmd_idle(atoi(argv[2]), atoi(argv[3]));
	else if (!strcmp(argv[1], "churn"))
		cmd_churn(atoi(argv[2]));
	else
		return 2;
	return 0;
}
