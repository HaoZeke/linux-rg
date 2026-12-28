#!/usr/bin/env bash
# Build a KASAN and lockdep kernel and boot ci/sched-deadline/init.
#
#   ci/sched-deadline/run.sh TREE WORKDIR
#
# The configuration is defconfig, kvm_guest.config, guest.config and
# kasan.config. From the environment:
#
#   GENERATION  new (the patch is applied) or old (it is not)
#   IMAGE       a bzImage to boot instead of building one
#   BOOT_ONLY   1 boots the kernel already in WORKDIR
#   BUILD_ONLY  1 does not start the guest
#   ACCEL       kvm or tcg. kvm without /dev/kvm is a failure
#   TIMEOUT     of the guest, in seconds
#   LOG         WORKDIR/serial.log
set -euo pipefail

usage='usage: ci/sched-deadline/run.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
log=${LOG:-$work/serial.log}
generation=${GENERATION:-new}
accel=${ACCEL:-kvm}
fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|Call Trace:|possible .*deadlock|suspicious RCU'

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

if [[ $generation != new && $generation != old ]]; then
	die "GENERATION must be new or old"
fi
if [[ $accel != kvm && $accel != tcg ]]; then
	die "ACCEL must be kvm or tcg"
fi
if [[ $accel == kvm && ! -c /dev/kvm ]]; then
	die '/dev/kvm is missing'
fi

kmake() {
	make -C "$tree" O="$work/build" ARCH=x86 -s -j"$(nproc)" "$@"
}

build() {
	local config=$work/build/.config dropped fragment=$work/fragment
	if [[ -n ${IMAGE:-} || -n ${BOOT_ONLY:-} ]]; then
		return 0
	fi
	kmake defconfig kvm_guest.config
	cat -- "$here/guest.config" "$here/kasan.config" >"$fragment"
	cat -- "$fragment" >>"$config"
	kmake olddefconfig
	dropped=$(grep '^CONFIG_' "$fragment" | grep -vxFf "$config" || true)
	[[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
	kmake bzImage
}

pack() {
	local name stage=$work/stage
	rm -rf -- "$stage"
	mkdir -p "$stage"/{bin,dev,proc,sys,tmp}
	for name in $(busybox --list); do
		ln -s busybox "$stage/bin/$name"
	done
	install "$(command -v busybox)" "$stage/bin/busybox"
	gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/deadline-probe" \
		"$here/deadline-probe.c"
	install "$here/init" "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

result() {
	local key=$1
	grep -E -o "RESULT ${key}=-?[0-9]+" "$log" | tail -n 1 | cut -d= -f2
}

expect_new() {
	local alive exit_ms second delay
	alive=$(result throttled_alive)
	exit_ms=$(result throttled_exit_ms)
	second=$(result long_second)
	delay=$(result long_delay_us)
	[[ $alive == 0 ]] || die "the throttled task was still alive"
	[[ -n $exit_ms && $exit_ms -lt 2000 ]] || die "SIGKILL did not finish within 2s"
	[[ $(result long_first) == 0 ]] || die "the first 3.1s/4s reservation returned $(result long_first)"
	[[ $second == 0 ]] || die "the second reservation returned $second"
	[[ -n $delay && $delay -lt 1000000 ]] || die "the second reservation took ${delay}us"
}

expect_old() {
	local alive second
	alive=$(result throttled_alive)
	second=$(result long_second)
	[[ $alive == 1 ]] || die "the throttled task died, alive=$alive"
	[[ $(result throttled_exit_ms) == 2000 ]] || die "the 2s cap was not reached"
	[[ $(result long_first) == 0 ]] || die "the first 3.1s/4s reservation returned $(result long_first)"
	[[ $second == 16 ]] || die "the second reservation returned $second, not EBUSY"
}

boot() {
	local kernel append cpu=qemu64 raw=$work/guest.raw status
	if [[ -n ${IMAGE:-} ]]; then
		kernel=$IMAGE
	else
		kernel=$work/build/arch/x86/boot/bzImage
	fi
	[[ -f $kernel ]] || die "no kernel $kernel"
	[[ $accel == kvm ]] && cpu=host
	# earlyprintk stays only until the console is registered. With keep it
	# writes every later line a second time, and on KVM the two copies
	# mix bytes, so the result lines no longer parse.
	append="earlyprintk=serial,ttyS0,115200 console=ttyS0,115200 panic=1 oops=panic loglevel=8 ignore_loglevel mitigations=off"
	: >"$raw"
	set +e
	timeout --kill-after=20 "${TIMEOUT:-1800}" qemu-system-x86_64 \
		-accel "$accel" -cpu "$cpu" -smp 4 -m 2G \
		-display none -monitor none -no-reboot -nic none \
		-serial "file:$raw" \
		-kernel "$kernel" -initrd "$work/initramfs.gz" \
		-append "$append"
	status=$?
	set -e
	tr -d '\r' <"$raw" >"$log"
	rm -f -- "$raw"
	printf 'qemu_exit=%s\n' "$status" >>"$log"
	sed -n '/^=== the guest/,$p' "$log"
	if grep -qE "$fault" "$log"; then
		grep -nE -m 1 -A 40 "$fault" "$log" >&2 || true
		die "the kernel reported a fault, see $log"
	fi
	if grep -q '^FAIL' "$log"; then
		die "a check failed, see $log"
	fi
	[[ $status == 0 ]] || die "qemu exited $status, see $log"
	if [[ $generation == new ]]; then
		expect_new
	else
		expect_old
	fi
	echo "deadline admission ($generation): 0 checks failed"
}

[[ -n ${BOOT_ONLY:-} || -n ${IMAGE:-} ]] || build
[[ -z ${BUILD_ONLY:-} ]] || exit 0
pack
boot
