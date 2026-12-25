// SPDX-License-Identifier: GPL-2.0-only
/*
 * What a guest can learn from KVM, and how long KVM polls for it.
 *
 *   probe clock                    ask for the host's clocks from a small VM
 *   probe khz                      print the frequency of a guest's TSC
 *   probe steal                    ask for steal time, on a CPU that is busy
 *   probe latch                    change hide_host_steal_time while a VM exists
 *   probe poll CPU MAX SETTING...  measure halt polling on one CPU
 *   probe as /init                 print what a Linux guest learns from KVM
 *
 * The small VM has 32-bit code and no kernel, so nothing in the guest holds
 * the requests back. A SETTING is "asis" or LOW_POWER_MODE:LIMIT, with a mode
 * of 0 or 1, which is written to the parameters of the kvm module while the VM
 * exists. MAX is the value for KVM_CAP_HALT_POLL, or "-" to leave the VM
 * without one.
 */
#define _GNU_SOURCE
#include <cpuid.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/kvm.h>
#include <linux/kvm_para.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MEM_SIZE	0x100000
#define CODE		0x1000
#define GDT		0x2000
#define IDT		0x3000
#define STACK		0x5000
#define DATA		0x6000
#define PARAM		"/sys/module/kvm/parameters/"
#define TRACE		"/sys/kernel/tracing/"
#define WARM		"1000000000"

/* The code of the guest. Every entry ends in an exit to this program. */
extern const char guest_start[], guest_end[];
extern const char guest_vmcall[], guest_vmmcall[], guest_wrmsr[], guest_rdmsr[];
extern const char guest_cpuid[], guest_gp[], guest_halt[], guest_timer[];
asm(".pushsection .rodata\n"
    ".code32\n"
    "guest_start:\n"
    "guest_vmcall: .byte 0x0f, 0x01, 0xc1\n"
    "	out %al, $0x10\n"
    "guest_vmmcall: .byte 0x0f, 0x01, 0xd9\n"
    "	out %al, $0x10\n"
    "guest_wrmsr: wrmsr\n"
    "	out %al, $0x10\n"
    "guest_rdmsr: rdmsr\n"
    "	out %al, $0x10\n"
    "guest_cpuid: cpuid\n"
    "	out %al, $0x10\n"
    /* A general protection fault answers on another port. */
    "guest_gp: out %al, $0x11\n"
    /* ECX halts, each until a timer of EDI nanoseconds expires. */
    "guest_halt: movl $0x1ff, 0xfee000f0\n"
    "	movl $0x40, 0xfee00320\n"
    "	movl $0xb, 0xfee003e0\n"
    "1:	movl %edi, 0xfee00380\n"
    "	sti\n"
    "guest_hlt: hlt\n"
    "	cli\n"
    "	decl %ecx\n"
    "	jnz 1b\n"
    "	out %al, $0x10\n"
    /* An emulated STI may let the timer in before HLT. Then skip the HLT. */
    "guest_timer: movl $0, 0xfee000b0\n"
    "	cmpl $0x1000 + guest_hlt - guest_start, (%esp)\n"
    "	jne 2f\n"
    "	incl (%esp)\n"
    "2:	iretl\n"
    "guest_end:\n"
    ".code64\n"
    ".popsection\n");

struct vm {
	int kvm, vm, vcpu;
	uint8_t *mem;
	struct kvm_run *run;
	struct kvm_cpuid2 *cpuid;
};

static void die(const char *format, ...)
{
	va_list args;

	printf("FAIL probe: ");
	va_start(args, format);
	vprintf(format, args);
	va_end(args);
	printf(": %s\n", strerror(errno));
	exit(1);
}

static int xioctl(int fd, unsigned long request, void *arg, const char *name)
{
	int ret = ioctl(fd, request, arg);

	if (ret < 0)
		die("%s", name);
	return ret;
}

static uint32_t entry(const char *label)
{
	return CODE + (label - guest_start);
}

static void put64(struct vm *vm, uint32_t address, uint64_t value)
{
	memcpy(vm->mem + address, &value, sizeof(value));
}

