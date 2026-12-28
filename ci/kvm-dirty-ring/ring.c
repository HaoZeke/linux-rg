// SPDX-License-Identifier: GPL-2.0-only
/*
 * One guest page on a dirty ring that userspace has already marked RESET.
 *
 * The ring is mapped writable. This program sets KVM_DIRTY_GFN_F_RESET on
 * entry 0 before KVM has pushed anything, calls KVM_RESET_DIRTY_RINGS, then
 * runs a guest that writes one word. The write has to push that page. The
 * program then sets RESET on every dirty entry and resets again.
 *
 *   ring
 *
 * It prints one RESULT line. It does not decide which kernel is correct.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/kvm.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#define PAGE		4096
#define RING_BYTES	(64 * 1024)
#define MEM_BYTES	(8 * 1024 * 1024)
#define SLOT0_BYTES	(4 * 1024 * 1024)
#define SLOT1_GPA	(4 * 1024 * 1024)
#define SLOT1_BYTES	(2 * 1024 * 1024)
#define CODE		0x1000
#define PML4		0x2000
#define PDPT		0x3000
#define PD		0x4000
#define PORT		0x10
#define WORD		0x12345678u
/* Above KVM_USER_MEM_SLOTS, so a reset of this entry does not touch a slot. */
#define BOGUS_SLOT	0xffffu

extern const char guest_start[], guest_end[];
asm(".pushsection .rodata\n"
    "guest_start:\n"
    "	movl $0x400000, %eax\n"
    "	movl $0x12345678, (%rax)\n"
    "	mov $0x10, %dx\n"
    "	movb $0x42, %al\n"
    "	outb %al, %dx\n"
    "	hlt\n"
    "guest_end:\n"
    ".popsection\n");

static void die(const char *format, ...)
{
	va_list args;

	printf("FAIL  ring: ");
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

static const char *exit_name(uint32_t reason)
{
	switch (reason) {
	case KVM_EXIT_IO: return "IO";
	case KVM_EXIT_HLT: return "HLT";
	case KVM_EXIT_SHUTDOWN: return "SHUTDOWN";
	case KVM_EXIT_FAIL_ENTRY: return "FAIL_ENTRY";
	case KVM_EXIT_INTERNAL_ERROR: return "INTERNAL_ERROR";
	case KVM_EXIT_DIRTY_RING_FULL: return "DIRTY_RING_FULL";
	default: return "other";
	}
}

static void read_kmsg(int *warning, int *kasan, int *lockdep)
{
	char buf[8192];
	int fd, n;

	*warning = *kasan = *lockdep = 0;
	fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK);
	if (fd < 0)
		die("/dev/kmsg");
	while ((n = read(fd, buf, sizeof(buf) - 1)) > 0) {
		char *msg;

		buf[n] = 0;
		msg = strchr(buf, ';');
		if (!msg)
			continue;
		msg++;
		if (strstr(msg, "WARNING:") && strstr(msg, "kvm_dirty_ring_push"))
			(*warning)++;
		if (strstr(msg, "KASAN:"))
			(*kasan)++;
		if (strstr(msg, "possible circular locking dependency") ||
		    strstr(msg, "possible recursive locking") ||
		    strstr(msg, "inconsistent lock state") ||
		    strstr(msg, "suspicious RCU"))
			(*lockdep)++;
	}
	if (n < 0 && errno != EAGAIN)
		die("read /dev/kmsg");
	close(fd);
}

