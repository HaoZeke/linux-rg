/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Boot-guest probe for patch 0068 (KernelSnitch mitigation: keyed SipHash
 * for global/private futex buckets and pointer-free POSIX timer buckets).
 *
 * Usage: probe <futex_hashsize> <timer_hashsize> <expect_mode>
 *   expect_mode:
 *     unpatched - /proc/sys/kernel/rg_keyed_kernel_hash absent; jhash2 active
 *     disabled  - sysctl reads 0 (boot arg rg_keyed_kernel_hash=0); jhash2 active
 *     enabled   - sysctl reads 1 (default); boot-keyed SipHash active
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <linux/futex.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef PR_TIMER_CREATE_RESTORE_IDS
#define PR_TIMER_CREATE_RESTORE_IDS		77
#define PR_TIMER_CREATE_RESTORE_IDS_OFF		0
#define PR_TIMER_CREATE_RESTORE_IDS_ON		1
#define PR_TIMER_CREATE_RESTORE_IDS_GET		2
#endif

#ifndef PR_FUTEX_HASH
#define PR_FUTEX_HASH				78
#define PR_FUTEX_HASH_SET_SLOTS			1
#define PR_FUTEX_HASH_GET_SLOTS			2
#endif

#define PAGE_SZ		4096UL
#define N_FUTEX_WAITERS	128
#define N_TIMER_PACK	192
#define N_PROBES	32
#define N_BURSTS	5
#define N_BURST_ITERS	80
#define PRIV_SLOTS	64
#define PRIV_SWEEP	384

/* Exact Linux include/linux/jhash.h implementation */
static inline uint32_t rol32(uint32_t word, unsigned int shift)
{
	return (word << (shift & 31)) | (word >> ((-shift) & 31));
}

#define JHASH_INITVAL 0xdeadbeefU

#define __jhash_mix(a, b, c) do {			\
	(a) -= (c); (a) ^= rol32((c), 4);  (c) += (b);	\
	(b) -= (a); (b) ^= rol32((a), 6);  (a) += (c);	\
	(c) -= (b); (c) ^= rol32((b), 8);  (b) += (a);	\
	(a) -= (c); (a) ^= rol32((c), 16); (c) += (b);	\
	(b) -= (a); (b) ^= rol32((a), 19); (a) += (c);	\
	(c) -= (b); (c) ^= rol32((b), 4);  (b) += (a);	\
} while (0)

#define __jhash_final(a, b, c) do {			\
	(c) ^= (b); (c) -= rol32((b), 14);		\
	(a) ^= (c); (a) -= rol32((c), 11);		\
	(b) ^= (a); (b) -= rol32((a), 25);		\
	(c) ^= (b); (c) -= rol32((b), 16);		\
	(a) ^= (c); (a) -= rol32((c), 4);		\
	(b) ^= (a); (b) -= rol32((a), 14);		\
	(c) ^= (b); (c) -= rol32((b), 24);		\
} while (0)

static uint32_t jhash2(const uint32_t *k, uint32_t length, uint32_t initval)
{
	uint32_t a, b, c;

	a = b = c = JHASH_INITVAL + (length << 2) + initval;

	while (length > 3) {
		a += k[0];
		b += k[1];
		c += k[2];
		__jhash_mix(a, b, c);
		length -= 3;
		k += 3;
	}

	switch (length) {
	case 3:
		c += k[2];
		/* fallthrough */
	case 2:
		b += k[1];
		/* fallthrough */
	case 1:
		a += k[0];
		__jhash_final(a, b, c);
		break;
	case 0:
		break;
	}

	return c;
}

static uint32_t futex_jhash_global(uint64_t mm, uintptr_t uaddr)
{
	uint64_t page = (uint64_t)(uaddr & ~(PAGE_SZ - 1));
	uint32_t off = (uint32_t)(uaddr & (PAGE_SZ - 1));
	uint32_t k[4] = {
		(uint32_t)(mm & 0xffffffffULL),
		(uint32_t)(mm >> 32),
		(uint32_t)(page & 0xffffffffULL),
		(uint32_t)(page >> 32),
	};

	return jhash2(k, 4, off);
}

