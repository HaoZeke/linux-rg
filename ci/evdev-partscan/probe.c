// SPDX-License-Identifier: GPL-2.0-only
/*
 * The program of the guest of ci/evdev-partscan/run.sh.
 *
 *   probe mkdisk FILE           8 MiB with an MBR that has two partitions
 *   probe reread DEVICE         BLKRRPART
 *   probe addpart DEVICE N      BLKPG, as partx does it after its own parsing
 *   probe hold SECONDS          a uinput device that one client keeps open
 *   probe close DEVICE COUNT    time of close() on an event device
 *   probe race SECONDS          clients come and go under a stream of events
 */
#include <errno.h>
#include <fcntl.h>
#include <linux/blkpg.h>
#include <linux/fs.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define SECTORS 16384
#define CLIENTS 6

static atomic_bool stop;
static atomic_int uinput_fd = -1;
static atomic_long opened, sent, devices;
static char event_path[64];
static pthread_mutex_t path_lock = PTHREAD_MUTEX_INITIALIZER;

static void die(const char *what)
{
	printf("probe: %s: %s\n", what, strerror(errno));
	exit(1);
}

static double now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}

static void put32(unsigned char *at, unsigned int value)
{
	for (int i = 0; i < 4; i++)
		at[i] = value >> (8 * i);
}

static int mkdisk(const char *path)
{
	unsigned char mbr[512] = { 0 };
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);

	for (int i = 0; i < 2; i++) {
		unsigned char *entry = mbr + 446 + 16 * i;

		entry[4] = 0x83;
		put32(entry + 8, 2048 + 4096 * i);
		put32(entry + 12, 4096);
	}
	mbr[510] = 0x55;
	mbr[511] = 0xaa;
	if (fd < 0 || write(fd, mbr, sizeof(mbr)) != sizeof(mbr) ||
	    ftruncate(fd, SECTORS * 512L))
		die(path);
	return 0;
}

static int reread(const char *path)
{
	int fd = open(path, O_RDONLY);

	if (fd < 0)
		die(path);
	printf("BLKRRPART %s: %s\n", path,
	       ioctl(fd, BLKRRPART) ? strerror(errno) : "ok");
	return 0;
}

static int addpart(const char *path, int number)
{
	struct blkpg_partition part = {
		.start = 2048 * 512, .length = 4096 * 512, .pno = number,
	};
	struct blkpg_ioctl_arg arg = {
		.op = BLKPG_ADD_PARTITION, .datalen = sizeof(part), .data = &part,
	};
	int fd = open(path, O_RDONLY);

	if (fd < 0)
		die(path);
	printf("BLKPG_ADD_PARTITION %s: %s\n", path,
	       ioctl(fd, BLKPG, &arg) ? strerror(errno) : "ok");
	return 0;
}

/* A mouse with a wheel. Its event node goes to event_path. */
static int make_device(void)
{
	struct uinput_setup setup = { .id = { .bustype = BUS_VIRTUAL }, .name = "probe" };
	char name[32], path[128];
	int fd = open("/dev/uinput", O_RDWR | O_NONBLOCK);

	if (fd < 0)
		die("/dev/uinput");
	if (ioctl(fd, UI_SET_EVBIT, EV_KEY) || ioctl(fd, UI_SET_KEYBIT, BTN_LEFT) ||
	    ioctl(fd, UI_SET_EVBIT, EV_REL) || ioctl(fd, UI_SET_RELBIT, REL_X) ||
	    ioctl(fd, UI_SET_RELBIT, REL_WHEEL) || ioctl(fd, UI_DEV_SETUP, &setup) ||
	    ioctl(fd, UI_DEV_CREATE) || ioctl(fd, UI_GET_SYSNAME(sizeof(name)), name) < 0)
		die("uinput");
	pthread_mutex_lock(&path_lock);
	event_path[0] = 0;
	for (int i = 0; i < 32; i++) {
		snprintf(path, sizeof(path), "/sys/class/input/%s/event%d", name, i);
		if (!access(path, F_OK))
			snprintf(event_path, sizeof(event_path), "/dev/input/event%d", i);
	}
	pthread_mutex_unlock(&path_lock);
	return fd;
}

/* SIGUSR1 closes the client and leaves the device. The device ends with this. */
static int hold(int seconds)
{
	int uinput = make_device(), client = open(event_path, O_RDONLY);
	struct timespec limit = { .tv_sec = seconds };
	sigset_t set;

	if (client < 0)
		die("the event device");
	sigemptyset(&set);
	sigaddset(&set, SIGUSR1);
	sigprocmask(SIG_BLOCK, &set, NULL);
	printf("%s\n", event_path);
	fflush(stdout);
	if (sigtimedwait(&set, NULL, &limit) == SIGUSR1) {
		close(client);
		printf("closed\n");
		fflush(stdout);
		sleep(seconds);
	}
	close(uinput);
	return 0;
}