int main(void)
{
	struct kvm_userspace_memory_region plain = {
		.slot = 0,
		.guest_phys_addr = 0,
		.memory_size = SLOT0_BYTES,
	};
	struct kvm_userspace_memory_region logged = {
		.slot = 1,
		.flags = KVM_MEM_LOG_DIRTY_PAGES,
		.guest_phys_addr = SLOT1_GPA,
		.memory_size = SLOT1_BYTES,
	};
	struct kvm_enable_cap cap = {
		.cap = KVM_CAP_DIRTY_LOG_RING_ACQ_REL,
		.args[0] = RING_BYTES,
	};
	struct kvm_segment code = {
		.limit = 0xffffffff, .selector = 8, .type = 11, .present = 1,
		.s = 1, .l = 1, .g = 1,
	}, data = {
		.limit = 0xffffffff, .selector = 16, .type = 3, .present = 1,
		.s = 1, .db = 1, .g = 1,
	};
	struct kvm_cpuid2 *cpuid;
	struct kvm_sregs sregs;
	struct kvm_regs regs = { .rip = CODE, .rflags = 2, .rsp = 0x8000 };
	struct kvm_dirty_gfn *ring;
	struct kvm_run *run;
	uint8_t *mem;
	uint64_t *table;
	uint32_t flags, slot = 0;
	uint64_t offset = 0;
	int kvm, vm, vcpu, run_size, entries, i;
	int ext, bogus, harvested, dirty = 0, found = 0, bad = 0;
	int warning, kasan, lockdep;
	uint32_t value, exit_reason;

	kvm = open("/dev/kvm", O_RDWR | O_CLOEXEC);
	if (kvm < 0)
		die("/dev/kvm");
	if (xioctl(kvm, KVM_GET_API_VERSION, 0, "KVM_GET_API_VERSION") != 12)
		die("KVM_GET_API_VERSION");
	vm = xioctl(kvm, KVM_CREATE_VM, 0, "KVM_CREATE_VM");
	ext = ioctl(vm, KVM_CHECK_EXTENSION, KVM_CAP_DIRTY_LOG_RING_ACQ_REL);
	if (ext < RING_BYTES)
		die("KVM_CAP_DIRTY_LOG_RING_ACQ_REL (%d)", ext);
	xioctl(vm, KVM_ENABLE_CAP, &cap, "KVM_ENABLE_CAP dirty ring");
	xioctl(vm, KVM_SET_TSS_ADDR, (void *)0xfffbd000, "KVM_SET_TSS_ADDR");

	mem = mmap(NULL, MEM_BYTES, PROT_READ | PROT_WRITE,
		   MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (mem == MAP_FAILED)
		die("guest memory");
	plain.userspace_addr = (uintptr_t)mem;
	logged.userspace_addr = (uintptr_t)mem + SLOT1_GPA;
	xioctl(vm, KVM_SET_USER_MEMORY_REGION, &plain, "slot 0");
	xioctl(vm, KVM_SET_USER_MEMORY_REGION, &logged, "slot 1");

	vcpu = xioctl(vm, KVM_CREATE_VCPU, 0, "KVM_CREATE_VCPU");
	run_size = xioctl(kvm, KVM_GET_VCPU_MMAP_SIZE, 0, "KVM_GET_VCPU_MMAP_SIZE");
	run = mmap(NULL, run_size, PROT_READ | PROT_WRITE, MAP_SHARED, vcpu, 0);
	if (run == MAP_FAILED)
		die("struct kvm_run");
	ring = mmap(NULL, RING_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, vcpu,
		    (off_t)KVM_DIRTY_LOG_PAGE_OFFSET * PAGE);
	if (ring == MAP_FAILED)
		die("dirty ring");
	entries = RING_BYTES / (int)sizeof(*ring);

	cpuid = calloc(1, sizeof(*cpuid) + 256 * sizeof(cpuid->entries[0]));
	if (!cpuid)
		die("cpuid");
	cpuid->nent = 256;
	xioctl(kvm, KVM_GET_SUPPORTED_CPUID, cpuid, "KVM_GET_SUPPORTED_CPUID");
	xioctl(vcpu, KVM_SET_CPUID2, cpuid, "KVM_SET_CPUID2");
	free(cpuid);

	memcpy(mem + CODE, guest_start, (size_t)(guest_end - guest_start));
	*(uint64_t *)(mem + PML4) = PDPT | 3;
	*(uint64_t *)(mem + PDPT) = PD | 3;
	table = (uint64_t *)(mem + PD);
	for (i = 0; i < 4; i++)
		table[i] = ((uint64_t)i << 21) | 0x83;

	xioctl(vcpu, KVM_GET_SREGS, &sregs, "KVM_GET_SREGS");
	sregs.cs = code;
	sregs.ds = sregs.es = sregs.fs = sregs.gs = sregs.ss = data;
	sregs.cr3 = PML4;
	sregs.cr4 |= 1 << 5;
	sregs.cr0 |= 1U << 31 | 1;
	sregs.efer |= 1 << 8 | 1 << 10;
	xioctl(vcpu, KVM_SET_SREGS, &sregs, "KVM_SET_SREGS");
	xioctl(vcpu, KVM_SET_REGS, &regs, "KVM_SET_REGS");

	/*
	 * Entry 0 is the first slot KVM would push into. Mark it harvested
	 * before that push. Slot 0xffff is not a userspace memslot.
	 */
	ring[0].slot = BOGUS_SLOT;
	ring[0].offset = 0;
	__atomic_store_n(&ring[0].flags, KVM_DIRTY_GFN_F_RESET, __ATOMIC_RELEASE);
	bogus = xioctl(vm, KVM_RESET_DIRTY_RINGS, 0, "KVM_RESET_DIRTY_RINGS before any push");
	flags = __atomic_load_n(&ring[0].flags, __ATOMIC_ACQUIRE);
	printf("bogus reset cleared %d, entry 0 flags %u\n", bogus, flags);

	printf("dirty one guest page\n");
	do {
		if (ioctl(vcpu, KVM_RUN, 0) == 0)
			break;
	} while (errno == EINTR);
	if (errno != 0 && run->exit_reason == 0)
		die("KVM_RUN");

	exit_reason = run->exit_reason;
	value = *(uint32_t *)(mem + SLOT1_GPA);
	if (exit_reason != KVM_EXIT_IO || run->io.port != PORT ||
	    run->io.direction != KVM_EXIT_IO_OUT) {
		printf("FAIL  unexpected exit %s (%u) port %u direction %u\n",
		       exit_name(exit_reason), exit_reason,
		       exit_reason == KVM_EXIT_IO ? run->io.port : 0,
		       exit_reason == KVM_EXIT_IO ? run->io.direction : 0);
		bad = 1;
	}

	printf("ring");
	for (i = 0; i < 4 && i < entries; i++) {
		uint32_t f = __atomic_load_n(&ring[i].flags, __ATOMIC_ACQUIRE);

		printf(" %u:%u:%llu", f, ring[i].slot, (unsigned long long)ring[i].offset);
	}
	printf("\n");

	for (i = 0; i < entries; i++) {
		uint32_t f = __atomic_load_n(&ring[i].flags, __ATOMIC_ACQUIRE);

		if (!(f & KVM_DIRTY_GFN_F_DIRTY))
			continue;
		if (dirty == 0) {
			slot = ring[i].slot;
			offset = ring[i].offset;
		}
		dirty++;
		if (ring[i].slot == 1 && ring[i].offset == 0)
			found = 1;
		__atomic_store_n(&ring[i].flags, f | KVM_DIRTY_GFN_F_RESET,
				 __ATOMIC_RELEASE);
	}
	harvested = xioctl(vm, KVM_RESET_DIRTY_RINGS, 0, "KVM_RESET_DIRTY_RINGS after the push");
	if (!found)
		bad = 1;

	read_kmsg(&warning, &kasan, &lockdep);
	printf("RESULT warning=%d dirty=%d harvested=%d bogus=%d slot=%u offset=%llu value=%u exit=%u kasan=%d lockdep=%d found=%d\n",
	       warning, dirty, harvested, bogus, slot,
	       (unsigned long long)offset, value, exit_reason, kasan, lockdep, found);
	return bad;
}
