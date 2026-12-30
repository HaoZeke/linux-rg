// SPDX-License-Identifier: GPL-2.0-only
/*
 * Call KVM_SET_BOOT_CPU_ID on a VM that has no vCPU.
 *
 *   bootcpu
 *
 * Each id gets its own VM. The ids are 4095, 4096, and 4097.
 * KVM_MAX_VCPU_IDS is 4096 when CONFIG_KVM_MAX_NR_VCPUS is 1024.
 * The program prints the ioctl results. It does not decide which
 * kernel is correct.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/kvm.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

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

/* Create a VM, do not create a vCPU, and set the boot id. */
static int set_boot_id(int kvm, unsigned long id, int *cap)
{
	int vm;
	int ret;

	vm = ioctl(kvm, KVM_CREATE_VM, 0);
	if (vm < 0)
		return -errno;
	if (cap)
		*cap = ioctl(vm, KVM_CHECK_EXTENSION,
			     (unsigned long)KVM_CAP_MAX_VCPU_ID);
	printf("kvm-max-vcpu-id: set id=%lu\n", id);
	ret = ioctl(vm, KVM_SET_BOOT_CPU_ID, id);
	if (ret < 0)
		ret = -errno;
	close(vm);
	return ret;
}

int main(void)
{
	int kvm;
	int api;
	int cap = -1;
	int id4095;
	int id4096;
	int id4097;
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
		bad = 1;
		goto out;
	}
	id4095 = set_boot_id(kvm, 4095, &cap);
	id4096 = set_boot_id(kvm, 4096, NULL);
	id4097 = set_boot_id(kvm, 4097, NULL);
	if (id4095 != 0 || (id4096 != 0 && id4096 != -EINVAL) ||
	    id4097 != -EINVAL) {
		printf("FAIL  unexpected ioctl result\n");
		bad = 1;
	}
	if (cap != 4096) {
		printf("FAIL  KVM_CAP_MAX_VCPU_ID returned %d\n", cap);
		bad = 1;
	}
	count_kmsg(&kasan, &lockdep);
	printf("kvm-max-vcpu-id: cap=%d\n", cap);
	printf("kvm-max-vcpu-id: id 4095 ret=%d\n", id4095);
	printf("kvm-max-vcpu-id: id 4096 ret=%d\n", id4096);
	printf("kvm-max-vcpu-id: id 4097 ret=%d\n", id4097);
	printf("kvm-max-vcpu-id: result api=%d cap=%d id4095=%d id4096=%d id4097=%d kasan=%d lockdep=%d\n",
	       api, cap, id4095, id4096, id4097, kasan, lockdep);
out:
	close(kvm);
	return bad;
}
