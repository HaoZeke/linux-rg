// SPDX-License-Identifier: GPL-2.0-only
/*
 * Exercise KVM_CREATE_GUEST_MEMFD on the kernel that is running.
 *
 * The program is the first process of that kernel. It asks KVM for the
 * guest_memfd capabilities, then on a normal VM it creates a guest_memfd,
 * maps it, punches a hole, and binds it. When the kernel offers in-place
 * conversion, a software-protected VM moves one page between shared and
 * private memory. The layouts below are the Linux 7.4 UAPI. The size
 * checks fail the build if a layout drifts.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/falloc.h>
#include <linux/reboot.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <unistd.h>

#define KVMIO 0xAE

struct kvm_userspace_memory_region2 {
	uint32_t slot;
	uint32_t flags;
	uint64_t guest_phys_addr;
	uint64_t memory_size;
	uint64_t userspace_addr;
	uint64_t guest_memfd_offset;
	uint32_t guest_memfd;
	uint32_t pad1;
	uint64_t pad2[14];
};

struct kvm_create_guest_memfd {
	uint64_t size;
	uint64_t flags;
	uint64_t reserved[6];
};

struct kvm_memory_attributes2 {
	union {
		uint64_t address;
		uint64_t offset;
	};
	uint64_t size;
	uint64_t attributes;
	uint64_t flags;
	uint64_t error_offset;
	uint64_t reserved[11];
};

_Static_assert(sizeof(struct kvm_userspace_memory_region2) == 160,
	       "kvm_userspace_memory_region2");
_Static_assert(sizeof(struct kvm_create_guest_memfd) == 64,
	       "kvm_create_guest_memfd");
_Static_assert(sizeof(struct kvm_memory_attributes2) == 128,
	       "kvm_memory_attributes2");

#define KVM_GET_API_VERSION _IO(KVMIO, 0x00)
#define KVM_CREATE_VM _IO(KVMIO, 0x01)
#define KVM_CHECK_EXTENSION _IO(KVMIO, 0x03)
#define KVM_SET_USER_MEMORY_REGION2 \
	_IOW(KVMIO, 0x49, struct kvm_userspace_memory_region2)
#define KVM_SET_MEMORY_ATTRIBUTES2 \
	_IOWR(KVMIO, 0xd2, struct kvm_memory_attributes2)
#define KVM_CREATE_GUEST_MEMFD \
	_IOWR(KVMIO, 0xd4, struct kvm_create_guest_memfd)

#define KVM_MEM_GUEST_MEMFD (1UL << 2)
#define KVM_CAP_USER_MEMORY2 231
#define KVM_CAP_MEMORY_ATTRIBUTES 233
#define KVM_CAP_GUEST_MEMFD 234
#define KVM_CAP_VM_TYPES 235
#define KVM_CAP_GUEST_MEMFD_FLAGS 244
#define KVM_CAP_GUEST_MEMFD_MEMORY_ATTRIBUTES 252
#define KVM_MEMORY_ATTRIBUTE_PRIVATE (1ULL << 3)
#define GUEST_MEMFD_FLAG_MMAP (1ULL << 0)
#define GUEST_MEMFD_FLAG_INIT_SHARED (1ULL << 1)
#define GUEST_MEMFD_FLAGS_ALL \
	(GUEST_MEMFD_FLAG_MMAP | GUEST_MEMFD_FLAG_INIT_SHARED)
#define KVM_X86_DEFAULT_VM 0
#define KVM_X86_SW_PROTECTED_VM 1
#define KVM_API_VERSION 12

static long page_size;
static sigjmp_buf bus_env;

static void fail(const char *format, ...)
{
	va_list args;

	printf("guest_memfd: FAIL ");
	va_start(args, format);
	vprintf(format, args);
	va_end(args);
	printf("\n");
	exit(1);
}

/* rdinit is already in the initramfs, so the kernel does not mount
 * devtmpfs. KVM creates /dev/kvm on that filesystem. */
static void mount_dev(void)
{
	if (mkdir("/dev", 0755) != 0 && errno != EEXIST)
		fail("mkdir /dev: %s", strerror(errno));
	if (mount("devtmpfs", "/dev", "devtmpfs", 0, NULL) != 0 &&
	    errno != EBUSY)
		fail("mount /dev: %s", strerror(errno));
}