static void set_gate(struct vm *vm, int vector, uint32_t handler)
{
	put64(vm, IDT + vector * 8, (handler & 0xffff) | 8 << 16 | 0x8e00ULL << 32 |
	      (uint64_t)(handler >> 16) << 48);
}

static void vm_create(struct vm *vm)
{
	struct kvm_userspace_memory_region region = { .memory_size = MEM_SIZE };
	struct kvm_segment code = {
		.limit = 0xffffffff, .selector = 8, .type = 11, .present = 1,
		.db = 1, .s = 1, .g = 1,
	}, data = code;
	struct kvm_sregs sregs;
	int size;

	vm->kvm = open("/dev/kvm", O_RDWR | O_CLOEXEC);
	if (vm->kvm < 0)
		die("/dev/kvm");
	vm->vm = xioctl(vm->kvm, KVM_CREATE_VM, 0, "KVM_CREATE_VM");
	xioctl(vm->vm, KVM_SET_TSS_ADDR, (void *)0xfffbd000, "KVM_SET_TSS_ADDR");
	xioctl(vm->vm, KVM_CREATE_IRQCHIP, 0, "KVM_CREATE_IRQCHIP");
	vm->mem = mmap(NULL, MEM_SIZE, PROT_READ | PROT_WRITE,
		       MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (vm->mem == MAP_FAILED)
		die("memory of the guest");
	region.userspace_addr = (uintptr_t)vm->mem;
	xioctl(vm->vm, KVM_SET_USER_MEMORY_REGION, &region, "KVM_SET_USER_MEMORY_REGION");
	vm->vcpu = xioctl(vm->vm, KVM_CREATE_VCPU, 0, "KVM_CREATE_VCPU");
	size = xioctl(vm->kvm, KVM_GET_VCPU_MMAP_SIZE, 0, "KVM_GET_VCPU_MMAP_SIZE");
	vm->run = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, vm->vcpu, 0);
	if (vm->run == MAP_FAILED)
		die("struct kvm_run");

	vm->cpuid = calloc(1, sizeof(*vm->cpuid) + 256 * sizeof(vm->cpuid->entries[0]));
	vm->cpuid->nent = 256;
	xioctl(vm->kvm, KVM_GET_SUPPORTED_CPUID, vm->cpuid, "KVM_GET_SUPPORTED_CPUID");
	xioctl(vm->vcpu, KVM_SET_CPUID2, vm->cpuid, "KVM_SET_CPUID2");

	memcpy(vm->mem + CODE, guest_start, guest_end - guest_start);
	put64(vm, GDT + 8, 0x00cf9b000000ffffULL);
	put64(vm, GDT + 16, 0x00cf93000000ffffULL);
	set_gate(vm, 13, entry(guest_gp));
	set_gate(vm, 0x40, entry(guest_timer));

	xioctl(vm->vcpu, KVM_GET_SREGS, &sregs, "KVM_GET_SREGS");
	data.selector = 16;
	data.type = 3;
	sregs.cs = code;
	sregs.ds = sregs.es = sregs.fs = sregs.gs = sregs.ss = data;
	sregs.gdt.base = GDT;
	sregs.gdt.limit = 23;
	sregs.idt.base = IDT;
	sregs.idt.limit = 0x41 * 8 - 1;
	sregs.cr0 |= 1;
	xioctl(vm->vcpu, KVM_SET_SREGS, &sregs, "KVM_SET_SREGS");
}

/* Runs one entry of the guest. Returns true when it raised #GP. */
static bool vm_run(struct vm *vm, const char *label, struct kvm_regs *regs)
{
	regs->rip = entry(label);
	regs->rsp = STACK;
	regs->rflags = 2;
	xioctl(vm->vcpu, KVM_SET_REGS, regs, "KVM_SET_REGS");
	xioctl(vm->vcpu, KVM_RUN, 0, "KVM_RUN");
	if (vm->run->exit_reason != KVM_EXIT_IO)
		die("the guest stopped with exit reason %u", vm->run->exit_reason);
	xioctl(vm->vcpu, KVM_GET_REGS, regs, "KVM_GET_REGS");
	return vm->run->io.port == 0x11;
}

