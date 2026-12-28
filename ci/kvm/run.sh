#!/usr/bin/env bash
# Test the KVM of a patched tree: which clocks of the host a guest can read,
# whether it learns that the host is busy, and how long KVM polls when a vCPU
# halts.
#
#   run.sh build TREE OUT
#   run.sh guest OUT WORKDIR
#   run.sh check CONSOLE
#   run.sh check-without-0062 CONSOLE
#
# The kernel from TREE runs in a virtual machine, and its KVM runs the guests.
# So the machine needs nested virtualization. ACCEL=tcg emulates an AMD
# processor with SVM instead; that is slow, and its times mean nothing. Nested
# paging is off there: QEMU 8.2 ignores it while the guest has paging off.
# WORKDIR/console has the output. check fails unless it is that of a kernel
# with 0051, 0052 and 0062. check-without-0062 fails unless the tests of 0062
# tell a kernel without that patch apart.
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|Call Trace:'

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

build() {
	local tree out dropped
	tree=$(cd -- "$1" && pwd)
	mkdir -p "$2"
	out=$(cd -- "$2" && pwd)
	kmake() { make -C "$tree" O="$out" ARCH=x86 -s -j"$(nproc)" "$@"; }
	kmake defconfig kvm_guest.config
	cat "$here/guest.config" >>"$out/.config"
	kmake olddefconfig
	dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$out/.config" || true)
	[[ -z $dropped ]] || die "the configuration dropped: $dropped"
	kmake bzImage modules
	rm -rf -- "$out/efficiency-cpu"
	cp -r "$here/efficiency-cpu" "$out/efficiency-cpu"
	kmake M="$out/efficiency-cpu" modules
	gcc -O2 -Wall -Wextra -Werror -static -o "$out/probe" "$here/probe.c"
}

pack() {
	(cd "$1" && find . | cpio -o -H newc -R 0:0 --quiet | gzip) >"$2"
}

guest() {
	local out work stage status=0
	local -a accel=(-accel kvm -cpu "host,migratable=no,+invtsc")
	out=$(cd -- "$1" && pwd)
	mkdir -p "$2"
	work=$(cd -- "$2" && pwd)
	if [[ ${ACCEL:-kvm} == tcg ]]; then
		accel=(-accel tcg -cpu "max,+svm,-npt,vendor=AuthenticAMD")
	else
		[[ -r /dev/kvm && -w /dev/kvm ]] || die "KVM is not available"
		grep -qE '^[1Y]' /sys/module/kvm_{amd,intel}/parameters/nested 2>/dev/null ||
			die "KVM of this machine has no nested virtualization"
	fi
	stage=$work/stage
	rm -rf -- "$stage"
	mkdir -p "$stage"/{proc,sys,dev}
	install "$out/probe" "$stage/init"
	pack "$stage" "$work/linux.gz"
	mkdir -p "$stage"/{bin,host}
	install "$(command -v busybox)" "$stage/bin/busybox"
	install "$out/probe" "$stage/bin/probe"
	install "$out/efficiency-cpu/efficiency-cpu.ko" "$stage/"
	install "$here/guest" "$stage/init"
	pack "$stage" "$work/host.gz"
	cp "$out/arch/x86/boot/bzImage" "$work/bzImage"
	# The TSC has to be the clock source, as on a real machine. KVM does not
	# answer KVM_HC_CLOCK_PAIRING otherwise.
	timeout --kill-after=10 "${TIMEOUT:-900}" qemu-system-x86_64 "${accel[@]}" \
		-smp 2 -m 3072 -display none -monitor none -no-reboot \
		-serial "file:$work/console.raw" \
		-virtfs local,path=/,mount_tag=host,security_model=none,readonly=on,multidevs=remap \
		-kernel "$work/bzImage" -initrd "$work/host.gz" \
		-append "console=ttyS0 quiet panic=-1 oops=panic no-kvmclock tsc=reliable clocksource=tsc work=$work" ||
		status=$?
	tr -d '\r' <"$work/console.raw" >"$work/console"
	if grep -qE "$fault" "$work/console"; then
		grep -nE -m 1 -A 60 "$fault" "$work/console" >&2
		die "the kernel reported a fault, see $work/console"
	fi
	if grep -q 'FAIL nested Linux guest timed out' "$work/console"; then
		tail -n 50 "$work/console" >&2
		die "the nested Linux guest timed out, see $work/console"
	fi
	grep -qx 'kvm test: end' "$work/console" || {
		tail -n 50 "$work/console" >&2
		die "the guest did not finish (QEMU exit status $status), see $work/console"
	}
}

