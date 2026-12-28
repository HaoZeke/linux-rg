/* Pin one thread to CPU 1, sleep so that CPU enters poll idle, then spin
 * in userspace for one second. The thread on CPU 0 reads CPU 1's local
 * timer from /proc/interrupts at three edges and not during the spin:
 *
 *   the sleep starts, the thread is back in userspace, the spin ends.
 *
 * The unpatched kernel restarts the tick for polling idle, so the count
 * advances about once a millisecond while the thread is asleep. The
 * patched kernel leaves that tick stopped. Neither kernel is required to
 * keep the tick running through the userspace spin: the first interrupt
 * after idle exit stops it.
 *
 *   poll-tick new    the sleep adds only a few interrupts
 *   poll-tick old    the sleep adds the tick
 */
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum {
	PHASE_INIT = 0,
	PHASE_SLEEP = 1,
	PHASE_AWAKE = 2,
	PHASE_DONE = 3
};

struct shared {
	atomic_int phase;
	atomic_int ack;
};

static void die(const char *what)
{
	printf("FAIL %s: %s\n", what, strerror(errno));
	fflush(stdout);
	exit(1);
}

static int pin(int cpu)
{
	cpu_set_t set;

	CPU_ZERO(&set);
	CPU_SET(cpu, &set);
	return sched_setaffinity(0, sizeof(set), &set);
}

static void relax(void)
{
	__asm__ __volatile__("pause" ::: "memory");
}

static int loc_cpu(int cpu, long *out, char *raw, size_t rawlen)
{
	FILE *fp;
	char line[4096];

	fp = fopen("/proc/interrupts", "r");
	if (!fp)
		return -1;
	while (fgets(line, sizeof(line), fp)) {
		char *p = line;
		int col = 0;
		int found = 0;

		while (*p == ' ' || *p == '\t')
			p++;
		if (strncmp(p, "LOC:", 4) != 0)
			continue;
		if (raw && rawlen) {
			size_t n = strcspn(line, "\r\n");

			if (n >= rawlen)
				n = rawlen - 1;
			memcpy(raw, line, n);
			raw[n] = '\0';
		}
		p += 4;
		while (*p) {
			char *end;
			long val;

			while (*p == ' ' || *p == '\t')
				p++;
			if (*p < '0' || *p > '9')
				break;
			errno = 0;
			val = strtol(p, &end, 10);
			if (end == p || errno)
				break;
			if (col == cpu) {
				*out = val;
				found = 1;
			}
			col++;
			p = end;
		}
		fclose(fp);
		return found ? 0 : -1;
	}
	fclose(fp);
	return -1;
}

static int cpu_idle_jiffies(int cpu, long *out)
{
	FILE *fp;
	char line[512];
	char key[16];
	int n;

	n = snprintf(key, sizeof(key), "cpu%d ", cpu);
	if (n < 0 || (size_t)n >= sizeof(key))
		return -1;
	fp = fopen("/proc/stat", "r");
	if (!fp)
		return -1;
	while (fgets(line, sizeof(line), fp)) {
		char *p;
		int field;

		if (strncmp(line, key, (size_t)n) != 0)
			continue;
		p = line + n;
		for (field = 0; field < 4; field++) {
			char *end;
			long val;

			while (*p == ' ' || *p == '\t')
				p++;
			errno = 0;
			val = strtol(p, &end, 10);
			if (end == p || errno) {
				fclose(fp);
				return -1;
			}
			if (field == 3)
				*out = val;
			p = end;
		}
		fclose(fp);
		return 0;
	}
	fclose(fp);
	return -1;
}

static int wait_phase(struct shared *sh, int phase)
{
	struct timespec watch, now;

	if (clock_gettime(CLOCK_MONOTONIC, &watch) != 0)
		return -1;
	for (;;) {
		double elapsed;

		if (atomic_load_explicit(&sh->phase, memory_order_acquire) >= phase)
			return 0;
		if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
			return -1;
		elapsed = (double)(now.tv_sec - watch.tv_sec);
		elapsed += (double)(now.tv_nsec - watch.tv_nsec) / 1000000000.0;
		if (elapsed > 5.0)
			return -1;
		relax();
	}
}

static void spin_one_second(void)
{
	struct timespec start, now;
	unsigned int n;

	if (clock_gettime(CLOCK_MONOTONIC, &start) != 0)
		die("clock_gettime");
	n = 0;
	for (;;) {
		double elapsed;

		if ((++n & 1023) != 0) {
			relax();
			continue;
		}
		if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
			die("clock_gettime");
		elapsed = (double)(now.tv_sec - start.tv_sec);
		elapsed += (double)(now.tv_nsec - start.tv_nsec) / 1000000000.0;
		if (elapsed >= 1.0)
			return;
	}
}