static void print_time(const char *what, int64_t seconds)
{
	time_t value = seconds;
	char text[32];

	strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S", gmtime(&value));
	printf("%s %s (%+lld s from the host)\n", what, text,
	       (long long)(seconds - time(NULL)));
}

static void clock_msr(struct vm *vm, const char *name, uint32_t msr, uint64_t value)
{
	struct { struct kvm_msrs head; struct kvm_msr_entry entry; } host = {
		.head.nmsrs = 1, .entry.index = msr,
	};
	struct kvm_regs regs = { .rcx = msr, .rax = value };
	int set, get;
	bool gp;

	memset(vm->mem + DATA, 0, 64);
	gp = vm_run(vm, guest_wrmsr, &regs);
	printf("guest: wrmsr %s: %s\n", name, gp ? "#GP" : "accepted");
	if (msr == MSR_KVM_WALL_CLOCK || msr == MSR_KVM_WALL_CLOCK_NEW) {
		uint32_t *wall = (uint32_t *)(vm->mem + DATA);

		if (wall[0])
			print_time("guest:   KVM wrote the wall clock", wall[1]);
		else
			printf("guest:   KVM wrote nothing\n");
	}
	regs = (struct kvm_regs){ .rcx = msr };
	gp = vm_run(vm, guest_rdmsr, &regs);
	if (gp)
		printf("guest: rdmsr %s: #GP\n", name);
	else
		printf("guest: rdmsr %s: 0x%llx\n", name, regs.rax);

	/* QEMU writes 0 when it resets a vCPU and aborts if that fails. */
	set = ioctl(vm->vcpu, KVM_SET_MSRS, &host);
	get = ioctl(vm->vcpu, KVM_GET_MSRS, &host);
	printf("vmm:   KVM_SET_MSRS %s = 0: %s, KVM_GET_MSRS: %s\n", name,
	       set == 1 ? "ok" : "refused", get == 1 ? "ok" : "refused");
}

static void probe_clock(void)
{
	struct kvm_regs regs = { .rax = KVM_HC_CLOCK_PAIRING, .rbx = DATA };
	uint32_t eax = 0, ebx, ecx, edx, i;
	struct vm vm;
	bool amd;

	vm_create(&vm);
	for (i = 0; i < vm.cpuid->nent; i++)
		if (vm.cpuid->entries[i].function == KVM_CPUID_FEATURES)
			eax = vm.cpuid->entries[i].eax;
	printf("vmm:   KVM_GET_SUPPORTED_CPUID: kvmclock %s\n",
	       eax & (1 << KVM_FEATURE_CLOCKSOURCE | 1 << KVM_FEATURE_CLOCKSOURCE2 |
		      1 << KVM_FEATURE_CLOCKSOURCE_STABLE_BIT) ? "offered" : "left out");

	__cpuid(0, eax, ebx, ecx, edx);
	amd = ebx == signature_AMD_ebx;
	if (vm_run(&vm, amd ? guest_vmmcall : guest_vmcall, &regs))
		die("the hypercall raised #GP");
	printf("guest: KVM_HC_CLOCK_PAIRING: %d%s\n", (int32_t)regs.rax,
	       (int32_t)regs.rax == -KVM_EOPNOTSUPP ? " (-KVM_EOPNOTSUPP)" : "");
	if (*(int64_t *)(vm.mem + DATA))
		print_time("guest:   KVM wrote the time", *(int64_t *)(vm.mem + DATA));
	else
		printf("guest:   KVM wrote nothing\n");

	clock_msr(&vm, "MSR_KVM_WALL_CLOCK_NEW", MSR_KVM_WALL_CLOCK_NEW, DATA);
	clock_msr(&vm, "MSR_KVM_WALL_CLOCK", MSR_KVM_WALL_CLOCK, DATA);
	clock_msr(&vm, "MSR_KVM_SYSTEM_TIME_NEW", MSR_KVM_SYSTEM_TIME_NEW, DATA | 1);
	clock_msr(&vm, "MSR_KVM_SYSTEM_TIME", MSR_KVM_SYSTEM_TIME, DATA | 1);
}