static uint32_t futex_jhash_private(uintptr_t uaddr)
{
	uint64_t page = (uint64_t)(uaddr & ~(PAGE_SZ - 1));
	uint32_t off = (uint32_t)(uaddr & (PAGE_SZ - 1));
	uint32_t k[2] = {
		(uint32_t)(page & 0xffffffffULL),
		(uint32_t)(page >> 32),
	};

	return jhash2(k, 2, off);
}

static uint32_t timer_jhash(uint64_t sig, uint32_t nr)
{
	uint32_t k[2] = {
		(uint32_t)(sig & 0xffffffffULL),
		(uint32_t)(sig >> 32),
	};

	return jhash2(k, 2, nr);
}

static uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int cmp_u64(const void *a, const void *b)
{
	uint64_t va = *(const uint64_t *)a;
	uint64_t vb = *(const uint64_t *)b;

	return (va > vb) - (va < vb);
}

static uint64_t median_u64(uint64_t *vals, size_t n)
{
	uint64_t tmp[512];

	if (n == 0 || n > 512)
		return 0;
	memcpy(tmp, vals, n * sizeof(uint64_t));
	qsort(tmp, n, sizeof(uint64_t), cmp_u64);
	return tmp[n / 2];
}

static int write_file_str(const char *path, const char *s)
{
	int fd = open(path, O_WRONLY | O_TRUNC);
	ssize_t n;

	if (fd < 0)
		return -errno;
	n = write(fd, s, strlen(s));
	if (n < 0) {
		int e = -errno;
		close(fd);
		return e;
	}
	close(fd);
	return 0;
}

static int append_file_str(const char *path, const char *s)
{
	int fd = open(path, O_WRONLY | O_APPEND);
	ssize_t n;

	if (fd < 0)
		return -errno;
	n = write(fd, s, strlen(s));
	if (n < 0) {
		int e = -errno;
		close(fd);
		return e;
	}
	close(fd);
	return 0;
}

static int sys_futex(uint32_t *uaddr, int op, uint32_t val)
{
	return (int)syscall(SYS_futex, uaddr, op, val, NULL, NULL, 0);
}

static int sys_timer_create(clockid_t clockid, struct sigevent *sev, int *tid)
{
	return (int)syscall(SYS_timer_create, clockid, sev, tid);
}

static int sys_timer_gettime(int tid, struct itimerspec *its)
{
	return (int)syscall(SYS_timer_gettime, tid, its);
}

static int sys_timer_settime(int tid, int flags, const struct itimerspec *new_v,
			     struct itimerspec *old_v)
{
	return (int)syscall(SYS_timer_settime, tid, flags, new_v, old_v);
}

static int sys_timer_delete(int tid)
{
	return (int)syscall(SYS_timer_delete, tid);
}

/*
 * Capture exact current->mm and current->signal via temporary kprobe_events
 * while still root, then immediately disable and remove both kprobes before
 * dropping privileges to UID 65534 for the actual timing measurements.
 */