static void power_off(void)
{
	printf("guest_memfd: end\n");
	fflush(stdout);
	if (getpid() != 1)
		return;
	syscall(SYS_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
		LINUX_REBOOT_CMD_POWER_OFF, NULL);
	for (;;)
		pause();
}

static int xioctl(int fd, unsigned long request, void *arg)
{
	int result;

	do {
		result = ioctl(fd, request, arg);
	} while (result < 0 && errno == EINTR);
	return result;
}

static int cap_of(int fd, int number)
{
	int result;

	do {
		result = ioctl(fd, KVM_CHECK_EXTENSION, number);
	} while (result < 0 && errno == EINTR);
	return result;
}

static void need_cap(int fd, int number, int want, const char *name)
{
	int got = cap_of(fd, number);

	if (got != want)
		fail("%s is %d, want %d", name, got, want);
}

static int create_vm(int kvm, unsigned long type)
{
	int fd;

	do {
		fd = ioctl(kvm, KVM_CREATE_VM, type);
	} while (fd < 0 && errno == EINTR);
	return fd;
}

static int create_gmem(int vm, uint64_t size, uint64_t flags)
{
	struct kvm_create_guest_memfd arg = {
		.size = size,
		.flags = flags,
	};

	return xioctl(vm, KVM_CREATE_GUEST_MEMFD, &arg);
}

static int set_attributes(int fd, uint64_t offset, uint64_t size,
			  uint64_t attributes)
{
	int result = -1;
	int tries;

	/*
	 * A page that still has a transient reference comes back as EAGAIN.
	 * The ioctl has not changed that page, so the same request is safe
	 * to repeat.
	 */
	for (tries = 0; tries < 20; tries++) {
		struct kvm_memory_attributes2 arg = {
			.offset = offset,
			.size = size,
			.attributes = attributes,
		};

		result = xioctl(fd, KVM_SET_MEMORY_ATTRIBUTES2, &arg);
		if (result == 0 || errno != EAGAIN)
			return result;
		usleep(1000);
	}
	return result;
}

static int punch(int fd, off_t offset, off_t length)
{
	int result;

	do {
		result = fallocate(fd, FALLOC_FL_KEEP_SIZE | FALLOC_FL_PUNCH_HOLE,
				   offset, length);
	} while (result < 0 && errno == EINTR);
	return result;
}

static int allocate(int fd, off_t offset, off_t length)
{
	int result;

	do {
		result = fallocate(fd, FALLOC_FL_KEEP_SIZE, offset, length);
	} while (result < 0 && errno == EINTR);
	return result;
}

static void on_bus(int signal_number)
{
	(void)signal_number;
	siglongjmp(bus_env, 1);
}

/* Return 1 when the access raises SIGBUS, 0 when it completes. */
static int access_raises_bus(volatile unsigned char *address, int is_write,
			     unsigned char value)
{
	struct sigaction action, previous;
	int raised;

	memset(&action, 0, sizeof(action));
	action.sa_handler = on_bus;
	sigemptyset(&action.sa_mask);
	if (sigaction(SIGBUS, &action, &previous) != 0)
		fail("sigaction: %s", strerror(errno));
	if (sigsetjmp(bus_env, 1) == 0) {
		if (is_write)
			*address = value;
		else
			(void)*address;
		raised = 0;
	} else {
		raised = 1;
	}
	if (sigaction(SIGBUS, &previous, NULL) != 0)
		fail("sigaction restore: %s", strerror(errno));
	return raised;
}

static void expect_errno(int result, int want, const char *what)
{
	if (result != -1 || errno != want)
		fail("%s returned %d errno %d (%s), want errno %d",
		     what, result, errno, strerror(errno), want);
}