# part NAME: the lines of one part of the console.
# A printk on ttyS0 can land in the middle of a guest line. The timestamp
# starts after the guest's text and the rest of that line follows the printk.
# The guest line is joined, and the printk is kept as its own line.
part() {
	awk -v want="== $1" '
		function emit_held() {
			if (!on) {
				hold = ""
				kmsg = ""
				return
			}
			if (hold != "")
				print hold
			if (kmsg != "")
				print kmsg
			hold = ""
			kmsg = ""
		}
		/^== / {
			emit_held()
			on = $0 == want
			next
		}
		hold != "" {
			if ($0 ~ /^\[[ ]*[0-9]+\.[0-9]+\]/)
				emit_held()
			else {
				if (on) {
					print hold $0
					if (kmsg != "")
						print kmsg
				}
				hold = ""
				kmsg = ""
				next
			}
		}
		match($0, /\[[ ]*[0-9]+\.[0-9]+\]/) && RSTART > 1 {
			hold = substr($0, 1, RSTART - 1)
			kmsg = substr($0, RSTART)
			next
		}
		on { print }
		END { emit_held() }
	' "$console"
}

failed=0
expect() {
	local what=$1 count=$2 name=$3 pattern=$4 found
	found=$(part "$name" | grep -cE -- "$pattern" || true)
	if [[ $found == "$count" ]]; then
		printf 'ok    %s\n' "$what"
	else
		printf 'FAIL  %s: %s lines and not %s\n' "$what" "$found" "$count"
		failed=1
	fi
}

# steal_open PART: the guest gets steal time.
steal_open() {
	expect "$1: steal time is offered" 1 "$1" 'SUPPORTED_CPUID: KVM_FEATURE_STEAL_TIME set$'
	expect "$1: the capability is there" 1 "$1" 'KVM_CAP_STEAL_TIME: 1 for /dev/kvm, 1 for the VM$'
	expect "$1: the guest sees the bit" 1 "$1" 'sets the bit: KVM_FEATURE_STEAL_TIME set$'
	expect "$1: a write is accepted" 1 "$1" 'wrmsr MSR_KVM_STEAL_TIME: accepted$'
	expect "$1: the guest learns that the host is busy" 1 "$1" 'KVM wrote a steal time of [1-9][0-9]+ ms$'
}

# poll_irq PART ANSWER: the ANSWER of KVM_HC_VAPIC_POLL_IRQ to a guest for which
# KVM enforces that it has no feature, and 0 to the others.
poll_irq() {
	expect "$1: KVM_HC_VAPIC_POLL_IRQ answers without enforcement" 1 "$1" 'not enforced: KVM_HC_VAPIC_POLL_IRQ: 0$'
	expect "$1: KVM_HC_VAPIC_POLL_IRQ answers with PV_UNHALT" 1 "$1" 'enforced, PV_UNHALT: KVM_HC_VAPIC_POLL_IRQ: 0$'
	expect "$1: KVM_HC_VAPIC_POLL_IRQ without a feature: ${2%% *}" 1 "$1" "no feature: KVM_HC_VAPIC_POLL_IRQ: $2"
	expect "$1: the other hypercalls without a feature" 2 "$1" 'no feature: (KVM_HC_KICK_CPU|a number .*): -1000 '
}

check-without-0062() {
	local start='steal time, as the kernel starts'
	console=$1
	steal_open "$start"
	expect "$start: a Linux guest has steal time" 1 "$start" 'linux: KVM_FEATURE_STEAL_TIME set$'
	poll_irq "$start" '0 *$'
	expect "no hide_host_steal_time" 0 machine '^hide_host_steal_time$'
	return "$failed"
}

