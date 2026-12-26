// SPDX-License-Identifier: GPL-2.0-only
/*
 * Attaches the memory policy in memcg.bpf.c to the cgroups of the seat, the
 * local inference, the coding agents and the herdr server, and keeps it there.
 *
 *   linux-rg-memcg run [--seat CGROUP] [--llm CGROUP] [--agent CGROUP]
 *       [--herdr CGROUP] [--idle SECONDS] [--cpu PERCENT]
 *       [--period MILLISECONDS] [--high PERCENT] [--low PERCENT] [--verbose]
 *
 * CGROUP is a path below /sys/fs/cgroup, or none. A cgroup that is not there is
 * picked up when it appears, so the order in which the slices start does not
 * matter, and one that never starts is no error. Nothing is pinned: when this
 * process ends, memory.low and memory.max work again as they do without it.
 */
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <bpf/bpf.h>
#include <bpf/btf.h>
#include <bpf/libbpf.h>
#include <linux/bpf.h>
#include "policy.h"
#include "memcg.skel.h"

#define CGROUP_ROOT "/sys/fs/cgroup"
#define SLICES "linux.slice/linux-rg.slice/"
#define NSEC_PER_SEC 1000000000ULL

/* How many periods the loader can miss before the program stops to trust it. */
#define STALE_PERIODS 5

enum { EXIT_USAGE = 2, EXIT_KERNEL = 3 };

struct role {
	const char *name;
	const char *path;		/* below CGROUP_ROOT, NULL for none */
	struct bpf_map *ops;
	struct bpf_link *link;
	struct role_state *state;
	int dir;			/* the attached cgroup, or -1 */
	unsigned long long cpu_usec;
	bool idle;
	int last_error;			/* so that an error is printed once */
};

static volatile sig_atomic_t stop;
static bool verbose;

static const char usage_text[] =
	"usage: linux-rg-memcg run [--seat CGROUP] [--llm CGROUP] [--agent CGROUP]\n"
	"           [--herdr CGROUP] [--idle SECONDS] [--cpu PERCENT]\n"
	"           [--period MILLISECONDS] [--high PERCENT] [--low PERCENT]\n"
	"           [--verbose]\n"
	"\n"
	"CGROUP is a path below /sys/fs/cgroup, or none. The defaults are\n"
	"linux-rg-seat.slice, linux-rg-llm.slice, linux-rg-agent.slice and\n"
	"linux-rg-herdr.slice below linux.slice/linux-rg.slice. The herdr server\n"
	"keeps memory.low for as long as a process runs in its cgroup.\n"
	"\n"
	"  --idle     the seat and the inference lose memory.low after this time (30),\n"
	"             and the herdr cgroup when no process was in it for this time\n"
	"  --cpu      with less than this much of one CPU they are idle (1)\n"
	"  --period   how often to look at them (1000)\n"
	"  --high     reclaim from the agents above this much of their limit (85)\n"
	"  --low      and down to this much of it (75)\n"
	"  --verbose  print what changes, and the counters at the end\n";

static void on_signal(int sig)
{
	(void)sig;
	stop = 1;
}

__attribute__((format(printf, 1, 2))) static void say(const char *format, ...)
{
	va_list args;

	va_start(args, format);
	vprintf(format, args);
	va_end(args);
	putchar('\n');
	fflush(stdout);
}

__attribute__((format(printf, 2, 3), noreturn))
static void die(int status, const char *format, ...)
{
	va_list args;

	fputs("linux-rg-memcg: ", stderr);
	va_start(args, format);
	vfprintf(stderr, format, args);
	va_end(args);
	fputc('\n', stderr);
	exit(status);
}

static unsigned long long now_ns(void)
{
	struct timespec now;

	/* the clock of bpf_ktime_get_ns() */
	clock_gettime(CLOCK_MONOTONIC, &now);
	return now.tv_sec * NSEC_PER_SEC + now.tv_nsec;
}

static unsigned long number(const char *option, const char *text,
			    unsigned long min, unsigned long max)
{
	unsigned long value;
	char *end;

	errno = 0;
	value = strtoul(text, &end, 10);
	if (errno || end == text || *end || *text == '-' || value < min || value > max)
		die(EXIT_USAGE, "--%s takes a number from %lu to %lu, not '%s'",
		    option, min, max, text);
	return value;
}

