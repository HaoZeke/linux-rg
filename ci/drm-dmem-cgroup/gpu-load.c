/*
 * A client of the mock GPU of modules/mock_gpu.c.
 *
 *   gpu-load now              prints the time in seconds
 *   gpu-load until TIME       waits for that time
 *   gpu-load stop NODE        lets insmod of mock_gpu.ko return
 *   gpu-load hog NODE START SECONDS JOB_US DEPTH [LEAD]
 *       keeps DEPTH jobs of JOB_US in the queue
 *   gpu-load broken NODE START SECONDS JOB_US DEPTH [LEAD]
 *       the same, and after each job comes one that fails or has nothing to do
 *   gpu-load frames NODE START SECONDS JOB_US JOBS PERIOD_US [LEAD]
 *       queues JOBS jobs of JOB_US each PERIOD_US, like a game or a compositor
 *
 * NODE is a path, or the number of a file that is open. The clients wait for
 * START, so that they all load the GPU for the same SECONDS. gpu_ms is how long
 * the jobs that finished in that time ran on the GPU, wait_* is how long a job
 * was in the queue, and frame_* is how long all jobs of a frame took.
 *
 * With LEAD a client starts that many seconds before START. What finishes until
 * START is in none of the results, and a frame has only one job until then.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include "mock-gpu.h"

#define MAX_SAMPLES 100000
#define NSEC 1000000000LL

struct samples {
	double ms[MAX_SAMPLES];
	int nr;
};

static struct samples waits, frames;
static long long start, end;
static int gpu;

static void die(const char *what)
{
	fprintf(stderr, "gpu-load: %s: %s\n", what, strerror(errno));
	exit(1);
}

static long long now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * NSEC + t.tv_nsec;
}

static void sleep_until(long long ns)
{
	struct timespec t = { ns / NSEC, ns % NSEC };

	while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL))
		;
}

static void add(struct samples *s, double ns)
{
	if (s->nr < MAX_SAMPLES)
		s->ms[s->nr++] = ns / 1e6;
}

static int compare(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;

	return (x > y) - (x < y);
}

static double quantile(struct samples *s, double q)
{
	if (!s->nr)
		return 0;
	qsort(s->ms, s->nr, sizeof(*s->ms), compare);
	return s->ms[(int)(q * (s->nr - 1) + 0.5)];
}

static unsigned int submit(unsigned int us, unsigned int kind)
{
	struct mock_gpu_submit s = { .duration_us = us, .kind = kind };

	if (ioctl(gpu, DRM_IOCTL_MOCK_GPU_SUBMIT, &s))
		die("submit");
	return s.job;
}

/* Returns for how long the job ran between start and end. */
static long long wait_job(unsigned int job)
{
	struct mock_gpu_wait w = { .job = job };
	long long t;

	if (ioctl(gpu, DRM_IOCTL_MOCK_GPU_WAIT, &w))
		die("wait");
	t = now();
	if (t >= start)
		add(&waits, w.queued_ns);
	return t >= start && t < end ? w.ran_ns : 0;
}

static unsigned int kind_of(unsigned int job, int broken)
{
	if (!broken || job % 2 == 0)
		return MOCK_GPU_RUNS;
	return job % 4 == 1 ? MOCK_GPU_FAILS : MOCK_GPU_SKIPS;
}

static long long hog(unsigned int us, unsigned int depth, int broken)
{
	unsigned int i, nr, first = 0;
	long long sum = 0;

	for (nr = 0; nr < depth; nr++)
		first = submit(us, kind_of(nr, broken)) - nr;
	for (;;) {
		sum += wait_job(first++);
		if (now() >= end)
			break;
		submit(us, kind_of(nr++, broken));
	}
	for (i = 1; i < depth; i++)
		wait_job(first++);
	return sum;
}

static long long run_frames(long long next, unsigned int us, unsigned int jobs,
			    long long period)
{
	unsigned int i, nr, first;
	long long t, sum = 0;

	while (next < end) {
		sleep_until(next);
		t = now();
		nr = t < start ? 1 : jobs;
		first = submit(us, MOCK_GPU_RUNS);
		for (i = 1; i < nr; i++)
			submit(us, MOCK_GPU_RUNS);
		for (i = 0; i < nr; i++)
			sum += wait_job(first + i);
		if (now() >= start)
			add(&frames, now() - t);
		/* A frame that is late does not make the next ones pile up. */
		do
			next += period;
		while (next < now());
	}
	return sum;
}

int main(int argc, char **argv)
{
	int broken, is_frames;
	long long sum, first;
	char *rest;

	if (argc == 2 && !strcmp(argv[1], "now")) {
		printf("%lld\n", now() / NSEC);
		return 0;
	}
	if (argc < 3)
		return 2;
	if (!strcmp(argv[1], "until")) {
		sleep_until(atoll(argv[2]) * NSEC);
		return 0;
	}

	gpu = strtol(argv[2], &rest, 10);
	if (*rest)
		gpu = open(argv[2], O_RDWR | O_CLOEXEC);
	if (gpu < 0)
		die(argv[2]);
	if (!strcmp(argv[1], "stop"))
		return ioctl(gpu, DRM_IOCTL_MOCK_GPU_STOP) ? 1 : 0;

	broken = !strcmp(argv[1], "broken");
	is_frames = !strcmp(argv[1], "frames");
	if (!broken && !is_frames && strcmp(argv[1], "hog"))
		return 2;
	if (argc < 7 + is_frames || argc > 8 + is_frames)
		return 2;

	start = atoll(argv[3]) * NSEC;
	end = start + atoll(argv[4]) * NSEC;
	first = start;
	if (argc == 8 + is_frames)
		first -= atoll(argv[7 + is_frames]) * NSEC;
	sleep_until(first);

	if (is_frames)
		sum = run_frames(first, atoi(argv[5]), atoi(argv[6]),
				 atoll(argv[7]) * 1000);
	else
		sum = hog(atoi(argv[5]), atoi(argv[6]), broken);

	printf("gpu_ms=%lld wait_median_ms=%.2f wait_p95_ms=%.2f",
	       sum / 1000000, quantile(&waits, 0.5), quantile(&waits, 0.95));
	if (is_frames)
		printf(" frames=%d frame_median_ms=%.2f frame_p95_ms=%.2f",
		       frames.nr, quantile(&frames, 0.5),
		       quantile(&frames, 0.95));
	printf("\n");
	return 0;
}