static int child_main(struct shared *sh)
{
	struct timespec sl = { .tv_sec = 0, .tv_nsec = 500000000 };

	if (pin(1) != 0)
		die("pin cpu 1");
	if (sched_getcpu() != 1) {
		printf("FAIL child on cpu %d\n", sched_getcpu());
		return 1;
	}
	atomic_store_explicit(&sh->phase, PHASE_SLEEP, memory_order_release);
	if (nanosleep(&sl, NULL) != 0)
		die("nanosleep");
	atomic_store_explicit(&sh->phase, PHASE_AWAKE, memory_order_release);
	while (atomic_load_explicit(&sh->ack, memory_order_acquire) == 0)
		relax();
	spin_one_second();
	atomic_store_explicit(&sh->phase, PHASE_DONE, memory_order_release);
	return 0;
}

int main(int argc, char **argv)
{
	struct shared *sh;
	const char *mode;
	pid_t pid, got;
	int status;
	long idle_before = -1, idle_after = -1;
	long loc_idle = -1, loc_wake = -1, loc_end = -1;
	long idle_delta, spin_delta;
	char raw_wake[512], raw_end[512];

	if (argc != 2 || (strcmp(argv[1], "new") != 0 && strcmp(argv[1], "old") != 0)) {
		printf("FAIL usage: poll-tick new|old\n");
		return 1;
	}
	mode = argv[1];
	sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE,
		  MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (sh == MAP_FAILED)
		die("mmap");
	atomic_store_explicit(&sh->phase, PHASE_INIT, memory_order_relaxed);
	atomic_store_explicit(&sh->ack, 0, memory_order_relaxed);
	if (pin(0) != 0)
		die("pin cpu 0");
	if (sched_getcpu() != 0) {
		printf("FAIL parent on cpu %d\n", sched_getcpu());
		return 1;
	}

	pid = fork();
	if (pid < 0)
		die("fork");
	if (pid == 0)
		return child_main(sh);

	if (wait_phase(sh, PHASE_SLEEP) != 0) {
		printf("FAIL child did not sleep\n");
		return 1;
	}
	if (cpu_idle_jiffies(1, &idle_before) != 0)
		die("idle before");
	if (loc_cpu(1, &loc_idle, NULL, 0) != 0)
		die("loc idle");
	if (wait_phase(sh, PHASE_AWAKE) != 0) {
		printf("FAIL child did not wake\n");
		return 1;
	}
	if (loc_cpu(1, &loc_wake, raw_wake, sizeof(raw_wake)) != 0)
		die("loc wake");
	if (cpu_idle_jiffies(1, &idle_after) != 0)
		die("idle after");
	atomic_store_explicit(&sh->ack, 1, memory_order_release);
	if (wait_phase(sh, PHASE_DONE) != 0) {
		printf("FAIL child did not finish the spin\n");
		return 1;
	}
	if (loc_cpu(1, &loc_end, raw_end, sizeof(raw_end)) != 0)
		die("loc end");
	got = waitpid(pid, &status, 0);
	if (got != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		printf("FAIL child status %d\n", status);
		return 1;
	}

	idle_delta = loc_wake - loc_idle;
	spin_delta = loc_end - loc_wake;
	printf("idle-jiffies %ld %ld\n", idle_before, idle_after);
	printf("loc-idle-start %ld\n", loc_idle);
	printf("loc-idle-delta %ld\n", idle_delta);
	printf("loc-line-wake %s\n", raw_wake);
	printf("loc-line-end %s\n", raw_end);
	printf("loc-cpu1-wake %ld\n", loc_wake);
	printf("loc-cpu1-end %ld\n", loc_end);
	printf("loc-cpu1-delta %ld\n", spin_delta);
	fflush(stdout);

	if (idle_after <= idle_before) {
		printf("FAIL cpu 1 did not go idle (%ld to %ld)\n",
		       idle_before, idle_after);
		return 1;
	}
	if (strcmp(mode, "new") == 0) {
		if (idle_delta > 30) {
			printf("FAIL new kernel idle delta %ld, want at most 30\n",
			       idle_delta);
			return 1;
		}
	} else if (idle_delta < 200) {
		printf("FAIL old kernel idle delta %ld, want the tick\n",
		       idle_delta);
		return 1;
	}
	printf("poll-tick %s idle %ld spin %ld\n", mode, idle_delta, spin_delta);
	return 0;
}