static void check_file_ops(int fd)
{
	char buffer[8];

	errno = 0;
	if (read(fd, buffer, sizeof(buffer)) != -1 || errno != EINVAL)
		fail("read returned errno %d, want EINVAL", errno);
	errno = 0;
	if (write(fd, buffer, sizeof(buffer)) != -1 || errno != EINVAL)
		fail("write returned errno %d, want EINVAL", errno);
	errno = 0;
	if (pread(fd, buffer, sizeof(buffer), 0) != -1 || errno != EINVAL)
		fail("pread returned errno %d, want EINVAL", errno);
	errno = 0;
	if (pwrite(fd, buffer, sizeof(buffer), 0) != -1 || errno != EINVAL)
		fail("pwrite returned errno %d, want EINVAL", errno);
}

static void check_stat(int fd, off_t size)
{
	struct stat status;

	if (fstat(fd, &status) != 0)
		fail("fstat: %s", strerror(errno));
	if (status.st_size != size)
		fail("size %lld, want %lld", (long long)status.st_size,
		     (long long)size);
	if (status.st_blksize != page_size)
		fail("block size %ld, want %ld", (long)status.st_blksize,
		     page_size);
}

static void check_invalid_sizes(int vm, uint64_t flags)
{
	long size;
	int fd;

	fd = create_gmem(vm, 0, flags);
	expect_errno(fd, EINVAL, "size 0");
	for (size = 1; size < page_size; size++) {
		fd = create_gmem(vm, (uint64_t)size, flags);
		if (fd != -1 || errno != EINVAL)
			fail("size %ld returned %d errno %d, want EINVAL",
			     size, fd, errno);
	}
	fd = create_gmem(vm, (uint64_t)page_size + 1, flags);
	expect_errno(fd, EINVAL, "size one past a page");
}

static void check_two_files(int vm)
{
	struct stat first, second;
	int fd1, fd2;

	fd1 = create_gmem(vm, (uint64_t)page_size, 0);
	if (fd1 < 0)
		fail("first guest_memfd: %s", strerror(errno));
	fd2 = create_gmem(vm, (uint64_t)page_size * 2, 0);
	if (fd2 < 0)
		fail("second guest_memfd: %s", strerror(errno));
	if (fstat(fd1, &first) != 0 || fstat(fd2, &second) != 0)
		fail("fstat of two files: %s", strerror(errno));
	if (first.st_size != page_size || second.st_size != page_size * 2)
		fail("sizes %lld and %lld", (long long)first.st_size,
		     (long long)second.st_size);
	if (first.st_ino == second.st_ino)
		fail("two guest_memfds share an inode");
	close(fd2);
	if (fstat(fd1, &first) != 0 || first.st_size != page_size)
		fail("first file changed after the second was closed");
	close(fd1);
}

static void check_flags(int vm, uint64_t valid)
{
	uint64_t flag;
	int fd;

	for (flag = 1; flag != 0; flag <<= 1) {
		fd = create_gmem(vm, (uint64_t)page_size, flag);
		if (flag & valid) {
			if (fd < 0)
				fail("flag 0x%llx: %s",
				     (unsigned long long)flag, strerror(errno));
			close(fd);
		} else if (fd != -1 || errno != EINVAL) {
			fail("flag 0x%llx returned %d errno %d, want EINVAL",
			     (unsigned long long)flag, fd, errno);
		}
	}
}

static void check_fallocate_edges(int fd, off_t size)
{
	if (allocate(fd, 0, size) != 0)
		fail("allocate the file: %s", strerror(errno));
	expect_errno(punch(fd, page_size - 1, page_size), EINVAL,
		     "punch at an unaligned offset");
	expect_errno(punch(fd, page_size, page_size - 1), EINVAL,
		     "punch of an unaligned length");
	expect_errno(allocate(fd, size, page_size), EINVAL,
		     "allocate at the end");
	expect_errno(allocate(fd, size + page_size, page_size), EINVAL,
		     "allocate past the end");
	if (punch(fd, size, page_size) != 0)
		fail("punch at the end: %s", strerror(errno));
	if (punch(fd, size + page_size, page_size) != 0)
		fail("punch past the end: %s", strerror(errno));
	if (punch(fd, page_size, page_size) != 0)
		fail("punch one page: %s", strerror(errno));
	if (allocate(fd, page_size, page_size) != 0)
		fail("restore one page: %s", strerror(errno));
	errno = 0;
	if (fallocate(fd, 0, 0, page_size) != -1 || errno != EOPNOTSUPP)
		fail("allocate without keep-size returned errno %d, want EOPNOTSUPP",
		     errno);
}

