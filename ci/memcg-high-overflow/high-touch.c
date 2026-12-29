/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Charge one page into a cgroup whose memory.high is one page and whose
 * usage is 2048 pages, so the fault is the 2049th page.
 *
 * The parent stays in the root cgroup. The child is a user task. A shared
 * page, faulted by the parent before the fork, carries the commands, so a
 * command does not charge the child. The child fills anonymous pages and
 * locks its executable. Swap is off, so reclaim cannot free anonymous
 * pages, and the locked executable stays put. The parent drains the
 * per-cpu stock, then drops pages inside the first page table until the
 * counter is 2048. Page 0 stays mapped, so that page table stays
 * allocated. memory.max is then 2049 pages and memory.high is 4096 bytes,
 * both written without reclaim. The child stores into the hole. The
 * 64-page batch cannot fit, so the kernel charges one page and the
 * handler runs once on the way back to user space.
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define PAGE 4096UL
#define FILL_PAGES 2300u
#define TARGET_HIGH 2049ul
#define PTE_PAGES 512u

enum {
	CMD_IDLE = 0,
	CMD_FILL = 1,
	CMD_LOCK = 2,
	CMD_DONTNEED = 3,
	CMD_RETOUCH = 4,
	CMD_QUIT = 5,
	CMD_FAIL = 99
};

struct ctrl {
	unsigned int cmd;
	unsigned int arg;
	unsigned int status;
	unsigned int ready;
	unsigned int err;
};

static struct ctrl *ctrl;
static pid_t child_pid;
static char *cg;
static void *mem;
static unsigned int mem_pages;

static void fail(const char *msg)
{
	fprintf(stderr, "memcg-high-overflow: FAIL %s (%s)\n", msg, strerror(errno));
	if (child_pid > 0)
		kill(child_pid, SIGKILL);
	_exit(1);
}

static void child_fail(unsigned int err)
{
	__atomic_store_n(&ctrl->err, err, __ATOMIC_RELAXED);
	__atomic_store_n(&ctrl->status, CMD_FAIL, __ATOMIC_RELEASE);
	_exit(1);
}

static void write_all(const char *path, const char *text, int nonblock)
{
	size_t len = strlen(text);
	int fd = open(path, O_WRONLY | (nonblock ? O_NONBLOCK : 0));
	ssize_t n;

	if (fd < 0)
		fail(path);
	n = write(fd, text, len);
	if (n < 0 || (size_t)n != len)
		fail(path);
	if (close(fd) != 0)
		fail(path);
}

static unsigned long long read_number(const char *path)
{
	char buf[64];
	char *end;
	int fd = open(path, O_RDONLY);
	ssize_t n;
	unsigned long long v;

	if (fd < 0)
		fail(path);
	n = read(fd, buf, sizeof(buf) - 1);
	if (close(fd) != 0)
		fail(path);
	if (n <= 0)
		fail(path);
	buf[n] = 0;
	v = strtoull(buf, &end, 10);
	if (end == buf)
		fail(path);
	return v;
}

static unsigned long read_pages(void)
{
	char path[PATH_MAX];
	unsigned long long bytes;

	snprintf(path, sizeof(path), "%s/memory.current", cg);
	bytes = read_number(path);
	if (bytes % PAGE)
		fail("memory.current is not a multiple of the page size");
	return (unsigned long)(bytes / PAGE);
}

static void on_alarm(int sig)
{
	const char msg[] = "memcg-high-overflow: FAIL alarm\n";

	(void)sig;
	if (write(STDERR_FILENO, msg, sizeof(msg) - 1) < 0)
		_exit(1);
	if (child_pid > 0)
		kill(child_pid, SIGKILL);
	_exit(1);
}

