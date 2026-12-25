// SPDX-License-Identifier: 0BSD
/*
 * Starts the two kinds of tasks that BORE treats on their own, and prints the
 * penalty that the scheduler gives them. scripts/linux-rg-boot-guest judges it.
 *
 *   bore-worker-vcpu-test worker          a worker of io_uring
 *   bore-worker-vcpu-test hold SECONDS    one that is busy for so long, from a
 *                                         thread without a penalty
 *   bore-worker-vcpu-test busy SECONDS    a vCPU whose guest never halts
 *   bore-worker-vcpu-test halt SECONDS    a vCPU whose guest halts between two
 *                                         interrupts that are 20 ms apart
 *
 * The others start from a thread that has the full penalty. The caller sets the
 * sysctls so that this takes about a second. Exit status 3 means that this
 * machine has no KVM. ci/bore-cgroup-scale uses "hold".
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/io_uring.h>
#include <linux/kvm.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#define PF_VCPU		0x00000001UL
#define PF_USER_WORKER	0x00004000UL
#define FULL_PENALTY	39

static void die(const char *what)
{
	fprintf(stderr, "bore-worker-vcpu-test: %s: %s\n", what, strerror(errno));
	exit(1);
}

static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

/* Reads a file of a thread of this process. False when the thread is gone. */
static int read_task(int tid, const char *name, char *buf, size_t size)
{
	char path[64];
	ssize_t got;
	int fd;

	snprintf(path, sizeof(path), "/proc/self/task/%d/%s", tid, name);
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return 0;
	got = read(fd, buf, size - 1);
	close(fd);
	if (got <= 0)
		return 0;
	buf[got] = 0;
	return 1;
}

/* The penalty as the scheduler uses it, or -1. */
static int score_of(int tid)
{
	char buf[8192], *at;

	if (!read_task(tid, "sched", buf, sizeof(buf)))
		return -1;
	at = strstr(buf, "bore.score");
	at = at ? strchr(at, ':') : NULL;
	return at ? atoi(at + 1) : -1;
}

static unsigned long flags_of(int tid)
{
	unsigned long flags = 0;
	char buf[1024], *at;

	if (!read_task(tid, "stat", buf, sizeof(buf)))
		return 0;
	at = strrchr(buf, ')');
	if (!at || sscanf(at + 1, " %*c %*d %*d %*d %*d %*d %lu", &flags) != 1)
		return 0;
	return flags;
}

/* Computes without a pause until this thread has the full penalty. */
static int earn_penalty(void)
{
	double end = now() + 20;
	int score;

	do {
		for (double next = now() + 0.02; now() < next; )
			;
		score = score_of(gettid());
	} while (score < FULL_PENALTY && now() < end);
	return score;
}

static int find_worker(void)
{
	DIR *dir = opendir("/proc/self/task");
	struct dirent *entry;
	int found = 0;

	if (!dir)
		die("/proc/self/task");
	while (!found && (entry = readdir(dir))) {
		int tid = atoi(entry->d_name);

		if (tid && (flags_of(tid) & PF_USER_WORKER))
			found = tid;
	}
	closedir(dir);
	return found;
}

/*
 * Returns a ring with reads that wait for submit_reads(). The kernel hands them
 * to a worker, because they are marked as asynchronous. They are linked, so one
 * worker does all of them, and /dev/zero never makes it wait.
 */