static void print_khz(void)
{
	struct vm vm;

	vm_create(&vm);
	printf("%d\n", xioctl(vm.vcpu, KVM_GET_TSC_KHZ, 0, "KVM_GET_TSC_KHZ"));
}

static void put_file(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY | O_TRUNC);

	if (fd < 0 || write(fd, text, strlen(text)) != (ssize_t)strlen(text))
		die("%s", path);
	close(fd);
}

static unsigned int get_number(const char *path)
{
	FILE *file = fopen(path, "r");
	unsigned int value;

	if (!file || fscanf(file, "%u", &value) != 1)
		die("%s", path);
	fclose(file);
	return value;
}

static struct kvm_cpuid_entry2 *kvm_features(struct vm *vm)
{
	uint32_t i;

	for (i = 0; i < vm->cpuid->nent; i++)
		if (vm->cpuid->entries[i].function == KVM_CPUID_FEATURES)
			return &vm->cpuid->entries[i];
	die("no KVM_CPUID_FEATURES");
	return NULL;
}

/* Only before the first run. KVM refuses a change of CPUID after it. */
static void set_features(struct vm *vm, uint32_t features)
{
	kvm_features(vm)->eax = features;
	xioctl(vm->vcpu, KVM_SET_CPUID2, vm->cpuid, "KVM_SET_CPUID2");
}

static const char *steal_bit(uint32_t features)
{
	return features & 1 << KVM_FEATURE_STEAL_TIME ? "set" : "clear";
}

static uint32_t guest_features(struct vm *vm)
{
	struct kvm_regs regs = { .rax = KVM_CPUID_FEATURES };

	vm_run(vm, guest_cpuid, &regs);
	return regs.rax;
}

static bool enable_steal(struct vm *vm)
{
	struct kvm_regs regs = {
		.rcx = MSR_KVM_STEAL_TIME, .rax = DATA | KVM_MSR_ENABLED,
	};

	memset(vm->mem + DATA, 0, sizeof(struct kvm_steal_time));
	return !vm_run(vm, guest_wrmsr, &regs);
}

static void hypercall(struct vm *vm, const char *who, const char *name, uint32_t nr)
{
	struct kvm_regs regs = { .rax = nr };
	uint32_t eax, ebx, ecx, edx;

	__cpuid(0, eax, ebx, ecx, edx);
	if (vm_run(vm, ebx == signature_AMD_ebx ? guest_vmmcall : guest_vmcall, &regs))
		die("the hypercall raised #GP");
	printf("guest: %s: %s: %d%s\n", who, name, (int32_t)regs.rax,
	       (int32_t)regs.rax == -KVM_ENOSYS ? " (-KVM_ENOSYS)" : "");
}

static void enforce(struct vm *vm, uint32_t features)
{
	struct kvm_enable_cap cap = {
		.cap = KVM_CAP_ENFORCE_PV_FEATURE_CPUID, .args[0] = 1,
	};

	vm_create(vm);
	xioctl(vm->vcpu, KVM_ENABLE_CAP, &cap, "KVM_CAP_ENFORCE_PV_FEATURE_CPUID");
	set_features(vm, features);
}

static double now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

/* Runs the vCPU for 300 ms on a CPU that another process of the host wants. */
static void run_contended(struct vm *vm)
{
	double end = now_ms() + 300;
	pid_t child = fork();

	if (child < 0)
		die("fork");
	if (!child)
		for (;;)
			;
	while (now_ms() < end)
		guest_features(vm);
	kill(child, SIGKILL);
	waitpid(child, NULL, 0);
}

