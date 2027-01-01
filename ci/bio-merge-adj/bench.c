/* 4K random reads through io_uring, then one adjacent batch and one gapped
 * batch. The random run is the timed sample. The two batches read
 * /sys/block/nullb0/stat so a merge still happens only for neighbors.
 * No libc: the guest image is this one static binary.
 */
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long u64;
typedef int s32;
typedef long s64;

enum {
	SYS_read = 0,
	SYS_write = 1,
	SYS_close = 3,
	SYS_mmap = 9,
	SYS_exit_group = 231,
	SYS_openat = 257,
	SYS_clock_gettime = 228,
	SYS_io_uring_setup = 425,
	SYS_io_uring_enter = 426,
	AT_FDCWD = -100,
	O_RDONLY = 0,
	O_DIRECT = 040000,
	PROT_READ = 1,
	PROT_WRITE = 2,
	MAP_SHARED = 1,
	MAP_ANONYMOUS = 0x20,
	CLOCK_MONOTONIC = 1,
	IORING_OP_READ = 22,
	IORING_ENTER_GETEVENTS = 1,
	IORING_OFF_SQ_RING = 0,
	IORING_OFF_CQ_RING = 0x8000000,
	IORING_OFF_SQES = 0x10000000,
	IORING_FEAT_SINGLE_MMAP = 1,
	DEPTH = 64,
	PROBE_N = 32,
	BLK = 4096
};

#ifndef WARMUP_N
#define WARMUP_N 65536
#endif
#ifndef MEASURE_N
#define MEASURE_N 262144
#endif

struct timespec_x {
	s64 tv_sec;
	s64 tv_nsec;
};

struct io_sqring_offsets {
	u32 head, tail, ring_mask, ring_entries, flags, dropped, array, resv1;
	u64 user_addr;
};

struct io_cqring_offsets {
	u32 head, tail, ring_mask, ring_entries, overflow, cqes, flags, resv1;
	u64 user_addr;
};

struct io_uring_params {
	u32 sq_entries, cq_entries, flags, sq_thread_cpu, sq_thread_idle;
	u32 features, wq_fd, resv[3];
	struct io_sqring_offsets sq_off;
	struct io_cqring_offsets cq_off;
};

struct io_uring_sqe {
	u8 opcode;
	u8 flags;
	u16 ioprio;
	s32 fd;
	u64 off;
	u64 addr;
	u32 len;
	u32 rw_flags;
	u64 user_data;
	u16 buf_index;
	u16 personality;
	s32 splice_fd_in;
	u64 addr3;
	u64 pad2;
};

struct io_uring_cqe {
	u64 user_data;
	s32 res;
	u32 flags;
};

_Static_assert(sizeof(struct io_uring_sqe) == 64, "sqe is 64 bytes");
_Static_assert(sizeof(struct io_uring_cqe) == 16, "cqe is 16 bytes");

static u8 bufs[DEPTH][BLK] __attribute__((aligned(4096)));

static long sys(long n, long a, long b, long c, long d, long e, long f)
{
	long ret;
	register long r10 __asm__("r10") = d;
	register long r8 __asm__("r8") = e;
	register long r9 __asm__("r9") = f;

	__asm__ volatile("syscall"
		     : "=a"(ret)
		     : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
		     : "rcx", "r11", "memory");
	return ret;
}

static void wrn(const char *s, long n)
{
	while (n > 0) {
		long w = sys(SYS_write, 1, (long)s, n, 0, 0, 0);

		if (w <= 0)
			sys(SYS_exit_group, 1, 0, 0, 0, 0, 0);
		s += w;
		n -= w;
	}
}

static void wr(const char *s)
{
	long n = 0;

	while (s[n])
		n++;
	wrn(s, n);
}

static void die(const char *msg)
{
	wr("FAIL ");
	wr(msg);
	wr("\n");
	sys(SYS_exit_group, 1, 0, 0, 0, 0, 0);
}

static u64 udiv(u64 n, u64 d)
{
	u64 q = 0;
	u64 bit = 1;

	if (d == 0)
		return 0;
	while ((d & (1ULL << 63)) == 0 && d <= (n >> 1)) {
		d <<= 1;
		bit <<= 1;
	}
	while (bit) {
		if (n >= d) {
			n -= d;
			q += bit;
		}
		d >>= 1;
		bit >>= 1;
	}
	return q;
}