static void check_shared_map(int fd, size_t size)
{
	volatile unsigned char *mem;
	size_t i;

	mem = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
	if (mem != MAP_FAILED || errno != EINVAL)
		fail("private map returned %p errno %d, want EINVAL",
		     (void *)mem, errno);

	mem = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (mem == MAP_FAILED)
		fail("shared map: %s", strerror(errno));
	for (i = 0; i < size; i++)
		mem[i] = 0xaa;
	if (punch(fd, 0, page_size) != 0)
		fail("punch the first page: %s", strerror(errno));
	for (i = 0; i < (size_t)page_size; i++) {
		if (mem[i] != 0)
			fail("punched byte %zu is 0x%02x", i, mem[i]);
	}
	for (; i < size; i++) {
		if (mem[i] != 0xaa)
			fail("byte %zu is 0x%02x after the punch", i, mem[i]);
	}
	for (i = 0; i < (size_t)page_size; i++)
		mem[i] = 0xaa;
	if (punch(fd, 0, (off_t)size) != 0)
		fail("punch the whole file: %s", strerror(errno));
	if (allocate(fd, 0, (off_t)size) != 0)
		fail("restore the file: %s", strerror(errno));
	for (i = 0; i < size; i++) {
		if (mem[i] != 0)
			fail("restored byte %zu is 0x%02x", i, mem[i]);
	}
	if (munmap((void *)mem, size) != 0)
		fail("munmap: %s", strerror(errno));
}

static void check_overflow(int fd, size_t size)
{
	volatile unsigned char *mem;
	size_t i;

	mem = mmap(NULL, size + (size_t)page_size, PROT_READ | PROT_WRITE,
		   MAP_SHARED, fd, 0);
	if (mem == MAP_FAILED)
		fail("map past the end: %s", strerror(errno));
	for (i = 0; i < size; i++)
		mem[i] = 0xaa;
	if (!access_raises_bus(mem + size, 1, 0xbb))
		fail("the byte past the end did not raise SIGBUS");
	for (i = 0; i < size; i++) {
		if (mem[i] != 0xaa)
			fail("byte %zu changed after the fault", i);
	}
	if (munmap((void *)mem, size + (size_t)page_size) != 0)
		fail("munmap overflow: %s", strerror(errno));
}

static void check_private_fault(int fd, size_t size)
{
	volatile unsigned char *mem;

	mem = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (mem == MAP_FAILED)
		fail("map of private memory: %s", strerror(errno));
	if (!access_raises_bus(mem, 0, 0) || !access_raises_bus(mem, 1, 0x11))
		fail("private memory did not raise SIGBUS");
	if (munmap((void *)mem, size) != 0)
		fail("munmap private: %s", strerror(errno));
}

static void check_binding(int vm, int fd, uint64_t size)
{
	struct kvm_userspace_memory_region2 region = {
		.slot = 0,
		.flags = KVM_MEM_GUEST_MEMFD,
		.guest_phys_addr = 0,
		.memory_size = (uint64_t)page_size,
		.userspace_addr = 0,
		.guest_memfd_offset = size,
		.guest_memfd = (uint32_t)fd,
	};

	expect_errno(xioctl(vm, KVM_SET_USER_MEMORY_REGION2, &region), EINVAL,
		     "bind past the end");

	region.guest_memfd_offset = 0;
	region.memory_size = size;
	if (xioctl(vm, KVM_SET_USER_MEMORY_REGION2, &region) != 0)
		fail("bind: %s", strerror(errno));
	region.memory_size = 0;
	region.flags = 0;
	if (xioctl(vm, KVM_SET_USER_MEMORY_REGION2, &region) != 0)
		fail("remove the binding: %s", strerror(errno));
}