static void probe_steal(void)
{
	struct { struct kvm_msrs head; struct kvm_msr_entry entry; } host = {
		.head.nmsrs = 1, .entry.index = MSR_KVM_STEAL_TIME,
	};
	struct kvm_regs regs = { .rcx = MSR_KVM_STEAL_TIME };
	struct kvm_steal_time *steal;
	int set, get, enable;
	cpu_set_t cpus;
	struct vm vm;

	CPU_ZERO(&cpus);
	CPU_SET(0, &cpus);
	if (sched_setaffinity(0, sizeof(cpus), &cpus))
		die("CPU 0");
	vm_create(&vm);
	steal = (void *)(vm.mem + DATA);
	printf("vmm:   KVM_GET_SUPPORTED_CPUID: KVM_FEATURE_STEAL_TIME %s\n",
	       steal_bit(kvm_features(&vm)->eax));
	printf("vmm:   KVM_CAP_STEAL_TIME: %d for /dev/kvm, %d for the VM\n",
	       ioctl(vm.kvm, KVM_CHECK_EXTENSION, KVM_CAP_STEAL_TIME),
	       ioctl(vm.vm, KVM_CHECK_EXTENSION, KVM_CAP_STEAL_TIME));
	/* As a VMM with a fixed table does, which does not ask KVM. */
	set_features(&vm, kvm_features(&vm)->eax | 1 << KVM_FEATURE_STEAL_TIME);
	printf("guest: CPUID when the VMM sets the bit: KVM_FEATURE_STEAL_TIME %s\n",
	       steal_bit(guest_features(&vm)));

	printf("guest: wrmsr MSR_KVM_STEAL_TIME: %s\n",
	       enable_steal(&vm) ? "accepted" : "#GP");
	run_contended(&vm);
	if (steal->version)
		printf("guest:   KVM wrote a steal time of %llu ms\n",
		       (unsigned long long)steal->steal / 1000000);
	else
		printf("guest:   KVM wrote nothing\n");
	if (vm_run(&vm, guest_rdmsr, &regs))
		printf("guest: rdmsr MSR_KVM_STEAL_TIME: #GP\n");
	else
		printf("guest: rdmsr MSR_KVM_STEAL_TIME: 0x%llx\n", regs.rax);

	/* QEMU writes 0 when it resets a vCPU and aborts if that fails. */
	set = ioctl(vm.vcpu, KVM_SET_MSRS, &host);
	get = ioctl(vm.vcpu, KVM_GET_MSRS, &host);
	host.entry.data = DATA | KVM_MSR_ENABLED;
	enable = ioctl(vm.vcpu, KVM_SET_MSRS, &host);
	printf("vmm:   MSR_KVM_STEAL_TIME: write 0 %s, read %s, enable %s\n",
	       set == 1 ? "ok" : "refused", get == 1 ? "ok" : "refused",
	       enable == 1 ? "ok" : "refused");

	vm_create(&vm);
	hypercall(&vm, "features not enforced", "KVM_HC_VAPIC_POLL_IRQ", KVM_HC_VAPIC_POLL_IRQ);
	enforce(&vm, 1 << KVM_FEATURE_PV_UNHALT);
	hypercall(&vm, "enforced, PV_UNHALT", "KVM_HC_VAPIC_POLL_IRQ", KVM_HC_VAPIC_POLL_IRQ);
	enforce(&vm, 0);
	hypercall(&vm, "enforced, no feature", "KVM_HC_VAPIC_POLL_IRQ", KVM_HC_VAPIC_POLL_IRQ);
	hypercall(&vm, "enforced, no feature", "KVM_HC_KICK_CPU", KVM_HC_KICK_CPU);
	hypercall(&vm, "enforced, no feature", "a number without a hypercall", 999);
}

/* A VM keeps the value of its creation, whatever the parameter is later. */
static void probe_latch(void)
{
	struct vm old, new;

	put_file(PARAM "hide_host_steal_time", "0");
	vm_create(&old);
	put_file(PARAM "hide_host_steal_time", "1");
	vm_create(&new);
	printf("guest: created with 0, now 1: wrmsr MSR_KVM_STEAL_TIME: %s\n",
	       enable_steal(&old) ? "accepted" : "#GP");
	put_file(PARAM "hide_host_steal_time", "0");
	printf("guest: created with 1, now 0: wrmsr MSR_KVM_STEAL_TIME: %s\n",
	       enable_steal(&new) ? "accepted" : "#GP");
}