static int capture_mm_and_sig(uint64_t *mm_out, uint64_t *sig_out)
{
	const char *tdir = "/sys/kernel/tracing";
	char p_on[128], p_tr[128], p_kp[128], p_ef[128], p_et[128];
	uint32_t sentinel = 0;
	uintptr_t s_addr = (uintptr_t)&sentinel;
	uint64_t want_word = (uint64_t)(s_addr & ~(PAGE_SZ - 1));
	uint32_t want_off = (uint32_t)(s_addr & (PAGE_SZ - 1));
	struct sigevent sev;
	struct itimerspec its;
	int tid = 77777;
	FILE *fp;
	char line[512];
	uint64_t found_mm = 0, found_sig = 0;
	int rc = 0;

	snprintf(p_on, sizeof(p_on), "%s/tracing_on", tdir);
	snprintf(p_tr, sizeof(p_tr), "%s/trace", tdir);
	snprintf(p_kp, sizeof(p_kp), "%s/kprobe_events", tdir);
	snprintf(p_ef, sizeof(p_ef), "%s/events/kprobes/kh_futex/enable", tdir);
	snprintf(p_et, sizeof(p_et), "%s/events/kprobes/kh_timer/enable", tdir);

	write_file_str(p_on, "0\n");
	write_file_str(p_ef, "0\n");
	write_file_str(p_et, "0\n");
	write_file_str(p_kp, "\n");
	write_file_str(p_tr, "\n");

	if (append_file_str(p_kp,
		"p:kh_futex futex_hash ptr=+0(%di):x64 word=+8(%di):x64 off=+16(%di):u32\n") < 0) {
		printf("kh: FAIL cannot register kh_futex kprobe\n");
		return -1;
	}
	if (append_file_str(p_kp,
		"p:kh_timer common_timer_get tid=+32(%di):s32 sig=+48(%di):x64\n") < 0) {
		printf("kh: FAIL cannot register kh_timer kprobe\n");
		return -1;
	}

	write_file_str(p_ef, "1\n");
	write_file_str(p_et, "1\n");
	write_file_str(p_on, "1\n");

	/* Trigger global futex_hash on sentinel address */
	sys_futex(&sentinel, FUTEX_WAKE_PRIVATE, 0);

	/* Trigger common_timer_get on known timer id 77777 */
	if (prctl(PR_TIMER_CREATE_RESTORE_IDS, PR_TIMER_CREATE_RESTORE_IDS_ON,
		  0, 0, 0) < 0) {
		printf("kh: FAIL PR_TIMER_CREATE_RESTORE_IDS_ON errno=%d\n", errno);
		rc = -1;
		goto cleanup;
	}
	memset(&sev, 0, sizeof(sev));
	sev.sigev_notify = SIGEV_NONE;
	if (sys_timer_create(CLOCK_MONOTONIC, &sev, &tid) == 0) {
		sys_timer_gettime(tid, &its);
		sys_timer_delete(tid);
	} else {
		printf("kh: FAIL probe timer_create errno=%d\n", errno);
		rc = -1;
		goto cleanup;
	}

	write_file_str(p_on, "0\n");
	write_file_str(p_ef, "0\n");
	write_file_str(p_et, "0\n");

	fp = fopen(p_tr, "r");
	if (!fp) {
		printf("kh: FAIL fopen trace errno=%d\n", errno);
		rc = -1;
		goto cleanup;
	}
	while (fgets(line, sizeof(line), fp)) {
		unsigned long long ptr = 0, word = 0, sig = 0;
		unsigned int off = 0;
		int ktid = -1;
		char *p;

		if ((p = strstr(line, "kh_futex:")) != NULL) {
			char *pp = strstr(p, "ptr=0x");
			char *pw = strstr(p, "word=0x");
			char *po = strstr(p, "off=");
			if (pp && pw && po &&
			    sscanf(pp, "ptr=0x%llx", &ptr) == 1 &&
			    sscanf(pw, "word=0x%llx", &word) == 1 &&
			    sscanf(po, "off=%u", &off) == 1) {
				if (word == want_word && off == want_off)
					found_mm = (uint64_t)ptr;
			}
		} else if ((p = strstr(line, "kh_timer:")) != NULL) {
			char *pt = strstr(p, "tid=");
			char *ps = strstr(p, "sig=0x");
			if (pt && ps &&
			    sscanf(pt, "tid=%d", &ktid) == 1 &&
			    sscanf(ps, "sig=0x%llx", &sig) == 1) {
				if (ktid == 77777)
					found_sig = (uint64_t)sig;
			}
		}
	}
	fclose(fp);

cleanup:
	write_file_str(p_on, "0\n");
	write_file_str(p_ef, "0\n");
	write_file_str(p_et, "0\n");
	write_file_str(p_kp, "\n");
	write_file_str(p_tr, "\n");

	if (rc != 0 || !found_mm || !found_sig) {
		printf("kh: FAIL oracle capture mm=0x%" PRIx64 " sig=0x%" PRIx64 "\n",
		       found_mm, found_sig);
		return -1;
	}

	*mm_out = found_mm;
	*sig_out = found_sig;
	return 0;
}

struct waiter_arg {
	uint32_t *uaddr;
	int *ready;
};

static void *futex_waiter_fn(void *arg)
{
	struct waiter_arg *wa = (struct waiter_arg *)arg;

	__atomic_fetch_add(wa->ready, 1, __ATOMIC_RELEASE);
	while (__atomic_load_n(wa->uaddr, __ATOMIC_ACQUIRE) == 0)
		sys_futex(wa->uaddr, FUTEX_WAIT_PRIVATE, 0);
	return NULL;
}