check() {
	local start='clock, as the kernel starts' hidden='clock, hide_host_wallclock=1'
	local ignore='clock, ignore_msrs=1 as well' again='clock, hide_host_wallclock=0 again'
	local low='halt polling, low_power_mode=1' own='halt polling, a VM with its own limit'
	local core='halt polling, CPU 1 is an efficiency core' part
	local latch='steal time, the parameter changes while a VM exists'
	local steal='steal time, hide_host_steal_time=1'
	console=$1
	expect "halt polling, as the kernel starts: 200 us" 1 'halt polling, as the kernel starts' \
		'setting asis .*halt_poll_ns 200000 '
	for part in "$start" "$again"; do
		expect "$part: the hypercall answers" 1 "$part" 'CLOCK_PAIRING: 0$'
		expect "$part: the MSRs are accepted" 4 "$part" 'wrmsr .*: accepted$'
		expect "$part: the time comes from the host" 3 "$part" 'KVM wrote the .*\([+-][0-2] s from'
	done
	expect "$start: a Linux guest reads the host's clock" 1 "$start" 'linux: KVM PTP clock'
	for part in "$hidden" "$ignore"; do
		expect "$part: the hypercall is refused" 1 "$part" 'CLOCK_PAIRING: -95 '
		expect "$part: every write raises #GP" 4 "$part" 'wrmsr .*: #GP$'
		expect "$part: every read raises #GP" 4 "$part" 'rdmsr .*: #GP$'
		expect "$part: KVM writes no time" 3 "$part" 'KVM wrote nothing$'
		expect "$part: userspace can reset the MSRs" 4 "$part" '= 0: ok, KVM_GET_MSRS: ok$'
		expect "$part: kvmclock is not offered" 1 "$part" 'kvmclock left out$'
	done
	expect "$hidden: a Linux guest has no KVM PTP clock" 1 "$hidden" 'linux: no KVM PTP clock'
	expect "$hidden: a Linux guest keeps its own time" 1 "$hidden" 'CLOCK_REALTIME 15790[45]'
	for part in 'steal time, as the kernel starts' 'steal time, hide_host_steal_time=0 again'; do
		steal_open "$part"
		poll_irq "$part" '-1000 \(-KVM_ENOSYS\)$'
	done
	for part in 'steal time, hide_host_steal_time=1' 'steal time, ignore_msrs=1 as well'; do
		expect "$part: steal time is not offered" 1 "$part" 'SUPPORTED_CPUID: KVM_FEATURE_STEAL_TIME clear$'
		expect "$part: the capability is gone" 1 "$part" 'KVM_CAP_STEAL_TIME: 0 for /dev/kvm, 0 for the VM$'
		expect "$part: the guest does not see the bit" 1 "$part" 'sets the bit: KVM_FEATURE_STEAL_TIME clear$'
		expect "$part: a write raises #GP" 1 "$part" 'wrmsr MSR_KVM_STEAL_TIME: #GP$'
		expect "$part: a read raises #GP" 1 "$part" 'rdmsr MSR_KVM_STEAL_TIME: #GP$'
		expect "$part: KVM writes no steal time" 1 "$part" 'KVM wrote nothing$'
		poll_irq "$part" '-1000 \(-KVM_ENOSYS\)$'
	done
	# With ignore_msrs, KVM reports success for a write that it drops.
	expect "$steal: userspace can reset the MSR and not enable it" 1 "$steal" 'write 0 ok, read ok, enable refused$'
	expect "$steal: a Linux guest has no steal time" 1 "$steal" 'linux: KVM_FEATURE_STEAL_TIME clear$'
	expect "$steal: a Linux guest reports no fault" 0 "$steal" 'unchecked|WARNING|Oops|panic'
	expect "$latch: a VM keeps steal time" 1 "$latch" 'with 0, now 1: .*: accepted$'
	expect "$latch: a VM stays without it" 1 "$latch" 'with 1, now 0: .*: #GP$'
	expect "$low: the limit is off" 2 "$low" 'setting 0:10000 .*halt_poll_ns 200000 '
	expect "$low: 10 us" 1 "$low" 'setting 1:10000 .*halt_poll_ns  10000 '
	expect "$low: 80 us" 1 "$low" 'setting 1:80000 .*halt_poll_ns  80000 '
	expect "$low: no polling" 1 "$low" 'setting 1:0 .*polled    0.000 ms'
	expect "$low: a large limit does not raise halt_poll_ns" 1 "$low" 'setting 1:4000000000 .*halt_poll_ns 200000 '
	expect "$own: used without low_power_mode" 1 "$own" 'setting 0:10000 .*halt_poll_ns 150000 '
	expect "$own: capped by low_power_mode" 1 "$own" 'setting 1:10000 .*halt_poll_ns  10000 '
	expect "$core: 10 us there" 2 "$core" '^cpu 1  setting 0:10000 .*halt_poll_ns  10000 '
	expect "$core: 80 us there" 1 "$core" '^cpu 1  setting 0:80000 .*halt_poll_ns  80000 '
	expect "$core: the other CPU, and CPU 1 afterwards" 2 "$core" 'setting 0:10000 .*halt_poll_ns 200000 '
	return "$failed"
}

case ${1:-}/$# in
build/3 | guest/3 | check/2 | check-without-0062/2) "$@" ;;
*)
	sed -n '6,9s/^# *//p' "$0" >&2
	exit 2
	;;
esac
