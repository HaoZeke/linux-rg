// SPDX-License-Identifier: GPL-2.0-only
/*
 * Doorbells of a small VM, and what it costs to learn their values.
 *
 *   doorbell count HOW WHERE WIDTH NUMBER   ring NUMBER times, one by one
 *   doorbell speed HOW WHERE WIDTH NUMBER ROUNDS
 *   doorbell checks                         wrong arguments, and odd memory
 *   doorbell race SECONDS                   change everything while it rings
 *
 * The guest writes 1, 2, 3 and so on to the doorbell. A thread of this program
 * stands in for the device: it sleeps on an eventfd and reads the value from
 * memory. HOW says who puts the value there and signals the eventfd:
 *
 *   value   KVM, if it has KVM_CAP_IOEVENTFD_POST_WRITE. Otherwise "vmm"
 *   vmm     the thread that runs the vCPU, after KVM_RUN returned to it
 *   plain   nobody. An ioeventfd without the flag signals and drops the value
 *
 * WHERE is mmio or pio, WIDTH is in bytes. With "count" the guest waits for the
 * device before it rings again, so the device has to see every single value.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/kvm.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

/* The headers of the build machine are older than the flag. */
#ifndef KVM_CAP_IOEVENTFD_POST_WRITE
#define KVM_CAP_IOEVENTFD_POST_WRITE 253
#define KVM_IOEVENTFD_FLAG_POST_WRITE (1 << 5)
#endif

struct ioeventfd_post {
	uint64_t datamatch, addr;
	uint32_t len;
	int32_t fd;
	uint32_t flags, pad0;
	uint64_t post_addr;
	uint8_t pad[24];
};
_Static_assert(sizeof(struct ioeventfd_post) == sizeof(struct kvm_ioeventfd),
	       "the size is part of the ioctl number");

#define MEM_SIZE	0x100000
#define CODE		0x1000
#define PML4		0x2000
#define PDPT		0x3000
#define PD		0x4000
#define ACK		0x6000
#define STOP		0x7000
#define MMIO		0x10000000
#define PORT		0xe000
#define END_PORT	0x10

/*
 * RDI is the doorbell, RBX the last value, RSI the value to end with. The guest
 * waits for the device at R8 if R9 is set, and also ends when R10 points to
 * something other than 0.
 */
extern const char guest_start[], guest_end[];
extern const char guest_mmio1[], guest_mmio2[], guest_mmio4[], guest_mmio8[];
extern const char guest_pio4[];
#define RING(label, instruction)	\
	label ": incq %rbx\n"		\
	instruction "\n"		\
	"	testq %r9, %r9\n"	\
	"	jz 2f\n"		\
	"1:	cmpq %rbx, (%r8)\n"	\
	"	jne 1b\n"		\
	"2:	cmpq $0, (%r10)\n"	\
	"	jne 3f\n"		\
	"	cmpq %rsi, %rbx\n"	\
	"	jne " label "\n"	\
	"3:	out %al, $0x10\n"
asm(".pushsection .rodata\n"
    "guest_start:\n"
    RING("guest_mmio1", "movb %bl, (%rdi)")
    RING("guest_mmio2", "movw %bx, (%rdi)")
    RING("guest_mmio4", "movl %ebx, (%rdi)")
    RING("guest_mmio8", "movq %rbx, (%rdi)")
    RING("guest_pio4", "movl %edi, %edx\n movl %ebx, %eax\n outl %eax, %dx")
    "guest_end:\n"
    ".popsection\n");

struct vm {
	int kvm, vm, vcpu, stats;
	uint8_t *mem;
	struct kvm_run *run;
};

struct doorbell {
	struct vm vm;
	bool pio;
	int width, efd;
	/* Where the device finds the value. A page of its own. */
	uint64_t *posted;
	/* What the threads count. */
	uint64_t returns, signals, received, wrong;
	bool check_values, wait;
	uint64_t number;
};

static int failed;

static void die(const char *format, ...)
{
	va_list args;

	printf("FAIL  doorbell: ");
	va_start(args, format);
	vprintf(format, args);
	va_end(args);
	printf(": %s\n", strerror(errno));
	exit(1);
}

