/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Workloads for the scx_rg_seat guest. Cgroups are named relative to
 * /sys/fs/cgroup.
 *
 *   probe hogs SECONDS GROUP...
 *     GROUP is CGROUP:CPUS:COUNT:START. COUNT processes spin in CGROUP from
 *     second START on. CPUS is one CPU, a range such as 0-1, or "any".
 *     Prints one line per group:
 *       cpu_ms    CPU time of all its processes
 *       busy_ms   the same measured by the processes themselves, which leaves
 *                 out what the kernel charges for time spent throttled
 *       min_ms    CPU time of the process that got the least
 *       wait_ms   the longest time one process waited for its turn, from the
 *                 kernel's delay accounting
 *       gap_ms    the longest time in which one process made no progress. More
 *                 than wait_ms when a turn was lost, for example because the
 *                 host stopped the virtual CPU
 *       never_ran processes that did not run at all
 *
 *   probe churn CGROUP WORKERS SECONDS
 *     Each worker creates child cgroups with a small cpu.max, changes it while
 *     tasks run there, kills them and removes the cgroup.
 *
 *   probe unpark CGROUP CPU_MAX
 *     Prints how long a task without budget takes to run again after cpu.max
 *     becomes CPU_MAX, the longest of 5 tries.
 *
 *   probe rt CGROUP
 *     Prints how long a task without budget is off the CPU when a FIFO task has
 *     taken the CPU that it ran on, the longest of 30 tries.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/genetlink.h>
#include <linux/taskstats.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define NS_PER_MS	1000000ULL
#define NS_PER_S	1000000000ULL
#define MAX_GROUPS	256
#define MAX_HOGS	1024
/* A longer gap between two looks at the clock was spent off the CPU. */
#define ON_CPU_GAP_NS	(2 * NS_PER_MS)

struct hog {
	_Atomic uint64_t cpu_ns;
	_Atomic uint64_t busy_ns;
	_Atomic uint64_t gap_ns;
	_Atomic uint64_t last_ns;
	pid_t pid;
};

struct group {
	const char *spec;
	char cgroup[128];
	cpu_set_t cpus;
	int count;
	uint64_t start_ns;
	struct hog *hogs;
};

static void die(const char *what)
{
	perror(what);
	exit(1);
}

static uint64_t clock_ns(clockid_t clock)
{
	struct timespec ts;

	if (clock_gettime(clock, &ts))
		die("clock_gettime");
	return (uint64_t)ts.tv_sec * NS_PER_S + (uint64_t)ts.tv_nsec;
}

static uint64_t now_ns(void)
{
	return clock_ns(CLOCK_MONOTONIC);
}

static void sleep_ns(uint64_t ns)
{
	struct timespec ts = {
		.tv_sec = (time_t)(ns / NS_PER_S),
		.tv_nsec = (long)(ns % NS_PER_S),
	};

	while (nanosleep(&ts, &ts) && errno == EINTR)
		;
}

static void spin(void)
{
	for (volatile int i = 0; i < 2000; i++)
		;
}

static void *shared(size_t size)
{
	void *mem = mmap(NULL, size, PROT_READ | PROT_WRITE,
			 MAP_SHARED | MAP_ANONYMOUS, -1, 0);

	if (mem == MAP_FAILED)
		die("mmap");
	return mem;
}

static int cgroup_write(const char *cgroup, const char *file, const char *value)
{
	size_t len = strlen(value);
	char path[512];
	ssize_t done;
	int fd;

	snprintf(path, sizeof(path), "/sys/fs/cgroup/%s/%s", cgroup, file);
	fd = open(path, O_WRONLY);
	if (fd < 0)
		return -1;
	done = write(fd, value, len);
	close(fd);
	return done == (ssize_t)len ? 0 : -1;
}

static pid_t fork_into(const char *cgroup)
{
	pid_t pid = fork();

	if (pid < 0)
		die("fork");
	if (!pid && cgroup_write(cgroup, "cgroup.procs", "0"))
		die(cgroup);
	return pid;
}

static void reap(pid_t pid)
{
	while (waitpid(pid, NULL, 0) < 0 && errno == EINTR)
		;
}

static void parse_group(struct group *g, const char *spec)
{
	int first, last, start;
	char cpus[32];

	g->spec = spec;
	if (sscanf(spec, "%127[^:]:%31[^:]:%d:%d", g->cgroup, cpus, &g->count,
		   &start) != 4 || g->count < 1 || start < 0)
		goto bad;
	g->start_ns = (uint64_t)start * NS_PER_S;

	CPU_ZERO(&g->cpus);
	if (!strcmp(cpus, "any")) {
		first = 0;
		last = CPU_SETSIZE - 1;
	} else {
		switch (sscanf(cpus, "%d-%d", &first, &last)) {
		case 1:
			last = first;
			break;
		case 2:
			break;
		default:
			goto bad;
		}
	}
	for (int cpu = first; cpu <= last; cpu++)
		CPU_SET(cpu, &g->cpus);
	return;
bad:
	fprintf(stderr, "bad group: %s\n", spec);
	exit(2);
}