static uint64_t statistic(int fd, const char *name)
{
	struct kvm_stats_header header;
	char buffer[sizeof(struct kvm_stats_desc) + 256];
	struct kvm_stats_desc *desc = (void *)buffer;
	uint64_t value;
	uint32_t i;

	if (pread(fd, &header, sizeof(header), 0) != sizeof(header))
		die("statistics");
	for (i = 0; i < header.num_desc; i++) {
		size_t size = sizeof(*desc) + header.name_size;

		if (pread(fd, buffer, size, header.desc_offset + i * size) != (ssize_t)size)
			die("statistics");
		if (strcmp(desc->name, name))
			continue;
		if (pread(fd, &value, sizeof(value), header.data_offset + desc->offset) !=
		    sizeof(value))
			die("statistics");
		return value;
	}
	die("no statistic %s", name);
	return 0;
}

/*
 * Returns the largest value that a vCPU had when KVM grew or shrank it. LAST is
 * the value that the vCPU has since then.
 */
static unsigned int traced_maximum(unsigned int *last)
{
	unsigned int new, old, max = 0;
	FILE *trace = fopen(TRACE "trace", "r");
	char line[256], *at;

	if (!trace)
		die("trace");
	*last = 0;
	while (fgets(line, sizeof(line), trace)) {
		at = strstr(line, "halt_poll_ns ");
		if (!at || (sscanf(at, "halt_poll_ns %u (grow %u)", &new, &old) != 2 &&
			    sscanf(at, "halt_poll_ns %u (shrink %u)", &new, &old) != 2))
			continue;
		*last = new;
		if (old > max)
			max = old;
	}
	fclose(trace);
	return max;
}

static void halt(struct vm *vm, unsigned int count, unsigned int us)
{
	struct kvm_regs regs = { .rcx = count, .rdi = us * 1000 };

	vm_run(vm, guest_halt, &regs);
}

static void limit_vm(struct vm *vm, const char *max)
{
	struct kvm_enable_cap cap = {
		.cap = KVM_CAP_HALT_POLL, .args[0] = strtoul(max, NULL, 0),
	};

	xioctl(vm->vm, KVM_ENABLE_CAP, &cap, "KVM_CAP_HALT_POLL");
}

/*
 * Makes the vCPU poll for longer than any limit that the test measures. KVM
 * raises halt_poll_ns only after a halt that was shorter than the limit. A
 * nested guest seldom sleeps and wakes up within 10 us, so under that limit a
 * vCPU that starts from 0 gets there by luck. With a limit of a second every
 * halt is short enough. Once the limits are back, the next halt cuts the value
 * to the lowest of them, however slow the machine is.
 */
static void warm_up(struct vm *vm, const char *max, const char *setting)
{
	unsigned int ceiling = get_number(PARAM "halt_poll_ns"), last;
	bool own = strcmp(max, "-"), asis = !strcmp(setting, "asis");
	char text[16], mode[2] = { setting[0] };

	snprintf(text, sizeof(text), "%u", ceiling);
	if (own) {
		ceiling = strtoul(max, NULL, 0);
		limit_vm(vm, WARM);
	} else {
		put_file(PARAM "halt_poll_ns", WARM);
	}
	if (!asis) {
		put_file(PARAM "halt_poll_ns_low_power", WARM);
		put_file(PARAM "low_power_mode", mode);
	}

	put_file(TRACE "trace", "\n");
	halt(vm, 50, 2000);
	traced_maximum(&last);
	if (own)
		limit_vm(vm, max);
	else
		put_file(PARAM "halt_poll_ns", text);
	if (!asis)
		put_file(PARAM "halt_poll_ns_low_power", setting + 2);

	if (last < ceiling) {
		errno = ERANGE;
		die("the vCPU polls for %u ns and not for %u", last, ceiling);
	}
}

