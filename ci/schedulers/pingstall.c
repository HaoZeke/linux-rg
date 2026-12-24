/* Two threads hand a byte through two pipes. After 2000 trips on CPU X they
 * may use X and Y. Thread C, pinned to X, sleeps 1 ms and records the wait.
 * pingstall X Y SECONDS. X and Y share an LLC and are not SMT siblings.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
static int X, Y, SECS, ab[2], ba[2];
static atomic_long trips, on_x, on_y, on_other;
static atomic_long c_wakes, c_max_late_us, c_late_10ms, c_late_1s;
static atomic_int stop, widened;
static long now_us(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000L + ts.tv_nsec / 1000;
}
static void pin(int a, int b) {
	cpu_set_t set;
	CPU_ZERO(&set); CPU_SET(a, &set);
	if (b >= 0) CPU_SET(b, &set);
	if (sched_setaffinity(0, sizeof set, &set)) perror("sched_setaffinity");
}
static void where(void) {
	int cpu = sched_getcpu();
	if (cpu == X) on_x++; else if (cpu == Y) on_y++; else on_other++;
}
static void *pa(void *arg) {
	char token = 0; long n = 0;
	(void)arg; pin(X, -1);
	while (!stop) {
		if (n == 2000) pin(X, Y);
		if (write(ab[1], &token, 1) != 1 || read(ba[0], &token, 1) != 1) break;
		trips++; n++;
		if ((n & 255) == 0) where();
	}
	return NULL;
}
static void *pb(void *arg) {
	char token; long n = 0;
	(void)arg; pin(X, -1);
	while (!stop) {
		if (read(ab[0], &token, 1) != 1) break;
		n++;
		if (n == 2000) { pin(X, Y); widened = 1; }
		if (write(ba[1], &token, 1) != 1) break;
	}
	return NULL;
}
static void *pc(void *arg) {
	(void)arg; pin(X, -1);
	while (!stop) {
		struct timespec delay = {0, 1000000};
		long start = now_us(), late;
		nanosleep(&delay, NULL);
		late = now_us() - start - 1000;
		c_wakes++;
		if (late > c_max_late_us) c_max_late_us = late;
		if (late > 10000) c_late_10ms++;
		if (late > 1000000) { c_late_1s++; printf("C ran %.3f s late\n", late / 1e6); fflush(stdout); }
	}
	return NULL;
}
int main(int argc, char **argv) {
	pthread_t thread_a, thread_b, thread_c;
	long end, last_trips = 0, last_wakes = 0;
	if (argc != 4) return 2;
	X = atoi(argv[1]); Y = atoi(argv[2]); SECS = atoi(argv[3]);
	if (pipe(ab) || pipe(ba)) return 1;
	pthread_create(&thread_b, NULL, pb, NULL);
	pthread_create(&thread_a, NULL, pa, NULL);
	while (!widened) usleep(1000);
	usleep(100000);
	pthread_create(&thread_c, NULL, pc, NULL);
	printf("pair on {%d,%d} after 2000 trips pinned to %d; C pinned to %d\n", X, Y, X, X);
	printf("sec  trips/s  pair@X  pair@Y  pair@other  C_wakes/s  C_max_late_us\n");
	end = now_us() + (long)SECS * 1000000L;
	for (int sec = 1; now_us() < end; sec++) {
		long seen, wakes;
		sleep(1); seen = trips; wakes = c_wakes;
		printf("%3d %8ld %7ld %7ld %11ld %10ld %14ld\n", sec, seen - last_trips,
		       (long)on_x, (long)on_y, (long)on_other, wakes - last_wakes, (long)c_max_late_us);
		fflush(stdout); last_trips = seen; last_wakes = wakes;
	}
	stop = 1;
	printf("SUMMARY trips=%ld pair_samples X=%ld Y=%ld other=%ld C_wakes=%ld "
	       "C_max_late_us=%ld C_late>10ms=%ld C_late>1s=%ld\n",
	       (long)trips, (long)on_x, (long)on_y, (long)on_other, (long)c_wakes,
	       (long)c_max_late_us, (long)c_late_10ms, (long)c_late_1s);
	fflush(stdout);
	_exit(0);
}