static uint64_t time_futex_wake(uint32_t *uaddr)
{
	uint64_t best = UINT64_MAX;

	/* Warm up once */
	sys_futex(uaddr, FUTEX_WAKE_PRIVATE, 1);
	for (int b = 0; b < N_BURSTS; b++) {
		uint64_t t0 = now_ns();
		for (int i = 0; i < N_BURST_ITERS; i++)
			sys_futex(uaddr, FUTEX_WAKE_PRIVATE, 1);
		uint64_t dt = (now_ns() - t0) / N_BURST_ITERS;
		if (dt < best)
			best = dt;
	}
	return best;
}

static uint64_t time_timer_gettime(int tid)
{
	struct itimerspec its;
	uint64_t best = UINT64_MAX;

	sys_timer_gettime(tid, &its);
	for (int b = 0; b < N_BURSTS; b++) {
		uint64_t t0 = now_ns();
		for (int i = 0; i < N_BURST_ITERS; i++)
			sys_timer_gettime(tid, &its);
		uint64_t dt = (now_ns() - t0) / N_BURST_ITERS;
		if (dt < best)
			best = dt;
	}
	return best;
}

/*
 * Check 1: sysctl /proc/sys/kernel/rg_keyed_kernel_hash presence, value, mode,
 * and read-only enforcement.
 */
static int check_sysctl(const char *expect_mode)
{
	const char *path = "/proc/sys/kernel/rg_keyed_kernel_hash";
	struct stat st;
	int fd, val = -1;
	char buf[32];
	ssize_t n;

	if (strcmp(expect_mode, "unpatched") == 0) {
		if (stat(path, &st) == 0) {
			printf("kh: FAIL sysctl unexpectedly exists on unpatched kernel\n");
			return -1;
		}
		printf("kh: sysctl absent (expected on unpatched 7.4)\n");
		return 0;
	}

	if (stat(path, &st) != 0) {
		printf("kh: FAIL sysctl %s missing errno=%d\n", path, errno);
		return -1;
	}
	if ((st.st_mode & 0777) != 0444) {
		printf("kh: FAIL sysctl mode 0%o != 0444\n", st.st_mode & 0777);
		return -1;
	}

	fd = open(path, O_RDONLY);
	if (fd < 0) {
		printf("kh: FAIL open sysctl O_RDONLY errno=%d\n", errno);
		return -1;
	}
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0) {
		printf("kh: FAIL read sysctl\n");
		return -1;
	}
	buf[n] = '\0';
	val = atoi(buf);

	/* Verify write is refused even as root (mode 0444, __ro_after_init) */
	fd = open(path, O_WRONLY);
	if (fd >= 0) {
		close(fd);
		printf("kh: FAIL sysctl allowed O_WRONLY\n");
		return -1;
	}
	if (errno != EACCES) {
		printf("kh: FAIL sysctl O_WRONLY errno=%d != EACCES\n", errno);
		return -1;
	}

	int want = (strcmp(expect_mode, "enabled") == 0) ? 1 : 0;
	if (val != want) {
		printf("kh: FAIL sysctl=%d want=%d\n", val, want);
		return -1;
	}
	printf("kh: sysctl rg_keyed_kernel_hash=%d mode=0444 ro_write_denied=EACCES\n", val);
	return 0;
}

/*
 * Check 2: Global futex (__futex_hash) jhash2 collision probe using mm_struct *.
 */