static void check_default_attributes(int vm, int attributes_offered)
{
	int fd, result;

	fd = create_gmem(vm, (uint64_t)page_size,
			  GUEST_MEMFD_FLAG_MMAP | GUEST_MEMFD_FLAG_INIT_SHARED);
	if (fd < 0)
		fail("guest_memfd for the attribute check: %s", strerror(errno));
	result = set_attributes(fd, 0, (uint64_t)page_size,
				KVM_MEMORY_ATTRIBUTE_PRIVATE);
	if (attributes_offered)
		expect_errno(result, EINVAL, "private attribute on a normal VM");
	else
		expect_errno(result, ENOTTY, "attribute ioctl on a normal VM");
	close(fd);
	printf("guest_memfd: default attributes refused\n");
}

static void lifecycle(int vm, uint64_t valid_flags, int attributes_offered)
{
	size_t size = (size_t)page_size * 4;
	int fd;

	printf("guest_memfd: phase lifecycle\n");
	if (valid_flags != GUEST_MEMFD_FLAGS_ALL)
		fail("normal VM flags are 0x%llx, want 0x%llx",
		     (unsigned long long)valid_flags,
		     (unsigned long long)GUEST_MEMFD_FLAGS_ALL);

	check_invalid_sizes(vm, GUEST_MEMFD_FLAGS_ALL);
	check_two_files(vm);
	check_flags(vm, valid_flags);

	fd = create_gmem(vm, size, 0);
	if (fd < 0)
		fail("guest_memfd with no flags: %s", strerror(errno));
	check_file_ops(fd);
	check_stat(fd, (off_t)size);
	{
		void *mem = mmap(NULL, (size_t)page_size, PROT_READ | PROT_WRITE,
				 MAP_SHARED, fd, 0);
		if (mem != MAP_FAILED || errno != ENODEV)
			fail("map without the mmap flag returned %p errno %d, want ENODEV",
			     mem, errno);
	}
	close(fd);

	fd = create_gmem(vm, size,
			  GUEST_MEMFD_FLAG_MMAP | GUEST_MEMFD_FLAG_INIT_SHARED);
	if (fd < 0)
		fail("shared guest_memfd: %s", strerror(errno));
	check_file_ops(fd);
	check_stat(fd, (off_t)size);
	check_fallocate_edges(fd, (off_t)size);
	check_shared_map(fd, size);
	check_overflow(fd, size);
	check_binding(vm, fd, size);
	close(fd);

	fd = create_gmem(vm, size, GUEST_MEMFD_FLAG_MMAP);
	if (fd < 0)
		fail("private guest_memfd: %s", strerror(errno));
	check_private_fault(fd, size);
	close(fd);

	check_default_attributes(vm, attributes_offered);
	printf("guest_memfd: lifecycle ok\n");
}

static void expect_byte(volatile unsigned char *address, unsigned char want,
			const char *what)
{
	unsigned char got;

	if (access_raises_bus(address, 0, 0))
		fail("%s raised SIGBUS", what);
	got = *address;
	if (got != want)
		fail("%s is 0x%02x, want 0x%02x", what, got, want);
}