static void wr_u64(u64 v)
{
	char tmp[24];
	int i = 24;

	if (v == 0) {
		wr("0");
		return;
	}
	while (v) {
		u64 q = udiv(v, 10);

		tmp[--i] = (char)('0' + (v - q * 10));
		v = q;
	}
	wrn(tmp + i, 24 - i);
}

static void zero(void *p, u64 n)
{
	u8 *b = p;

	while (n--)
		*b++ = 0;
}

static int rd_file(const char *path, char *dst, int cap)
{
	long fd = sys(SYS_openat, AT_FDCWD, (long)path, O_RDONLY, 0, 0, 0);
	long n;

	if (fd < 0)
		return -1;
	n = sys(SYS_read, fd, (long)dst, cap - 1, 0, 0, 0);
	sys(SYS_close, fd, 0, 0, 0, 0, 0);
	if (n < 0)
		return -1;
	dst[n] = 0;
	return (int)n;
}

static const char *find(const char *s, const char *key)
{
	int k = 0;

	while (key[k])
		k++;
	for (; *s; s++) {
		int i = 0;

		while (i < k && s[i] == key[i])
			i++;
		if (i == k)
			return s + k;
	}
	return 0;
}

static u64 parse_u64(const char *s)
{
	u64 v = 0;

	while (*s == ' ' || *s == '\t')
		s++;
	if (*s < '0' || *s > '9')
		return 0;
	while (*s >= '0' && *s <= '9') {
		v = v * 10 + (u64)(*s - '0');
		s++;
	}
	return v;
}

static void active_sched(const char *s, char *out, int cap)
{
	const char *p = s;
	int i = 0;

	while (*p && *p != '[')
		p++;
	if (*p == '[')
		p++;
	else
		p = s;
	while (*p && *p != ']' && *p != ' ' && *p != '\n' && i + 1 < cap)
		out[i++] = *p++;
	out[i] = 0;
}

static u64 stat_pair(u64 *merges)
{
	char buf[256];
	const char *s;
	u64 ios;

	if (rd_file("/sys/block/nullb0/stat", buf, sizeof(buf)) < 0)
		die("cannot read nullb0 stat");
	s = buf;
	while (*s == ' ')
		s++;
	ios = parse_u64(s);
	while (*s >= '0' && *s <= '9')
		s++;
	while (*s == ' ')
		s++;
	*merges = parse_u64(s);
	return ios;
}

struct ring {
	int fd;
	u32 *sq_head;
	u32 *sq_tail;
	u32 *sq_array;
	u32 *sq_dropped;
	u32 sq_mask;
	struct io_uring_sqe *sqes;
	u32 *cq_head;
	u32 *cq_tail;
	struct io_uring_cqe *cqes;
	u32 cq_mask;
};

static void *mmap_off(u64 len, int fd, u64 off)
{
	long p = sys(SYS_mmap, 0, (long)len, PROT_READ | PROT_WRITE, MAP_SHARED,
		     fd, (long)off);

	if (p < 0)
		die("mmap failed");
	return (void *)p;
}

static void ring_open(struct ring *r)
{
	struct io_uring_params p;
	u64 sq_sz, cq_sz, sqe_sz;
	void *sq, *cq;

	zero(&p, sizeof(p));
	r->fd = (int)sys(SYS_io_uring_setup, 256, (long)&p, 0, 0, 0, 0);
	if (r->fd < 0)
		die("io_uring_setup failed");
	if (p.sq_entries < DEPTH)
		die("sq ring is smaller than the queue depth");
	sq_sz = (u64)p.sq_off.array + (u64)p.sq_entries * 4;
	cq_sz = (u64)p.cq_off.cqes + (u64)p.cq_entries * sizeof(struct io_uring_cqe);
	sqe_sz = (u64)p.sq_entries * sizeof(struct io_uring_sqe);
	if ((p.features & IORING_FEAT_SINGLE_MMAP) && cq_sz > sq_sz)
		sq_sz = cq_sz;
	sq = mmap_off(sq_sz, r->fd, IORING_OFF_SQ_RING);
	if (p.features & IORING_FEAT_SINGLE_MMAP)
		cq = sq;
	else
		cq = mmap_off(cq_sz, r->fd, IORING_OFF_CQ_RING);
	r->sqes = mmap_off(sqe_sz, r->fd, IORING_OFF_SQES);
	r->sq_head = (u32 *)((u8 *)sq + p.sq_off.head);
	r->sq_tail = (u32 *)((u8 *)sq + p.sq_off.tail);
	r->sq_array = (u32 *)((u8 *)sq + p.sq_off.array);
	r->sq_dropped = (u32 *)((u8 *)sq + p.sq_off.dropped);
	r->sq_mask = *(u32 *)((u8 *)sq + p.sq_off.ring_mask);
	r->cq_head = (u32 *)((u8 *)cq + p.cq_off.head);
	r->cq_tail = (u32 *)((u8 *)cq + p.cq_off.tail);
	r->cqes = (struct io_uring_cqe *)((u8 *)cq + p.cq_off.cqes);
	r->cq_mask = *(u32 *)((u8 *)cq + p.cq_off.ring_mask);
	for (u32 i = 0; i < p.sq_entries; i++)
		r->sq_array[i] = i;
}