static int check_global_futex(uint64_t mm, uint32_t futex_hashsize, bool expect_keyed)
{
	uint32_t mask = futex_hashsize - 1;
	size_t map_pages = 4096;
	uint8_t *region;
	uint32_t *wait_addrs[N_FUTEX_WAITERS];
	uint32_t *coll_addrs[N_PROBES];
	uint32_t *ctrl_addrs[N_PROBES];
	int n_wait = 0, n_coll = 0, n_ctrl = 0;
	pthread_t tids[N_FUTEX_WAITERS];
	struct waiter_arg args[N_FUTEX_WAITERS];
	pthread_attr_t attr;
	int ready = 0;
	uint32_t target_bucket = 0;
	uint64_t coll_t[N_PROBES], ctrl_t[N_PROBES];
	uint64_t coll_med, ctrl_med;
	int spikes = 0;
	double ratio;

	region = mmap(NULL, map_pages * PAGE_SZ, PROT_READ | PROT_WRITE,
		      MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
	if (region == MAP_FAILED) {
		printf("kh: FAIL mmap global futex region errno=%d\n", errno);
		return -1;
	}

	for (size_t p = 0; p < map_pages && (n_wait < N_FUTEX_WAITERS ||
	     n_coll < N_PROBES || n_ctrl < N_PROBES); p++) {
		for (size_t off = 0; off < PAGE_SZ; off += 64) {
			uintptr_t ua = (uintptr_t)(region + p * PAGE_SZ + off);
			uint32_t b = futex_jhash_global(mm, ua) & mask;

			if (b == target_bucket) {
				if (n_wait < N_FUTEX_WAITERS)
					wait_addrs[n_wait++] = (uint32_t *)ua;
				else if (n_coll < N_PROBES)
					coll_addrs[n_coll++] = (uint32_t *)ua;
			} else if (n_ctrl < N_PROBES && off == 0 && (p & 3) == 0) {
				ctrl_addrs[n_ctrl++] = (uint32_t *)ua;
			}
		}
	}
	if (n_wait < N_FUTEX_WAITERS || n_coll < N_PROBES || n_ctrl < N_PROBES) {
		printf("kh: FAIL global futex candidate generation (%d/%d/%d)\n",
		       n_wait, n_coll, n_ctrl);
		munmap(region, map_pages * PAGE_SZ);
		return -1;
	}

	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, 64 * 1024);
	for (int i = 0; i < N_FUTEX_WAITERS; i++) {
		*wait_addrs[i] = 0;
		args[i].uaddr = wait_addrs[i];
		args[i].ready = &ready;
		if (pthread_create(&tids[i], &attr, futex_waiter_fn, &args[i]) != 0) {
			printf("kh: FAIL pthread_create %d\n", i);
			return -1;
		}
	}
	pthread_attr_destroy(&attr);

	while (__atomic_load_n(&ready, __ATOMIC_ACQUIRE) < N_FUTEX_WAITERS)
		usleep(1000);
	usleep(50000);

	for (int i = 0; i < N_PROBES; i++) {
		ctrl_t[i] = time_futex_wake(ctrl_addrs[i]);
		coll_t[i] = time_futex_wake(coll_addrs[i]);
	}

	/* Functional sanity: wake all 64 waiters and verify every wake returns 1 */
	int woken_total = 0;
	for (int i = 0; i < N_FUTEX_WAITERS; i++) {
		__atomic_store_n(wait_addrs[i], 1, __ATOMIC_RELEASE);
		int w = sys_futex(wait_addrs[i], FUTEX_WAKE_PRIVATE, INT_MAX);
		if (w > 0)
			woken_total += w;
	}
	for (int i = 0; i < N_FUTEX_WAITERS; i++)
		pthread_join(tids[i], NULL);
	munmap(region, map_pages * PAGE_SZ);

	coll_med = median_u64(coll_t, N_PROBES);
	ctrl_med = median_u64(ctrl_t, N_PROBES);
	ratio = ctrl_med ? ((double)coll_med / (double)ctrl_med) : 0.0;

	uint64_t thresh = (ctrl_med * 17) / 10; /* 1.7x control median */
	for (int i = 0; i < N_PROBES; i++) {
		if (coll_t[i] > thresh)
			spikes++;
	}

	printf("kh: global_futex buckets=%u waiters=%d woken=%d jhash2_coll_med_ns=%" PRIu64
	       " ctrl_med_ns=%" PRIu64 " ratio=%.2fx spikes=%d/%d\n",
	       futex_hashsize, N_FUTEX_WAITERS, woken_total,
	       coll_med, ctrl_med, ratio, spikes, N_PROBES);

	if (woken_total < N_FUTEX_WAITERS) {
		printf("kh: FAIL global futex wake regression woken=%d < %d\n",
		       woken_total, N_FUTEX_WAITERS);
		return -1;
	}

	if (expect_keyed) {
		if (ratio >= 1.50 || spikes >= N_PROBES / 2) {
			printf("kh: FAIL global futex still correlates with unkeyed jhash2 (ratio=%.2fx spikes=%d/%d)\n",
			       ratio, spikes, N_PROBES);
			return -1;
		}
	} else {
		if (ratio < 1.80 || spikes < (N_PROBES * 3) / 4) {
			printf("kh: FAIL global futex expected jhash2 collision spike (ratio=%.2fx spikes=%d/%d)\n",
			       ratio, spikes, N_PROBES);
			return -1;
		}
	}
	return 0;
}