static void conversion(int vm, uint64_t valid_flags, uint64_t attributes)
{
	volatile unsigned char *mem;
	size_t size = (size_t)page_size * 2;
	int fd;

	printf("guest_memfd: phase conversion\n");
	if (valid_flags != GUEST_MEMFD_FLAGS_ALL)
		fail("software-protected flags are 0x%llx, want 0x%llx",
		     (unsigned long long)valid_flags,
		     (unsigned long long)GUEST_MEMFD_FLAGS_ALL);
	if (attributes != KVM_MEMORY_ATTRIBUTE_PRIVATE)
		fail("software-protected attributes are 0x%llx, want 0x%llx",
		     (unsigned long long)attributes,
		     (unsigned long long)KVM_MEMORY_ATTRIBUTE_PRIVATE);

	fd = create_gmem(vm, size,
			  GUEST_MEMFD_FLAG_MMAP | GUEST_MEMFD_FLAG_INIT_SHARED);
	if (fd < 0)
		fail("shared guest_memfd for conversion: %s", strerror(errno));
	mem = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (mem == MAP_FAILED)
		fail("map for conversion: %s", strerror(errno));
	mem[0] = 0x11;
	mem[page_size] = 0x22;

	if (set_attributes(fd, 0, (uint64_t)page_size,
			   KVM_MEMORY_ATTRIBUTE_PRIVATE) != 0)
		fail("convert page 0 to private: %s", strerror(errno));
	if (!access_raises_bus(mem, 0, 0) || !access_raises_bus(mem, 1, 0x33))
		fail("private page 0 did not raise SIGBUS");
	expect_byte(mem + page_size, 0x22, "shared page 1");

	if (set_attributes(fd, 0, (uint64_t)page_size, 0) != 0)
		fail("convert page 0 to shared: %s", strerror(errno));
	expect_byte(mem, 0x11, "page 0 after it became shared again");
	expect_byte(mem + page_size, 0x22, "page 1 after page 0 was restored");

	if (set_attributes(fd, 0, size, KVM_MEMORY_ATTRIBUTE_PRIVATE) != 0)
		fail("convert both pages to private: %s", strerror(errno));
	if (!access_raises_bus(mem, 0, 0) ||
	    !access_raises_bus(mem + page_size, 0, 0))
		fail("a private page stayed readable");
	if (punch(fd, 0, page_size) != 0)
		fail("punch a private page: %s", strerror(errno));
	if (!access_raises_bus(mem, 0, 0))
		fail("a punched private page became readable");
	if (set_attributes(fd, 0, (uint64_t)page_size, 0) != 0)
		fail("share the punched page: %s", strerror(errno));
	expect_byte(mem, 0, "punched page after it became shared");
	if (!access_raises_bus(mem + page_size, 0, 0))
		fail("page 1 did not stay private");

	expect_errno(set_attributes(fd, 1, (uint64_t)page_size, 0), EINVAL,
		     "unaligned conversion");
	expect_errno(set_attributes(fd, 0, 0, 0), EINVAL, "empty conversion");
	{
		struct kvm_memory_attributes2 arg = {
			.offset = 0,
			.size = (uint64_t)page_size,
			.attributes = 0,
			.flags = 1,
		};
		expect_errno(xioctl(fd, KVM_SET_MEMORY_ATTRIBUTES2, &arg),
			     EINVAL, "conversion with a flag");
	}
	if (set_attributes(fd, (uint64_t)page_size, (uint64_t)page_size, 0) != 0)
		fail("share page 1: %s", strerror(errno));
	expect_byte(mem + page_size, 0x22, "page 1 after it became shared again");

	if (munmap((void *)mem, size) != 0)
		fail("munmap conversion: %s", strerror(errno));
	close(fd);

	fd = create_gmem(vm, (uint64_t)page_size, GUEST_MEMFD_FLAG_MMAP);
	if (fd < 0)
		fail("initially private guest_memfd: %s", strerror(errno));
	mem = mmap(NULL, (size_t)page_size, PROT_READ | PROT_WRITE, MAP_SHARED,
		   fd, 0);
	if (mem == MAP_FAILED)
		fail("map initially private memory: %s", strerror(errno));
	if (!access_raises_bus(mem, 0, 0))
		fail("initially private memory was readable");
	if (set_attributes(fd, 0, (uint64_t)page_size, 0) != 0)
		fail("share initially private memory: %s", strerror(errno));
	expect_byte(mem, 0, "initially private page once shared");
	mem[0] = 0x44;
	expect_byte(mem, 0x44, "write to a page that started private");
	if (munmap((void *)mem, (size_t)page_size) != 0)
		fail("munmap initially private: %s", strerror(errno));
	close(fd);
	printf("guest_memfd: conversion ok\n");
}

static void print_cap(const char *name, long long value)
{
	printf("guest_memfd: cap %s 0x%llx\n", name, value);
}

