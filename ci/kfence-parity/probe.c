#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAX_SAMPLES 2048
#define MAX_CACHES  128
#define CACHE_NAME_LEN 64

struct sample {
	uint64_t ts_us;
	char cache[CACHE_NAME_LEN];
};

struct cache_count {
	char name[CACHE_NAME_LEN];
	int count;
};

struct run_stats {
	int total;
	int cred_jar;
	int isolated;
	int accounted_cg;
	int non_isolated;
	int n_deltas;
	double min_ms;
	double p25_ms;
	double median_ms;
	double p75_ms;
	double max_ms;
	double mean_ms;
	double stddev_ms;
	double cv_pct;
	double iqr_ms;
	int distinct_ms;
	double sample_deltas[32];
	int n_sample_deltas;
	struct cache_count caches[MAX_CACHES];
	int n_caches;
};

static double simple_sqrt(double x)
{
	double g;
	int i;

	if (x <= 0.0)
		return 0.0;
	g = x > 1.0 ? x * 0.5 : 1.0;
	for (i = 0; i < 40; i++)
		g = 0.5 * (g + x / g);
	return g;
}

static int cmp_u64(const void *a, const void *b)
{
	uint64_t va = *(const uint64_t *)a;
	uint64_t vb = *(const uint64_t *)b;

	if (va < vb)
		return -1;
	if (va > vb)
		return 1;
	return 0;
}

static int cmp_double(const void *a, const void *b)
{
	double va = *(const double *)a;
	double vb = *(const double *)b;

	if (va < vb)
		return -1;
	if (va > vb)
		return 1;
	return 0;
}

static int cmp_cache_count(const void *a, const void *b)
{
	const struct cache_count *ca = (const struct cache_count *)a;
	const struct cache_count *cb = (const struct cache_count *)b;

	if (cb->count != ca->count)
		return cb->count - ca->count;
	return strcmp(ca->name, cb->name);
}

static int read_file_str(const char *path, char *buf, size_t len)
{
	int fd = open(path, O_RDONLY);
	ssize_t n;

	if (fd < 0)
		return -errno;
	n = read(fd, buf, len - 1);
	close(fd);
	if (n < 0)
		return -errno;
	buf[n] = '\0';
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
		buf[--n] = '\0';
	return 0;
}

static int write_file_str(const char *path, const char *val)
{
	int fd = open(path, O_WRONLY);
	ssize_t n;
	size_t len = strlen(val);

	if (fd < 0)
		return -errno;
	n = write(fd, val, len);
	if (n < 0) {
		int err = -errno;

		close(fd);
		return err;
	}
	close(fd);
	return (size_t)n == len ? 0 : -EIO;
}

static long read_stat_counter(const char *stats_path, const char *prefix)
{
	FILE *f = fopen(stats_path, "r");
	char line[256];
	size_t plen = strlen(prefix);
	long val = -1;

	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		if (strncmp(line, prefix, plen) == 0) {
			val = strtol(line + plen, NULL, 10);
			break;
		}
	}
	fclose(f);
	return val;
}

static int is_cred_cache(const char *name)
{
	return strcmp(name, "cred") == 0 || strcmp(name, "cred_jar") == 0;
}

static int is_isolated_no_merge_cache(const char *name)
{
	if (is_cred_cache(name))
		return 1;
	if (strcmp(name, "key_jar") == 0)
		return 1;
	if (strcmp(name, "kmalloc_buckets") == 0)
		return 1;
	if (strncmp(name, "kmalloc-part-", 13) == 0)
		return 1;
	if (strncmp(name, "kmalloc-rnd-", 12) == 0)
		return 1;
	return 0;
}

static int is_accounted_cg_cache(const char *name)
{
	return strncmp(name, "kmalloc-cg-", 11) == 0;
}

static void add_cache_count(struct run_stats *st, const char *name)
{
	int i;

	for (i = 0; i < st->n_caches; i++) {
		if (strcmp(st->caches[i].name, name) == 0) {
			st->caches[i].count++;
			return;
		}
	}
	if (st->n_caches < MAX_CACHES) {
		snprintf(st->caches[st->n_caches].name, CACHE_NAME_LEN, "%s", name);
		st->caches[st->n_caches].count = 1;
		st->n_caches++;
	}
}