static int by_value(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;

	return (x > y) - (x < y);
}

static int time_close(const char *path, int count)
{
	double *took = calloc(count, sizeof(*took)), sum = 0;

	for (int i = 0; i < count; i++) {
		int fd = open(path, O_RDONLY);

		if (fd < 0)
			die(path);
		took[i] = now();
		close(fd);
		took[i] = now() - took[i];
		sum += took[i];
	}
	qsort(took, count, sizeof(*took), by_value);
	printf("closes=%d total_ms=%.1f median_us=%.0f max_us=%.0f\n", count,
	       sum / 1000, took[count / 2], took[count - 1]);
	free(took);
	return 0;
}

static void *client_thread(void *arg)
{
	unsigned int seed = (unsigned long)arg;
	unsigned char codes[KEY_CNT / 8];

	while (!stop) {
		struct input_mask mask = {
			.type = EV_KEY, .codes_size = sizeof(codes),
			.codes_ptr = (unsigned long)codes,
		};
		struct input_event events[8];
		struct pollfd wait = { .events = POLLIN };
		char path[sizeof(event_path)];

		pthread_mutex_lock(&path_lock);
		memcpy(path, event_path, sizeof(path));
		pthread_mutex_unlock(&path_lock);
		wait.fd = open(path, O_RDWR | O_NONBLOCK);
		/* The device can be gone, also after open() found the node. */
		if (wait.fd < 0) {
			sched_yield();
			continue;
		}
		opened++;
		memset(codes, rand_r(&seed), sizeof(codes));
		if (rand_r(&seed) % 2)
			ioctl(wait.fd, EVIOCSMASK, &mask);
		if (rand_r(&seed) % 4 == 0)
			ioctl(wait.fd, EVIOCGRAB, 1);
		if (rand_r(&seed) % 4 == 0) {
			fcntl(wait.fd, F_SETOWN, getpid());
			fcntl(wait.fd, F_SETFL, O_RDWR | O_NONBLOCK | O_ASYNC);
		}
		if (rand_r(&seed) % 2 && poll(&wait, 1, 2) > 0 &&
		    read(wait.fd, events, sizeof(events)) < 0 &&
		    errno != EAGAIN && errno != ENODEV)
			die("read");
		if (rand_r(&seed) % 8 == 0)
			ioctl(wait.fd, EVIOCREVOKE, 0);
		close(wait.fd);
	}
	return NULL;
}

static void *event_thread(void *arg)
{
	struct input_event events[3] = {
		{ .type = EV_REL, .code = REL_X, .value = 1 },
		{ .type = EV_KEY, .code = BTN_LEFT },
		{ .type = EV_SYN, .code = SYN_REPORT },
	};

	(void)arg;
	while (!stop) {
		events[1].value ^= 1;
		if (write(uinput_fd, events, sizeof(events)) > 0)
			sent++;
	}
	return NULL;
}

/* The device goes away under its clients four times a second. */
static int race(int seconds)
{
	pthread_t threads[CLIENTS + 1];
	double end = now() + seconds * 1e6;

	signal(SIGIO, SIG_IGN);
	uinput_fd = make_device();
	for (long i = 0; i < CLIENTS; i++)
		pthread_create(&threads[i], NULL, client_thread, (void *)(i + 1));
	pthread_create(&threads[CLIENTS], NULL, event_thread, NULL);
	while (now() < end) {
		int old = uinput_fd;

		usleep(250000);
		ioctl(old, UI_DEV_DESTROY);
		uinput_fd = make_device();
		close(old);
		devices++;
	}
	stop = 1;
	for (int i = 0; i <= CLIENTS; i++)
		pthread_join(threads[i], NULL);
	close(uinput_fd);
	printf("race: %ld clients, %ld reports, %ld devices removed\n",
	       opened, sent, devices);
	return !(opened && sent && devices);
}

int main(int argc, char **argv)
{
	const char *what = argc > 2 ? argv[1] : "";

	if (!strcmp(what, "mkdisk"))
		return mkdisk(argv[2]);
	if (!strcmp(what, "reread"))
		return reread(argv[2]);
	if (!strcmp(what, "addpart") && argc == 4)
		return addpart(argv[2], atoi(argv[3]));
	if (!strcmp(what, "hold"))
		return hold(atoi(argv[2]));
	if (!strcmp(what, "close") && argc == 4)
		return time_close(argv[2], atoi(argv[3]));
	if (!strcmp(what, "race"))
		return race(atoi(argv[2]));
	fprintf(stderr, "usage: probe mkdisk|reread|addpart|hold|close|race ...\n");
	return 2;
}