/*
 * Check 3: Private futex (__futex_hash_private) empirical bucket-collision map.
 * Runs in a child process with a fixed 64-slot private hash table and fixed
 * user virtual base 0x20000000 so the exact observed colliding address indices
 * can be compared against jhash2 AND compared across two boots!
 */
static int check_private_futex_map(bool expect_keyed)
{
	pid_t pid = fork();

	if (pid < 0) {
		printf("kh: FAIL fork for private futex check\n");
		return -1;
	}
	if (pid > 0) {
		int status = 0;
		waitpid(pid, &status, 0);
		return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
	}

	/* Child process: fresh mm -> request 64-slot private futex hash */
	if (prctl(PR_FUTEX_HASH, PR_FUTEX_HASH_SET_SLOTS, PRIV_SLOTS, 0, 0) < 0) {
		printf("kh: FAIL PR_FUTEX_HASH_SET_SLOTS(%d) errno=%d\n",
		       PRIV_SLOTS, errno);
		_exit(1);
	}

	void *want_base = (void *)0x20000000UL;
	size_t map_len = (PRIV_SWEEP + 2) * PAGE_SZ;
	uint8_t *base = mmap(want_base, map_len, PROT_READ | PROT_WRITE,
			     MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE | MAP_FIXED_NOREPLACE,
			     -1, 0);
	if (base == MAP_FAILED) {
		base = mmap(NULL, map_len, PROT_READ | PROT_WRITE,
			    MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
	}
	if (base == MAP_FAILED) {
		printf("kh: FAIL mmap private futex region\n");
		_exit(1);
	}

	uint32_t *anchor = (uint32_t *)base;
	*anchor = 0;

	pthread_t tids[N_FUTEX_WAITERS];
	struct waiter_arg args[N_FUTEX_WAITERS];
	pthread_attr_t attr;
	int ready = 0;

	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, 64 * 1024);
	for (int i = 0; i < N_FUTEX_WAITERS; i++) {
		args[i].uaddr = anchor;
		args[i].ready = &ready;
		if (pthread_create(&tids[i], &attr, futex_waiter_fn, &args[i]) != 0)
			_exit(1);
	}
	pthread_attr_destroy(&attr);

	while (__atomic_load_n(&ready, __ATOMIC_ACQUIRE) < N_FUTEX_WAITERS)
		usleep(1000);
	usleep(50000);

	uint64_t times[PRIV_SWEEP];
	for (int k = 1; k <= PRIV_SWEEP; k++) {
		uint32_t *p = (uint32_t *)(base + (size_t)k * PAGE_SZ);
		times[k - 1] = time_futex_wake(p);
	}

	__atomic_store_n(anchor, 1, __ATOMIC_RELEASE);
	sys_futex(anchor, FUTEX_WAKE_PRIVATE, INT_MAX);
	for (int i = 0; i < N_FUTEX_WAITERS; i++)
		pthread_join(tids[i], NULL);

	uint64_t med = median_u64(times, PRIV_SWEEP);
	uint64_t thresh = (med * 22) / 10; /* 2.2x sweep median (128-waiter walk is ~3x) */
	uint32_t anchor_jbucket = futex_jhash_private((uintptr_t)anchor) & (PRIV_SLOTS - 1);

	int obs_idx[PRIV_SWEEP], n_obs = 0;
	int jh_idx[PRIV_SWEEP], n_jh = 0;
	int overlap = 0;

	for (int k = 1; k <= PRIV_SWEEP; k++) {
		uintptr_t ua = (uintptr_t)(base + (size_t)k * PAGE_SZ);
		bool is_jh = (futex_jhash_private(ua) & (PRIV_SLOTS - 1)) == anchor_jbucket;
		bool is_obs = times[k - 1] > thresh;

		if (is_jh)
			jh_idx[n_jh++] = k;
		if (is_obs)
			obs_idx[n_obs++] = k;
		if (is_jh && is_obs)
			overlap++;
	}

	printf("kh: private_futex_map slots=%d base=0x%" PRIxPTR " sweep_med_ns=%" PRIu64
	       " jhash2_pred=%d obs_hits=%d overlap=%d\n",
	       PRIV_SLOTS, (uintptr_t)base, med, n_jh, n_obs, overlap);

	printf("kh: private_futex_jhash2_set");
	for (int i = 0; i < n_jh; i++)
		printf(" %d", jh_idx[i]);
	printf("\n");

	printf("kh: private_futex_obs_set");
	for (int i = 0; i < n_obs; i++)
		printf(" %d", obs_idx[i]);
	printf("\n");

	munmap(base, map_len);

	if (expect_keyed) {
		/* Must still observe real bucket distribution, but not equal to jhash2 */
		if (n_obs == 0 || (n_obs == n_jh && overlap == n_jh)) {
			printf("kh: FAIL private futex map matches unkeyed jhash2 or found 0 hits\n");
			_exit(1);
		}
	} else {
		if (n_jh == 0 || overlap != n_jh || n_obs < n_jh) {
			printf("kh: FAIL private futex map did not match jhash2 (overlap=%d/%d obs=%d)\n",
			       overlap, n_jh, n_obs);
			_exit(1);
		}
	}
	_exit(0);
}