static int parse_kfence_objects(const char *path, uint64_t after_us,
				struct sample *out, int max_out,
				uint64_t *max_ts_seen)
{
	FILE *f = fopen(path, "r");
	char line[512];
	char cur_cache[CACHE_NAME_LEN] = "";
	int have_cache = 0;
	int count = 0;

	if (!f)
		return -errno;
	if (max_ts_seen)
		*max_ts_seen = 0;

	while (fgets(line, sizeof(line), f)) {
		const char *p;

		if (strncmp(line, "kfence-#", 8) == 0) {
			have_cache = 0;
			cur_cache[0] = '\0';
			p = strstr(line, "cache=");
			if (p) {
				size_t i = 0;

				p += 6;
				while (p[i] && p[i] != '\n' && p[i] != '\r' &&
				       p[i] != ' ' && i + 1 < CACHE_NAME_LEN) {
					cur_cache[i] = p[i];
					i++;
				}
				cur_cache[i] = '\0';
				have_cache = 1;
			}
			continue;
		}

		if (have_cache && strncmp(line, "allocated by task ", 18) == 0) {
			const char *at = strstr(line, " at ");
			unsigned long sec = 0, usec = 0;

			if (at && sscanf(at + 4, "%lu.%06lus", &sec, &usec) == 2) {
				uint64_t ts_us = (uint64_t)sec * 1000000ULL + (uint64_t)usec;

				if (max_ts_seen && ts_us > *max_ts_seen)
					*max_ts_seen = ts_us;
				if (ts_us > after_us && count < max_out) {
					out[count].ts_us = ts_us;
					snprintf(out[count].cache, CACHE_NAME_LEN,
						 "%s", cur_cache);
					count++;
				}
			}
			have_cache = 0;
		}
	}

	fclose(f);
	return count;
}

static void compute_stats(const struct sample *samples, int n, struct run_stats *st)
{
	uint64_t ts[MAX_SAMPLES];
	double deltas[MAX_SAMPLES];
	double sorted[MAX_SAMPLES];
	int buckets[1024];
	int n_buckets = 0;
	int i, j;
	double sum = 0.0, var = 0.0;

	memset(st, 0, sizeof(*st));
	st->total = n;
	if (n <= 0)
		return;
	if (n > MAX_SAMPLES)
		n = MAX_SAMPLES;

	for (i = 0; i < n; i++) {
		ts[i] = samples[i].ts_us;
		add_cache_count(st, samples[i].cache);
		if (is_cred_cache(samples[i].cache))
			st->cred_jar++;
		if (is_isolated_no_merge_cache(samples[i].cache))
			st->isolated++;
		else
			st->non_isolated++;
		if (is_accounted_cg_cache(samples[i].cache))
			st->accounted_cg++;
	}

	qsort(st->caches, (size_t)st->n_caches, sizeof(st->caches[0]), cmp_cache_count);
	qsort(ts, (size_t)n, sizeof(ts[0]), cmp_u64);

	for (i = 1; i < n; i++) {
		uint64_t d = ts[i] - ts[i - 1];
		double ms = (double)d / 1000.0;
		int b = (int)(ms + 0.5);
		int seen = 0;

		if (d == 0)
			continue;
		deltas[st->n_deltas] = ms;
		sorted[st->n_deltas] = ms;
		if (st->n_sample_deltas < 32)
			st->sample_deltas[st->n_sample_deltas++] = ms;
		st->n_deltas++;
		sum += ms;

		for (j = 0; j < n_buckets; j++) {
			if (buckets[j] == b) {
				seen = 1;
				break;
			}
		}
		if (!seen && n_buckets < 1024)
			buckets[n_buckets++] = b;
	}

	st->distinct_ms = n_buckets;
	if (st->n_deltas <= 0)
		return;

	st->mean_ms = sum / (double)st->n_deltas;
	for (i = 0; i < st->n_deltas; i++) {
		double diff = deltas[i] - st->mean_ms;

		var += diff * diff;
	}
	st->stddev_ms = simple_sqrt(var / (double)st->n_deltas);
	st->cv_pct = st->mean_ms > 0.0 ? (100.0 * st->stddev_ms / st->mean_ms) : 0.0;

	qsort(sorted, (size_t)st->n_deltas, sizeof(sorted[0]), cmp_double);
	st->min_ms = sorted[0];
	st->max_ms = sorted[st->n_deltas - 1];
	st->p25_ms = sorted[st->n_deltas / 4];
	st->median_ms = sorted[st->n_deltas / 2];
	st->p75_ms = sorted[(st->n_deltas * 3) / 4];
	st->iqr_ms = st->p75_ms - st->p25_ms;
}

