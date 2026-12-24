/*
 * pingstall: two threads A and B hand a byte back and forth through two pipes,
 * so every wake-up is a sync wake-up. For the first 2000 round trips both are
 * pinned to CPU X, which makes X their previous CPU. After that they may use X
 * and Y. A third thread C is pinned to X, sleeps 1 ms in a loop and records how
 * late each wake-up runs.
 *
 * Prints one line per second and a summary line. While C is starved, its
 * C_wakes/s column stays at 0.
 *
 * usage: pingstall X Y SECONDS   (X and Y in one LLC, not SMT siblings)
 * build: gcc -O2 -pthread -o pingstall pingstall.c
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static int X, Y, SECS;
static int ab[2], ba[2];
static atomic_long trips, on_x, on_y, on_other;
static atomic_long c_wakes, c_max_late_us, c_late_10ms, c_late_1s;
static atomic_int stop, widened;

static long now_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000L + ts.tv_nsec / 1000;
}

static void pin(int a, int b)
{
	cpu_set_t s;

	CPU_ZERO(&s);
	CPU_SET(a, &s);
	if (b >= 0)
		CPU_SET(b, &s);
	if (sched_setaffinity(0, sizeof(s), &s))
		perror("sched_setaffinity");
}

static void where(void)
{
	int c = sched_getcpu();

	if (c == X)
		on_x++;
	else if (c == Y)
		on_y++;
	else
		on_other++;
}

/* A: writes the token, then waits for it to come back */
static void *pa(void *arg)
{
	char t = 0;
	long n = 0;

	(void)arg;
	pin(X, -1);
	while (!stop) {
		if (n == 2000)
			pin(X, Y);
		if (write(ab[1], &t, 1) != 1 || read(ba[0], &t, 1) != 1)
			break;
		trips++;
		n++;
		if ((n & 255) == 0)
			where();
	}
	return NULL;
}

/* B: waits for the token, then sends it back */
static void *pb(void *arg)
{
	char t;
	long n = 0;

	(void)arg;
	pin(X, -1);
	while (!stop) {
		if (read(ab[0], &t, 1) != 1)
			break;
		n++;
		if (n == 2000) {
			pin(X, Y);
			widened = 1;
		}
		if (write(ba[1], &t, 1) != 1)
			break;
	}
	return NULL;
}

/* C: pinned to X, sleeps 1 ms and measures how late it runs */
static void *pc(void *arg)
{
	(void)arg;
	pin(X, -1);
	while (!stop) {
		struct timespec d = { 0, 1000000 };
		long t0 = now_us(), late;

		nanosleep(&d, NULL);
		late = now_us() - t0 - 1000;
		c_wakes++;
		if (late > c_max_late_us)
			c_max_late_us = late;
		if (late > 10000)
			c_late_10ms++;
		if (late > 1000000) {
			c_late_1s++;
			printf("C ran %.3f s late\n", late / 1e6);
			fflush(stdout);
		}
	}
	return NULL;
}

int main(int argc, char **argv)
{
	pthread_t a, b, c;
	long t_end, last_trips = 0, last_wakes = 0;

	if (argc != 4) {
		fprintf(stderr, "usage: pingstall X Y SECONDS\n");
		return 2;
	}
	X = atoi(argv[1]);
	Y = atoi(argv[2]);
	SECS = atoi(argv[3]);
	if (pipe(ab) || pipe(ba))
		return 1;
	pthread_create(&b, NULL, pb, NULL);
	pthread_create(&a, NULL, pa, NULL);
	while (!widened)
		usleep(1000);
	usleep(100000);
	pthread_create(&c, NULL, pc, NULL);
	printf("pair on {%d,%d} after 2000 trips pinned to %d; C pinned to %d\n", X, Y, X, X);
	printf("sec  trips/s  pair@X  pair@Y  pair@other  C_wakes/s  C_max_late_us\n");
	t_end = now_us() + SECS * 1000000L;
	for (int s = 1; now_us() < t_end; s++) {
		long tr, w;

		sleep(1);
		tr = trips;
		w = c_wakes;
		printf("%3d %8ld %7ld %7ld %11ld %10ld %14ld\n", s, tr - last_trips, (long)on_x, (long)on_y,
		       (long)on_other, w - last_wakes, (long)c_max_late_us);
		fflush(stdout);
		last_trips = tr;
		last_wakes = w;
	}
	stop = 1;
	printf("SUMMARY trips=%ld pair_samples X=%ld Y=%ld other=%ld C_wakes=%ld C_max_late_us=%ld "
	       "C_late>10ms=%ld C_late>1s=%ld\n", (long)trips, (long)on_x, (long)on_y, (long)on_other,
	       (long)c_wakes, (long)c_max_late_us, (long)c_late_10ms, (long)c_late_1s);
	fflush(stdout);
	_exit(0);
}