static void run_hog(struct hog *hog, uint64_t start, uint64_t end)
{
	uint64_t now = now_ns(), last = start, busy = 0, gap = 0;

	if (now < start) {
		sleep_ns(start - now);
		now = now_ns();
	}
	if (now >= end) {
		atomic_store(&hog->gap_ns, now - start);
		return;
	}
	do {
		spin();
		now = now_ns();
		if (now - last > gap) {
			gap = now - last;
			atomic_store(&hog->gap_ns, gap);
		}
		if (now - last < ON_CPU_GAP_NS)
			busy += now - last;
		last = now;
		atomic_store(&hog->busy_ns, busy);
		atomic_store(&hog->cpu_ns, clock_ns(CLOCK_PROCESS_CPUTIME_ID));
		atomic_store(&hog->last_ns, now);
	} while (now < end);
}

/*
 * Send a generic netlink request with one attribute, and return attribute
 * @want of the answer in @buf. @want may also be nested in the first one.
 */
static void *genl_ask(int fd, char *buf, size_t size, uint16_t family,
		      uint8_t cmd, uint16_t type, const void *data, uint16_t len,
		      uint16_t want)
{
	struct nlmsghdr *msg = (struct nlmsghdr *)buf;
	struct genlmsghdr *genl = NLMSG_DATA(msg);
	struct nlattr *attr = (struct nlattr *)(genl + 1);
	ssize_t got;
	char *end;

	memset(buf, 0, size);
	*msg = (struct nlmsghdr) {
		.nlmsg_len = NLMSG_LENGTH(GENL_HDRLEN + NLA_HDRLEN + NLA_ALIGN(len)),
		.nlmsg_type = family,
		.nlmsg_flags = NLM_F_REQUEST,
	};
	*genl = (struct genlmsghdr) { .cmd = cmd, .version = 1 };
	*attr = (struct nlattr) { .nla_len = NLA_HDRLEN + len, .nla_type = type };
	memcpy(attr + 1, data, len);
	if (send(fd, buf, msg->nlmsg_len, 0) < 0)
		die("netlink send");
	got = recv(fd, buf, size, 0);
	if (got < (ssize_t)NLMSG_LENGTH(GENL_HDRLEN) ||
	    msg->nlmsg_type == NLMSG_ERROR)
		return NULL;

	end = buf + got;
	while ((char *)(attr + 1) <= end && attr->nla_len >= NLA_HDRLEN) {
		if (attr->nla_type == want)
			return attr + 1;
		if (attr->nla_type == TASKSTATS_TYPE_AGGR_PID &&
		    want == TASKSTATS_TYPE_STATS)
			attr++;
		else
			attr = (struct nlattr *)((char *)attr +
						 NLA_ALIGN(attr->nla_len));
	}
	return NULL;
}

/* The longest that @pid, which may be a zombie, has waited for a CPU. */
static uint64_t max_wait_ns(pid_t pid)
{
	static uint16_t family;
	static int fd = -1;
	char buf[4096] __attribute__((aligned(8)));
	struct taskstats stats;
	void *answer;

	if (fd < 0) {
		fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_GENERIC);
		if (fd < 0)
			die("netlink socket");
		answer = genl_ask(fd, buf, sizeof(buf), GENL_ID_CTRL,
				  CTRL_CMD_GETFAMILY, CTRL_ATTR_FAMILY_NAME,
				  TASKSTATS_GENL_NAME, sizeof(TASKSTATS_GENL_NAME),
				  CTRL_ATTR_FAMILY_ID);
		if (!answer)
			die("no taskstats");
		memcpy(&family, answer, sizeof(family));
	}
	answer = genl_ask(fd, buf, sizeof(buf), family, TASKSTATS_CMD_GET,
			  TASKSTATS_CMD_ATTR_PID, &pid, sizeof(pid),
			  TASKSTATS_TYPE_STATS);
	if (!answer)
		die("taskstats of a hog");
	memcpy(&stats, answer, sizeof(stats));
	return stats.cpu_delay_max;
}

