/* How long a waiting thread takes to run after another CPU wakes it.
 *
 * linux-rg-wake WAKER SLEEPER GAP_US PAUSE_US PERCENT SECONDS
 *
 * The thread on CPU WAKER writes the time into a pipe, and the thread on CPU
 * SLEEPER reads it and compares it with its own clock. PERCENT of the writes
 * come GAP_US after the last one and the others PAUSE_US after it, in an order
 * that is irregular and the same in each run. No timer announces these wakeups
 * to the idle governor of SLEEPER. It learns that most come soon, and is wrong
 * in each pause.
 *
 * With WAKER equal to SLEEPER there is no pipe. One thread sleeps until a timer
 * and measures how late it runs.
 *
 * Prints one JSON line after SECONDS.
 */
#define _GNU_SOURCE
#include <err.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/prctl.h>
#include <time.h>
#include <unistd.h>

static int ends[2];
static uint32_t *late_ns;
static size_t room, count;

static int64_t now_ns(void)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return now.tv_sec * 1000000000LL + now.tv_nsec;
}

static void sleep_until(int64_t ns)
{
	struct timespec at = { ns / 1000000000LL, ns % 1000000000LL };

	clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &at, NULL);
}

static void pin(int cpu)
{
	cpu_set_t one;

	CPU_ZERO(&one);
	CPU_SET(cpu, &one);
	if (sched_setaffinity(0, sizeof(one), &one))
		err(1, "CPU %d", cpu);
	/* The slack of 50 us would blur the gaps. */
	prctl(PR_SET_TIMERSLACK, 1);
}

static void record(int64_t since)
{
	int64_t late = now_ns() - since;

	if (count < room)
		late_ns[count++] = late < 0 ? 0 : late > UINT32_MAX ? UINT32_MAX : late;
}

static void *sleeper(void *arg)
{
	int64_t written;

	pin(*(int *)arg);
	while (read(ends[0], &written, sizeof(written)) == sizeof(written))
		record(written);
	return NULL;
}

static int by_value(const void *a, const void *b)
{
	uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;

	return (x > y) - (x < y);
}

int main(int argc, char **argv)
{
	int64_t next, end, written, gap_ns, pause_ns;
	int waker, other, percent;
	pthread_t thread;
	double seconds;
	long pauses = 0;

	if (argc != 7)
		errx(2, "usage: linux-rg-wake WAKER SLEEPER GAP_US PAUSE_US PERCENT SECONDS");
	waker = atoi(argv[1]);
	other = atoi(argv[2]);
	gap_ns = atol(argv[3]) * 1000;
	pause_ns = atol(argv[4]) * 1000;
	percent = atoi(argv[5]);
	seconds = atof(argv[6]);
	if (gap_ns <= 0 || pause_ns < gap_ns || percent < 0 || percent > 100 || seconds <= 0)
		errx(2, "a number is out of range");
	room = seconds * 1e9 / gap_ns + 16;
	late_ns = calloc(room, sizeof(*late_ns));
	if (!late_ns || pipe(ends))
		err(1, "cannot start");
	if (waker != other && pthread_create(&thread, NULL, sleeper, &other))
		errx(1, "pthread_create failed");
	pin(waker);

	next = now_ns();
	end = next + seconds * 1e9;
	srandom(1);
	while (next < end) {
		if (random() % 100 < percent) {
			next += gap_ns;
		} else {
			next += pause_ns;
			pauses++;
		}
		sleep_until(next);
		if (waker == other) {
			record(next);
			continue;
		}
		written = now_ns();
		if (write(ends[1], &written, sizeof(written)) != sizeof(written))
			err(1, "write");
	}
	close(ends[1]);
	if (waker != other)
		pthread_join(thread, NULL);
	if (!count)
		errx(1, "no wakeup");

	qsort(late_ns, count, sizeof(*late_ns), by_value);
	printf("{\"wakeups\": %zu, \"pauses\": %ld, \"wake_us_p50\": %.1f, "
	       "\"wake_us_p90\": %.1f, \"wake_us_p99\": %.1f}\n",
	       count, pauses, late_ns[count / 2] / 1e3,
	       late_ns[count * 9 / 10] / 1e3, late_ns[count * 99 / 100] / 1e3);
	return 0;
}