static u64 rng_state = 0x123456789abcdefULL;

static u64 rnd(void)
{
	u64 x = rng_state;

	x ^= x >> 12;
	x ^= x << 25;
	x ^= x >> 27;
	rng_state = x;
	return x * 0x2545F4914F6CDD1DULL;
}

static u64 blocks;

static int devfd;

static u32 reap(struct ring *r)
{
	u32 head = __atomic_load_n(r->cq_head, __ATOMIC_RELAXED);
	u32 tail = __atomic_load_n(r->cq_tail, __ATOMIC_ACQUIRE);
	u32 n = 0;

	while (head != tail) {
		struct io_uring_cqe *cqe = &r->cqes[head & r->cq_mask];

		if (cqe->res != BLK)
			die("a read did not return 4096");
		head++;
		n++;
	}
	__atomic_store_n(r->cq_head, head, __ATOMIC_RELEASE);
	return n;
}

static void submit(struct ring *r, const u64 *offs, u32 n)
{
	u32 tail = __atomic_load_n(r->sq_tail, __ATOMIC_RELAXED);
	u32 i;

	if (n > DEPTH)
		die("batch is deeper than the queue");
	for (i = 0; i < n; i++) {
		u32 idx = tail & r->sq_mask;
		struct io_uring_sqe *sqe = &r->sqes[idx];

		zero(sqe, sizeof(*sqe));
		sqe->opcode = IORING_OP_READ;
		sqe->fd = devfd;
		sqe->off = offs[i];
		sqe->addr = (u64)&bufs[i];
		sqe->len = BLK;
		sqe->user_data = offs[i];
		r->sq_array[idx] = idx;
		tail++;
	}
	__atomic_store_n(r->sq_tail, tail, __ATOMIC_RELEASE);
	if (sys(SYS_io_uring_enter, r->fd, n, n, IORING_ENTER_GETEVENTS, 0, 0) < 0)
		die("io_uring_enter failed");
	if (reap(r) != n)
		die("the batch did not complete");
	if (__atomic_load_n(r->sq_dropped, __ATOMIC_RELAXED) != 0)
		die("the sq ring dropped an entry");
}

static u64 draw_off(void)
{
	u64 x = rnd();
	u64 idx = x - udiv(x, blocks) * blocks;

	return idx * BLK;
}

static void run_random(struct ring *r, u32 count)
{
	u64 offs[DEPTH];
	u32 left = count;

	while (left) {
		u32 n = left > DEPTH ? DEPTH : left;
		u32 i;

		for (i = 0; i < n; i++)
			offs[i] = draw_off();
		submit(r, offs, n);
		left -= n;
	}
}

static u64 nsec(void)
{
	struct timespec_x ts;

	zero(&ts, sizeof(ts));
	if (sys(SYS_clock_gettime, CLOCK_MONOTONIC, (long)&ts, 0, 0, 0, 0) < 0)
		die("clock_gettime failed");
	return (u64)ts.tv_sec * 1000000000ULL + (u64)ts.tv_nsec;
}

static void probe(struct ring *r, int adjacent, u64 *ios, u64 *merges)
{
	u64 offs[PROBE_N];
	u64 before_ios, before_m, after_m;
	u32 i;

	for (i = 0; i < PROBE_N; i++)
		offs[i] = adjacent ? (u64)i * BLK : (u64)i * (BLK * 2);
	before_ios = stat_pair(&before_m);
	submit(r, offs, PROBE_N);
	*ios = stat_pair(&after_m) - before_ios;
	*merges = after_m - before_m;
}

