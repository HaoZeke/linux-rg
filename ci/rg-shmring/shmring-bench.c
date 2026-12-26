/*
 * Functional test suite and two-process 1,000,000-message IPC benchmark for
 * /dev/rg_shmring (patch 0093).
 *
 * Subcommands:
 *   shmring-bench selftest   - validate ioctl bounds, mmap guards, poll/epoll,
 *                              POLLHUP, show_fdinfo, same-UID isolation, MPSC
 *   shmring-bench bench [N]  - two-process N-message IPC benchmark (default
 *                              1,000,000) at 64 B and 4096 B comparing
 *                              AF_UNIX SOCK_SEQPACKET, pipe(), and
 *                              /dev/rg_shmring mmap() SPSC rings.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/perf_event.h>
#include <linux/rg_shmring.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DEV_PATH "/dev/rg_shmring"

static int g_failed;

static void check(int cond, const char *name)
{
	if (cond) {
		printf("ok    %s\n", name);
	} else {
		printf("FAIL  %s (errno=%d: %s)\n", name, errno, strerror(errno));
		g_failed++;
	}
	fflush(stdout);
}

static inline uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static inline void cpu_relax(void)
{
#if defined(__x86_64__) || defined(__i386__)
	__builtin_ia32_pause();
#else
	__asm__ __volatile__("" ::: "memory");
#endif
}

static int cmp_u32(const void *a, const void *b)
{
	uint32_t x = *(const uint32_t *)a;
	uint32_t y = *(const uint32_t *)b;

	return (x > y) - (x < y);
}

/* Open a perf tracepoint counter for raw_syscalls:sys_enter on pid (0 = self). */
static int read_sys_enter_id(void)
{
	static const char *const paths[] = {
		"/sys/kernel/tracing/events/raw_syscalls/sys_enter/id",
		"/sys/kernel/debug/tracing/events/raw_syscalls/sys_enter/id",
	};
	for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
		FILE *fp = fopen(paths[i], "r");
		if (fp) {
			int id = -1;
			if (fscanf(fp, "%d", &id) == 1 && id > 0) {
				fclose(fp);
				return id;
			}
			fclose(fp);
		}
	}
	return -1;
}

static int open_syscall_counter(int tp_id)
{
	struct perf_event_attr pe;

	if (tp_id <= 0)
		return -1;
	memset(&pe, 0, sizeof(pe));
	pe.type = PERF_TYPE_TRACEPOINT;
	pe.size = sizeof(pe);
	pe.config = (uint64_t)tp_id;
	pe.disabled = 1;
	pe.exclude_kernel = 0;
	pe.exclude_hv = 1;
	return (int)syscall(__NR_perf_event_open, &pe, 0, -1, -1, 0);
}

static uint64_t read_counter(int fd)
{
	uint64_t val = 0;

	if (fd < 0)
		return 0;
	if (read(fd, &val, sizeof(val)) != (ssize_t)sizeof(val))
		return 0;
	return val;
}

static int send_all_pipe(int fd, const void *buf, size_t len, uint64_t *calls)
{
	const uint8_t *p = buf;
	size_t left = len;

	while (left > 0) {
		ssize_t n = write(fd, p, left);
		(*calls)++;
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		p += (size_t)n;
		left -= (size_t)n;
	}
	return 0;
}

static int recv_all_pipe(int fd, void *buf, size_t len, uint64_t *calls)
{
	uint8_t *p = buf;
	size_t left = len;

	while (left > 0) {
		ssize_t n = read(fd, p, left);
		(*calls)++;
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (n == 0)
			return -1;
		p += (size_t)n;
		left -= (size_t)n;
	}
	return 0;
}

static void shmring_init_hdr(struct rg_shmring_hdr *hdr,
			     const struct rg_shmring_create *cr)
{
	hdr->magic = RG_SHMRING_HEADER_MAGIC;
	hdr->version = RG_SHMRING_ABI_VERSION;
	hdr->flags = cr->flags;
	hdr->slot_count = cr->slot_count;
	hdr->slot_size = cr->slot_size;
	hdr->slot_stride = cr->slot_stride;
	hdr->data_offset = cr->data_offset;
	hdr->mmap_size = cr->mmap_size;
	__atomic_store_n(&hdr->prod_head, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&hdr->prod_tail, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&hdr->cons_head, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&hdr->prod_waiting, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&hdr->cons_waiting, 0, __ATOMIC_RELEASE);
}

static inline struct rg_shmring_slot_hdr *
shmring_slot(void *base, const struct rg_shmring_hdr *hdr, uint64_t idx)
{
	uint64_t mask = (uint64_t)hdr->slot_count - 1ULL;
	size_t off = (size_t)hdr->data_offset +
		     (size_t)(idx & mask) * (size_t)hdr->slot_stride;

	return (struct rg_shmring_slot_hdr *)((uint8_t *)base + off);
}

/* --------------------- Functional selftests --------------------- */