/* Turns a path into one below CGROUP_ROOT without slashes around it. */
static const char *cgroup_path(const char *option, char *text)
{
	size_t length;

	if (!strcmp(text, "none"))
		return NULL;
	if (!strncmp(text, CGROUP_ROOT "/", sizeof(CGROUP_ROOT)))
		text += sizeof(CGROUP_ROOT);
	text += strspn(text, "/");
	for (length = strlen(text); length && text[length - 1] == '/'; length--)
		text[length - 1] = '\0';
	if (!*text || strstr(text, "//") || strstr(text, ".."))
		die(EXIT_USAGE, "--%s takes the path of a cgroup below " CGROUP_ROOT,
		    option);
	return text;
}

static unsigned long long depth(const char *path)
{
	unsigned long long level = 1;

	for (; *path; path++)
		level += *path == '/';
	return level;
}

/* Reads a small file of a cgroup. */
static int read_file(int dir, const char *name, char *text, size_t size)
{
	int fd = openat(dir, name, O_RDONLY | O_CLOEXEC);
	ssize_t length;

	if (fd < 0)
		return -errno;
	length = read(fd, text, size - 1);
	if (length < 0)
		length = -errno;
	close(fd);
	if (length < 0)
		return length;
	text[length] = '\0';
	return 0;
}

/* A limit in pages. "max" is ULLONG_MAX. */
static int read_limit(int dir, const char *name, unsigned long long *pages)
{
	char text[64];
	int err = read_file(dir, name, text, sizeof(text));

	if (err)
		return err;
	*pages = ULLONG_MAX;
	if (strncmp(text, "max", 3))
		*pages = strtoull(text, NULL, 10) / sysconf(_SC_PAGESIZE);
	return 0;
}

static int read_cpu(int dir, unsigned long long *usec)
{
	char text[1024], *field;
	int err = read_file(dir, "cpu.stat", text, sizeof(text));

	if (err)
		return err;
	field = strstr(text, "usage_usec ");
	if (!field)
		return -EINVAL;
	*usec = strtoull(field + strlen("usage_usec "), NULL, 10);
	return 0;
}

/* Whether a process runs in the cgroup or below it. */
static int read_populated(int dir, bool *populated)
{
	char text[256];
	int err = read_file(dir, "cgroup.events", text, sizeof(text));

	if (err)
		return err;
	*populated = strstr(text, "populated 1");
	return 0;
}

static void complain(struct role *role, int err, const char *what)
{
	if (role->last_error == err)
		return;
	role->last_error = err;
	fprintf(stderr, "linux-rg-memcg: %s: %s %s: %s\n", role->name, what,
		role->path, strerror(-err));
}

static void detach(struct role *role)
{
	/* A role without an ID, a limit or a sample is left alone by the program. */
	role->state->cgroup_id = 0;
	role->state->limit = 0;
	role->state->sampled_ns = 0;
	role->state->held = 0;
	bpf_link__destroy(role->link);
	role->link = NULL;
	close(role->dir);
	role->dir = -1;
}

static void attach(struct role *role)
{
	/* A session can have a policy of its own below the slice. */
	LIBBPF_OPTS(bpf_cgroup_opts, opts, .flags = BPF_F_ALLOW_OVERRIDE);
	char path[PATH_MAX];
	struct stat info;
	int err;

	snprintf(path, sizeof(path), CGROUP_ROOT "/%s", role->path);
	role->dir = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (role->dir < 0) {
		if (errno != ENOENT)
			complain(role, -errno, "cannot open");
		return;
	}
	err = fstat(role->dir, &info) ? -errno : 0;
	err = err ?: read_cpu(role->dir, &role->cpu_usec);
	if (err) {
		complain(role, err, "cannot read");
		goto close;
	}
	role->state->level = depth(role->path);
	role->state->active_ns = now_ns();
	role->state->cgroup_id = info.st_ino;
	role->idle = false;

	role->link = bpf_map__attach_cgroup_opts(role->ops, role->dir, &opts);
	if (!role->link) {
		complain(role, -errno, "cannot attach to");
		role->state->cgroup_id = 0;
		goto close;
	}
	role->last_error = 0;
	say("%s: attached to %s", role->name, role->path);
	return;
close:
	close(role->dir);
	role->dir = -1;
}

