/* What a desktop program does while something heavy runs beside it.
 *
 * Three threads wake 60 times a second, read pages of a mapped file and do a
 * fixed amount of work. Each thread walks through the whole file in four
 * seconds, so pages that reclaim took away come back from the disk and make
 * a frame late. The work is a chain of multiplications that depend on each
 * other: its time shows how fast the processor was that it ran on.
 *
 * linux-rg-frame FILE runs until SIGTERM or SIGINT and prints one JSON line.
 */
#define _GNU_SOURCE
#include <err.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define THREADS 3
#define PERIOD_NS 16666667L
#define FRAMES_PER_WALK 240
/* About 2.5 ms at 5 GHz. */
#define STEPS 4400000
/* A day. The kernel gives memory only to the samples that are written. */
#define MAX_FRAMES (24 * 3600 * 60)

struct worker {
	pthread_t thread;
	size_t first_page;
	size_t frames;
	uint32_t *wake_us;
	uint32_t *frame_us;
};

static atomic_bool stop;
static const volatile uint8_t *file;
static size_t pages, page_size;
static struct timespec start;

static uint32_t us_since(const struct timespec *planned)
{
	struct timespec now;
	int64_t ns;

	clock_gettime(CLOCK_MONOTONIC, &now);
	ns = (now.tv_sec - planned->tv_sec) * 1000000000L + now.tv_nsec - planned->tv_nsec;
	return ns > 0 ? (uint32_t)(ns / 1000) : 0;
}

static void *draw(void *arg)
{
	struct worker *w = arg;
	struct timespec planned = start;
	size_t per_frame = pages / FRAMES_PER_WALK + 1;
	size_t next = w->first_page;
	uint64_t x = 1;

	while (!stop && w->frames < MAX_FRAMES) {
		planned.tv_nsec += PERIOD_NS;
		if (planned.tv_nsec >= 1000000000L) {
			planned.tv_nsec -= 1000000000L;
			planned.tv_sec++;
		}
		clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &planned, NULL);
		w->wake_us[w->frames] = us_since(&planned);

		for (size_t i = 0; i < per_frame; i++)
			x += file[next++ % pages * page_size];
		for (int i = 0; i < STEPS; i++) {
			x = x * 6364136223846793005ULL + 1;
			/* Keeps the compiler from joining the steps. */
			__asm__ volatile("" : "+r"(x));
		}
		w->frame_us[w->frames++] = us_since(&planned);
	}
	return NULL;
}

static int by_value(const void *a, const void *b)
{
	uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;

	return (x > y) - (x < y);
}

/* Sorts the samples. */
static void print_times(const char *name, uint32_t *us, size_t n)
{
	qsort(us, n, sizeof(*us), by_value);
	printf("\"%s_p50\": %u, \"%s_p99\": %u, \"%s_p999\": %u, \"%s_max\": %u, ",
	       name, us[n / 2], name, us[n * 99 / 100], name, us[n * 999 / 1000], name, us[n - 1]);
}

int main(int argc, char **argv)
{
	struct worker workers[THREADS] = { 0 };
	size_t frames = 0, late = 0, very_late = 0;
	uint32_t *wake_us, *frame_us;
	struct rusage usage;
	struct stat st;
	sigset_t signals;
	int fd, sig;

	if (argc != 2)
		errx(2, "usage: linux-rg-frame FILE");
	fd = open(argv[1], O_RDONLY | O_CLOEXEC);
	if (fd < 0 || fstat(fd, &st))
		err(1, "%s", argv[1]);
	page_size = sysconf(_SC_PAGESIZE);
	pages = st.st_size / page_size;
	if (!pages)
		errx(1, "%s is shorter than a page", argv[1]);
	file = mmap(NULL, pages * page_size, PROT_READ, MAP_SHARED, fd, 0);
	if (file == MAP_FAILED)
		err(1, "mmap");
	/* Each page that is gone costs its own read. */
	madvise((void *)file, pages * page_size, MADV_RANDOM);

	/* The threads inherit the mask; only sigwait() below takes a signal. */
	sigemptyset(&signals);
	sigaddset(&signals, SIGTERM);
	sigaddset(&signals, SIGINT);
	pthread_sigmask(SIG_BLOCK, &signals, NULL);
	prctl(PR_SET_PDEATHSIG, SIGTERM);

	wake_us = calloc(THREADS * (size_t)MAX_FRAMES, sizeof(*wake_us));
	frame_us = calloc(THREADS * (size_t)MAX_FRAMES, sizeof(*frame_us));
	if (!wake_us || !frame_us)
		err(1, "calloc");
	clock_gettime(CLOCK_MONOTONIC, &start);
	for (int i = 0; i < THREADS; i++) {
		workers[i].first_page = i * (pages / THREADS);
		workers[i].wake_us = wake_us + i * (size_t)MAX_FRAMES;
		workers[i].frame_us = frame_us + i * (size_t)MAX_FRAMES;
		if (pthread_create(&workers[i].thread, NULL, draw, &workers[i]))
			errx(1, "pthread_create failed");
	}
	sigwait(&signals, &sig);
	stop = true;

	for (int i = 0; i < THREADS; i++) {
		pthread_join(workers[i].thread, NULL);
		for (size_t n = 0; n < workers[i].frames; n++) {
			wake_us[frames] = workers[i].wake_us[n];
			frame_us[frames] = workers[i].frame_us[n];
			late += frame_us[frames] > PERIOD_NS / 1000;
			very_late += frame_us[frames] > 100000;
			frames++;
		}
	}
	if (!frames)
		errx(1, "stopped before the first frame");
	getrusage(RUSAGE_SELF, &usage);
	printf("{");
	print_times("wake_us", wake_us, frames);
	print_times("frame_us", frame_us, frames);
	printf("\"late_per_1000\": %.2f, \"frames_over_100ms\": %zu, \"frame_major_faults\": %ld}\n",
	       1000.0 * late / frames, very_late, usage.ru_majflt);
	return 0;
}
