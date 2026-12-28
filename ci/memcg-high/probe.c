// SPDX-License-Identifier: GPL-2.0-only
/*
 * Charge memory to a cgroup over its memory.high in the ways that matter for
 * who has to reclaim it, and print one line of results for each:
 *
 *   local       the task of the cgroup faults its own memory
 *   khugepaged  a kernel thread collapses the half-filled huge pages of a task
 *   loop        a kernel worker writes the file behind a loop device
 *   remote      a task of another cgroup faults the memory with
 *               process_vm_writev(), at a rate that a worker can follow
 *   burst       the same, as fast as it can
 *   caller      the same, while the cgroup of the writer is over its own limit
 *   max         the task of the cgroup runs into the memory.max of the parent
 *
 * The data does not compress, except in local and remote. zswap then keeps each
 * page as it is and charges a whole page for it while it reclaims, which is the
 * charge that can queue high_work from high_work. Usage does not fall in these
 * tests, also when reclaim works.
 *
 * The program does not judge the numbers. report.py does, because it knows
 * which kernel is running.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/loop.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CG "/sys/fs/cgroup"
#define TR "/sys/kernel/tracing"
#define THP "/sys/kernel/mm/transparent_hugepage"
#define PAGE 4096UL
#define HUGE (2UL << 20)
#define MB (1UL << 20)

static void die(const char *what)
{
	printf("memcg-high: FAIL %s: %s\n", what, strerror(errno));
	exit(1);
}

static void put(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY | O_TRUNC);

	if (fd < 0 || write(fd, text, strlen(text)) != (ssize_t)strlen(text))
		die(path);
	close(fd);
}

static __attribute__((format(printf, 3, 4)))
void cg_put(const char *cg, const char *file, const char *fmt, ...)
{
	char path[256], text[64];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(text, sizeof(text), fmt, ap);
	va_end(ap);
	snprintf(path, sizeof(path), CG "/%s/%s", cg, file);
	put(path, text);
}

/* The number after KEY in a file, or the only number of a file without KEY. */
static long cg_get(const char *cg, const char *file, const char *key)
{
	char path[256], line[256];
	long value = -1;
	FILE *f;

	snprintf(path, sizeof(path), CG "/%s/%s", cg, file);
	f = fopen(path, "r");
	if (!f)
		die(path);
	while (fgets(line, sizeof(line), f)) {
		size_t n = key ? strlen(key) : 0;

		if (key && (strncmp(line, key, n) || line[n] != ' '))
			continue;
		value = strtol(line + n, NULL, 10);
		break;
	}
	fclose(f);
	return value;
}

static void cg_make(const char *cg)
{
	char path[256];

	snprintf(path, sizeof(path), CG "/%s", cg);
	if (mkdir(path, 0755))
		die(path);
}

static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

/* Data that zstd cannot make smaller. */
static void noise(void *to, size_t size)
{
	static uint64_t x = 88172645463325252ULL;
	uint64_t *p = to;
	size_t i;

	for (i = 0; i < size / 8; i++) {
		x ^= x << 13;
		x ^= x >> 7;
		x ^= x << 17;
		p[i] = x;
	}
}