static uint64_t monotonic_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static void run_cred_worker(int duration_ms)
{
	uint64_t end = monotonic_ms() + (uint64_t)duration_ms;
	unsigned long iter = 0;

	while (monotonic_ms() < end) {
		/*
		 * Alternating egid avoids __sys_setresgid()'s no-op fast path
		 * while keeping euid=0/CAP_SETGID, forcing prepare_creds() ->
		 * kmem_cache_alloc(cred_jar) on every syscall.
		 */
		if (setresgid(0, (iter & 1) ? 1 : 0, 0) < 0)
			break;
		iter++;
	}
	_exit(0);
}

static void run_general_worker(int duration_ms)
{
	uint64_t end = monotonic_ms() + (uint64_t)duration_ms;
	char buf[128];

	while (monotonic_ms() < end) {
		int pfd[2], fd;

		if (pipe(pfd) == 0) {
			if (write(pfd[1], "kfence", 6) == 6) {
				ssize_t r = read(pfd[0], buf, 6);

				(void)r;
			}
			close(pfd[0]);
			close(pfd[1]);
		}
		fd = open("/proc/self/stat", O_RDONLY);
		if (fd >= 0) {
			ssize_t r = read(fd, buf, sizeof(buf));

			(void)r;
			close(fd);
		}
		usleep(200);
	}
	_exit(0);
}

static int run_stress_window(const char *tag, int duration_ms, struct run_stats *st,
			     long *skip_incompat_delta)
{
	static struct sample samples[MAX_SAMPLES];
	uint64_t watermark = 0;
	long skip_before, skip_after;
	pid_t p1, p2;
	int n;

	/* Let any already-armed timer settle before capturing the watermark. */
	usleep(120000);
	if (parse_kfence_objects("/sys/kernel/debug/kfence/objects", 0,
				 samples, MAX_SAMPLES, &watermark) < 0) {
		printf("kfence: FAIL %s cannot read /sys/kernel/debug/kfence/objects: %s\n",
		       tag, strerror(errno));
		return -1;
	}
	skip_before = read_stat_counter("/sys/kernel/debug/kfence/stats",
					"skipped allocations (incompatible):");

	p1 = fork();
	if (p1 == 0)
		run_cred_worker(duration_ms);
	p2 = fork();
	if (p2 == 0)
		run_general_worker(duration_ms);

	if (p1 > 0)
		waitpid(p1, NULL, 0);
	if (p2 > 0)
		waitpid(p2, NULL, 0);

	skip_after = read_stat_counter("/sys/kernel/debug/kfence/stats",
				       "skipped allocations (incompatible):");
	if (skip_incompat_delta)
		*skip_incompat_delta = (skip_before >= 0 && skip_after >= 0) ?
				       (skip_after - skip_before) : -1;

	n = parse_kfence_objects("/sys/kernel/debug/kfence/objects", watermark,
				 samples, MAX_SAMPLES, NULL);
	if (n < 0) {
		printf("kfence: FAIL %s cannot parse kfence objects\n", tag);
		return -1;
	}
	compute_stats(samples, n, st);
	return 0;
}

static void print_stats(const char *tag, const struct run_stats *st, long skip_delta)
{
	int i, limit;

	printf("kfence: %s samples=%d cred_jar=%d isolated_no_merge=%d kmalloc_cg=%d non_isolated=%d skip_incompat_delta=%ld\n",
	       tag, st->total, st->cred_jar, st->isolated, st->accounted_cg,
	       st->non_isolated, skip_delta);
	printf("kfence: %s intervals n=%d min_ms=%.2f p25_ms=%.2f median_ms=%.2f p75_ms=%.2f max_ms=%.2f iqr_ms=%.2f mean_ms=%.2f stddev_ms=%.2f cv_pct=%.2f distinct_ms=%d\n",
	       tag, st->n_deltas, st->min_ms, st->p25_ms, st->median_ms,
	       st->p75_ms, st->max_ms, st->iqr_ms, st->mean_ms,
	       st->stddev_ms, st->cv_pct, st->distinct_ms);

	printf("kfence: %s top_caches:", tag);
	limit = st->n_caches < 8 ? st->n_caches : 8;
	for (i = 0; i < limit; i++)
		printf(" %s=%d", st->caches[i].name, st->caches[i].count);
	printf("\n");

	printf("kfence: %s first_deltas_ms:", tag);
	limit = st->n_sample_deltas < 24 ? st->n_sample_deltas : 24;
	for (i = 0; i < limit; i++)
		printf(" %.1f", st->sample_deltas[i]);
	printf("\n");
}