/*
 * Check 4: POSIX timer (hash_bucket) jhash2 collision probe using signal_struct *.
 */
static int check_posix_timers(uint64_t sig, uint32_t timer_hashsize, bool expect_keyed)
{
	uint32_t mask = timer_hashsize - 1;
	int pack_ids[N_TIMER_PACK];
	int coll_ids[N_PROBES];
	int ctrl_ids[N_PROBES];
	int n_pack = 0, n_coll = 0, n_ctrl = 0;
	uint32_t target_bucket = 0;
	struct sigevent sev;
	uint64_t coll_t[N_PROBES], ctrl_t[N_PROBES];
	uint64_t coll_med, ctrl_med;
	int spikes = 0;
	double ratio;

	if (prctl(PR_TIMER_CREATE_RESTORE_IDS, PR_TIMER_CREATE_RESTORE_IDS_ON,
		  0, 0, 0) < 0) {
		printf("kh: FAIL PR_TIMER_CREATE_RESTORE_IDS_ON errno=%d\n", errno);
		return -1;
	}

	for (uint32_t id = 1; id < 2000000 && (n_pack < N_TIMER_PACK ||
	     n_coll < N_PROBES || n_ctrl < N_PROBES); id++) {
		uint32_t b = timer_jhash(sig, id) & mask;

		if (b == target_bucket) {
			if (n_pack < N_TIMER_PACK)
				pack_ids[n_pack++] = (int)id;
			else if (n_coll < N_PROBES)
				coll_ids[n_coll++] = (int)id;
		} else if (n_ctrl < N_PROBES && (id % 97) == 0) {
			ctrl_ids[n_ctrl++] = (int)id;
		}
	}
	if (n_pack < N_TIMER_PACK || n_coll < N_PROBES || n_ctrl < N_PROBES) {
		printf("kh: FAIL posix timer candidate generation (%d/%d/%d)\n",
		       n_pack, n_coll, n_ctrl);
		return -1;
	}

	memset(&sev, 0, sizeof(sev));
	sev.sigev_notify = SIGEV_NONE;
	for (int i = 0; i < N_TIMER_PACK; i++) {
		int req = pack_ids[i];
		if (sys_timer_create(CLOCK_MONOTONIC, &sev, &req) != 0 ||
		    req != pack_ids[i]) {
			printf("kh: FAIL timer_create id=%d errno=%d\n",
			       pack_ids[i], errno);
			return -1;
		}
	}

	/* Functional sanity: arm and read back first timer */
	struct itimerspec arm = {
		.it_interval = { 0, 0 },
		.it_value = { 60, 0 },
	};
	struct itimerspec cur;
	if (sys_timer_settime(pack_ids[0], 0, &arm, NULL) != 0 ||
	    sys_timer_gettime(pack_ids[0], &cur) != 0 ||
	    cur.it_value.tv_sec <= 0) {
		printf("kh: FAIL timer_settime/gettime functional sanity\n");
		return -1;
	}

	/* Measure lookup latency of non-existent colliding vs non-colliding IDs */
	for (int i = 0; i < N_PROBES; i++) {
		ctrl_t[i] = time_timer_gettime(ctrl_ids[i]);
		coll_t[i] = time_timer_gettime(coll_ids[i]);
	}

	for (int i = 0; i < N_TIMER_PACK; i++) {
		if (sys_timer_delete(pack_ids[i]) != 0) {
			printf("kh: FAIL timer_delete id=%d errno=%d\n",
			       pack_ids[i], errno);
			return -1;
		}
	}

	coll_med = median_u64(coll_t, N_PROBES);
	ctrl_med = median_u64(ctrl_t, N_PROBES);
	ratio = ctrl_med ? ((double)coll_med / (double)ctrl_med) : 0.0;

	uint64_t thresh = (ctrl_med * 15) / 10; /* 1.5x control median */
	for (int i = 0; i < N_PROBES; i++) {
		if (coll_t[i] > thresh)
			spikes++;
	}

	printf("kh: posix_timer buckets=%u packed=%d jhash2_coll_med_ns=%" PRIu64
	       " ctrl_med_ns=%" PRIu64 " ratio=%.2fx spikes=%d/%d\n",
	       timer_hashsize, N_TIMER_PACK, coll_med, ctrl_med,
	       ratio, spikes, N_PROBES);

	if (expect_keyed) {
		if (ratio >= 1.40 || spikes >= N_PROBES / 2) {
			printf("kh: FAIL posix timer still correlates with unkeyed jhash2 (ratio=%.2fx spikes=%d/%d)\n",
			       ratio, spikes, N_PROBES);
			return -1;
		}
	} else {
		if (ratio < 1.60 || spikes < (N_PROBES * 3) / 4) {
			printf("kh: FAIL posix timer expected jhash2 collision spike (ratio=%.2fx spikes=%d/%d)\n",
			       ratio, spikes, N_PROBES);
			return -1;
		}
	}
	return 0;
}