static void check(bool ok, const char *format, ...)
{
	va_list args;

	printf(ok ? "ok    " : "FAIL  ");
	va_start(args, format);
	vprintf(format, args);
	va_end(args);
	printf("\n");
	failed |= !ok;
}

static int xioctl(int fd, unsigned long request, void *arg, const char *name)
{
	int ret = ioctl(fd, request, arg);

	if (ret < 0)
		die("%s", name);
	return ret;
}

static void vm_create(struct vm *vm)
{
	struct kvm_userspace_memory_region region = { .memory_size = MEM_SIZE };
	struct kvm_segment code = {
		.limit = 0xffffffff, .selector = 8, .type = 11, .present = 1,
		.s = 1, .l = 1, .g = 1,
	}, data = {
		.limit = 0xffffffff, .selector = 16, .type = 3, .present = 1,
		.s = 1, .db = 1, .g = 1,
	};
	struct kvm_cpuid2 *cpuid;
	struct kvm_sregs sregs;
	uint64_t *table;
	int size, i;

	vm->kvm = open("/dev/kvm", O_RDWR | O_CLOEXEC);
	if (vm->kvm < 0)
		die("/dev/kvm");
	vm->vm = xioctl(vm->kvm, KVM_CREATE_VM, 0, "KVM_CREATE_VM");
	xioctl(vm->vm, KVM_SET_TSS_ADDR, (void *)0xfffbd000, "KVM_SET_TSS_ADDR");
	vm->mem = mmap(NULL, MEM_SIZE, PROT_READ | PROT_WRITE,
		       MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (vm->mem == MAP_FAILED)
		die("memory of the guest");
	region.userspace_addr = (uintptr_t)vm->mem;
	xioctl(vm->vm, KVM_SET_USER_MEMORY_REGION, &region, "KVM_SET_USER_MEMORY_REGION");
	vm->vcpu = xioctl(vm->vm, KVM_CREATE_VCPU, 0, "KVM_CREATE_VCPU");
	vm->stats = xioctl(vm->vcpu, KVM_GET_STATS_FD, 0, "KVM_GET_STATS_FD");
	size = xioctl(vm->kvm, KVM_GET_VCPU_MMAP_SIZE, 0, "KVM_GET_VCPU_MMAP_SIZE");
	vm->run = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, vm->vcpu, 0);
	if (vm->run == MAP_FAILED)
		die("struct kvm_run");

	cpuid = calloc(1, sizeof(*cpuid) + 256 * sizeof(cpuid->entries[0]));
	cpuid->nent = 256;
	xioctl(vm->kvm, KVM_GET_SUPPORTED_CPUID, cpuid, "KVM_GET_SUPPORTED_CPUID");
	xioctl(vm->vcpu, KVM_SET_CPUID2, cpuid, "KVM_SET_CPUID2");
	free(cpuid);

	/* The first GiB, at the same addresses, in pages of 2 MiB. */
	memcpy(vm->mem + CODE, guest_start, guest_end - guest_start);
	*(uint64_t *)(vm->mem + PML4) = PDPT | 3;
	*(uint64_t *)(vm->mem + PDPT) = PD | 3;
	table = (uint64_t *)(vm->mem + PD);
	for (i = 0; i < 512; i++)
		table[i] = (uint64_t)i << 21 | 0x83;

	xioctl(vm->vcpu, KVM_GET_SREGS, &sregs, "KVM_GET_SREGS");
	sregs.cs = code;
	sregs.ds = sregs.es = sregs.fs = sregs.gs = sregs.ss = data;
	sregs.cr3 = PML4;
	sregs.cr4 |= 1 << 5;
	sregs.cr0 |= 1U << 31 | 1;
	sregs.efer |= 1 << 8 | 1 << 10;
	xioctl(vm->vcpu, KVM_SET_SREGS, &sregs, "KVM_SET_SREGS");
}

static void vm_free(struct vm *vm)
{
	int size = xioctl(vm->kvm, KVM_GET_VCPU_MMAP_SIZE, 0, "KVM_GET_VCPU_MMAP_SIZE");

	munmap(vm->run, size);
	munmap(vm->mem, MEM_SIZE);
	close(vm->stats);
	close(vm->vcpu);
	close(vm->vm);
	close(vm->kvm);
}