static int prepare_reads(unsigned int reads)
{
	enum { PIECES = 1024, PIECE = 2 << 20 };
	struct io_uring_params params = { 0 };
	struct io_uring_sqe *sqes;
	struct iovec *vec = calloc(PIECES, sizeof(*vec));
	unsigned int *tail, *mask, *array;
	int ring, zero;
	char *sq, *data;

	zero = open("/dev/zero", O_RDONLY);
	data = mmap(NULL, PIECE, PROT_READ | PROT_WRITE,
		    MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
	if (zero < 0 || !vec || data == MAP_FAILED)
		die("buffer");
	for (int i = 0; i < PIECES; i++)
		vec[i] = (struct iovec){ data, PIECE };

	ring = syscall(__NR_io_uring_setup, reads, &params);
	if (ring < 0)
		die("io_uring_setup");
	sq = mmap(NULL, params.sq_off.array + params.sq_entries * sizeof(*array),
		  PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, ring,
		  IORING_OFF_SQ_RING);
	sqes = mmap(NULL, params.sq_entries * sizeof(*sqes), PROT_READ | PROT_WRITE,
		    MAP_SHARED | MAP_POPULATE, ring, IORING_OFF_SQES);
	if (sq == MAP_FAILED || sqes == MAP_FAILED)
		die("the rings");
	tail = (unsigned int *)(sq + params.sq_off.tail);
	mask = (unsigned int *)(sq + params.sq_off.ring_mask);
	array = (unsigned int *)(sq + params.sq_off.array);
	for (unsigned int i = 0; i < reads; i++) {
		sqes[i] = (struct io_uring_sqe){
			.opcode = IORING_OP_READV,
			.flags = IOSQE_ASYNC | (i + 1 < reads ? IOSQE_IO_LINK : 0),
			.fd = zero,
			.addr = (unsigned long)vec,
			.len = PIECES,
		};
		array[i & *mask] = i;
	}
	atomic_store((_Atomic unsigned int *)tail, reads);
	return ring;
}

/* Returns the worker that does the reads. */
static int submit_reads(int ring, unsigned int reads)
{
	double end = now() + 5;
	int tid;

	if (syscall(__NR_io_uring_enter, ring, reads, 0, 0, NULL, 0) != (long)reads)
		die("io_uring_enter");
	do
		tid = find_worker();
	while (!tid && now() < end);
	if (!tid)
		die("no worker");
	return tid;
}

/*
 * The parent does not sleep between its loop and the first look at the worker,
 * since a sleep would end its burst.
 */
static int worker(void)
{
	enum { READS = 32 };
	int ring = prepare_reads(READS), parent, tid, first, later = -1;
	unsigned long flags;
	double end;

	parent = earn_penalty();
	tid = submit_reads(ring, READS);
	first = score_of(tid);
	flags = flags_of(tid);

	/* The worker goes on without a pause, which costs a program its lead. */
	for (end = now() + 1; now() < end; ) {
		int score = score_of(tid);

		if (score > later)
			later = score;
		usleep(10000);
	}
	printf("parent=%d first=%d later=%d flags=0x%lx\n", parent, first, later,
	       flags);
	return 0;
}

/* The caller looks at the worker. The reads take longer than the test. */
static int hold(int seconds)
{
	enum { READS = 4096 };
	int tid = submit_reads(prepare_reads(READS), READS);

	printf("worker=%d flags=0x%lx\n", tid, flags_of(tid));
	fflush(stdout);
	sleep(seconds);
	return 0;
}

static int vcpu_fd;
static struct kvm_run *run;
static size_t run_size;
static atomic_int vcpu_tid, leave;
static unsigned char *memory;

static void wake(int sig)
{
	(void)sig;
}

/* Runs the guest until the main thread wants it to stop, then computes. */
static void *vcpu_thread(void *arg)
{
	atomic_store(&vcpu_tid, gettid());
	while (!atomic_load(&leave)) {
		if (ioctl(vcpu_fd, KVM_RUN, 0) < 0) {
			if (errno == EINTR || errno == EAGAIN)
				continue;
			die("KVM_RUN");
		}
		fprintf(stderr, "the guest stopped with exit reason %u\n",
			run->exit_reason);
		exit(1);
	}
	usleep(1000);
	while (atomic_load(&leave) == 1)
		;
	return arg;
}

/*
 * A machine with one vCPU in real mode and 8 KiB of memory. The interrupt that
 * ends a halt is an NMI, because that needs no interrupt controller set up by
 * the guest. Its handler counts at address 0x500.
 */
static int make_machine(int busy)
{
	static const unsigned char loop[] = { 0xeb, 0xfe };		/* jmp . */
	static const unsigned char halt[] = { 0xf4, 0xeb, 0xfd };	/* hlt; jmp */
	static const unsigned char handler[] = {
		0xff, 0x06, 0x00, 0x05,					/* inc word [0x500] */
		0xcf,							/* iret */
	};
	struct kvm_userspace_memory_region region = { .memory_size = 0x2000 };
	struct kvm_regs regs = { .rip = 0x1000, .rsp = 0x1000, .rflags = 2 };
	__u64 identity = 0xfffbc000;
	struct kvm_lapic_state lapic;
	struct kvm_sregs sregs;
	int kvm, vm;

	kvm = open("/dev/kvm", O_RDWR | O_CLOEXEC);
	if (kvm < 0)
		exit(3);
	vm = ioctl(kvm, KVM_CREATE_VM, 0);
	if (vm < 0)
		die("KVM_CREATE_VM");
	if (ioctl(vm, KVM_SET_IDENTITY_MAP_ADDR, &identity) < 0 ||
	    ioctl(vm, KVM_SET_TSS_ADDR, 0xfffbd000) < 0)
		die("the areas of KVM");
	if (ioctl(vm, KVM_CREATE_IRQCHIP, 0) < 0)
		die("KVM_CREATE_IRQCHIP");

	memory = mmap(NULL, region.memory_size, PROT_READ | PROT_WRITE,
		      MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (memory == MAP_FAILED)
		die("memory");
	if (busy)
		memcpy(memory + 0x1000, loop, sizeof(loop));
	else
		memcpy(memory + 0x1000, halt, sizeof(halt));
	memcpy(memory + 0x1100, handler, sizeof(handler));
	memory[2 * 4] = 0x00;		/* vector 2: 0000:1100 */
	memory[2 * 4 + 1] = 0x11;
	region.userspace_addr = (unsigned long)memory;
	if (ioctl(vm, KVM_SET_USER_MEMORY_REGION, &region) < 0)
		die("KVM_SET_USER_MEMORY_REGION");

	vcpu_fd = ioctl(vm, KVM_CREATE_VCPU, 0);
	if (vcpu_fd < 0)
		die("KVM_CREATE_VCPU");
	run_size = ioctl(kvm, KVM_GET_VCPU_MMAP_SIZE, 0);
	run = mmap(NULL, run_size, PROT_READ | PROT_WRITE, MAP_SHARED, vcpu_fd, 0);
	if (run == MAP_FAILED)
		die("kvm_run");
	if (ioctl(vcpu_fd, KVM_GET_SREGS, &sregs) < 0)
		die("KVM_GET_SREGS");
	sregs.cs.base = 0;
	sregs.cs.selector = 0;
	if (ioctl(vcpu_fd, KVM_SET_SREGS, &sregs) < 0 ||
	    ioctl(vcpu_fd, KVM_SET_REGS, &regs) < 0)
		die("the registers");
	/* KVM finds the target of an interrupt only after this. */
	if (ioctl(vcpu_fd, KVM_GET_LAPIC, &lapic) < 0 ||
	    ioctl(vcpu_fd, KVM_SET_LAPIC, &lapic) < 0)
		die("the interrupt controller");
	return vm;
}

static void interrupt(int vm)
{
	struct kvm_msi nmi = { .address_lo = 0xfee00000, .data = 4 << 8 };

	if (ioctl(vm, KVM_SIGNAL_MSI, &nmi) <= 0)
		die("KVM_SIGNAL_MSI");
}

static int vcpu(int busy, int seconds)
{
	int vm = make_machine(busy);
	int parent, tid, least = 1000, most = -1, after = -1, in_guest = 0, looks = 0;
	struct sigaction action = { .sa_handler = wake };
	unsigned short *count = (unsigned short *)(memory + 0x500);
	pthread_t thread;
	double end;

	sigaction(SIGUSR1, &action, NULL);
	/* Setting registers loads the vCPU, which counts until the burst ends. */
	usleep(1000);
	parent = earn_penalty();
	if (pthread_create(&thread, NULL, vcpu_thread, NULL))
		die("pthread_create");
	while (!(tid = atomic_load(&vcpu_tid)))
		;
	/* The guest runs, and a tick of the scheduler has seen it. */
	for (int i = 0; i < 25; i++) {
		usleep(20000);
		if (!busy)
			interrupt(vm);
	}
	/* The caller traces these two from now on. */
	printf("vcpu=%d waker=%d\n", tid, gettid());
	fflush(stdout);

	for (end = now() + seconds; now() < end; ) {
		int score = score_of(tid);

		if (score > most)
			most = score;
		if (score < least)
			least = score;
		in_guest += !!(flags_of(tid) & PF_VCPU);
		looks++;
		usleep(20000);
		if (!busy)
			interrupt(vm);
	}
	atomic_store(&leave, 1);
	pthread_kill(thread, SIGUSR1);
	/* Outside of the guest the same thread is like any other. */
	for (end = now() + 5; after < FULL_PENALTY && now() < end; ) {
		usleep(20000);
		after = score_of(tid);
		pthread_kill(thread, SIGUSR1);
	}
	atomic_store(&leave, 2);
	pthread_join(thread, NULL);
	printf("parent=%d least=%d most=%d in_guest=%d looks=%d interrupts=%u after=%d\n",
	       parent, least, most, in_guest, looks, *(volatile unsigned short *)count,
	       after);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc == 2 && !strcmp(argv[1], "worker"))
		return worker();
	if (argc == 3 && !strcmp(argv[1], "hold"))
		return hold(atoi(argv[2]));
	if (argc == 3 && !strcmp(argv[1], "busy"))
		return vcpu(1, atoi(argv[2]));
	if (argc == 3 && !strcmp(argv[1], "halt"))
		return vcpu(0, atoi(argv[2]));
	return 2;
}