static void test_validation_and_mmap_guards(void)
{
	int fd = open(DEV_PATH, O_RDWR);
	check(fd >= 0, "open /dev/rg_shmring");
	if (fd < 0)
		return;

	/* mmap before CREATE/ATTACH must fail with ENODEV */
	void *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	check(p == MAP_FAILED && errno == ENODEV, "mmap before bind fails with ENODEV");

	/* Invalid slot_count / slot_size / flags */
	struct rg_shmring_create cr;
	memset(&cr, 0, sizeof(cr));
	cr.slot_count = 3; /* not power of two */
	cr.slot_size = 64;
	check(ioctl(fd, RG_SHMRING_IOC_CREATE, &cr) < 0 && errno == EINVAL,
	      "CREATE rejects non-power-of-two slot_count with EINVAL");

	memset(&cr, 0, sizeof(cr));
	cr.slot_count = 8; /* below MIN_SLOTS=16 */
	cr.slot_size = 64;
	check(ioctl(fd, RG_SHMRING_IOC_CREATE, &cr) < 0 && errno == EINVAL,
	      "CREATE rejects slot_count < 16 with EINVAL");

	memset(&cr, 0, sizeof(cr));
	cr.slot_count = 64;
	cr.slot_size = 8; /* below MIN_SLOT_SIZE=16 */
	check(ioctl(fd, RG_SHMRING_IOC_CREATE, &cr) < 0 && errno == EINVAL,
	      "CREATE rejects slot_size < 16 with EINVAL");

	memset(&cr, 0, sizeof(cr));
	cr.slot_count = 64;
	cr.slot_size = 64;
	cr.flags = 0x8000U;
	check(ioctl(fd, RG_SHMRING_IOC_CREATE, &cr) < 0 && errno == EINVAL,
	      "CREATE rejects unknown flags with EINVAL");

	/* Unknown ioctl -> ENOTTY */
	check(ioctl(fd, _IO(RG_SHMRING_IOC_MAGIC, 0x7F), 0) < 0 && errno == ENOTTY,
	      "unknown ioctl returns ENOTTY");

	/* Nonexistent attach -> ENOENT */
	struct rg_shmring_attach at;
	memset(&at, 0, sizeof(at));
	at.ring_id = 999999U;
	check(ioctl(fd, RG_SHMRING_IOC_ATTACH, &at) < 0 && errno == ENOENT,
	      "ATTACH nonexistent ring returns ENOENT");

	/* Valid CREATE */
	memset(&cr, 0, sizeof(cr));
	cr.slot_count = 64;
	cr.slot_size = 64;
	cr.flags = RG_SHMRING_F_SPSC;
	check(ioctl(fd, RG_SHMRING_IOC_CREATE, &cr) == 0 && cr.ring_id > 0 &&
	      cr.mmap_size >= 8192 && cr.num_pages >= 2,
	      "CREATE valid SPSC ring succeeds");

	/* Double CREATE on same fd -> EBUSY */
	check(ioctl(fd, RG_SHMRING_IOC_CREATE, &cr) < 0 && errno == EBUSY,
	      "second CREATE on bound fd returns EBUSY");

	/* mmap guard checks */
	p = mmap(NULL, cr.mmap_size, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
	check(p == MAP_FAILED && errno == EINVAL, "mmap rejects MAP_PRIVATE with EINVAL");

	p = mmap(NULL, cr.mmap_size - 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	check(p == MAP_FAILED && errno == EINVAL, "mmap rejects wrong size with EINVAL");

	p = mmap(NULL, cr.mmap_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 4096);
	check(p == MAP_FAILED && errno == EINVAL, "mmap rejects non-zero pgoff with EINVAL");

	p = mmap(NULL, cr.mmap_size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_SHARED, fd, 0);
	check(p == MAP_FAILED && errno == EPERM, "mmap rejects PROT_EXEC with EPERM");

	/* Valid mmap */
	p = mmap(NULL, cr.mmap_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	check(p != MAP_FAILED, "valid MAP_SHARED mmap succeeds");
	if (p != MAP_FAILED) {
		/* Verify pages were zeroed (__GFP_ZERO). */
		const uint8_t *b = p;
		int all_zero = 1;
		for (size_t i = 0; i < cr.mmap_size; i++) {
			if (b[i] != 0) {
				all_zero = 0;
				break;
			}
		}
		check(all_zero, "newly mapped ring pages are zero-filled");
		munmap(p, cr.mmap_size);
	}

	/* show_fdinfo check */
	char path[64], buf[512];
	snprintf(path, sizeof(path), "/proc/self/fdinfo/%d", fd);
	int fdi = open(path, O_RDONLY);
	ssize_t n = (fdi >= 0) ? read(fdi, buf, sizeof(buf) - 1) : -1;
	if (fdi >= 0)
		close(fdi);
	if (n > 0)
		buf[n] = '\0';
	check(n > 0 && strstr(buf, "rg_shmring_id:") != NULL &&
	      strstr(buf, "rg_shmring_mode:\tspsc") != NULL &&
	      strstr(buf, "rg_shmring_slots:\t64") != NULL,
	      "/proc/self/fdinfo exposes rg_shmring metadata");

	/* INFO ioctl */
	struct rg_shmring_info info;
	memset(&info, 0, sizeof(info));
	check(ioctl(fd, RG_SHMRING_IOC_INFO, &info) == 0 &&
	      info.ring_id == cr.ring_id && info.attached == 1 &&
	      info.slot_count == 64 && info.slot_size == 64,
	      "INFO ioctl returns exact ring metadata");

	close(fd);
}

static void test_poll_epoll_and_hup(void)
{
	int tx_fd = open(DEV_PATH, O_RDWR);
	int rx_fd = open(DEV_PATH, O_RDWR);
	check(tx_fd >= 0 && rx_fd >= 0, "open two fds for poll/epoll test");
	if (tx_fd < 0 || rx_fd < 0)
		return;

	struct rg_shmring_create cr;
	memset(&cr, 0, sizeof(cr));
	cr.slot_count = 64;
	cr.slot_size = 64;
	check(ioctl(tx_fd, RG_SHMRING_IOC_CREATE, &cr) == 0, "poll test: CREATE");

	struct rg_shmring_attach at;
	memset(&at, 0, sizeof(at));
	at.ring_id = cr.ring_id;
	check(ioctl(rx_fd, RG_SHMRING_IOC_ATTACH, &at) == 0, "poll test: ATTACH");

	int ep = epoll_create1(0);
	struct epoll_event ev;
	memset(&ev, 0, sizeof(ev));
	ev.events = EPOLLIN;
	ev.data.fd = rx_fd;
	check(ep >= 0 && epoll_ctl(ep, EPOLL_CTL_ADD, rx_fd, &ev) == 0,
	      "epoll_ctl(ADD, EPOLLIN) succeeds");

	/* Verify epoll does not spuriously fire before NOTIFY_DATA. */
	struct epoll_event out;
	int rc = epoll_wait(ep, &out, 1, 20);
	check(rc == 0, "epoll_wait times out cleanly when no data notified");

	/* Fork notifier to wake rx_fd via RG_SHMRING_IOC_NOTIFY(NOTIFY_DATA). */
	pid_t pid = fork();
	if (pid == 0) {
		usleep(40000);
		struct rg_shmring_notify nt;
		memset(&nt, 0, sizeof(nt));
		nt.flags = RG_SHMRING_NOTIFY_DATA;
		nt.msgs = 1;
		nt.bytes = 64;
		_exit(ioctl(tx_fd, RG_SHMRING_IOC_NOTIFY, &nt) == 0 ? 0 : 1);
	}

	uint64_t t0 = now_ns();
	rc = epoll_wait(ep, &out, 1, 2000);
	uint64_t dt_ms = (now_ns() - t0) / 1000000ULL;
	int st = 0;
	waitpid(pid, &st, 0);
	check(rc == 1 && (out.events & EPOLLIN) != 0 && dt_ms < 1500 &&
	      WIFEXITED(st) && WEXITSTATUS(st) == 0,
	      "epoll_wait wakes promptly with EPOLLIN on NOTIFY_DATA");

	/* Acknowledge epoch and verify POLLIN clears. */
	struct rg_shmring_notify ack;
	memset(&ack, 0, sizeof(ack));
	ack.flags = RG_SHMRING_NOTIFY_ACK;
	check(ioctl(rx_fd, RG_SHMRING_IOC_NOTIFY, &ack) == 0, "NOTIFY_ACK succeeds");

	struct pollfd pfd = { .fd = rx_fd, .events = POLLIN };
	check(poll(&pfd, 1, 10) == 0, "POLLIN clears after NOTIFY_ACK");

	/* Close producer fd -> consumer gets POLLHUP. */
	close(tx_fd);
	pfd.revents = 0;
	rc = poll(&pfd, 1, 500);
	check(rc == 1 && (pfd.revents & POLLHUP) != 0,
	      "closing peer fd triggers POLLHUP on remaining peer");

	close(ep);
	close(rx_fd);
}

static void test_same_uid_isolation(void)
{
	int p_id[2], p_done[2];
	if (pipe(p_id) != 0 || pipe(p_done) != 0) {
		check(0, "uid isolation: pipe setup");
		return;
	}

	pid_t owner = fork();
	if (owner == 0) {
		close(p_id[0]);
		close(p_done[1]);
		if (setgid(1000) != 0 || setuid(1000) != 0)
			_exit(10);
		int fd = open(DEV_PATH, O_RDWR);
		if (fd < 0)
			_exit(11);
		struct rg_shmring_create cr;
		memset(&cr, 0, sizeof(cr));
		cr.slot_count = 32;
		cr.slot_size = 64;
		if (ioctl(fd, RG_SHMRING_IOC_CREATE, &cr) != 0)
			_exit(12);
		uint32_t rid = cr.ring_id;
		if (write(p_id[1], &rid, sizeof(rid)) != (ssize_t)sizeof(rid))
			_exit(13);
		char ch = 0;
		if (read(p_done[0], &ch, 1) < 0)
			_exit(14);
		close(fd);
		_exit(0);
	}

	close(p_id[1]);
	close(p_done[0]);
	uint32_t rid = 0;
	ssize_t n = read(p_id[0], &rid, sizeof(rid));
	close(p_id[0]);
	check(n == (ssize_t)sizeof(rid) && rid > 0, "UID 1000 created ring");

	/* Different UID (1001) must get EACCES. */
	pid_t foreign = fork();
	if (foreign == 0) {
		if (setgid(1001) != 0 || setuid(1001) != 0)
			_exit(20);
		int fd = open(DEV_PATH, O_RDWR);
		if (fd < 0)
			_exit(21);
		struct rg_shmring_attach at;
		memset(&at, 0, sizeof(at));
		at.ring_id = rid;
		int rc = ioctl(fd, RG_SHMRING_IOC_ATTACH, &at);
		int err = errno;
		close(fd);
		_exit((rc < 0 && err == EACCES) ? 0 : 22);
	}
	int st = 0;
	waitpid(foreign, &st, 0);
	check(WIFEXITED(st) && WEXITSTATUS(st) == 0,
	      "different UID (1001) ATTACH rejected with EACCES");

	/* Same UID (1000) must succeed. */
	pid_t peer = fork();
	if (peer == 0) {
		if (setgid(1000) != 0 || setuid(1000) != 0)
			_exit(30);
		int fd = open(DEV_PATH, O_RDWR);
		if (fd < 0)
			_exit(31);
		struct rg_shmring_attach at;
		memset(&at, 0, sizeof(at));
		at.ring_id = rid;
		int rc = ioctl(fd, RG_SHMRING_IOC_ATTACH, &at);
		close(fd);
		_exit(rc == 0 ? 0 : 32);
	}
	waitpid(peer, &st, 0);
	check(WIFEXITED(st) && WEXITSTATUS(st) == 0,
	      "same UID (1000) ATTACH succeeds");

	char go = 1;
	if (write(p_done[1], &go, 1) != 1)
		check(0, "uid isolation: signal owner exit");
	close(p_done[1]);
	waitpid(owner, &st, 0);
	check(WIFEXITED(st) && WEXITSTATUS(st) == 0, "UID 1000 owner exited cleanly");
}

static void test_mpsc_multiprocess(void)
{
	const int n_prod = 4;
	const uint64_t per_prod = 10000;
	const uint64_t total = (uint64_t)n_prod * per_prod;

	int fd = open(DEV_PATH, O_RDWR);
	check(fd >= 0, "MPSC: open /dev/rg_shmring");
	if (fd < 0)
		return;

	struct rg_shmring_create cr;
	memset(&cr, 0, sizeof(cr));
	cr.slot_count = 1024;
	cr.slot_size = 64;
	cr.flags = RG_SHMRING_F_MPSC;
	check(ioctl(fd, RG_SHMRING_IOC_CREATE, &cr) == 0, "MPSC: CREATE ring");

	void *base = mmap(NULL, cr.mmap_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	check(base != MAP_FAILED, "MPSC: mmap ring");
	if (base == MAP_FAILED) {
		close(fd);
		return;
	}
	struct rg_shmring_hdr *hdr = base;
	shmring_init_hdr(hdr, &cr);

	pid_t pids[4];
	for (int p = 0; p < n_prod; p++) {
		pids[p] = fork();
		if (pids[p] == 0) {
			int pfd = open(DEV_PATH, O_RDWR);
			if (pfd < 0)
				_exit(1);
			struct rg_shmring_attach at;
			memset(&at, 0, sizeof(at));
			at.ring_id = cr.ring_id;
			if (ioctl(pfd, RG_SHMRING_IOC_ATTACH, &at) != 0)
				_exit(2);
			void *pbase = mmap(NULL, at.mmap_size, PROT_READ | PROT_WRITE,
					   MAP_SHARED, pfd, 0);
			if (pbase == MAP_FAILED)
				_exit(3);
			struct rg_shmring_hdr *ph = pbase;
			uint64_t cap = ph->slot_count;

			for (uint64_t i = 0; i < per_prod; i++) {
				uint64_t ticket = __atomic_fetch_add(&ph->prod_head, 1,
								     __ATOMIC_ACQ_REL);
				while (ticket - __atomic_load_n(&ph->cons_head, __ATOMIC_ACQUIRE) >= cap)
					sched_yield();

				struct rg_shmring_slot_hdr *s = shmring_slot(pbase, ph, ticket);
				uint64_t *payload = (uint64_t *)(s + 1);
				payload[0] = (uint64_t)p;
				payload[1] = i;
				payload[2] = ((uint64_t)p << 48) ^ i ^ 0x5A5A5A5A5A5A5A5AULL;
				s->len = 24;
				s->flags = (uint32_t)p;
				__atomic_store_n(&s->seq, ticket + 1, __ATOMIC_RELEASE);
			}
			munmap(pbase, at.mmap_size);
			close(pfd);
			_exit(0);
		}
	}

	uint64_t seen_per_prod[4] = { 0, 0, 0, 0 };
	int bad = 0;
	for (uint64_t c = 0; c < total; c++) {
		struct rg_shmring_slot_hdr *s = shmring_slot(base, hdr, c);
		while (__atomic_load_n(&s->seq, __ATOMIC_ACQUIRE) != c + 1)
			cpu_relax();
		const uint64_t *payload = (const uint64_t *)(s + 1);
		uint64_t who = payload[0];
		uint64_t idx = payload[1];
		uint64_t chk = ((who << 48) ^ idx ^ 0x5A5A5A5A5A5A5A5AULL);
		if (who >= 4 || payload[2] != chk || s->len != 24)
			bad++;
		else
			seen_per_prod[who]++;
		__atomic_store_n(&hdr->cons_head, c + 1, __ATOMIC_RELEASE);
	}

	int all_ok = (bad == 0);
	for (int p = 0; p < n_prod; p++) {
		int st = 0;
		waitpid(pids[p], &st, 0);
		if (!WIFEXITED(st) || WEXITSTATUS(st) != 0)
			all_ok = 0;
		if (seen_per_prod[p] != per_prod)
			all_ok = 0;
	}
	check(all_ok, "MPSC 4-process 40,000-message lock-free transfer verified intact");

	munmap(base, cr.mmap_size);
	close(fd);
}

/* --------------------- 2-process IPC benchmark --------------------- */

struct bench_result {
	const char *transport;
	size_t payload_bytes;
	uint64_t msgs;
	uint64_t elapsed_ns;
	uint64_t p50_ns;
	uint64_t p99_ns;
	uint64_t tx_syscalls_kern;
	uint64_t rx_syscalls_kern;
	uint64_t tx_syscalls_user;
	uint64_t rx_syscalls_user;
	uint64_t bad_msgs;
};

struct bench_shared {
	uint64_t tx_syscalls_kern;
	uint64_t tx_syscalls_user;
	uint64_t tx_ready;
	uint64_t start_go;
};

static void fill_msg(uint8_t *buf, size_t len, uint64_t seq, uint64_t ts)
{
	memcpy(buf, &ts, sizeof(ts));
	memcpy(buf + 8, &seq, sizeof(seq));
	buf[len - 1] = (uint8_t)(seq ^ 0xA5U);
}

static int verify_msg(const uint8_t *buf, size_t len, uint64_t expected_seq,
		      uint64_t *ts_out)
{
	uint64_t seq = 0;

	memcpy(ts_out, buf, sizeof(*ts_out));
	memcpy(&seq, buf + 8, sizeof(seq));
	if (seq != expected_seq)
		return 0;
	if (buf[len - 1] != (uint8_t)(expected_seq ^ 0xA5U))
		return 0;
	return 1;
}

static struct bench_result run_unix_seqpacket(uint64_t n_msgs, size_t payload, int tp_id)
{
	struct bench_result res;
	memset(&res, 0, sizeof(res));
	res.transport = "AF_UNIX_SEQPACKET";
	res.payload_bytes = payload;
	res.msgs = n_msgs;

	int sv[2];
	if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) != 0)
		exit(2);

	struct bench_shared *sh = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
				       MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	uint32_t *lats = calloc(n_msgs, sizeof(uint32_t));
	uint8_t *buf = calloc(1, payload);
	if (!sh || !lats || !buf)
		exit(3);

	pid_t pid = fork();
	if (pid == 0) {
		close(sv[0]);
		int pfd = open_syscall_counter(tp_id);
		uint64_t calls = 0;
		__atomic_store_n(&sh->tx_ready, 1, __ATOMIC_RELEASE);
		while (!__atomic_load_n(&sh->start_go, __ATOMIC_ACQUIRE))
			cpu_relax();
		if (pfd >= 0) {
			ioctl(pfd, PERF_EVENT_IOC_RESET, 0);
			ioctl(pfd, PERF_EVENT_IOC_ENABLE, 0);
		}
		for (uint64_t i = 0; i < n_msgs; i++) {
			fill_msg(buf, payload, i, now_ns());
			ssize_t n;
			do {
				n = send(sv[1], buf, payload, 0);
				calls++;
			} while (n < 0 && errno == EINTR);
			if (n != (ssize_t)payload)
				_exit(10);
		}
		if (pfd >= 0) {
			ioctl(pfd, PERF_EVENT_IOC_DISABLE, 0);
			sh->tx_syscalls_kern = read_counter(pfd);
			close(pfd);
		}
		sh->tx_syscalls_user = calls;
		close(sv[1]);
		_exit(0);
	}

	close(sv[1]);
	int pfd = open_syscall_counter(tp_id);
	uint64_t rx_calls = 0;
	while (!__atomic_load_n(&sh->tx_ready, __ATOMIC_ACQUIRE))
		cpu_relax();

	if (pfd >= 0) {
		ioctl(pfd, PERF_EVENT_IOC_RESET, 0);
		ioctl(pfd, PERF_EVENT_IOC_ENABLE, 0);
	}
	uint64_t t0 = now_ns();
	__atomic_store_n(&sh->start_go, 1, __ATOMIC_RELEASE);

	for (uint64_t i = 0; i < n_msgs; i++) {
		ssize_t n;
		do {
			n = recv(sv[0], buf, payload, 0);
			rx_calls++;
		} while (n < 0 && errno == EINTR);
		uint64_t t1 = now_ns();
		uint64_t ts = 0;
		if (n != (ssize_t)payload || !verify_msg(buf, payload, i, &ts))
			res.bad_msgs++;
		uint64_t d = (t1 >= ts) ? (t1 - ts) : 0;
		lats[i] = (d > UINT32_MAX) ? UINT32_MAX : (uint32_t)d;
	}
	res.elapsed_ns = now_ns() - t0;
	if (pfd >= 0) {
		ioctl(pfd, PERF_EVENT_IOC_DISABLE, 0);
		res.rx_syscalls_kern = read_counter(pfd);
		close(pfd);
	}
	res.rx_syscalls_user = rx_calls;

	int st = 0;
	waitpid(pid, &st, 0);
	res.tx_syscalls_kern = sh->tx_syscalls_kern;
	res.tx_syscalls_user = sh->tx_syscalls_user;

	qsort(lats, n_msgs, sizeof(uint32_t), cmp_u32);
	res.p50_ns = lats[n_msgs / 2];
	res.p99_ns = lats[(n_msgs * 99) / 100];

	close(sv[0]);
	free(buf);
	free(lats);
	munmap(sh, 4096);
	return res;
}

static struct bench_result run_pipe(uint64_t n_msgs, size_t payload, int tp_id)
{
	struct bench_result res;
	memset(&res, 0, sizeof(res));
	res.transport = "pipe()";
	res.payload_bytes = payload;
	res.msgs = n_msgs;

	int p[2];
	if (pipe(p) != 0)
		exit(2);

	struct bench_shared *sh = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
				       MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	uint32_t *lats = calloc(n_msgs, sizeof(uint32_t));
	uint8_t *buf = calloc(1, payload);
	if (!sh || !lats || !buf)
		exit(3);

	pid_t pid = fork();
	if (pid == 0) {
		close(p[0]);
		int pfd = open_syscall_counter(tp_id);
		uint64_t calls = 0;
		__atomic_store_n(&sh->tx_ready, 1, __ATOMIC_RELEASE);
		while (!__atomic_load_n(&sh->start_go, __ATOMIC_ACQUIRE))
			cpu_relax();
		if (pfd >= 0) {
			ioctl(pfd, PERF_EVENT_IOC_RESET, 0);
			ioctl(pfd, PERF_EVENT_IOC_ENABLE, 0);
		}
		for (uint64_t i = 0; i < n_msgs; i++) {
			fill_msg(buf, payload, i, now_ns());
			if (send_all_pipe(p[1], buf, payload, &calls) != 0)
				_exit(11);
		}
		if (pfd >= 0) {
			ioctl(pfd, PERF_EVENT_IOC_DISABLE, 0);
			sh->tx_syscalls_kern = read_counter(pfd);
			close(pfd);
		}
		sh->tx_syscalls_user = calls;
		close(p[1]);
		_exit(0);
	}

	close(p[1]);
	int pfd = open_syscall_counter(tp_id);
	uint64_t rx_calls = 0;
	while (!__atomic_load_n(&sh->tx_ready, __ATOMIC_ACQUIRE))
		cpu_relax();

	if (pfd >= 0) {
		ioctl(pfd, PERF_EVENT_IOC_RESET, 0);
		ioctl(pfd, PERF_EVENT_IOC_ENABLE, 0);
	}
	uint64_t t0 = now_ns();
	__atomic_store_n(&sh->start_go, 1, __ATOMIC_RELEASE);

	for (uint64_t i = 0; i < n_msgs; i++) {
		if (recv_all_pipe(p[0], buf, payload, &rx_calls) != 0)
			res.bad_msgs++;
		uint64_t t1 = now_ns();
		uint64_t ts = 0;
		if (!verify_msg(buf, payload, i, &ts))
			res.bad_msgs++;
		uint64_t d = (t1 >= ts) ? (t1 - ts) : 0;
		lats[i] = (d > UINT32_MAX) ? UINT32_MAX : (uint32_t)d;
	}
	res.elapsed_ns = now_ns() - t0;
	if (pfd >= 0) {
		ioctl(pfd, PERF_EVENT_IOC_DISABLE, 0);
		res.rx_syscalls_kern = read_counter(pfd);
		close(pfd);
	}
	res.rx_syscalls_user = rx_calls;

	int st = 0;
	waitpid(pid, &st, 0);
	res.tx_syscalls_kern = sh->tx_syscalls_kern;
	res.tx_syscalls_user = sh->tx_syscalls_user;

	qsort(lats, n_msgs, sizeof(uint32_t), cmp_u32);
	res.p50_ns = lats[n_msgs / 2];
	res.p99_ns = lats[(n_msgs * 99) / 100];

	close(p[0]);
	free(buf);
	free(lats);
	munmap(sh, 4096);
	return res;
}

static struct bench_result run_rg_shmring(uint64_t n_msgs, size_t payload, int tp_id)
{
	struct bench_result res;
	memset(&res, 0, sizeof(res));
	res.transport = "rg_shmring_mmap";
	res.payload_bytes = payload;
	res.msgs = n_msgs;

	int rx_fd = open(DEV_PATH, O_RDWR);
	if (rx_fd < 0)
		exit(4);

	struct rg_shmring_create cr;
	memset(&cr, 0, sizeof(cr));
	/* Bounded ring (64 KiB at 4 KiB slots, 4 KiB at 64 B slots) keeps queue depth tight. */
	cr.slot_count = (payload >= 4096) ? 16 : 64;
	cr.slot_size = (uint32_t)payload;
	cr.flags = RG_SHMRING_F_SPSC;
	if (ioctl(rx_fd, RG_SHMRING_IOC_CREATE, &cr) != 0)
		exit(5);

	void *rx_base = mmap(NULL, cr.mmap_size, PROT_READ | PROT_WRITE,
			     MAP_SHARED, rx_fd, 0);
	if (rx_base == MAP_FAILED)
		exit(6);
	struct rg_shmring_hdr *rx_hdr = rx_base;
	shmring_init_hdr(rx_hdr, &cr);

	struct bench_shared *sh = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
				       MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	uint32_t *lats = calloc(n_msgs, sizeof(uint32_t));
	if (!sh || !lats)
		exit(7);

	pid_t pid = fork();
	if (pid == 0) {
		munmap(rx_base, cr.mmap_size);
		close(rx_fd);

		int tx_fd = open(DEV_PATH, O_RDWR);
		if (tx_fd < 0)
			_exit(20);
		struct rg_shmring_attach at;
		memset(&at, 0, sizeof(at));
		at.ring_id = cr.ring_id;
		if (ioctl(tx_fd, RG_SHMRING_IOC_ATTACH, &at) != 0)
			_exit(21);
		void *tx_base = mmap(NULL, at.mmap_size, PROT_READ | PROT_WRITE,
				     MAP_SHARED, tx_fd, 0);
		if (tx_base == MAP_FAILED)
			_exit(22);
		struct rg_shmring_hdr *hdr = tx_base;
		uint64_t cap = hdr->slot_count;
		uint64_t head = 0;
		uint64_t overruns = 0;
		uint64_t calls = 0;

		int pfd = open_syscall_counter(tp_id);
		__atomic_store_n(&sh->tx_ready, 1, __ATOMIC_RELEASE);
		while (!__atomic_load_n(&sh->start_go, __ATOMIC_ACQUIRE))
			cpu_relax();

		if (pfd >= 0) {
			ioctl(pfd, PERF_EVENT_IOC_RESET, 0);
			ioctl(pfd, PERF_EVENT_IOC_ENABLE, 0);
		}

		for (uint64_t i = 0; i < n_msgs; i++) {
			uint32_t spins = 0;
			while (head - __atomic_load_n(&hdr->cons_head, __ATOMIC_ACQUIRE) >= cap) {
				if (++spins < 1024U) {
					cpu_relax();
				} else {
					overruns++;
					__atomic_store_n(&hdr->prod_waiting, 1, __ATOMIC_RELEASE);
					if (head - __atomic_load_n(&hdr->cons_head, __ATOMIC_ACQUIRE) >= cap) {
						struct pollfd pf = { .fd = tx_fd, .events = POLLOUT };
						(void)poll(&pf, 1, 2);
						calls++;
						struct rg_shmring_notify ack = { .flags = RG_SHMRING_NOTIFY_ACK };
						(void)ioctl(tx_fd, RG_SHMRING_IOC_NOTIFY, &ack);
						calls++;
					}
					__atomic_store_n(&hdr->prod_waiting, 0, __ATOMIC_RELEASE);
					spins = 0;
				}
			}

			struct rg_shmring_slot_hdr *s = shmring_slot(tx_base, hdr, head);
			uint8_t *dst = (uint8_t *)(s + 1);
			fill_msg(dst, payload, i, now_ns());
			s->len = (uint32_t)payload;
			s->flags = 0;
			__atomic_store_n(&s->seq, head + 1, __ATOMIC_RELEASE);
			head++;
			__atomic_store_n(&hdr->prod_head, head, __ATOMIC_RELEASE);

			if (__builtin_expect(__atomic_load_n(&hdr->cons_waiting, __ATOMIC_ACQUIRE) != 0, 0)) {
				struct rg_shmring_notify nt = { .flags = RG_SHMRING_NOTIFY_DATA };
				(void)ioctl(tx_fd, RG_SHMRING_IOC_NOTIFY, &nt);
				calls++;
			}
		}

		/* One final stats telemetry commit into kernel debugfs. */
		struct rg_shmring_notify fin;
		memset(&fin, 0, sizeof(fin));
		fin.flags = RG_SHMRING_NOTIFY_STATS_ONLY | RG_SHMRING_NOTIFY_DATA;
		fin.msgs = n_msgs;
		fin.bytes = n_msgs * (uint64_t)payload;
		fin.overruns = overruns;
		(void)ioctl(tx_fd, RG_SHMRING_IOC_NOTIFY, &fin);
		calls++;

		if (pfd >= 0) {
			ioctl(pfd, PERF_EVENT_IOC_DISABLE, 0);
			sh->tx_syscalls_kern = read_counter(pfd);
			close(pfd);
		}
		sh->tx_syscalls_user = calls;

		munmap(tx_base, at.mmap_size);
		close(tx_fd);
		_exit(0);
	}

	int pfd = open_syscall_counter(tp_id);
	uint64_t rx_calls = 0;
	uint64_t tail = 0;
	while (!__atomic_load_n(&sh->tx_ready, __ATOMIC_ACQUIRE))
		cpu_relax();

	if (pfd >= 0) {
		ioctl(pfd, PERF_EVENT_IOC_RESET, 0);
		ioctl(pfd, PERF_EVENT_IOC_ENABLE, 0);
	}
	uint64_t t0 = now_ns();
	__atomic_store_n(&sh->start_go, 1, __ATOMIC_RELEASE);

	for (uint64_t i = 0; i < n_msgs; i++) {
		uint32_t spins = 0;
		while (__atomic_load_n(&rx_hdr->prod_head, __ATOMIC_ACQUIRE) <= tail) {
			if (++spins < 1024U) {
				cpu_relax();
			} else {
				__atomic_store_n(&rx_hdr->cons_waiting, 1, __ATOMIC_RELEASE);
				if (__atomic_load_n(&rx_hdr->prod_head, __ATOMIC_ACQUIRE) <= tail) {
					struct pollfd pf = { .fd = rx_fd, .events = POLLIN };
					(void)poll(&pf, 1, 2);
					rx_calls++;
					struct rg_shmring_notify ack = { .flags = RG_SHMRING_NOTIFY_ACK };
					(void)ioctl(rx_fd, RG_SHMRING_IOC_NOTIFY, &ack);
					rx_calls++;
				}
				__atomic_store_n(&rx_hdr->cons_waiting, 0, __ATOMIC_RELEASE);
				spins = 0;
			}
		}

		struct rg_shmring_slot_hdr *s = shmring_slot(rx_base, rx_hdr, tail);
		while (__atomic_load_n(&s->seq, __ATOMIC_ACQUIRE) != tail + 1)
			cpu_relax();
		const uint8_t *src = (const uint8_t *)(s + 1);
		/* Zero-copy in-place verification directly from the mmap'd slot. */
		uint8_t acc = 0;
		for (size_t off = 0; off < payload; off += 64)
			acc ^= src[off];
		__asm__ __volatile__("" : "+r"(acc));
		uint64_t t1 = now_ns();
		uint64_t ts = 0;
		if (s->len != (uint32_t)payload || !verify_msg(src, payload, i, &ts))
			res.bad_msgs++;
		uint64_t d = (t1 >= ts) ? (t1 - ts) : 0;
		lats[i] = (d > UINT32_MAX) ? UINT32_MAX : (uint32_t)d;

		tail++;
		__atomic_store_n(&rx_hdr->cons_head, tail, __ATOMIC_RELEASE);
		if (__builtin_expect(__atomic_load_n(&rx_hdr->prod_waiting, __ATOMIC_ACQUIRE) != 0, 0)) {
			struct rg_shmring_notify nt = { .flags = RG_SHMRING_NOTIFY_SPACE };
			(void)ioctl(rx_fd, RG_SHMRING_IOC_NOTIFY, &nt);
			rx_calls++;
		}
	}

	res.elapsed_ns = now_ns() - t0;
	if (pfd >= 0) {
		ioctl(pfd, PERF_EVENT_IOC_DISABLE, 0);
		res.rx_syscalls_kern = read_counter(pfd);
		close(pfd);
	}
	res.rx_syscalls_user = rx_calls;

	int st = 0;
	waitpid(pid, &st, 0);
	res.tx_syscalls_kern = sh->tx_syscalls_kern;
	res.tx_syscalls_user = sh->tx_syscalls_user;

	qsort(lats, n_msgs, sizeof(uint32_t), cmp_u32);
	res.p50_ns = lats[n_msgs / 2];
	res.p99_ns = lats[(n_msgs * 99) / 100];

	munmap(rx_base, cr.mmap_size);
	close(rx_fd);
	free(lats);
	munmap(sh, 4096);
	return res;
}

static void print_result(const struct bench_result *r)
{
	double sec = (double)r->elapsed_ns / 1e9;
	double msgs_s = sec > 0.0 ? (double)r->msgs / sec : 0.0;
	double mib_s = sec > 0.0 ? ((double)r->msgs * (double)r->payload_bytes) /
				   (1024.0 * 1024.0 * sec) : 0.0;
	uint64_t kern_sc = r->tx_syscalls_kern + r->rx_syscalls_kern;
	uint64_t user_sc = r->tx_syscalls_user + r->rx_syscalls_user;

	printf("BENCH payload=%zuB transport=%-18s msgs=%" PRIu64 " bad=%" PRIu64
	       " elapsed_ms=%.1f throughput=%.0f_msg/s bw=%.1f_MiB/s"
	       " p50_ns=%" PRIu64 " p99_ns=%" PRIu64
	       " syscalls_kern=%" PRIu64 " syscalls_user=%" PRIu64 "\n",
	       r->payload_bytes, r->transport, r->msgs, r->bad_msgs,
	       sec * 1000.0, msgs_s, mib_s, r->p50_ns, r->p99_ns,
	       kern_sc, user_sc);
	fflush(stdout);
}

static void run_bench_suite(uint64_t n_msgs)
{
	int tp_id = read_sys_enter_id();
	printf("raw_syscalls:sys_enter tracepoint id=%d\n", tp_id);
	fflush(stdout);

	static const size_t sizes[] = { 64, 4096 };
	for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		size_t sz = sizes[i];
		struct bench_result r_unix = run_unix_seqpacket(n_msgs, sz, tp_id);
		print_result(&r_unix);

		struct bench_result r_pipe = run_pipe(n_msgs, sz, tp_id);
		print_result(&r_pipe);

		struct bench_result r_shm = run_rg_shmring(n_msgs, sz, tp_id);
		print_result(&r_shm);

		uint64_t unix_sc = r_unix.tx_syscalls_kern + r_unix.rx_syscalls_kern;
		uint64_t shm_sc = r_shm.tx_syscalls_kern + r_shm.rx_syscalls_kern;
		if (tp_id <= 0) {
			unix_sc = r_unix.tx_syscalls_user + r_unix.rx_syscalls_user;
			shm_sc = r_shm.tx_syscalls_user + r_shm.rx_syscalls_user;
		}

		char label[128];
		snprintf(label, sizeof(label),
			 "%zuB: zero corrupted messages across all transports", sz);
		check(r_unix.bad_msgs == 0 && r_pipe.bad_msgs == 0 && r_shm.bad_msgs == 0,
		      label);

		snprintf(label, sizeof(label),
			 "%zuB: rg_shmring lowers syscall count vs AF_UNIX SOCK_SEQPACKET", sz);
		check(shm_sc * 100ULL < unix_sc, label);

		snprintf(label, sizeof(label),
			 "%zuB: rg_shmring lowers p99 latency vs AF_UNIX SOCK_SEQPACKET", sz);
		check(r_shm.p99_ns < r_unix.p99_ns, label);
	}
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: %s selftest | bench [n_msgs]\n", argv[0]);
		return 2;
	}

	if (strcmp(argv[1], "selftest") == 0) {
		test_validation_and_mmap_guards();
		test_poll_epoll_and_hup();
		test_same_uid_isolation();
		test_mpsc_multiprocess();
	} else if (strcmp(argv[1], "bench") == 0) {
		uint64_t n = 1000000ULL;
		if (argc >= 3)
			n = strtoull(argv[2], NULL, 10);
		run_bench_suite(n);
	} else {
		fprintf(stderr, "unknown command: %s\n", argv[1]);
		return 2;
	}

	printf("shmring-bench %s: %d checks failed\n", argv[1], g_failed);
	return g_failed == 0 ? 0 : 1;
}