static void child_work(unsigned int cmd, unsigned int arg)
{
	unsigned int i;

	switch (cmd) {
	case CMD_FILL:
		if (mem != NULL)
			child_fail(1);
		mem_pages = arg;
		mem = mmap(NULL, (size_t)mem_pages * PAGE, PROT_READ | PROT_WRITE,
			   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (mem == MAP_FAILED)
			child_fail(2);
		if (madvise(mem, (size_t)mem_pages * PAGE, MADV_NOHUGEPAGE) != 0 &&
		    errno != EINVAL)
			child_fail(3);
		for (i = 0; i < mem_pages; i++)
			((volatile unsigned char *)mem)[(size_t)i * PAGE] = 1;
		break;
	case CMD_LOCK:
		/*
		 * Lock the executable only. Anonymous pages cannot be
		 * reclaimed while swap is off, and mlockall would fault
		 * the holes back in. A later drop must not repopulate them.
		 */
		{
			FILE *maps = fopen("/proc/self/maps", "r");
			char line[512];

			if (maps == NULL)
				child_fail(4);
			while (fgets(line, sizeof(line), maps) != NULL) {
				unsigned long start, end;
				char perms[8];
				char path[256];
				int n;

				path[0] = 0;
				n = sscanf(line, "%lx-%lx %7s %*s %*s %*s %255s",
					   &start, &end, perms, path);
				if (n < 4 || path[0] == 0 || path[0] == '[')
					continue;
				if (perms[0] != 'r')
					continue;
				if (mlock((void *)start, end - start) != 0 &&
				    strstr(path, "high-touch") != NULL)
					child_fail(4);
			}
			fclose(maps);
		}
		break;
	case CMD_DONTNEED:
		if (mem == NULL || arg == 0 || arg >= mem_pages)
			child_fail(5);
		if (madvise((unsigned char *)mem + (size_t)arg * PAGE, PAGE,
			    MADV_DONTNEED) != 0)
			child_fail(10);
		break;
	case CMD_RETOUCH:
		if (mem == NULL || arg == 0 || arg >= mem_pages)
			child_fail(7);
		((volatile unsigned char *)mem)[(size_t)arg * PAGE] = 2;
		break;
	case CMD_QUIT:
		__atomic_store_n(&ctrl->status, CMD_QUIT, __ATOMIC_RELEASE);
		_exit(0);
	default:
		child_fail(8);
	}
}

static void child_main(void)
{
	__atomic_store_n(&ctrl->ready, 1, __ATOMIC_RELEASE);
	for (;;) {
		unsigned int cmd = __atomic_load_n(&ctrl->cmd, __ATOMIC_ACQUIRE);
		unsigned int arg;
		unsigned int status;

		if (cmd == CMD_IDLE) {
			sched_yield();
			continue;
		}
		status = __atomic_load_n(&ctrl->status, __ATOMIC_RELAXED);
		if (status == cmd) {
			sched_yield();
			continue;
		}
		arg = __atomic_load_n(&ctrl->arg, __ATOMIC_RELAXED);
		child_work(cmd, arg);
		__atomic_store_n(&ctrl->status, cmd, __ATOMIC_RELEASE);
		while (__atomic_load_n(&ctrl->cmd, __ATOMIC_ACQUIRE) == cmd)
			sched_yield();
	}
}

static void send(unsigned int cmd, unsigned int arg)
{
	int ws;

	__atomic_store_n(&ctrl->status, 0, __ATOMIC_RELAXED);
	__atomic_store_n(&ctrl->arg, arg, __ATOMIC_RELAXED);
	__atomic_store_n(&ctrl->cmd, cmd, __ATOMIC_RELEASE);
	for (;;) {
		unsigned int st = __atomic_load_n(&ctrl->status, __ATOMIC_ACQUIRE);

		if (st == cmd)
			break;
		if (st == CMD_FAIL) {
			fprintf(stderr, "memcg-high-overflow: FAIL child err %u\n",
				__atomic_load_n(&ctrl->err, __ATOMIC_RELAXED));
			fail("child failed a command");
		}
		if (waitpid(child_pid, &ws, WNOHANG) == child_pid) {
			if (cmd == CMD_QUIT &&
			    (WIFEXITED(ws) && WEXITSTATUS(ws) == 0))
				return;
			fail("child exited");
		}
		sched_yield();
	}
	__atomic_store_n(&ctrl->cmd, CMD_IDLE, __ATOMIC_RELEASE);
}

static void trace_write(const char *name, const char *text, int trunc)
{
	char path[PATH_MAX];
	int flags = O_WRONLY | (trunc ? O_TRUNC : 0);
	int fd;
	size_t len = strlen(text);
	ssize_t n;

	snprintf(path, sizeof(path), "/sys/kernel/debug/tracing/%s", name);
	fd = open(path, flags);
	if (fd < 0)
		fail(path);
	if (len > 0) {
		n = write(fd, text, len);
		if (n < 0 || (size_t)n != len)
			fail(path);
	}
	if (close(fd) != 0)
		fail(path);
}

static int trace_write_try(const char *name, const char *text)
{
	char path[PATH_MAX];
	int fd;
	size_t len = strlen(text);
	ssize_t n;

	snprintf(path, sizeof(path), "/sys/kernel/debug/tracing/%s", name);
	fd = open(path, O_WRONLY | O_APPEND);
	if (fd < 0)
		return -1;
	n = write(fd, text, len);
	if (close(fd) != 0)
		return -1;
	if (n < 0 || (size_t)n != len)
		return -1;
	return 0;
}

static void arm_trace(void)
{
	char pid[32];
	const char *probe = "p:high_sleep schedule_timeout_killable timeout=$arg1:s64\n";

	snprintf(pid, sizeof(pid), "%d\n", (int)child_pid);
	trace_write("tracing_on", "0\n", 0);
	trace_write("current_tracer", "nop\n", 0);
	trace_write("set_ftrace_filter", "", 1);
	trace_write("set_graph_function", "", 1);
	trace_write("set_ftrace_pid", "", 1);
	trace_write("set_event_pid", "", 1);
	trace_write("kprobe_events", "", 1);
	if (trace_write_try("kprobe_events", probe) != 0) {
		probe = "p:high_sleep schedule_timeout_killable timeout=%di:s64\n";
		trace_write("kprobe_events", "", 1);
		if (trace_write_try("kprobe_events", probe) != 0)
			fail("kprobe");
		printf("memcg-high-overflow: probe=di\n");
	} else {
		printf("memcg-high-overflow: probe=arg1\n");
	}
	trace_write("events/kprobes/high_sleep/enable", "1\n", 0);
	trace_write("set_graph_function", "schedule_timeout_killable\n", 0);
	trace_write("max_graph_depth", "1\n", 0);
	trace_write("set_ftrace_pid", pid, 0);
	trace_write("set_event_pid", pid, 0);
	trace_write("current_tracer", "function_graph\n", 0);
	trace_write("trace", "", 1);
	trace_write("tracing_on", "1\n", 0);
}

static void report_trace(void)
{
	FILE *fp;
	char line[512];
	int calls = 0;
	int graphs = 0;
	long timeout = -1;

	trace_write("tracing_on", "0\n", 0);
	fp = fopen("/sys/kernel/debug/tracing/trace", "r");
	if (fp == NULL)
		fail("trace");
	while (fgets(line, sizeof(line), fp) != NULL) {
		char *p;

		if (strstr(line, "high_sleep:") != NULL) {
			p = strstr(line, "timeout=");
			if (p == NULL)
				fail("event has no timeout");
			calls++;
			if (calls == 1)
				timeout = strtol(p + strlen("timeout="), NULL, 0);
			if (calls <= 4)
				printf("memcg-high-overflow: event %s", line);
		}
		if (strstr(line, "schedule_timeout_killable") != NULL) {
			graphs++;
			if (graphs <= 4)
				printf("memcg-high-overflow: graph %s", line);
		}
	}
	if (ferror(fp))
		fail("read trace");
	fclose(fp);
	printf("memcg-high-overflow: calls=%d\n", calls);
	if (calls == 0)
		printf("memcg-high-overflow: timeout=none\n");
	else
		printf("memcg-high-overflow: timeout=%ld\n", timeout);
	printf("memcg-high-overflow: graph_lines=%d\n", graphs);
}

static void drop_to(unsigned long target, unsigned int *idx, unsigned int *hole)
{
	while (read_pages() > target) {
		unsigned long before;
		unsigned long after;

		if (*idx == 0 || *idx >= PTE_PAGES - 1 || *idx >= mem_pages)
			fail("unmap would drop the first page table");
		before = read_pages();
		send(CMD_DONTNEED, *idx);
		after = read_pages();
		if (after + 1 != before) {
			printf("memcg-high-overflow: drop index=%u before=%lu after=%lu\n",
			       *idx, before, after);
			fail("drop did not free one page");
		}
		*hole = *idx;
		(*idx)++;
	}
	if (read_pages() != target)
		fail("usage missed the target");
}

int main(void)
{
	struct rlimit lim = { RLIM_INFINITY, RLIM_INFINITY };
	char path[PATH_MAX];
	char buf[64];
	unsigned long pages;
	unsigned long high_bytes;
	unsigned long max_bytes;
	unsigned int idx = 1;
	unsigned int hole = 0;
	int thp;

	setvbuf(stdout, NULL, _IOLBF, 0);
	setvbuf(stderr, NULL, _IOLBF, 0);
	if (sysconf(_SC_PAGESIZE) != (long)PAGE)
		fail("page size is not 4096");
	if (setrlimit(RLIMIT_MEMLOCK, &lim) != 0)
		fail("memlock");
	signal(SIGALRM, on_alarm);
	alarm(700);

	thp = open("/sys/kernel/mm/transparent_hugepage/enabled", O_WRONLY);
	if (thp >= 0) {
		if (write(thp, "never", 5) != 5)
			fail("thp");
		close(thp);
	}

	ctrl = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (ctrl == MAP_FAILED)
		fail("ctrl");
	memset(ctrl, 0, sizeof(*ctrl));
	((volatile unsigned char *)ctrl)[0] = 0;

	if (mkdir("/sys/fs/cgroup/job", 0755) != 0 && errno != EEXIST)
		fail("mkdir");
	write_all("/sys/fs/cgroup/cgroup.subtree_control", "+memory\n", 0);
	cg = "/sys/fs/cgroup/job";

	child_pid = fork();
	if (child_pid < 0)
		fail("fork");
	if (child_pid == 0)
		child_main();

	while (__atomic_load_n(&ctrl->ready, __ATOMIC_ACQUIRE) == 0)
		sched_yield();
	snprintf(buf, sizeof(buf), "%d\n", (int)child_pid);
	write_all("/sys/fs/cgroup/job/cgroup.procs", buf, 0);
	printf("memcg-high-overflow: child=%d\n", (int)child_pid);

	printf("memcg-high-overflow: stage=fill\n");
	send(CMD_FILL, FILL_PAGES);
	mem_pages = FILL_PAGES;
	printf("memcg-high-overflow: stage=lock\n");
	send(CMD_LOCK, 0);

	pages = read_pages();
	printf("memcg-high-overflow: after_fill=%lu\n", pages);
	if (pages < TARGET_HIGH + 32)
		fail("usage after fill is too small");
	snprintf(buf, sizeof(buf), "%lu\n", (pages - 1) * PAGE);
	snprintf(path, sizeof(path), "%s/memory.high", cg);
	printf("memcg-high-overflow: stage=drain\n");
	write_all(path, buf, 0);
	pages = read_pages();
	printf("memcg-high-overflow: after_drain=%lu\n", pages);
	write_all(path, "max\n", 1);
	if (pages <= TARGET_HIGH)
		fail("drain left usage at or below the target");

	printf("memcg-high-overflow: stage=shrink\n");
	drop_to(TARGET_HIGH, &idx, &hole);
	drop_to(TARGET_HIGH - 1, &idx, &hole);
	pages = read_pages();
	printf("memcg-high-overflow: before_touch_pages=%lu hole=%u\n", pages, hole);

	snprintf(path, sizeof(path), "%s/memory.max", cg);
	snprintf(buf, sizeof(buf), "%lu\n", TARGET_HIGH * PAGE);
	write_all(path, buf, 1);
	snprintf(path, sizeof(path), "%s/memory.high", cg);
	write_all(path, "4096\n", 1);

	snprintf(path, sizeof(path), "%s/memory.high", cg);
	high_bytes = (unsigned long)read_number(path);
	snprintf(path, sizeof(path), "%s/memory.max", cg);
	max_bytes = (unsigned long)read_number(path);
	printf("memcg-high-overflow: armed_high_bytes=%lu armed_max_bytes=%lu\n",
	       high_bytes, max_bytes);
	if (high_bytes != PAGE || max_bytes != TARGET_HIGH * PAGE)
		fail("limits did not stick");
	if (read_pages() != TARGET_HIGH - 1)
		fail("usage moved while the limits were set");

	printf("memcg-high-overflow: stage=retouch\n");
	arm_trace();
	send(CMD_RETOUCH, hole);
	pages = read_pages();
	snprintf(path, sizeof(path), "%s/memory.high", cg);
	high_bytes = (unsigned long)read_number(path);
	printf("memcg-high-overflow: usage_pages=%lu\n", pages);
	printf("memcg-high-overflow: high_bytes=%lu\n", high_bytes);
	report_trace();
	send(CMD_QUIT, 0);
	printf("memcg-high-overflow: stage=done\n");
	return 0;
}