static int check_param_validation(void)
{
	const char *p_skip = "/sys/module/kfence/parameters/skip_no_merge";
	const char *p_jit = "/sys/module/kfence/parameters/interval_jitter_pct";
	const char *bad_skip[] = { "3", "99", "-1", "abc", NULL };
	const char *bad_jit[] = { "51", "100", "-5", "xyz", NULL };
	char orig_skip[32], orig_jit[32], cur[32];
	int i, rc, failed = 0;

	if (read_file_str(p_skip, orig_skip, sizeof(orig_skip)) != 0 ||
	    read_file_str(p_jit, orig_jit, sizeof(orig_jit)) != 0) {
		printf("kfence: FAIL could not read patched parameters\n");
		return 1;
	}

	for (i = 0; bad_skip[i]; i++) {
		rc = write_file_str(p_skip, bad_skip[i]);
		if (rc == 0) {
			printf("kfence: FAIL skip_no_merge accepted invalid '%s'\n", bad_skip[i]);
			failed++;
		}
	}
	if (read_file_str(p_skip, cur, sizeof(cur)) != 0 || strcmp(cur, orig_skip) != 0) {
		printf("kfence: FAIL skip_no_merge changed after invalid writes (%s != %s)\n",
		       cur, orig_skip);
		failed++;
	}

	for (i = 0; bad_jit[i]; i++) {
		rc = write_file_str(p_jit, bad_jit[i]);
		if (rc == 0) {
			printf("kfence: FAIL interval_jitter_pct accepted invalid '%s'\n", bad_jit[i]);
			failed++;
		}
	}
	if (read_file_str(p_jit, cur, sizeof(cur)) != 0 || strcmp(cur, orig_jit) != 0) {
		printf("kfence: FAIL interval_jitter_pct changed after invalid writes (%s != %s)\n",
		       cur, orig_jit);
		failed++;
	}

	/* Verify valid boundary writes round-trip cleanly. */
	if (write_file_str(p_skip, "0") != 0 || write_file_str(p_skip, "2") != 0 ||
	    write_file_str(p_skip, orig_skip) != 0) {
		printf("kfence: FAIL skip_no_merge rejected valid values 0/2/%s\n", orig_skip);
		failed++;
	}
	if (write_file_str(p_jit, "0") != 0 || write_file_str(p_jit, "50") != 0 ||
	    write_file_str(p_jit, orig_jit) != 0) {
		printf("kfence: FAIL interval_jitter_pct rejected valid values 0/50/%s\n", orig_jit);
		failed++;
	}

	printf("kfence: param_validation %s (skip_no_merge=%s interval_jitter_pct=%s)\n",
	       failed == 0 ? "PASS" : "FAIL", orig_skip, orig_jit);
	return failed;
}