static uint64_t statistic(struct vm *vm, const char *name)
{
	struct kvm_stats_header header;
	char buffer[sizeof(struct kvm_stats_desc) + 256];
	struct kvm_stats_desc *desc = (void *)buffer;
	uint64_t value;
	uint32_t i;

	if (pread(vm->stats, &header, sizeof(header), 0) != sizeof(header))
		die("statistics");
	for (i = 0; i < header.num_desc; i++) {
		size_t size = sizeof(*desc) + header.name_size;

		if (pread(vm->stats, buffer, size, header.desc_offset + i * size) !=
		    (ssize_t)size)
			die("statistics");
		if (strcmp(desc->name, name))
			continue;
		if (pread(vm->stats, &value, sizeof(value),
			  header.data_offset + desc->offset) != sizeof(value))
			die("statistics");
		return value;
	}
	die("no statistic %s", name);
	return 0;
}

static bool can_post(struct vm *vm)
{
	return ioctl(vm->vm, KVM_CHECK_EXTENSION, KVM_CAP_IOEVENTFD_POST_WRITE) > 0;
}

/* Returns 0 or an errno. FLAGS is without the one for the bus. */
static int ioeventfd(struct doorbell *bell, uint32_t len, uint32_t flags,
		     uint64_t datamatch, uint64_t post_addr)
{
	struct ioeventfd_post args = {
		.datamatch = datamatch,
		.addr = bell->pio ? PORT : MMIO,
		.len = len,
		.fd = bell->efd,
		.flags = flags | (bell->pio ? KVM_IOEVENTFD_FLAG_PIO : 0),
		.post_addr = post_addr,
	};

	return ioctl(bell->vm.vm, KVM_IOEVENTFD, &args) ? errno : 0;
}

static uint64_t truncate_to(uint64_t value, int width)
{
	return width == 8 ? value : value & ((1ULL << width * 8) - 1);
}

static void store(void *to, uint64_t value, int width)
{
	switch (width) {
	case 1: __atomic_store_n((uint8_t *)to, value, __ATOMIC_RELEASE); break;
	case 2: __atomic_store_n((uint16_t *)to, value, __ATOMIC_RELEASE); break;
	case 4: __atomic_store_n((uint32_t *)to, value, __ATOMIC_RELEASE); break;
	default: __atomic_store_n((uint64_t *)to, value, __ATOMIC_RELEASE); break;
	}
}

static void pin(int cpu)
{
	cpu_set_t set;

	CPU_ZERO(&set);
	CPU_SET(cpu, &set);
	if (sched_setaffinity(0, sizeof(set), &set))
		die("CPU %d", cpu);
}

/* The device. It ends after as many signals as there are doorbells. */
static void *device(void *arg)
{
	struct doorbell *bell = arg;
	uint64_t count, value;

	pin(2);
	while (bell->signals < bell->number) {
		if (read(bell->efd, &count, sizeof(count)) != sizeof(count))
			die("the eventfd");
		bell->signals += count;
		if (bell->check_values) {
			value = __atomic_load_n(bell->posted, __ATOMIC_ACQUIRE);
			/* Without the wait only the newest value is left. */
			if (bell->wait) {
				if (count == 1 && value == truncate_to(bell->signals, bell->width))
					bell->received++;
				else
					bell->wrong++;
			}
		}
		__atomic_store_n((uint64_t *)(bell->vm.mem + ACK), bell->signals,
				 __ATOMIC_RELEASE);
	}
	return NULL;
}

static void start_guest(struct doorbell *bell, uint64_t from)
{
	const char *entry = bell->pio ? guest_pio4 :
			    bell->width == 1 ? guest_mmio1 :
			    bell->width == 2 ? guest_mmio2 :
			    bell->width == 4 ? guest_mmio4 : guest_mmio8;
	struct kvm_regs regs = {
		.rip = CODE + (entry - guest_start), .rflags = 2,
		.rdi = bell->pio ? PORT : MMIO, .rbx = from,
		.rsi = from + bell->number, .r8 = ACK, .r9 = bell->wait, .r10 = STOP,
	};

	xioctl(bell->vm.vcpu, KVM_SET_REGS, &regs, "KVM_SET_REGS");
}

/*
 * Runs the guest until it is done. Returns false at the end, and true when
 * KVM_RUN came back with a doorbell, whose value is then in VALUE.
 */