int main(int argc, char **argv)
{
	uint32_t futex_hs, timer_hs;
	const char *mode;
	bool expect_keyed;
	uint64_t mm = 0, sig = 0;

	setvbuf(stdout, NULL, _IOLBF, 0);

	if (argc != 4) {
		fprintf(stderr, "usage: probe <futex_hashsize> <timer_hashsize> <unpatched|disabled|enabled>\n");
		return 2;
	}
	futex_hs = (uint32_t)strtoul(argv[1], NULL, 10);
	timer_hs = (uint32_t)strtoul(argv[2], NULL, 10);
	mode = argv[3];
	expect_keyed = (strcmp(mode, "enabled") == 0);

	if (check_sysctl(mode) != 0)
		return 1;

	/* Switch this process to global futex hash before oracle capture */
	if (prctl(PR_FUTEX_HASH, PR_FUTEX_HASH_SET_SLOTS, 0, 0, 0) < 0) {
		printf("kh: FAIL PR_FUTEX_HASH_SET_SLOTS(0) errno=%d\n", errno);
		return 1;
	}

	if (capture_mm_and_sig(&mm, &sig) != 0)
		return 1;

	/* Drop to unprivileged UID/GID 65534 for all collision probes */
	if (setgid(65534) != 0 || setuid(65534) != 0) {
		printf("kh: FAIL drop privileges errno=%d\n", errno);
		return 1;
	}
	printf("kh: uid=%u mode=%s futex_buckets=%u timer_buckets=%u\n",
	       (unsigned int)getuid(), mode, futex_hs, timer_hs);

	if (check_global_futex(mm, futex_hs, expect_keyed) != 0)
		return 1;
	if (check_private_futex_map(expect_keyed) != 0)
		return 1;
	if (check_posix_timers(sig, timer_hs, expect_keyed) != 0)
		return 1;

	printf("kh: ok\n");
	return 0;
}