/* A removed cgroup can still be open. A new one can have the same path. */
static bool is_current(const struct role *role)
{
	char path[PATH_MAX];
	struct stat info;

	snprintf(path, sizeof(path), CGROUP_ROOT "/%s", role->path);
	return !stat(path, &info) && info.st_ino == role->state->cgroup_id;
}

static int sample_limit(struct role *role)
{
	unsigned long long high, max;
	int err;

	err = read_limit(role->dir, "memory.high", &high);
	err = err ?: read_limit(role->dir, "memory.max", &max);
	if (err)
		return err;
	if (high < max)
		max = high;
	role->state->limit = max == ULLONG_MAX ? 0 : max;
	return 0;
}

/* The server is up as long as a process runs in its cgroup. */
static int sample_held(struct role *role)
{
	bool populated;
	int err = read_populated(role->dir, &populated);

	if (err)
		return err;
	/* The idle time starts when the server ends. */
	if (populated || role->state->held)
		role->state->active_ns = now_ns();
	role->state->held = populated;
	return 0;
}

static int sample_use(struct role *role, unsigned long long busy_usec,
		      unsigned long long idle_ns)
{
	unsigned long long usec, now;
	int err = read_cpu(role->dir, &usec);
	bool idle;

	if (err)
		return err;
	now = now_ns();
	if (usec - role->cpu_usec >= busy_usec)
		role->state->active_ns = now;
	role->cpu_usec = usec;
	role->state->sampled_ns = now;

	idle = policy_withdraw(now, role->state, idle_ns, NSEC_PER_SEC);
	if (idle != role->idle && verbose)
		say("%s: %s", role->name,
		    idle ? "idle, memory.low is withdrawn" : "in use, memory.low holds");
	role->idle = idle;
	return 0;
}

static int print_libbpf(enum libbpf_print_level level, const char *format,
			va_list args)
{
	if (level == LIBBPF_DEBUG || (level == LIBBPF_INFO && !verbose))
		return 0;
	return vfprintf(stderr, format, args);
}

static bool kernel_has_ops(void)
{
	struct btf *btf = btf__load_vmlinux_btf();
	bool found = btf && btf__find_by_name_kind(btf, "memcg_bpf_ops",
						   BTF_KIND_STRUCT) > 0;

	btf__free(btf);
	return found;
}

static void parse(int argc, char **argv, struct role *roles, unsigned long *idle,
		  unsigned long *cpu, unsigned long *period, unsigned long *high,
		  unsigned long *low)
{
	enum { SEAT = 1, LLM, AGENT, HERDR, IDLE, CPU, PERIOD, HIGH, LOW, VERBOSE, HELP };
	static const struct option options[] = {
		{ "seat", required_argument, NULL, SEAT },
		{ "llm", required_argument, NULL, LLM },
		{ "agent", required_argument, NULL, AGENT },
		{ "herdr", required_argument, NULL, HERDR },
		{ "idle", required_argument, NULL, IDLE },
		{ "cpu", required_argument, NULL, CPU },
		{ "period", required_argument, NULL, PERIOD },
		{ "high", required_argument, NULL, HIGH },
		{ "low", required_argument, NULL, LOW },
		{ "verbose", no_argument, NULL, VERBOSE },
		{ "help", no_argument, NULL, HELP },
		{ },
	};
	int option;

	while ((option = getopt_long(argc, argv, "", options, NULL)) != -1) {
		switch (option) {
		case SEAT:
			roles[ROLE_SEAT].path = cgroup_path("seat", optarg);
			break;
		case LLM:
			roles[ROLE_LLM].path = cgroup_path("llm", optarg);
			break;
		case AGENT:
			roles[ROLE_AGENT].path = cgroup_path("agent", optarg);
			break;
		case HERDR:
			roles[ROLE_HERDR].path = cgroup_path("herdr", optarg);
			break;
		case IDLE:
			*idle = number("idle", optarg, 1, 86400);
			break;
		case CPU:
			*cpu = number("cpu", optarg, 1, 100);
			break;
		case PERIOD:
			*period = number("period", optarg, 10, 60000);
			break;
		case HIGH:
			*high = number("high", optarg, 2, 99);
			break;
		case LOW:
			*low = number("low", optarg, 1, 98);
			break;
		case VERBOSE:
			verbose = true;
			break;
		case HELP:
			fputs(usage_text, stdout);
			exit(0);
		default:
			fputs(usage_text, stderr);
			exit(EXIT_USAGE);
		}
	}
	if (argc - optind != 1 || strcmp(argv[optind], "run")) {
		fputs(usage_text, stderr);
		exit(EXIT_USAGE);
	}
	if (*low >= *high)
		die(EXIT_USAGE, "--low has to be below --high");
}