static bool run_guest(struct doorbell *bell, uint64_t *value)
{
	struct kvm_run *run = bell->vm.run;

	while (ioctl(bell->vm.vcpu, KVM_RUN, 0))
		if (errno != EINTR)
			die("KVM_RUN");
	*value = 0;
	if (run->exit_reason == KVM_EXIT_IO && run->io.port == END_PORT)
		return false;
	if (run->exit_reason == KVM_EXIT_IO && bell->pio && run->io.port == PORT &&
	    run->io.direction == KVM_EXIT_IO_OUT && run->io.size == bell->width) {
		memcpy(value, (char *)run + run->io.data_offset, bell->width);
	} else if (run->exit_reason == KVM_EXIT_MMIO && !bell->pio && run->mmio.is_write &&
		   run->mmio.phys_addr == MMIO && (int)run->mmio.len == bell->width) {
		memcpy(value, run->mmio.data, bell->width);
	} else {
		errno = 0;
		die("the guest stopped with exit reason %u", run->exit_reason);
	}
	bell->returns++;
	return true;
}

static uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

static void doorbell_create(struct doorbell *bell, const char *where, int width)
{
	*bell = (struct doorbell){ .width = width, .pio = !strcmp(where, "pio") };
	vm_create(&bell->vm);
	bell->efd = eventfd(0, EFD_CLOEXEC);
	bell->posted = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
			    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (bell->efd < 0 || bell->posted == MAP_FAILED)
		die("the eventfd or its page");
}

static void doorbell_free(struct doorbell *bell)
{
	munmap(bell->posted, 4096);
	close(bell->efd);
	vm_free(&bell->vm);
}

/* Rings NUMBER times and returns the nanoseconds for each. */
static double ring(const char *how, const char *where, int width, uint64_t number,
		   bool wait, bool print)
{
	bool vmm = !strcmp(how, "vmm"), plain = !strcmp(how, "plain");
	uint64_t exits, value, one = 1, start, time;
	struct doorbell bell;
	pthread_t thread;
	int ret;

	doorbell_create(&bell, where, width);
	bell.number = number;
	bell.wait = wait;
	bell.check_values = !plain;
	if (!vmm && !plain && !can_post(&bell.vm))
		vmm = true;
	if (!vmm) {
		ret = ioeventfd(&bell, width, plain ? 0 : KVM_IOEVENTFD_FLAG_POST_WRITE, 0,
				plain ? 0 : (uintptr_t)bell.posted);
		if (ret) {
			errno = ret;
			die("KVM_IOEVENTFD");
		}
	}
	/* Fault the page in, so that every doorbell is like the others. */
	store(bell.posted, 0, 8);
	if (pthread_create(&thread, NULL, device, &bell))
		die("thread");
	pin(1);
	start_guest(&bell, 0);
	exits = statistic(&bell.vm, "exits");
	start = now_ns();
	while (run_guest(&bell, &value)) {
		if (!vmm)
			continue;
		store(bell.posted, value, width);
		if (write(bell.efd, &one, sizeof(one)) != sizeof(one))
			die("the eventfd");
	}
	pthread_join(thread, NULL);
	time = now_ns() - start;
	exits = statistic(&bell.vm, "exits") - exits;
	if (!plain && truncate_to(*bell.posted, width) != truncate_to(number, width))
		bell.wrong++;
	if (print)
		printf("RESULT how=%s by=%s where=%s width=%d doorbells=%llu signals=%llu "
		       "values_received=%llu wrong=%llu kvm_run_returns=%llu vm_exits=%llu\n",
		       how, vmm ? "vmm" : plain ? "ioeventfd" : "ioeventfd+post_write",
		       where, width, (unsigned long long)number,
		       (unsigned long long)bell.signals, (unsigned long long)bell.received,
		       (unsigned long long)bell.wrong, (unsigned long long)bell.returns,
		       (unsigned long long)exits);
	else if (bell.wrong)
		die("a wrong value");
	doorbell_free(&bell);
	return (double)time / number;
}

static int compare(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;

	return (x > y) - (x < y);
}