int main(void)
{
	struct utsname name;
	long long system_flags, system_attributes, vm_types;
	long long default_flags, default_attributes;
	int kvm, vm, api, attributes_offered;

	setvbuf(stdout, NULL, _IOLBF, 0);
	atexit(power_off);
	page_size = getpagesize();
	printf("guest_memfd: begin\n");
	if (uname(&name) != 0)
		fail("uname: %s", strerror(errno));
	printf("guest_memfd: release %s\n", name.release);
	printf("guest_memfd: page_size %ld\n", page_size);
	mount_dev();

	kvm = open("/dev/kvm", O_RDWR | O_CLOEXEC);
	if (kvm < 0)
		fail("open /dev/kvm: %s", strerror(errno));
	api = xioctl(kvm, KVM_GET_API_VERSION, NULL);
	if (api != KVM_API_VERSION)
		fail("KVM API version %d, want %d", api, KVM_API_VERSION);

	need_cap(kvm, KVM_CAP_GUEST_MEMFD, 1, "KVM_CAP_GUEST_MEMFD");
	need_cap(kvm, KVM_CAP_USER_MEMORY2, 1, "KVM_CAP_USER_MEMORY2");
	system_flags = cap_of(kvm, KVM_CAP_GUEST_MEMFD_FLAGS);
	system_attributes = cap_of(kvm, KVM_CAP_GUEST_MEMFD_MEMORY_ATTRIBUTES);
	vm_types = cap_of(kvm, KVM_CAP_VM_TYPES);
	if (system_flags < 0 || system_attributes < 0 || vm_types < 0)
		fail("a capability check failed");
	print_cap("guest_memfd", 1);
	print_cap("system_flags", system_flags);
	print_cap("system_attributes", system_attributes);
	print_cap("memory_attributes", cap_of(kvm, KVM_CAP_MEMORY_ATTRIBUTES));
	print_cap("vm_types", vm_types);
	if (system_flags != GUEST_MEMFD_FLAGS_ALL)
		fail("system flags are 0x%llx, want 0x%llx",
		     (unsigned long long)system_flags,
		     (unsigned long long)GUEST_MEMFD_FLAGS_ALL);
	if (cap_of(kvm, KVM_CAP_MEMORY_ATTRIBUTES) != 0)
		fail("per-VM memory attributes are offered");
	attributes_offered = (system_attributes & KVM_MEMORY_ATTRIBUTE_PRIVATE) != 0;
	if (attributes_offered &&
	    system_attributes != KVM_MEMORY_ATTRIBUTE_PRIVATE)
		fail("system attributes are 0x%llx",
		     (unsigned long long)system_attributes);
	if ((vm_types & (1LL << KVM_X86_DEFAULT_VM)) == 0)
		fail("the normal VM type is missing from 0x%llx",
		     (unsigned long long)vm_types);

	vm = create_vm(kvm, KVM_X86_DEFAULT_VM);
	if (vm < 0)
		fail("create a normal VM: %s", strerror(errno));
	default_flags = cap_of(vm, KVM_CAP_GUEST_MEMFD_FLAGS);
	default_attributes = cap_of(vm, KVM_CAP_GUEST_MEMFD_MEMORY_ATTRIBUTES);
	print_cap("default_flags", default_flags);
	print_cap("default_attributes", default_attributes);
	if (default_attributes != 0)
		fail("a normal VM offers attributes 0x%llx",
		     (unsigned long long)default_attributes);
	lifecycle(vm, (uint64_t)default_flags, attributes_offered);
	close(vm);

	if (!attributes_offered) {
		printf("guest_memfd: conversion not offered\n");
		return 0;
	}
	if ((vm_types & (1LL << KVM_X86_SW_PROTECTED_VM)) == 0)
		fail("in-place conversion is offered but the software-protected VM type is missing from 0x%llx",
		     (unsigned long long)vm_types);
	vm = create_vm(kvm, KVM_X86_SW_PROTECTED_VM);
	if (vm < 0)
		fail("create a software-protected VM: %s", strerror(errno));
	print_cap("sw_protected_flags", cap_of(vm, KVM_CAP_GUEST_MEMFD_FLAGS));
	print_cap("sw_protected_attributes",
		  cap_of(vm, KVM_CAP_GUEST_MEMFD_MEMORY_ATTRIBUTES));
	conversion(vm, (uint64_t)cap_of(vm, KVM_CAP_GUEST_MEMFD_FLAGS),
		   (uint64_t)cap_of(vm, KVM_CAP_GUEST_MEMFD_MEMORY_ATTRIBUTES));
	close(vm);
	close(kvm);
	return 0;
}