int main(int argc, char **argv)
{
	unsigned long idle = 30, cpu = 1, period = 1000, high = 85, low = 75;
	struct role roles[ROLE_COUNT] = {
		[ROLE_SEAT] = { .name = "seat", .path = SLICES "linux-rg-seat.slice" },
		[ROLE_LLM] = { .name = "llm", .path = SLICES "linux-rg-llm.slice" },
		[ROLE_AGENT] = { .name = "agent", .path = SLICES "linux-rg-agent.slice" },
		[ROLE_HERDR] = { .name = "herdr", .path = SLICES "linux-rg-herdr.slice" },
	};
	const struct sigaction action = { .sa_handler = on_signal };
	LIBBPF_OPTS(bpf_test_run_opts, prepare);
	struct memcg_bpf *skel;
	struct timespec pause;
	int i, err;

	parse(argc, argv, roles, &idle, &cpu, &period, &high, &low);
	sigaction(SIGINT, &action, NULL);
	sigaction(SIGTERM, &action, NULL);

	libbpf_set_print(print_libbpf);
	if (!kernel_has_ops())
		die(EXIT_KERNEL, "this kernel has no memcg_bpf_ops");
	skel = memcg_bpf__open();
	if (!skel)
		die(1, "cannot open the BPF program: %s", strerror(errno));
	skel->rodata->idle_ns = idle * NSEC_PER_SEC;
	skel->rodata->stale_ns = STALE_PERIODS * period * POLICY_NSEC_PER_MSEC;
	skel->rodata->high_percent = high;
	skel->rodata->low_percent = low;
	err = memcg_bpf__load(skel);
	if (err)
		die(1, "cannot load the BPF program: %s", strerror(-err));
	err = bpf_prog_test_run_opts(bpf_program__fd(skel->progs.prepare), &prepare);
	if (err || prepare.retval)
		die(1, "cannot set up the reclaim: %d", err ?: (int)prepare.retval);

	if (verbose)
		say("the program is loaded");

	roles[ROLE_SEAT].ops = skel->maps.seat_ops;
	roles[ROLE_LLM].ops = skel->maps.llm_ops;
	roles[ROLE_AGENT].ops = skel->maps.agent_ops;
	roles[ROLE_HERDR].ops = skel->maps.herdr_ops;
	for (i = 0; i < ROLE_COUNT; i++) {
		roles[i].state = &skel->bss->roles[i];
		roles[i].dir = -1;
	}

	pause.tv_sec = period / 1000;
	pause.tv_nsec = period % 1000 * POLICY_NSEC_PER_MSEC;

	while (!stop) {
		for (i = 0; i < ROLE_COUNT; i++) {
			struct role *role = &roles[i];

			if (!role->path)
				continue;
			if (role->link && !is_current(role)) {
				say("%s: %s is gone", role->name, role->path);
				detach(role);
			}
			if (!role->link)
				attach(role);
			if (!role->link)
				continue;
			err = i == ROLE_HERDR ? sample_held(role) : 0;
			/* percent of a CPU, and a period in ms: 10 us each */
			if (!err)
				err = i == ROLE_AGENT ? sample_limit(role) :
						sample_use(role, cpu * period * 10,
							   idle * NSEC_PER_SEC);
			if (err && is_current(role))
				complain(role, err, "cannot read");
		}
		nanosleep(&pause, NULL);
	}

	for (i = 0; i < ROLE_COUNT; i++) {
		struct role_state *state = roles[i].state;

		if (roles[i].link)
			detach(&roles[i]);
		if (!verbose || !roles[i].path)
			continue;
		if (i == ROLE_AGENT)
			say("agent: %llu reclaim runs, %llu pages, %llu delayed charges",
			    state->runs, state->reclaimed, state->delays);
		else
			say("%s: memory.low was withdrawn in %llu checks",
			    roles[i].name, state->withdrawn);
	}
	memcg_bpf__destroy(skel);
	return 0;
}
