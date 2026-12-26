// SPDX-License-Identifier: GPL-2.0-only
/*
 * Checks struct memcg_bpf_ops and bpf_try_to_free_mem_cgroup_pages() of 0087.
 *
 *   hooks-test DIR
 *
 * DIR is on a filesystem with a disk below, for file cache. It makes its cgroups
 * below /sys/fs/cgroup/hooks-test.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include <linux/bpf.h>
#include "hooks.h"
#include "skel/hooks.skel.h"

#define TOP "/sys/fs/cgroup/hooks-test"
#define MIB (1024UL * 1024)

/* MEMCG_RECLAIM_MAY_SWAP and MEMCG_RECLAIM_PROACTIVE, and one that is neither */
#define MAY_SWAP (1U << 1)
#define PROACTIVE (1U << 2)
#define UNKNOWN (1U << 3)

/* enum memcg_bpf_verdict */
enum { WITHDRAW = -1, DEFAULT = 0, PROTECT = 1 };

static int failed;
static const char *files;
static struct hooks_bpf *skel;

#define check(ok, ...)                                                        \
	do {                                                                  \
		bool passed = (ok);                                           \
									      \
		printf(passed ? "ok    " : "FAIL  ");                         \
		printf(__VA_ARGS__);                                          \
		putchar('\n');                                                \
		failed += !passed;                                            \
	} while (0)

static void put(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);

	if (fd < 0 || write(fd, text, strlen(text)) < 0) {
		fprintf(stderr, "cannot write '%s' to %s: %m\n", text, path);
		exit(1);
	}
	close(fd);
}

static long get(const char *path)
{
	char text[64] = "";
	int fd = open(path, O_RDONLY | O_CLOEXEC);

	if (fd < 0 || read(fd, text, sizeof(text) - 1) < 0) {
		fprintf(stderr, "cannot read %s: %m\n", path);
		exit(1);
	}
	close(fd);
	return atol(text);
}

static unsigned long long make(const char *path)
{
	struct stat info;

	if (mkdir(path, 0755) || stat(path, &info)) {
		fprintf(stderr, "cannot make %s: %m\n", path);
		exit(1);
	}
	return info.st_ino;
}

static void drop(const char *path)
{
	/* A process that has ended can still be on its way out of the cgroup. */
	for (int i = 0; rmdir(path); i++) {
		if (errno != EBUSY || i == 500) {
			fprintf(stderr, "cannot remove %s: %m\n", path);
			exit(1);
		}
		usleep(10000);
	}
}

static struct hook_counts counts_of(unsigned long long id)
{
	struct hook_counts counts = {};

	bpf_map_lookup_elem(bpf_map__fd(skel->maps.counts), &id, &counts);
	return counts;
}

static struct bpf_link *attach(struct bpf_map *map, const char *path, unsigned int flags)
{
	LIBBPF_OPTS(bpf_cgroup_opts, opts, .flags = flags);
	int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	struct bpf_link *link = bpf_map__attach_cgroup_opts(map, fd, &opts);
	int err = errno;

	close(fd);
	errno = err;
	return link;
}

/* A link that must not be made. */
static void refused(struct bpf_map *map, const char *path, unsigned int flags,
		    int error, const char *what)
{
	struct bpf_link *link = attach(map, path, flags);

	check(!link && errno == error, "%s: %s", what,
	      link ? "attached" : strerrorname_np(errno));
	bpf_link__destroy(link);
}

static double seconds(void)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return now.tv_sec + now.tv_nsec / 1e9;
}

