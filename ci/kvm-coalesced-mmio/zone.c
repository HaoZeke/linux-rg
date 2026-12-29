// SPDX-License-Identifier: GPL-2.0-only
/*
 * Register one 4-byte coalesced MMIO zone, then one zone whose size does
 * not fit in an int.
 *
 *   zone
 *
 * Each zone is its own VM. The program prints the ioctl results. It does
 * not decide which kernel is correct.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/kvm.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define HUGE_SIZE 0x80000000u
#define SMALL_SIZE 4u

static int ioctl_code(int fd, unsigned long request, void *arg)
{
	if (ioctl(fd, request, arg) == 0)
		return 0;
	return -errno;
}

static int zone_code(int vm, unsigned long request, __u64 addr, __u32 size)
{
	struct kvm_coalesced_mmio_zone zone;

	memset(&zone, 0, sizeof(zone));
	zone.addr = addr;
	zone.size = size;
	zone.pio = 0;
	return ioctl_code(vm, request, &zone);
}

static void count_kmsg(int *kasan, int *lockdep)
{
	char buf[8192];
	ssize_t n;
	int fd;

	*kasan = 0;
	*lockdep = 0;
	fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK);
	if (fd < 0) {
		*kasan = -1;
		*lockdep = -1;
		return;
	}
	while ((n = read(fd, buf, sizeof(buf) - 1)) > 0) {
		char *msg;

		buf[n] = 0;
		msg = strchr(buf, ';');
		if (!msg)
			continue;
		msg++;
		if (strstr(msg, "KASAN:"))
			(*kasan)++;
		if (strstr(msg, "possible circular locking dependency") ||
		    strstr(msg, "possible recursive locking") ||
		    strstr(msg, "inconsistent lock state") ||
		    strstr(msg, "suspicious RCU") ||
		    strstr(msg, "lockdep is turned off"))
			(*lockdep)++;
	}
	close(fd);
}

static int one_vm(int kvm, __u64 addr, __u32 size, int *reg, int *unreg)
{
	int vm;
	int cap;

	vm = (int)ioctl(kvm, KVM_CREATE_VM, (unsigned long)0);
	if (vm < 0) {
		printf("FAIL  KVM_CREATE_VM: %s\n", strerror(errno));
		return 1;
	}
	cap = (int)ioctl(vm, KVM_CHECK_EXTENSION, (unsigned long)KVM_CAP_COALESCED_MMIO);
	if (cap <= 0) {
		printf("FAIL  KVM_CAP_COALESCED_MMIO returned %d\n", cap);
		close(vm);
		return 1;
	}
	*reg = zone_code(vm, KVM_REGISTER_COALESCED_MMIO, addr, size);
	*unreg = zone_code(vm, KVM_UNREGISTER_COALESCED_MMIO, addr, size);
	close(vm);
	return 0;
}

int main(void)
{
	int kvm;
	int api;
	int small_reg = -1;
	int small_unreg = -1;
	int huge_reg = -1;
	int huge_unreg = -1;
	int kasan;
	int lockdep;
	int bad = 0;

	kvm = open("/dev/kvm", O_RDWR | O_CLOEXEC);
	if (kvm < 0) {
		printf("FAIL  /dev/kvm: %s\n", strerror(errno));
		return 1;
	}
	api = (int)ioctl(kvm, KVM_GET_API_VERSION, 0);
	if (api != 12) {
		printf("FAIL  KVM_GET_API_VERSION returned %d\n", api);
		close(kvm);
		return 1;
	}
	bad |= one_vm(kvm, 0x1000, SMALL_SIZE, &small_reg, &small_unreg);
	bad |= one_vm(kvm, 0xf0000000, HUGE_SIZE, &huge_reg, &huge_unreg);
	close(kvm);
	count_kmsg(&kasan, &lockdep);
	printf("kvm-coalesced-mmio: small register ret=%d\n", small_reg);
	printf("kvm-coalesced-mmio: small unregister ret=%d\n", small_unreg);
	printf("kvm-coalesced-mmio: huge register ret=%d\n", huge_reg);
	printf("kvm-coalesced-mmio: huge unregister ret=%d\n", huge_unreg);
	printf("kvm-coalesced-mmio: result api=%d small_reg=%d small_unreg=%d huge_reg=%d huge_unreg=%d kasan=%d lockdep=%d\n",
	       api, small_reg, small_unreg, huge_reg, huge_unreg, kasan, lockdep);
	return bad;
}