static void speed(const char *how, const char *where, int width, uint64_t number, int rounds)
{
	static const char * const what[] = { "write", "round trip" };
	double *times = calloc(rounds, sizeof(*times));
	int wait, i;

	for (wait = 0; wait < 2; wait++) {
		ring(how, where, width, number, wait, false);
		for (i = 0; i < rounds; i++)
			times[i] = ring(how, where, width, number, wait, false);
		qsort(times, rounds, sizeof(*times), compare);
		printf("SPEED how=%s where=%s width=%d: %s %.0f ns (%.0f to %.0f), %d rounds\n",
		       how, where, width, what[wait], times[rounds / 2], times[0],
		       times[rounds - 1], rounds);
	}
	free(times);
}

/* One pass of ten doorbells from the vCPU's side, without the device. */
static void ten(struct doorbell *bell, uint64_t *last, uint64_t *signals)
{
	uint64_t value;

	bell->number = 10;
	bell->returns = 0;
	*last = *signals = 0;
	start_guest(bell, 0);
	while (run_guest(bell, &value))
		*last = value;
	if (read(bell->efd, signals, sizeof(*signals)) != sizeof(*signals) && errno != EAGAIN)
		die("the eventfd");
}

static void checks(void)
{
	uint32_t post = KVM_IOEVENTFD_FLAG_POST_WRITE, out = KVM_IOEVENTFD_FLAG_DEASSIGN;
	uint64_t last, signals, address;
	struct doorbell bell;

	doorbell_create(&bell, "mmio", 4);
	fcntl(bell.efd, F_SETFL, O_NONBLOCK);
	address = (uintptr_t)bell.posted;
	if (!can_post(&bell.vm)) {
		check(ioeventfd(&bell, 4, post, 0, address) == EINVAL,
		      "this kernel has no capability 253 and refuses the flag");
		doorbell_free(&bell);
		return;
	}
	check(ioeventfd(&bell, 0, post, 0, address) == EINVAL, "no length is refused");
	check(ioeventfd(&bell, 4, post, 0, 0) == EINVAL, "address 0 is refused");
	check(ioeventfd(&bell, 4, post, 0, address + 2) == EINVAL,
	      "an address that is not aligned is refused");
	check(ioeventfd(&bell, 4, post, 0, 0xffff888000000000) == EINVAL,
	      "an address of the kernel is refused");

	check(!ioeventfd(&bell, 4, post, 0, address), "a posted ioeventfd is accepted");
	check(ioeventfd(&bell, 4, 0, 0, 0) == EEXIST, "a second one for the doorbell is refused");
	ten(&bell, &last, &signals);
	check(!bell.returns && signals == 10 && *bell.posted == 10,
	      "10 doorbells: %llu returns, %llu signals, value %llu",
	      (unsigned long long)bell.returns, (unsigned long long)signals,
	      (unsigned long long)*bell.posted);

	/* KVM cannot write there, so the VMM gets the doorbell and no signal. */
	if (mprotect(bell.posted, 4096, PROT_READ))
		die("mprotect");
	ten(&bell, &last, &signals);
	check(bell.returns == 10 && !signals && last == 10 && *bell.posted == 10,
	      "read-only page: %llu returns, %llu signals", (unsigned long long)bell.returns,
	      (unsigned long long)signals);
	if (munmap(bell.posted, 4096))
		die("munmap");
	ten(&bell, &last, &signals);
	check(bell.returns == 10 && !signals && last == 10,
	      "no page: %llu returns, %llu signals", (unsigned long long)bell.returns,
	      (unsigned long long)signals);
	bell.posted = mmap(bell.posted, 4096, PROT_READ | PROT_WRITE,
			   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	if (bell.posted == MAP_FAILED)
		die("mmap");
	ten(&bell, &last, &signals);
	check(!bell.returns && signals == 10 && *bell.posted == 10,
	      "the page is back: %llu returns, %llu signals", (unsigned long long)bell.returns,
	      (unsigned long long)signals);
	check(!ioeventfd(&bell, 4, post | out, 0, 0), "it can be removed");

	*bell.posted = 0;
	check(!ioeventfd(&bell, 4, post | KVM_IOEVENTFD_FLAG_DATAMATCH, 5, address),
	      "one that wants the value 5 is accepted");
	ten(&bell, &last, &signals);
	check(bell.returns == 9 && signals == 1 && *bell.posted == 5,
	      "10 doorbells: %llu returns, %llu signals, value %llu",
	      (unsigned long long)bell.returns, (unsigned long long)signals,
	      (unsigned long long)*bell.posted);
	doorbell_free(&bell);
}

struct race {
	struct doorbell *bell;
	bool stop;
	uint64_t assigned, mapped;
};

/* Takes the ioeventfd away and puts it back, at two addresses in turn. */
static void *change_ioeventfd(void *arg)
{
	uint32_t post = KVM_IOEVENTFD_FLAG_POST_WRITE;
	struct race *race = arg;
	int ret;

	while (!__atomic_load_n(&race->stop, __ATOMIC_RELAXED)) {
		ret = ioeventfd(race->bell, 4, post, 0,
				(uintptr_t)(race->bell->posted + (race->assigned & 1)));
		if (!ret) {
			usleep(1000);
			ret = ioeventfd(race->bell, 4, post | KVM_IOEVENTFD_FLAG_DEASSIGN, 0, 0);
		}
		if (ret) {
			errno = ret;
			die("KVM_IOEVENTFD");
		}
		race->assigned++;
	}
	return NULL;
}

/* Replaces the page, with a new one or with one that nobody may write. */
static void *change_page(void *arg)
{
	struct race *race = arg;

	while (!__atomic_load_n(&race->stop, __ATOMIC_RELAXED)) {
		int prot = race->mapped & 1 ? PROT_READ | PROT_WRITE : PROT_NONE;

		if (mmap(race->bell->posted, 4096, prot,
			 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
			die("mmap");
		race->mapped++;
		usleep(300);
	}
	return NULL;
}

static void *stop_later(void *arg)
{
	struct race *race = arg;

	while (!__atomic_load_n(&race->stop, __ATOMIC_RELAXED))
		usleep(10000);
	__atomic_store_n((uint64_t *)(race->bell->vm.mem + STOP), 1, __ATOMIC_RELEASE);
	return NULL;
}

static void *timer(void *arg)
{
	struct race *race = arg;

	sleep(race->bell->number);
	__atomic_store_n(&race->stop, true, __ATOMIC_RELAXED);
	return NULL;
}

/* Each doorbell has to end in a signal or in a return of KVM_RUN, not in both. */
static void race(int seconds)
{
	void *(*jobs[])(void *) = { change_ioeventfd, change_page, stop_later, timer };
	uint64_t value, signals = 0;
	pthread_t threads[4];
	struct doorbell bell;
	struct kvm_regs regs;
	struct race race = { .bell = &bell };
	int i;

	doorbell_create(&bell, "mmio", 4);
	if (!can_post(&bell.vm)) {
		printf("this kernel cannot post\n");
		return;
	}
	fcntl(bell.efd, F_SETFL, O_NONBLOCK);
	bell.number = 0;
	start_guest(&bell, 0);
	/* RSI is 0 and RBX starts at 1, so only the flag ends it. */
	bell.number = seconds;
	for (i = 0; i < 4; i++)
		if (pthread_create(&threads[i], NULL, jobs[i], &race))
			die("thread");
	while (run_guest(&bell, &value))
		;
	for (i = 0; i < 4; i++)
		pthread_join(threads[i], NULL);
	xioctl(bell.vm.vcpu, KVM_GET_REGS, &regs, "KVM_GET_REGS");
	if (read(bell.efd, &signals, sizeof(signals)) != sizeof(signals) && errno != EAGAIN)
		die("the eventfd");
	printf("%llu doorbells, %llu changes of the ioeventfd, %llu of the page\n",
	       regs.rbx, (unsigned long long)race.assigned, (unsigned long long)race.mapped);
	check(signals && bell.returns && signals + bell.returns == regs.rbx,
	      "%llu signals and %llu returns are all doorbells",
	      (unsigned long long)signals, (unsigned long long)bell.returns);
	doorbell_free(&bell);
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc == 6 && !strcmp(argv[1], "count"))
		ring(argv[2], argv[3], atoi(argv[4]), atoll(argv[5]), true, true);
	else if (argc == 7 && !strcmp(argv[1], "speed"))
		speed(argv[2], argv[3], atoi(argv[4]), atoll(argv[5]), atoi(argv[6]));
	else if (argc == 2 && !strcmp(argv[1], "checks"))
		checks();
	else if (argc == 3 && !strcmp(argv[1], "race"))
		race(atoi(argv[2]));
	else
		return 2;
	return failed;
}