#ifdef SELFTEST
void guest_main(void)
{
	if (udiv(10, 3) != 3)
		die("udiv 10/3");
	if (udiv(10, 10) != 1)
		die("udiv 10/10");
	if (udiv(3, 10) != 0)
		die("udiv 3/10");
	if (udiv(1000000000000ULL, 1000000000ULL) != 1000)
		die("udiv large");
	if (udiv(262144ULL * 1000000000ULL, 2000000000ULL) != 131072)
		die("udiv iops shape");
	wr("bench selftest ok\n");
	sys(SYS_exit_group, 0, 0, 0, 0, 0, 0);
}
#else
static void field(const char *k, const char *v)
{
	wr(" ");
	wr(k);
	wr("=");
	wr(v);
}

static void field_u(const char *k, u64 v)
{
	wr(" ");
	wr(k);
	wr("=");
	wr_u64(v);
}

void guest_main(void)
{
	struct ring r;
	char text[1024];
	char sched[32];
	char kernel[16];
	const char *p;
	u64 t0, t1, iops, sectors, seq_ios, seq_m, gap_ios, gap_m, rios;
	int i;

	zero(&r, sizeof(r));
	zero(kernel, sizeof(kernel));
	if (rd_file("/proc/cmdline", text, sizeof(text)) < 0)
		die("cannot read cmdline");
	p = find(text, "bio_merge.kernel=");
	if (!p)
		die("cmdline has no kernel tag");
	for (i = 0; p[i] && p[i] != ' ' && i < 15; i++)
		kernel[i] = p[i];
	kernel[i] = 0;
	if (rd_file("/sys/block/nullb0/size", text, sizeof(text)) < 0)
		die("nullb0 has no size");
	sectors = parse_u64(text);
	if (sectors < 16 || (sectors & 7))
		die("nullb0 size is not a multiple of 4K");
	blocks = udiv(sectors, 8);
	devfd = (int)sys(SYS_openat, AT_FDCWD, (long)"/dev/nullb0",
			 O_RDONLY | O_DIRECT, 0, 0, 0);
	if (devfd < 0)
		die("cannot open nullb0 O_DIRECT");
	ring_open(&r);
	run_random(&r, WARMUP_N);
	t0 = nsec();
	run_random(&r, MEASURE_N);
	t1 = nsec();
	if (t1 <= t0)
		die("the clock did not advance");
	iops = udiv((u64)MEASURE_N * 1000000000ULL, t1 - t0);
	probe(&r, 1, &seq_ios, &seq_m);
	probe(&r, 0, &gap_ios, &gap_m);
	if (rd_file("/sys/block/nullb0/queue/scheduler", text, sizeof(text)) < 0)
		die("cannot read the scheduler");
	active_sched(text, sched, sizeof(sched));
	if (rd_file("/sys/block/nullb0/queue/nomerges", text, sizeof(text)) < 0)
		die("cannot read nomerges");
	if (parse_u64(text) != 0)
		die("nomerges is not 0");
	if (rd_file("/proc/self/cgroup", text, sizeof(text)) < 0)
		die("cannot read cgroup");
	if (!find(text, "/bench"))
		die("the reader is not in the bench cgroup");
	rios = 0;
	if (rd_file("/sys/fs/cgroup/bench/io.stat", text, sizeof(text)) < 0)
		die("bench io.stat is missing");
	p = find(text, "rios=");
	if (p)
		rios = parse_u64(p);
	wr("bio-merge-adj: result");
	field("kernel", kernel);
	field_u("iops", iops);
	field_u("reads", MEASURE_N);
	field_u("elapsed_ns", t1 - t0);
	field_u("depth", DEPTH);
	field_u("warmup", WARMUP_N);
	field("scheduler", sched);
	field("nomerges", "0");
	field("cgroup", "bench");
	field_u("rios", rios);
	field_u("seq_n", PROBE_N);
	field_u("seq_ios", seq_ios);
	field_u("seq_merges", seq_m);
	field_u("gap_n", PROBE_N);
	field_u("gap_ios", gap_ios);
	field_u("gap_merges", gap_m);
	wr("\n");
	sys(SYS_exit_group, 0, 0, 0, 0, 0, 0);
}
#endif

/* The kernel enters here with the stack 16-byte aligned and no return
 * address. A C function expects the call to have pushed one. Align, then
 * call, so the movaps the compiler emits does not fault.
 */
__asm__(
	".text\n"
	".globl _start\n"
	".type _start, @function\n"
	"_start:\n"
	"\tendbr64\n"
	"\txor %ebp, %ebp\n"
	"\tand $-16, %rsp\n"
	"\tcall guest_main\n"
	"\tmov $231, %eax\n"
	"\txor %edi, %edi\n"
	"\tsyscall\n"
	"\tud2\n"
);
