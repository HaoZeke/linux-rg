// SPDX-License-Identifier: GPL-2.0-only
/*
 * Reject KVM_SET_VCPU_EVENTS that names a triple fault the VM did not
 * enable, and report whether that rejection changed nmi.pending.
 *
 *   events
 *
 * The VM is created without enabling KVM_CAP_X86_TRIPLE_FAULT_EVENT.
 * It saves KVM_GET_VCPU_EVENTS, then calls
 * KVM_SET_VCPU_EVENTS with KVM_VCPUEVENT_VALID_NMI_PENDING,
 * KVM_VCPUEVENT_VALID_TRIPLE_FAULT, nmi.pending 1, triple_fault.pending
 * 1, and a pending exception whose vector is below 32 and is not the
 * NMI vector. It prints the ioctl result and a second GET. It does not
 * decide which kernel is correct.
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

/* #GP. Below 32, and not NMI_VECTOR (2). */
#define EXC_NR 13

static int ioctl_code(int fd, unsigned long request, void *arg)
{
	if (ioctl(fd, request, arg) == 0)
		return 0;
	return -errno;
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

static int get_events(int vcpu, struct kvm_vcpu_events *events)
{
	memset(events, 0, sizeof(*events));
	return ioctl_code(vcpu, KVM_GET_VCPU_EVENTS, events);
}

int main(void)
{
	struct kvm_vcpu_events before;
	struct kvm_vcpu_events after;
	struct kvm_vcpu_events set;
	int kvm;
	int vm = -1;
	int vcpu = -1;
	int api;
	int cap;
	int enabled;
	int set_ret = -1;
	int same = 0;
	int kasan;
	int lockdep;
	int bad = 0;

	memset(&before, 0, sizeof(before));
	memset(&after, 0, sizeof(after));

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
	cap = (int)ioctl(kvm, KVM_CHECK_EXTENSION,
			 (unsigned long)KVM_CAP_X86_TRIPLE_FAULT_EVENT);
	if (cap != 1) {
		printf("FAIL  KVM_CAP_X86_TRIPLE_FAULT_EVENT returned %d\n", cap);
		bad = 1;
		goto out;
	}
	vm = (int)ioctl(kvm, KVM_CREATE_VM, (unsigned long)0);
	if (vm < 0) {
		printf("FAIL  KVM_CREATE_VM: %s\n", strerror(errno));
		bad = 1;
		goto out;
	}
	/* Do not enable KVM_CAP_X86_TRIPLE_FAULT_EVENT. */
	vcpu = (int)ioctl(vm, KVM_CREATE_VCPU, (unsigned long)0);
	if (vcpu < 0) {
		printf("FAIL  KVM_CREATE_VCPU: %s\n", strerror(errno));
		bad = 1;
		goto out;
	}
	if (get_events(vcpu, &before) != 0) {
		printf("FAIL  KVM_GET_VCPU_EVENTS before: %s\n", strerror(errno));
		bad = 1;
		goto out;
	}

	memset(&set, 0, sizeof(set));
	set.flags = KVM_VCPUEVENT_VALID_NMI_PENDING |
		    KVM_VCPUEVENT_VALID_TRIPLE_FAULT;
	set.nmi.pending = 1;
	set.triple_fault.pending = 1;
	set.exception.pending = 1;
	set.exception.nr = EXC_NR;
	printf("kvm-set-vcpu-events: set flags=%u nmi.pending=%u triple_fault.pending=%u exception.pending=%u exception.nr=%u\n",
	       set.flags, set.nmi.pending, set.triple_fault.pending,
	       set.exception.pending, set.exception.nr);
	set_ret = ioctl_code(vcpu, KVM_SET_VCPU_EVENTS, &set);
	if (get_events(vcpu, &after) != 0) {
		printf("FAIL  KVM_GET_VCPU_EVENTS after: %s\n", strerror(errno));
		bad = 1;
		goto out;
	}
	same = memcmp(&before, &after, sizeof(before)) == 0;
	enabled = ((before.flags | after.flags) & KVM_VCPUEVENT_VALID_TRIPLE_FAULT) ? 1 : 0;
	count_kmsg(&kasan, &lockdep);

	printf("kvm-set-vcpu-events: cap=%d\n", cap);
	printf("kvm-set-vcpu-events: triple fault event enabled=%d\n", enabled);
	printf("kvm-set-vcpu-events: set ret=%d\n", set_ret);
	printf("kvm-set-vcpu-events: nmi.pending before=%u after=%u\n",
	       before.nmi.pending, after.nmi.pending);
	printf("kvm-set-vcpu-events: result api=%d cap=%d enabled=%d set=%d nmi_before=%u nmi_after=%u exc_nr_before=%u exc_nr_after=%u exc_pending_before=%u exc_pending_after=%u triple_before=%u triple_after=%u flags_before=%u flags_after=%u same=%d kasan=%d lockdep=%d\n",
	       api, cap, enabled, set_ret,
	       before.nmi.pending, after.nmi.pending,
	       before.exception.nr, after.exception.nr,
	       before.exception.pending, after.exception.pending,
	       before.triple_fault.pending, after.triple_fault.pending,
	       before.flags, after.flags, same, kasan, lockdep);
out:
	if (vcpu >= 0)
		close(vcpu);
	if (vm >= 0)
		close(vm);
	close(kvm);
	return bad;
}