int main(int argc, char **argv)
{
	char buf[512];
	char p_interval[64] = "ABSENT";
	char p_defer[64] = "ABSENT";
	char p_skip[64] = "ABSENT";
	char p_jit[64] = "ABSENT";
	int duration_ms = 3500;
	int check_modes = 0;
	int enforce = 0;
	int patched = 0;
	int failures = 0;
	int i;
	struct run_stats st;
	long skip_delta = -1;

	/* Offline fixture parser mode for host selftest without booting QEMU. */
	if (argc >= 3 && strcmp(argv[1], "--parse-file") == 0) {
		static struct sample samples[MAX_SAMPLES];
		uint64_t after_us = 0;
		int n;

		if (argc >= 5 && strcmp(argv[3], "--after-us") == 0)
			after_us = strtoull(argv[4], NULL, 10);
		n = parse_kfence_objects(argv[2], after_us, samples, MAX_SAMPLES, NULL);
		if (n < 0) {
			fprintf(stderr, "parse failed: %s\n", strerror(-n));
			return 2;
		}
		compute_stats(samples, n, &st);
		print_stats("fixture", &st, 0);
		return 0;
	}

	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--check-modes") == 0)
			check_modes = 1;
		else if (strcmp(argv[i], "--enforce") == 0)
			enforce = 1;
		else if (strcmp(argv[i], "--duration-ms") == 0 && i + 1 < argc)
			duration_ms = atoi(argv[++i]);
	}

	if (read_file_str("/proc/version", buf, sizeof(buf)) == 0)
		printf("kfence: version %s\n", buf);
	if (read_file_str("/proc/cmdline", buf, sizeof(buf)) == 0)
		printf("kfence: cmdline %s\n", buf);

	(void)read_file_str("/sys/module/kfence/parameters/sample_interval",
			    p_interval, sizeof(p_interval));
	(void)read_file_str("/sys/module/kfence/parameters/deferrable",
			    p_defer, sizeof(p_defer));
	if (read_file_str("/sys/module/kfence/parameters/skip_no_merge",
			  p_skip, sizeof(p_skip)) == 0 &&
	    read_file_str("/sys/module/kfence/parameters/interval_jitter_pct",
			  p_jit, sizeof(p_jit)) == 0)
		patched = 1;

	printf("kfence: params patched=%d sample_interval=%s deferrable=%s skip_no_merge=%s interval_jitter_pct=%s\n",
	       patched, p_interval, p_defer, p_skip, p_jit);

	if (patched)
		failures += check_param_validation();

	if (run_stress_window("boot", duration_ms, &st, &skip_delta) != 0)
		return 1;
	print_stats("boot", &st, skip_delta);

	if (enforce) {
		if (!patched) {
			printf("kfence: FAIL patched parameters absent\n");
			failures++;
		}
		if (st.total < 20) {
			printf("kfence: FAIL too few KFENCE samples (%d < 20)\n", st.total);
			failures++;
		}
		if (st.cred_jar != 0 || st.isolated != 0) {
			printf("kfence: FAIL isolated SLAB_NO_MERGE sampled (cred_jar=%d isolated=%d)\n",
			       st.cred_jar, st.isolated);
			failures++;
		}
		if (st.non_isolated < 20) {
			printf("kfence: FAIL non-isolated caches stopped sampling (%d < 20)\n",
			       st.non_isolated);
			failures++;
		}
		if (st.cv_pct < 8.0 || st.distinct_ms < 5) {
			printf("kfence: FAIL interval jitter too low (cv_pct=%.2f distinct_ms=%d)\n",
			       st.cv_pct, st.distinct_ms);
			failures++;
		}
	}

	if (patched && check_modes) {
		struct run_stats st0, st2;
		long skip0 = -1, skip2 = -1;

		/* Mode 0 + jitter 0: verify upstream behavior can be restored cleanly. */
		if (write_file_str("/sys/module/kfence/parameters/skip_no_merge", "0") != 0 ||
		    write_file_str("/sys/module/kfence/parameters/interval_jitter_pct", "0") != 0) {
			printf("kfence: FAIL could not switch to mode0\n");
			failures++;
		} else if (run_stress_window("mode0", 2500, &st0, &skip0) == 0) {
			print_stats("mode0", &st0, skip0);
			if (enforce && st0.cred_jar == 0) {
				printf("kfence: FAIL mode0 did not sample cred_jar\n");
				failures++;
			}
		}

		/* Mode 2: verify SLAB_NO_MERGE and SLAB_ACCOUNT (kmalloc-cg-*) are skipped. */
		if (write_file_str("/sys/module/kfence/parameters/skip_no_merge", "2") != 0 ||
		    write_file_str("/sys/module/kfence/parameters/interval_jitter_pct", "25") != 0) {
			printf("kfence: FAIL could not switch to mode2\n");
			failures++;
		} else if (run_stress_window("mode2", 2000, &st2, &skip2) == 0) {
			print_stats("mode2", &st2, skip2);
			if (enforce && (st2.cred_jar != 0 || st2.isolated != 0 ||
					st2.accounted_cg != 0)) {
				printf("kfence: FAIL mode2 sampled isolated/accounted cache\n");
				failures++;
			}
		}

		/* Restore default mode 1 + jitter 25. */
		(void)write_file_str("/sys/module/kfence/parameters/skip_no_merge", "1");
		(void)write_file_str("/sys/module/kfence/parameters/interval_jitter_pct", "25");
	}

	printf("kfence: probe_status %d\n", failures);
	printf("kfence: %s\n", failures == 0 ? "ok" : "FAIL");
	return failures == 0 ? 0 : 1;
}