static char *area(size_t size)
{
	char *p = mmap(NULL, size + HUGE, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	if (p == MAP_FAILED)
		die("mmap");
	return (char *)(((uintptr_t)p + HUGE - 1) & ~(HUGE - 1));
}

struct child {
	pid_t pid;
	int go[2], done[2];
};

static void tell(int fd)
{
	if (write(fd, "x", 1) != 1)
		_exit(3);
}

static void hear(int fd)
{
	char c;

	if (read(fd, &c, 1) != 1)
		_exit(3);
}

/* Start FN in cgroup CG. It runs up to its first hear(c->go[0]). */
static struct child start(const char *cg, void (*fn)(struct child *, void *),
			  void *arg)
{
	struct child c;

	if (pipe(c.go) || pipe(c.done))
		die("pipe");
	fflush(stdout);
	c.pid = fork();
	if (c.pid < 0)
		die("fork");
	if (!c.pid) {
		close(c.go[1]);
		close(c.done[0]);
		cg_put(cg, "cgroup.procs", "0");
		fn(&c, arg);
		_exit(0);
	}
	close(c.go[0]);
	close(c.done[1]);
	return c;
}

static void step(struct child *c)
{
	char x;

	if (write(c->go[1], "x", 1) != 1)
		die("a child is gone");
	if (read(c->done[0], &x, 1) != 1)
		die("a child died");
}

static void finish(struct child *c)
{
	int status;

	close(c->go[1]);
	close(c->done[0]);
	kill(c->pid, SIGKILL);
	waitpid(c->pid, &status, 0);
}

/*
 * What the trace says about high_work. "self" counts the times that a worker
 * queued it while it was running it, in the context of the task. "late" counts
 * the runs that began after the last charge of the test, at the time MARK.
 */
struct work {
	long queued, self, by_irq, by_kthread, by_user, runs, late;
	double busy;
};

static void trace_start(void)
{
	put(TR "/tracing_on", "0");
	put(TR "/trace", "");
	put(TR "/tracing_on", "1");
}

static struct work trace_read(double mark)
{
	static char line[1024];
	double began[4096] = { 0 };
	struct work w = { 0 };
	FILE *f;

	put(TR "/tracing_on", "0");
	f = fopen(TR "/trace", "r");
	if (!f)
		die("trace");
	while (fgets(line, sizeof(line), f)) {
		char *flags, *event;
		double when;
		int pid, cpu;

		/* comm-PID [CPU] FLAGS TIME: EVENT: ... */
		if (line[0] == '#' || !(flags = strchr(line, '[')))
			continue;
		event = flags - 1;
		while (event > line && *event == ' ')
			event--;
		while (event > line && *event != '-')
			event--;
		pid = atoi(event + 1);
		if (sscanf(flags, "[%d]", &cpu) != 1)
			continue;
		flags = strchr(flags, ']') + 2;
		when = strtod(flags + strcspn(flags, " "), &event);
		if (*event != ':' || pid < 0 || pid >= 4096)
			die("a line of the trace has another form");
		event += 2;
		if (!strstr(event, "high_work_func"))
			continue;
		if (!strncmp(event, "workqueue_execute_start", 23)) {
			w.runs++;
			w.late += when > mark;
			began[pid] = when;
		} else if (!strncmp(event, "workqueue_execute_end", 21)) {
			w.busy += began[pid] ? when - began[pid] : 0;
			began[pid] = 0;
		} else if (!strncmp(event, "workqueue_queue_work", 20)) {
			w.queued++;
			if (strchr("hHsZz", flags[2]))
				w.by_irq++;
			else if (began[pid])
				w.self++;
			else if (!strncmp(line + strspn(line, " "), "probe", 5))
				w.by_user++;
			else
				w.by_kthread++;
		}
	}
	fclose(f);
	return w;
}

/* The end of a test: usage stands still for a second, or LIMIT is over. */
static void settle(const char *cg, double limit)
{
	double end = now() + limit;
	long last = -1, value;
	int same = 0;

	while (now() < end && same < 10) {
		usleep(100000);
		value = cg_get(cg, "memory.current", NULL);
		same = value == last ? same + 1 : 0;
		last = value;
	}
}

static void result(const char *name, const char *cg, long high, double ms,
		   double mark)
{
	struct work w = trace_read(mark);

	printf("memcg-high: result %s high_kb=%ld current_kb=%ld events_high=%ld events_max=%ld zswpout=%ld ms=%.0f queued=%ld self=%ld by_irq=%ld by_kthread=%ld by_user=%ld runs=%ld runs_after=%ld busy_ms=%.0f\n",
	       name, high / 1024, cg_get(cg, "memory.current", NULL) / 1024,
	       cg_get(cg, "memory.events", "high"),
	       cg_get(cg, "memory.events", "max"),
	       cg_get(cg, "memory.stat", "zswpout"), ms, w.queued, w.self,
	       w.by_irq, w.by_kthread, w.by_user, w.runs, w.late,
	       w.busy * 1000);
	fflush(stdout);
}

/* local, and the child of max, which passes a pointer to ask for noise */

static void toucher(struct child *c, void *arg)
{
	size_t size = 48 * MB, i;
	char *p = area(size);

	hear(c->go[0]);
	for (i = 0; i < size; i += PAGE)
		if (arg)
			noise(p + i, PAGE);
		else
			memset(p + i, 1 + i / PAGE % 100, 64);
	tell(c->done[1]);
	hear(c->go[0]);
}

static void test_local(void)
{
	struct child c;
	double t;

	cg_make("local");
	cg_put("local", "memory.high", "%lu", 16 * MB);
	c = start("local", toucher, NULL);
	trace_start();
	t = now();
	step(&c);
	t = now() - t;
	settle("local", 10);
	result("local", "local", 16 * MB, t * 1000, now());
	finish(&c);
}

static void test_max(void)
{
	struct child c;
	double t;

	cg_make("max");
	cg_put("max", "cgroup.subtree_control", "+memory");
	cg_make("max/child");
	cg_put("max", "memory.max", "%lu", 24 * MB);
	/* Without this, zswap at one page for a page never gets below it. */
	cg_put("max", "memory.zswap.max", "%lu", 8 * MB);
	c = start("max/child", toucher, "noise");
	trace_start();
	t = now();
	step(&c);
	t = now() - t;
	settle("max", 10);
	result("max", "max", 24 * MB, t * 1000, now());
	printf("memcg-high: max oom_kill=%ld\n",
	       cg_get("max", "memory.events", "oom_kill"));
	finish(&c);
}

/* khugepaged */

#define SPARSE (64 * MB)

/* Fill the first half of each huge page, with small pages. */
static void sparse(struct child *c, void *arg)
{
	char *p = area(SPARSE);
	size_t i;

	(void)arg;
	for (i = 0; i < SPARSE; i += HUGE)
		noise(p + i, HUGE / 2);
	tell(c->done[1]);
	hear(c->go[0]);
	if (madvise(p, SPARSE, MADV_HUGEPAGE))
		_exit(4);
	tell(c->done[1]);
	hear(c->go[0]);
}

static void test_khugepaged(void)
{
	long high = 40 * MB, before, collapsed = 0, last = 0;
	struct child c;
	double t, end;
	char x;

	cg_make("khugepaged");
	cg_put("khugepaged", "memory.high", "%ld", high);
	/*
	 * A pass does not look at the sleep interval, and the default pass
	 * covers eight huge pages. One page per pass, then a second of sleep,
	 * so this loop can stop the thread before the next pass.
	 */
	put(THP "/khugepaged/pages_to_scan", "512");
	put(THP "/khugepaged/scan_sleep_millisecs", "1000");
	c = start("khugepaged", sparse, NULL);
	if (read(c.done[0], &x, 1) != 1)
		die("the sparse child died");
	before = cg_get("khugepaged", "memory.current", NULL);
	trace_start();
	t = now();
	step(&c);
	/*
	 * The task is asleep from here on. Only khugepaged charges. Reclaim
	 * clears the accessed bits that khugepaged wants to see, so it may
	 * leave some of the memory alone.
	 */
	end = t + 10;
	while (now() < end && collapsed < (long)(SPARSE / HUGE)) {
		long current;

		usleep(20000);
		collapsed = cg_get("khugepaged", "memory.stat",
				   "thp_collapse_alloc");
		current = cg_get("khugepaged", "memory.current", NULL);
		if (collapsed != last)
			end = now() + 10;
		last = collapsed;
		/*
		 * high_work frees one batch and does not throttle this
		 * kernel thread. Stop before the next pass. The pass already
		 * running finishes one huge page.
		 */
		if (current > high) {
			put(THP "/khugepaged/scan_sleep_millisecs", "3600000");
			put(THP "/khugepaged/alloc_sleep_millisecs", "3600000");
			break;
		}
	}
	put(THP "/khugepaged/scan_sleep_millisecs", "3600000");
	put(THP "/khugepaged/alloc_sleep_millisecs", "3600000");
	t = now();
	settle("khugepaged", 20);
	printf("memcg-high: khugepaged before_kb=%ld collapsed=%ld\n",
	       before / 1024, collapsed);
	result("khugepaged", "khugepaged", high, 0, t);
	finish(&c);
}

/* loop */

/* A kernel without 0075 sleeps for some seconds for each MB. */
#define LOOPED (32 * MB)

static void direct(struct child *c, void *arg)
{
	char *p = area(HUGE);
	size_t i;
	int fd = open("/dev/loop0", O_WRONLY | O_DIRECT);

	(void)arg;
	if (fd < 0)
		_exit(4);
	noise(p, HUGE);
	hear(c->go[0]);
	for (i = 0; i < LOOPED; i += MB) {
		/* Other data each time, or it is one page for the page cache. */
		noise(p, MB);
		if (write(fd, p, MB) != (ssize_t)MB)
			_exit(5);
	}
	tell(c->done[1]);
	hear(c->go[0]);
}

static void test_loop(void)
{
	int file = open("/tmp/disk", O_RDWR | O_CREAT, 0600);
	int dev = open("/dev/loop0", O_RDWR);
	struct child c;
	double t, mark;

	if (file < 0 || ftruncate(file, LOOPED) || dev < 0 ||
	    ioctl(dev, LOOP_SET_FD, file))
		die("loop device");
	cg_make("loop");
	cg_put("loop", "memory.high", "%lu", 16 * MB);
	c = start("loop", direct, NULL);
	trace_start();
	t = now();
	step(&c);
	mark = now();
	t = mark - t;
	settle("loop", 20);
	result("loop", "loop", 16 * MB, t * 1000, mark);
	finish(&c);
	ioctl(dev, LOOP_CLR_FD, 0);
	close(dev);
	close(file);
	unlink("/tmp/disk");
}

/* remote, burst and caller */

struct target {
	pid_t pid;
	char *to;
	size_t size;
	int own, paced;
};

/*
 * One page of each huge page makes the page tables and the anon_vma. The first
 * task that faults pays for them, and here the writer must pay for nothing.
 */
static void victim(struct child *c, void *arg)
{
	struct target *t = arg;
	size_t i;

	for (i = 0; i < t->size; i += HUGE)
		t->to[i] = 1;
	tell(c->done[1]);
	hear(c->go[0]);
}

static void writer(struct child *c, void *arg)
{
	size_t i, chunk = 256 << 10;
	struct target *t = arg;
	char *p = area(HUGE), *own;
	struct iovec from, to;

	memset(p, 0, HUGE);
	if (t->paced)
		for (i = 0; i < chunk; i += PAGE)
			memset(p + i, 1 + i / PAGE, 64);
	if (t->own) {
		own = area(24 * MB);
		noise(own, 24 * MB);
	}
	hear(c->go[0]);
	tell(c->done[1]);
	hear(c->go[0]);
	for (i = 0; i < t->size; i += chunk) {
		if (t->paced)
			usleep(50000);
		else
			noise(p, chunk);
		from.iov_base = p;
		from.iov_len = chunk;
		to.iov_base = t->to + i;
		to.iov_len = chunk;
		if (process_vm_writev(t->pid, &from, 1, &to, 1, 0) !=
		    (ssize_t)chunk)
			_exit(5);
	}
	tell(c->done[1]);
	hear(c->go[0]);
}

/* The victim inherits the empty area, so both know its address. */
static void test_remote(const char *name, size_t size, long high, int own,
			int paced)
{
	struct target t = { .size = size, .own = own, .paced = paced };
	struct child v, w;
	double begin, mark;
	char from[64], x;
	long events;

	snprintf(from, sizeof(from), "%s-writer", name);
	cg_make(name);
	cg_make(from);
	cg_put(name, "memory.high", "%ld", high);
	t.to = area(size);
	v = start(name, victim, &t);
	if (read(v.done[0], &x, 1) != 1)
		die("the victim died");
	t.pid = v.pid;
	if (own)
		cg_put(from, "memory.swap.max", "0");
	w = start(from, writer, &t);
	step(&w);
	if (own)
		cg_put(from, "memory.high", "%lu", 12 * MB);
	events = cg_get(from, "memory.events", "high");
	trace_start();
	begin = now();
	step(&w);
	mark = now();
	settle(name, 20);
	result(name, name, high, (mark - begin) * 1000, mark);
	printf("memcg-high: %s writer_current_kb=%ld writer_events_high=%ld\n",
	       name, cg_get(from, "memory.current", NULL) / 1024,
	       cg_get(from, "memory.events", "high") - events);
	finish(&w);
	finish(&v);
}

int main(void)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	signal(SIGPIPE, SIG_IGN);
	cg_put("", "cgroup.subtree_control", "+memory +io");

	/* Huge pages come from khugepaged only, and it does not wait. */
	put(THP "/enabled", "madvise");
	put(THP "/khugepaged/scan_sleep_millisecs", "0");
	put(THP "/khugepaged/alloc_sleep_millisecs", "0");
	put(THP "/khugepaged/max_ptes_none", "511");
	put(THP "/khugepaged/max_ptes_swap", "0");

	put(TR "/buffer_size_kb", "8192");
	put(TR "/events/workqueue/workqueue_queue_work/filter",
	    "function.function == high_work_func");
	put(TR "/events/workqueue/workqueue_execute_start/filter",
	    "function.function == high_work_func");
	put(TR "/events/workqueue/workqueue_execute_end/filter",
	    "function.function == high_work_func");
	put(TR "/events/workqueue/workqueue_queue_work/enable", "1");
	put(TR "/events/workqueue/workqueue_execute_start/enable", "1");
	put(TR "/events/workqueue/workqueue_execute_end/enable", "1");
	put(TR "/trace_clock", "mono");

	test_local();
	test_khugepaged();
	test_loop();
	test_remote("remote", 32 * MB, 16 * MB, 0, 1);
	test_remote("burst", 64 * MB, 16 * MB, 0, 0);
	test_remote("caller", 4 * MB, 1 * MB, 1, 0);
	test_max();
	printf("memcg-high: ok\n");
	return 0;
}
