#!/usr/bin/env bash
# Test the KVM of a patched tree: which clocks of the host a guest can read,
# and how long KVM polls when a vCPU halts.
#
#   run.sh build TREE OUT
#   run.sh guest OUT WORKDIR
#   run.sh check CONSOLE
#
# The kernel from TREE runs in a virtual machine, and its KVM runs the guests.
# So the machine needs nested virtualization. ACCEL=tcg emulates an AMD
# processor with SVM instead; that is slow, and its times mean nothing. Nested
# paging is off there: QEMU 8.2 ignores it while the guest has paging off.
# WORKDIR/console has the output. check fails unless it is that of a kernel
# with 0051 and 0052.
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
	grep -qx 'kvm test: end' "$work/console" || {
		tail -n 50 "$work/console" >&2
		die "the guest did not finish (QEMU exit status $status), see $work/console"
	}
}

# part NAME: the lines of one part of the console.
part() {
	awk -v want="== $1" '/^== / { on = $0 == want; next } on' "$console"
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

check() {
	local start='clock, as the kernel starts' hidden='clock, hide_host_wallclock=1'
	local ignore='clock, ignore_msrs=1 as well' again='clock, hide_host_wallclock=0 again'
	local low='halt polling, low_power_mode=1' own='halt polling, a VM with its own limit'
	local core='halt polling, CPU 1 is an efficiency core' part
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
build/3 | guest/3 | check/2) "$@" ;;
*)
	sed -n '5,7s/^# *//p' "$0" >&2
	exit 2
	;;
esac