static void report(const struct group *g)
{
	uint64_t cpu = 0, busy = 0, min = UINT64_MAX, wait = 0, gap = 0;
	int never_ran = 0;

	for (int i = 0; i < g->count; i++) {
		struct hog *hog = &g->hogs[i];
		siginfo_t info;
		uint64_t ns;

		while (waitid(P_PID, (id_t)hog->pid, &info, WEXITED | WNOWAIT))
			if (errno != EINTR)
				die("waitid");
		ns = max_wait_ns(hog->pid);
		reap(hog->pid);
		if (ns > wait)
			wait = ns;
		if (hog->gap_ns > gap)
			gap = hog->gap_ns;
		if (hog->cpu_ns < min)
			min = hog->cpu_ns;
		if (!hog->last_ns)
			never_ran++;
		cpu += hog->cpu_ns;
		busy += hog->busy_ns;
	}
	printf("%s cpu_ms=%llu busy_ms=%llu min_ms=%llu wait_ms=%llu gap_ms=%llu never_ran=%d\n",
	       g->spec, (unsigned long long)(cpu / NS_PER_MS),
	       (unsigned long long)(busy / NS_PER_MS),
	       (unsigned long long)(min / NS_PER_MS),
	       (unsigned long long)(wait / NS_PER_MS),
	       (unsigned long long)(gap / NS_PER_MS), never_ran);
}

static int cmd_hogs(int argc, char **argv)
{
	static struct group groups[MAX_GROUPS];
	struct hog *hogs = shared(MAX_HOGS * sizeof(*hogs));
	int nr_groups = argc - 1, nr_hogs = 0;
	uint64_t begin, end;

	if (nr_groups < 1 || nr_groups > MAX_GROUPS)
		return 2;
	for (int i = 0; i < nr_groups; i++) {
		parse_group(&groups[i], argv[i + 1]);
		groups[i].hogs = hogs + nr_hogs;
		nr_hogs += groups[i].count;
		if (nr_hogs > MAX_HOGS)
			return 2;
	}

	begin = now_ns();
	end = begin + strtoull(argv[0], NULL, 10) * NS_PER_S;
	for (int i = 0; i < nr_groups; i++) {
		struct group *g = &groups[i];

		for (int j = 0; j < g->count; j++) {
			pid_t pid = fork_into(g->cgroup);

			if (pid) {
				g->hogs[j].pid = pid;
				continue;
			}
			if (sched_setaffinity(0, sizeof(g->cpus), &g->cpus))
				die("sched_setaffinity");
			run_hog(&g->hogs[j], begin + g->start_ns, end);
			_exit(0);
		}
	}

	for (int i = 0; i < nr_groups; i++)
		report(&groups[i]);
	return 0;
}

struct churn_result {
	_Atomic long cgroups;
	_Atomic long mkdir_errors;
	_Atomic long stuck;
};

static void churn_worker(const char *base, int id, uint64_t end,
			 struct churn_result *res)
{
	unsigned int seed = (unsigned int)id + 1;

	for (long n = 0; now_ns() < end; n++) {
		char cgroup[256], path[300];
		int changes, tries = 0;
		pid_t pids[2];

		snprintf(cgroup, sizeof(cgroup), "%s/w%d_%ld", base, id, n);
		snprintf(path, sizeof(path), "/sys/fs/cgroup/%s", cgroup);
		if (mkdir(path, 0755)) {
			atomic_fetch_add(&res->mkdir_errors, 1);
			continue;
		}
		cgroup_write(cgroup, "cpu.max", "1000 100000");
		for (int i = 0; i < 2; i++) {
			pids[i] = fork_into(cgroup);
			while (!pids[i])
				spin();
		}
		changes = rand_r(&seed) % 5;
		for (int i = 0; i < changes; i++) {
			sleep_ns((uint64_t)(rand_r(&seed) % 6000) * 1000);
			cgroup_write(cgroup, "cpu.max",
				     i & 1 ? "1000 50000" : "max 100000");
		}
		sleep_ns((uint64_t)(rand_r(&seed) % 4000) * 1000);
		cgroup_write(cgroup, "cgroup.kill", "1");
		for (int i = 0; i < 2; i++) {
			kill(pids[i], SIGKILL);
			reap(pids[i]);
		}
		while (rmdir(path) && tries++ < 2000)
			sleep_ns(200000);
		if (tries > 2000)
			atomic_fetch_add(&res->stuck, 1);
		atomic_fetch_add(&res->cgroups, 1);
	}
}

static int cmd_churn(int argc, char **argv)
{
	struct churn_result *res = shared(sizeof(*res));
	int workers;
	uint64_t end;

	if (argc != 3)
		return 2;
	workers = atoi(argv[1]);
	end = now_ns() + strtoull(argv[2], NULL, 10) * NS_PER_S;
	for (int i = 0; i < workers; i++) {
		pid_t pid = fork();

		if (pid < 0)
			die("fork");
		if (!pid) {
			churn_worker(argv[0], i, end, res);
			_exit(0);
		}
	}
	while (wait(NULL) > 0)
		;
	printf("churn cgroups=%ld mkdir_errors=%ld stuck=%ld\n",
	       atomic_load(&res->cgroups), atomic_load(&res->mkdir_errors),
	       atomic_load(&res->stuck));
	return 0;
}