static void probe_poll(int cpu, const char *max, int count, char **settings)
{
	cpu_set_t set;
	struct vm vm;
	int stats, i;

	CPU_ZERO(&set);
	CPU_SET(cpu, &set);
	if (sched_setaffinity(0, sizeof(set), &set))
		die("CPU %d", cpu);
	vm_create(&vm);
	stats = xioctl(vm.vcpu, KVM_GET_STATS_FD, 0, "KVM_GET_STATS_FD");
	put_file(TRACE "events/kvm/kvm_halt_poll_ns/enable", "1");

	for (i = 0; i < count; i++) {
		uint64_t polled, waited;
		unsigned int us, last, halts = 0;

		warm_up(&vm, max, settings[i]);
		put_file(TRACE "trace", "\n");
		polled = statistic(stats, "halt_poll_success_ns") +
			 statistic(stats, "halt_poll_fail_ns");
		waited = statistic(stats, "halt_wait_ns");
		/*
		 * KVM polls longer after a halt that was a little too long for it,
		 * up to 200 us on x86. The timer starts before the halt, and an exit
		 * can take 100 us in a nested guest, so go well beyond that.
		 */
		for (us = 10; us < 600; us += 5, halts += 50)
			halt(&vm, 50, us);
		/* KVM reports a value when it changes. These halts shrink any to 0. */
		halt(&vm, 100, 2000);
		halts += 100;
		polled = statistic(stats, "halt_poll_success_ns") +
			 statistic(stats, "halt_poll_fail_ns") - polled;
		waited = statistic(stats, "halt_wait_ns") - waited;
		printf("cpu %d  setting %-10s vm limit %-7s halts %u  largest halt_poll_ns %6u  polled %8.3f ms  slept %8.3f ms\n",
		       cpu, settings[i], max, halts, traced_maximum(&last), polled / 1e6, waited / 1e6);
	}
}

/* The clock that a driver of the guest reads from the host. */
static void linux_guest(void)
{
	char source[32] = "", name[32] = "";
	uint32_t eax, ebx, ecx, edx;
	struct timespec ts;
	int fd, i;

	mount("proc", "/proc", "proc", 0, NULL);
	mount("sysfs", "/sys", "sysfs", 0, NULL);
	mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
	fd = open("/sys/devices/system/clocksource/clocksource0/current_clocksource", O_RDONLY);
	if (fd >= 0 && read(fd, source, sizeof(source) - 1) > 0)
		printf("linux: clocksource %s", source);
	clock_gettime(CLOCK_REALTIME, &ts);
	printf("linux: CLOCK_REALTIME %lld\n", (long long)ts.tv_sec);
	__cpuid(KVM_CPUID_FEATURES, eax, ebx, ecx, edx);
	printf("linux: KVM_FEATURE_STEAL_TIME %s\n", steal_bit(eax));
	for (i = 0; i < 4; i++) {
		char path[64];

		snprintf(path, sizeof(path), "/sys/class/ptp/ptp%d/clock_name", i);
		fd = open(path, O_RDONLY);
		if (fd < 0)
			continue;
		if (read(fd, name, sizeof(name) - 1) > 0 && !strncmp(name, "KVM", 3)) {
			snprintf(path, sizeof(path), "/dev/ptp%d", i);
			fd = open(path, O_RDONLY);
			if (fd >= 0 && !clock_gettime(~(clockid_t)fd << 3 | 3, &ts)) {
				printf("linux: KVM PTP clock %lld\n", (long long)ts.tv_sec);
				break;
			}
		}
		close(fd);
	}
	if (i == 4)
		printf("linux: no KVM PTP clock\n");
	printf("linux: end\n");
	fflush(stdout);
	sleep(1);
	reboot(RB_AUTOBOOT);
	for (;;)
		pause();
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (getpid() == 1)
		linux_guest();
	else if (argc == 2 && !strcmp(argv[1], "clock"))
		probe_clock();
	else if (argc == 2 && !strcmp(argv[1], "khz"))
		print_khz();
	else if (argc == 2 && !strcmp(argv[1], "steal"))
		probe_steal();
	else if (argc == 2 && !strcmp(argv[1], "latch"))
		probe_latch();
	else if (argc >= 5 && !strcmp(argv[1], "poll"))
		probe_poll(atoi(argv[2]), argv[3], argc - 4, argv + 4);
	else
		return 2;
	return 0;
}