/* Runs a child in a cgroup that touches anonymous memory. */
static double touch(const char *cgroup, unsigned long size)
{
	char path[256];
	double start;
	pid_t child;
	int status;

	snprintf(path, sizeof(path), "%s/cgroup.procs", cgroup);
	start = seconds();
	child = fork();
	if (!child) {
		char *memory;

		put(path, "0");
		memory = mmap(NULL, size, PROT_READ | PROT_WRITE,
			      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		madvise(memory, size, MADV_NOHUGEPAGE);
		for (unsigned long i = 0; i < size; i += 4096)
			memory[i] = 1;
		_exit(0);
	}
	if (waitpid(child, &status, 0) < 0 || status)
		check(false, "a child in %s ended with status %d", cgroup, status);
	return seconds() - start;
}

/* Fills a cgroup with clean file cache. */
static void fill(const char *cgroup, const char *name, unsigned long size)
{
	char path[256], buffer[65536];
	pid_t child = fork();
	int status;

	if (!child) {
		unsigned long done;
		int fd;

		snprintf(path, sizeof(path), "%s/cgroup.procs", cgroup);
		put(path, "0");
		snprintf(path, sizeof(path), "%s/%s", files, name);
		fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
		memset(buffer, 7, sizeof(buffer));
		for (done = 0; done < size; done += sizeof(buffer))
			if (write(fd, buffer, sizeof(buffer)) != sizeof(buffer))
				_exit(1);
		_exit(fsync(fd) ? 1 : 0);
	}
	if (waitpid(child, &status, 0) < 0 || status)
		check(false, "cannot fill %s", cgroup);
}

static void forget(const char *name)
{
	char path[256];

	snprintf(path, sizeof(path), "%s/%s", files, name);
	unlink(path);
}

static void test_verifier(void)
{
	struct { const char *map, *prog, *what; } cases[] = {
		{ "ops_direct", "direct_charged", "the kfunc in a callback" },
		{ "ops_sleepable", "sleepable_charged", "a sleepable callback" },
		{ NULL, "tracing_reclaim", "the kfunc in a tracing program" },
	};

	for (unsigned int i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
		struct hooks_bpf *other = hooks_bpf__open();
		libbpf_print_fn_t print;
		int err;

		if (cases[i].map)
			bpf_map__set_autocreate(bpf_object__find_map_by_name(other->obj,
									     cases[i].map),
						true);
		bpf_program__set_autoload(bpf_object__find_program_by_name(other->obj,
									   cases[i].prog),
					  true);
		print = libbpf_set_print(NULL);
		err = hooks_bpf__load(other);
		libbpf_set_print(print);
		check(err, "%s is refused: %s", cases[i].what,
		      err ? strerrorname_np(-err) : "no");
		hooks_bpf__destroy(other);
	}
}

static void test_attach(void)
{
	struct bpf_map *a = skel->maps.ops_a, *b = skel->maps.ops_b;
	struct bpf_link *top, *below;
	unsigned long long id;

	make(TOP "/p");
	put(TOP "/p/cgroup.subtree_control", "+memory");
	id = make(TOP "/p/c");

	refused(a, TOP "/p", BPF_F_ALLOW_MULTI, EINVAL, "several programs");
	refused(a, TOP "/p", BPF_F_BEFORE, EINVAL, "an order");

	top = attach(a, TOP "/p", 0);
	check(top, "attached without override");
	refused(b, TOP "/p", 0, EBUSY, "a second one on the same cgroup");
	refused(b, TOP "/p", BPF_F_ALLOW_OVERRIDE, EBUSY, "the same with override");
	refused(b, TOP "/p/c", 0, EBUSY, "one below it");
	bpf_link__destroy(top);

	below = attach(b, TOP "/p/c", 0);
	check(below, "attached to the child after the detach");
	refused(a, TOP "/p", 0, EBUSY, "one above it without override");
	top = attach(a, TOP "/p", BPF_F_ALLOW_OVERRIDE);
	check(top, "one above it with override");
	touch(TOP "/p/c", 4 * MIB);
	check(counts_of(id).owner == 2, "the child has its own");
	bpf_link__destroy(below);
	touch(TOP "/p/c", 4 * MIB);
	check(counts_of(id).owner == 1, "the child has that of the parent after its own is gone");
	below = attach(b, TOP "/p/c", 0);
	check(below, "attached below one with override");
	bpf_link__destroy(below);
	bpf_link__destroy(top);

	drop(TOP "/p/c");
	drop(TOP "/p");
}

/* Whose memcg_charged runs for a cgroup: 1 for ops_a, 2 for ops_b, 3 for ops_c. */
static int owner(const char *path, unsigned long long id)
{
	touch(path, 4 * MIB);
	return counts_of(id).owner;
}

/*
 * Replaces the struct_ops of a link in place. A cgroup below that has another one
 * in effect keeps it, and run.sh fails when the kernel warns about it.
 */
static void test_update(void)
{
	struct bpf_map *a = skel->maps.ops_a, *b = skel->maps.ops_b, *c = skel->maps.ops_c;
	unsigned long long under, other;
	struct bpf_link *top, *below;
	unsigned int updated = 0;

	make(TOP "/p");
	put(TOP "/p/cgroup.subtree_control", "+memory");
	make(TOP "/p/own");
	put(TOP "/p/own/cgroup.subtree_control", "+memory");
	under = make(TOP "/p/own/under");
	other = make(TOP "/p/other");

	top = attach(a, TOP "/p", BPF_F_ALLOW_OVERRIDE);
	below = attach(b, TOP "/p/own", 0);
	check(top && below, "attached to the parent and to a child");
	check(!bpf_link__update_map(top, c), "the one of the parent is replaced");
	check(owner(TOP "/p/other", other) == 3, "a child without its own has the new one");
	check(owner(TOP "/p/own/under", under) == 2, "the child with its own keeps it");
	check(!bpf_link__update_map(below, a), "the one of the child is replaced");
	check(owner(TOP "/p/own/under", under) == 1, "the child has the new one");
	check(owner(TOP "/p/other", other) == 3, "the other child does not");
	bpf_link__destroy(below);
	check(owner(TOP "/p/own/under", under) == 3,
	      "the child has the new one of the parent after its own is gone");
	bpf_link__destroy(top);
	drop(TOP "/p/own/under");
	drop(TOP "/p/own");
	drop(TOP "/p/other");

	/* A removed child has its own until its release, also below one without override. */
	for (unsigned int i = 0; i < 20; i++) {
		make(TOP "/p/own");
		below = attach(b, TOP "/p/own", 0);
		drop(TOP "/p/own");
		top = attach(a, TOP "/p", 0);
		updated += below && top && !bpf_link__update_map(top, c);
		bpf_link__destroy(top);
		bpf_link__destroy(below);
	}
	check(updated == 20, "replaced %u times right after a child was removed", updated);
	drop(TOP "/p");
}

static void test_lifetime(void)
{
	struct bpf_link *link;
	struct hook_counts counts;
	unsigned long long id, charged;

	make(TOP "/p");
	put(TOP "/p/cgroup.subtree_control", "+memory");
	link = attach(skel->maps.ops_a, TOP "/p", 0);

	id = make(TOP "/p/c");
	touch(TOP "/p/c", 4 * MIB);
	fill(TOP "/p/c", "left", 8 * MIB);
	counts = counts_of(id);
	check(counts.online == 1 && !counts.offline, "mkdir: online %llu, offline %llu",
	      counts.online, counts.offline);
	check(counts.charged && counts.uncharged, "charged %llu times, uncharged %llu times",
	      counts.charged, counts.uncharged);
	drop(TOP "/p/c");
	usleep(500000);
	counts = counts_of(id);
	charged = counts.uncharged;
	check(counts.online == 1 && counts.offline == 1, "rmdir: online %llu, offline %llu",
	      counts.online, counts.offline);

	/* The cache of the removed cgroup keeps its memcg. This frees it. */
	forget("left");
	put("/proc/sys/vm/drop_caches", "3");
	usleep(500000);
	counts = counts_of(id);
	check(counts.uncharged == charged && counts.offline == 1,
	      "no callback for a removed cgroup");

	id = make(TOP "/p/c");
	put(TOP "/p/cgroup.subtree_control", "-memory");
	usleep(500000);
	counts = counts_of(id);
	check(counts.online == 1 && counts.offline == 1,
	      "controller off: online %llu, offline %llu", counts.online, counts.offline);
	drop(TOP "/p/c");
	usleep(500000);
	check(counts_of(id).offline == 1, "rmdir after that: offline %llu",
	      counts_of(id).offline);

	bpf_link__destroy(link);
	drop(TOP "/p");
}

/*
 * Reclaims 16 MiB from a cgroup with two children. Returns how many KiB of its
 * 32 MiB the first one lost.
 */
static long loss(const char *limit, const char *value, int low, int min)
{
	char path[256];
	long before, after;

	skel->bss->answer_id = make(TOP "/p/kept");
	make(TOP "/p/other");
	snprintf(path, sizeof(path), TOP "/p/kept/%s", limit);
	put(path, value);
	fill(TOP "/p/kept", "kept", 32 * MIB);
	fill(TOP "/p/other", "other", 64 * MIB);
	skel->bss->low_verdict = low;
	skel->bss->min_verdict = min;
	before = get(TOP "/p/kept/memory.current");
	put(TOP "/p/memory.reclaim", "16M");
	after = get(TOP "/p/kept/memory.current");
	skel->bss->low_verdict = DEFAULT;
	skel->bss->min_verdict = DEFAULT;
	forget("kept");
	forget("other");
	drop(TOP "/p/kept");
	drop(TOP "/p/other");
	return (before - after) / 1024;
}

static void test_protection(void)
{
	struct bpf_link *link;
	long lost;

	make(TOP "/p");
	put(TOP "/p/cgroup.subtree_control", "+memory");

	lost = loss("memory.low", "64M", WITHDRAW, WITHDRAW);
	check(lost < 512, "memory.low without a program: %ld KiB lost", lost);

	link = attach(skel->maps.ops_a, TOP "/p", 0);
	lost = loss("memory.low", "64M", DEFAULT, DEFAULT);
	check(lost < 512, "memory.low, no verdict: %ld KiB lost", lost);
	lost = loss("memory.low", "64M", WITHDRAW, DEFAULT);
	check(lost > 1024, "memory.low withdrawn: %ld KiB lost", lost);
	lost = loss("memory.low", "16M", WITHDRAW, DEFAULT);
	check(lost > 1024, "a memory.low below the usage withdrawn: %ld KiB lost", lost);
	lost = loss("memory.min", "64M", WITHDRAW, DEFAULT);
	check(lost < 512, "memory.min is not memory.low: %ld KiB lost", lost);
	lost = loss("memory.min", "64M", DEFAULT, WITHDRAW);
	check(lost > 1024, "memory.min withdrawn: %ld KiB lost", lost);
	lost = loss("memory.low", "0", DEFAULT, DEFAULT);
	check(lost > 1024, "no protection: %ld KiB lost", lost);
	lost = loss("memory.low", "0", PROTECT, DEFAULT);
	check(lost < 512, "protected by below_low: %ld KiB lost", lost);
	lost = loss("memory.low", "0", DEFAULT, PROTECT);
	check(lost < 512, "protected by below_min: %ld KiB lost", lost);
	bpf_link__destroy(link);
	drop(TOP "/p");
}

static void test_delay(void)
{
	double with, without, huge;
	struct bpf_link *link;

	link = attach(skel->maps.ops_a, TOP, 0);
	skel->bss->answer_id = make(TOP "/c");
	without = touch(TOP "/c", 2 * MIB);
	/* 2 MiB are at least eight batches of 64 pages. */
	skel->bss->delay_ms = 100;
	with = touch(TOP "/c", 2 * MIB);
	check(with > without + 0.7, "a delay of 100 ms for each batch: %.2f s, not %.2f s",
	      with, without);
	/* Two batches of 64 pages, and maybe two more for the page tables. */
	skel->bss->delay_ms = 3600 * 1000;
	huge = touch(TOP "/c", MIB / 2);
	check(huge > 1.9 && huge < 30, "a delay of an hour is cut to 2 s: %.2f s", huge);
	skel->bss->delay_ms = 0;
	bpf_link__destroy(link);
	drop(TOP "/c");
}

static long try_reclaim(struct reclaim_args args)
{
	LIBBPF_OPTS(bpf_test_run_opts, opts, .ctx_in = &args, .ctx_size_in = sizeof(args));
	int err = bpf_prog_test_run_opts(bpf_program__fd(skel->progs.try_reclaim), &opts);

	return err ? -E2BIG : (int)opts.retval;
}

static void test_kfunc(void)
{
	const struct { struct reclaim_args args; const char *what; } bad[] = {
		{ { .nr_pages = 0, .swappiness = -1 }, "no page" },
		{ { .nr_pages = 1, .swappiness = -2 }, "a swappiness of -2" },
		{ { .nr_pages = 1, .swappiness = 1000 }, "a swappiness of 1000" },
		{ { .nr_pages = 1, .swappiness = -1, .options = UNKNOWN }, "an unknown option" },
	};
	unsigned int kernel = skel->rodata->gfp_kernel;
	struct reclaim_args args = {
		.nr_pages = 256, .swappiness = -1, .options = MAY_SWAP | PROACTIVE,
	};
	struct bpf_link *link;
	long before, freed;

	args.cgroup_id = make(TOP "/c");
	fill(TOP "/c", "cache", 32 * MIB);

	for (unsigned int i = 0; i < sizeof(bad) / sizeof(*bad); i++) {
		struct reclaim_args wrong = bad[i].args;

		wrong.cgroup_id = args.cgroup_id;
		wrong.gfp_mask = kernel;
		freed = try_reclaim(wrong);
		check(freed == -EINVAL, "%s: %ld", bad[i].what, freed);
	}
	args.gfp_mask = 0;
	freed = try_reclaim(args);
	check(freed == -EINVAL, "a gfp_mask that cannot block: %ld", freed);
	args.gfp_mask = ~0U;
	freed = try_reclaim(args);
	check(freed == -EINVAL, "a gfp_mask with more than GFP_KERNEL: %ld", freed);

	args.gfp_mask = kernel;
	before = get(TOP "/c/memory.current");
	freed = try_reclaim(args);
	check(freed >= 256 && before - get(TOP "/c/memory.current") >= 256 * 4096,
	      "256 pages from a syscall program: %ld", freed);

	/* From the bpf_wq that ops_a starts when a cgroup comes online. */
	skel->bss->work_id = args.cgroup_id;
	link = attach(skel->maps.ops_a, TOP, 0);
	make(TOP "/d");
	for (int i = 0; i < 100 && skel->data->work_result < -1000; i++)
		usleep(100000);
	freed = skel->data->work_result;
	check(freed >= 512, "1024 pages, cut to 2 MiB, from a bpf_wq: %ld", freed);
	skel->bss->work_id = 0;
	bpf_link__destroy(link);
	drop(TOP "/d");
	forget("cache");
	drop(TOP "/c");
}

/* Attaches, detaches and removes while the callbacks run on every CPU. */
static void test_races(void)
{
	double end = seconds() + 10;
	unsigned int rounds = 0;
	pid_t load[4];
	int status;

	make(TOP "/p");
	put(TOP "/p/cgroup.subtree_control", "+memory");
	put(TOP "/p/memory.max", "48M");
	for (unsigned int i = 0; i < 4; i++) {
		load[i] = fork();
		if (load[i])
			continue;
		for (unsigned int j = 0; ; j++) {
			char cgroup[64], name[16];

			snprintf(cgroup, sizeof(cgroup), TOP "/p/%u-%u", i, j);
			snprintf(name, sizeof(name), "race%u", i);
			make(cgroup);
			fill(cgroup, name, 24 * MIB);
			touch(cgroup, 2 * MIB);
			drop(cgroup);
			if (seconds() > end)
				_exit(0);
		}
	}
	while (seconds() < end) {
		struct bpf_link *link = attach(skel->maps.ops_a, TOP "/p",
					       BPF_F_ALLOW_OVERRIDE);

		usleep(rounds % 8 * 1000);
		bpf_link__destroy(link);
		rounds += !!link;
	}
	for (unsigned int i = 0; i < 4; i++)
		check(waitpid(load[i], &status, 0) == load[i] && !status,
		      "load %u ended with %d", i, status);
	check(rounds > 5, "attached and detached %u times under load", rounds);
	for (unsigned int i = 0; i < 4; i++) {
		char name[16];

		snprintf(name, sizeof(name), "race%u", i);
		forget(name);
	}
	drop(TOP "/p");
}

int main(int argc, char **argv)
{
	static const struct { const char *what; void (*run)(void); } tests[] = {
		{ "the verifier", test_verifier },
		{ "attach and BPF_F_ALLOW_OVERRIDE", test_attach },
		{ "the update of a link", test_update },
		{ "online, offline, charge and uncharge", test_lifetime },
		{ "below_low and below_min", test_protection },
		{ "the delay of memcg_charged", test_delay },
		{ "bpf_try_to_free_mem_cgroup_pages", test_kfunc },
		{ "races", test_races },
	};

	if (argc != 2) {
		fputs("usage: hooks-test DIR\n", stderr);
		return 2;
	}
	files = argv[1];
	setvbuf(stdout, NULL, _IOLBF, 0);
	skel = hooks_bpf__open_and_load();
	if (!skel) {
		fputs("FAIL  the programs do not load\n", stderr);
		return 1;
	}
	make(TOP);
	put(TOP "/cgroup.subtree_control", "+memory");
	for (unsigned int i = 0; i < sizeof(tests) / sizeof(*tests); i++) {
		printf("\n=== hooks: %s\n", tests[i].what);
		tests[i].run();
	}
	drop(TOP);
	hooks_bpf__destroy(skel);
	printf("\nhooks test: %d checks failed\n", failed);
	return failed != 0;
}