static int cmd_unpark(int argc, char **argv)
{
	struct hog *hog = shared(sizeof(*hog));
	uint64_t longest = 0;

	if (argc != 2)
		return 2;
	for (int i = 0; i < 5; i++) {
		uint64_t begin, took;
		pid_t pid;

		if (cgroup_write(argv[0], "cpu.max", "1000 1000000"))
			die("cpu.max");
		pid = fork_into(argv[0]);
		if (!pid)
			run_hog(hog, now_ns(), UINT64_MAX);
		sleep_ns(150 * NS_PER_MS);
		begin = now_ns();
		if (cgroup_write(argv[0], "cpu.max", argv[1]))
			die("cpu.max");
		while (atomic_load(&hog->last_ns) < begin &&
		       now_ns() - begin < 5 * NS_PER_S)
			sleep_ns(500000);
		took = now_ns() - begin;
		if (took > longest)
			longest = took;
		kill(pid, SIGKILL);
		reap(pid);
	}
	printf("unpark ms=%llu\n", (unsigned long long)(longest / NS_PER_MS));
	return 0;
}

/* All CPUs if @cpu is negative. */
static void set_cpus(pid_t pid, int cpu)
{
	cpu_set_t cpus;

	CPU_ZERO(&cpus);
	for (int i = 0; i < CPU_SETSIZE; i++)
		if (cpu < 0 || i == cpu)
			CPU_SET(i, &cpus);
	if (sched_setaffinity(pid, sizeof(cpus), &cpus))
		die("sched_setaffinity");
}

/* Wait until @hog has made no progress for 50 ms, so it is out of budget. */
static void wait_throttled(struct hog *hog)
{
	uint64_t limit = now_ns() + 10 * NS_PER_S;

	while (now_ns() - atomic_load(&hog->last_ns) < 50 * NS_PER_MS) {
		if (now_ns() > limit)
			die("no throttling");
		sleep_ns(NS_PER_MS);
	}
}

/*
 * A hog with 100 ms of each 500 ms runs out of budget on CPU 0. Then a FIFO
 * task takes CPU 0. The hog may run on any CPU, so it has to go on when it has
 * budget. Reports the longest time from the end of a run to the next one.
 */
static int cmd_rt(int argc, char **argv)
{
	struct hog *hog = shared(sizeof(*hog));
	_Atomic int *busy = shared(sizeof(*busy));
	uint64_t longest = 0;
	pid_t pid, rt;

	if (argc != 1)
		return 2;
	if (cgroup_write(argv[0], "cpu.max", "100000 500000"))
		die("cpu.max");
	/* The FIFO task must not stop this one before the hog may move. */
	set_cpus(0, 1);
	rt = fork();
	if (rt < 0)
		die("fork");
	if (!rt) {
		struct sched_param param = { .sched_priority = 50 };

		set_cpus(0, 0);
		if (sched_setscheduler(0, SCHED_FIFO, &param))
			die("sched_setscheduler");
		for (;;) {
			if (!atomic_load(busy))
				sleep_ns(NS_PER_MS);
		}
	}
	atomic_store(&hog->last_ns, now_ns());
	pid = fork_into(argv[0]);
	if (!pid)
		run_hog(hog, now_ns(), UINT64_MAX);

	for (int i = 0; i < 30; i++) {
		uint64_t last;

		set_cpus(pid, 0);
		sleep_ns(600 * NS_PER_MS);
		wait_throttled(hog);
		last = atomic_load(&hog->last_ns);
		atomic_store(busy, 1);
		set_cpus(pid, -1);
		while (atomic_load(&hog->last_ns) == last &&
		       now_ns() - last < 40 * NS_PER_S)
			sleep_ns(NS_PER_MS);
		if (now_ns() - last > longest)
			longest = now_ns() - last;
		atomic_store(busy, 0);
	}
	kill(pid, SIGKILL);
	kill(rt, SIGKILL);
	reap(pid);
	reap(rt);
	printf("rt ms=%llu\n", (unsigned long long)(longest / NS_PER_MS));
	return 0;
}

int main(int argc, char **argv)
{
	int ret = 2;

	if (argc > 2 && !strcmp(argv[1], "hogs"))
		ret = cmd_hogs(argc - 2, argv + 2);
	else if (argc > 2 && !strcmp(argv[1], "churn"))
		ret = cmd_churn(argc - 2, argv + 2);
	else if (argc > 2 && !strcmp(argv[1], "unpark"))
		ret = cmd_unpark(argc - 2, argv + 2);
	else if (argc > 2 && !strcmp(argv[1], "rt"))
		ret = cmd_rt(argc - 2, argv + 2);
	if (ret == 2)
		fprintf(stderr, "usage: probe hogs|churn|unpark|rt ..., see probe.c\n");
	return ret;
}
