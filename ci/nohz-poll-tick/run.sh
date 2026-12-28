#!/usr/bin/env bash
# Build a kernel from TREE and boot the polling-idle guest.
#
#   ci/nohz-poll-tick/run.sh TREE WORKDIR
#
# TREE is a Linux tree, with 0116 or without it. The configuration is
# defconfig, kvm_guest.config and guest.config. WORKDIR keeps the build
# and serial.log. From the environment:
#
#   MODE     new with 0116, old without it. The guest expects a flat
#            local-timer count, or one that rises.
#   IMAGE    boot this bzImage and do not build
#   ACCEL    kvm when /dev/kvm exists, otherwise tcg
#   CPU      max with kvm, qemu64 with tcg
#   SMP      2
#   MEM      2G
#   TIMEOUT  of the guest, 900 seconds
#   LOG      WORKDIR/serial.log
#   BUILD_ONLY  1 does not start the guest
#   BOOT_ONLY   1 takes the kernel that is in WORKDIR
set -euo pipefail

export KBUILD_BUILD_USER=linux-rg
export KBUILD_BUILD_HOST=archlinux
export SOURCE_DATE_EPOCH=1766880000
export KBUILD_BUILD_TIMESTAMP
KBUILD_BUILD_TIMESTAMP=$(date -Ru -d "@${SOURCE_DATE_EPOCH}")
export KBUILD_BUILD_TIMESTAMP

usage='usage: ci/nohz-poll-tick/run.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
log=${LOG:-$work/serial.log}
fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|Call Trace:|possible .*deadlock|suspicious RCU'

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

if [[ -z ${ACCEL:-} ]]; then
	if [[ -c /dev/kvm ]]; then
		ACCEL=kvm
	else
		ACCEL=tcg
	fi
fi
if [[ -z ${CPU:-} ]]; then
	if [[ $ACCEL == kvm ]]; then
		CPU=max
	else
		CPU=qemu64
	fi
fi

kmake() {
	make -C "$tree" O="$work/build" ARCH=x86 -s -j"$(nproc)" "$@"
}

build() {
	local config=$work/build/.config dropped
	kmake defconfig kvm_guest.config
	cat -- "$here/guest.config" >>"$config"
	kmake olddefconfig
	dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$config" || true)
	[[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
	grep -qx 'CONFIG_NO_HZ_FULL=y' "$config" || die 'CONFIG_NO_HZ_FULL is off'
	grep -qx 'CONFIG_NO_HZ=y' "$config" || die 'CONFIG_NO_HZ is off'
	grep -qx 'CONFIG_KASAN=y' "$config" || die 'CONFIG_KASAN is off'
	grep -qx 'CONFIG_KASAN_GENERIC=y' "$config" || die 'generic KASAN is off'
	grep -qx 'CONFIG_PROVE_LOCKING=y' "$config" || die 'lockdep is off'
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
	gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/poll-tick" \
		"$here/poll-tick.c"
	install "$here/init" "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
	local append="earlyprintk=serial,ttyS0,115200,keep console=ttyS0,115200" kernel accel
	append+=" panic=1 oops=panic loglevel=7 tsc=reliable mitigations=off"
	append+=" nohz_full=1 rcu_nocbs=1 idle=poll"
	append+=" polltick.mode=${MODE:-new}"
	if [[ -n ${IMAGE:-} ]]; then
		kernel=$IMAGE
	else
		kernel=$work/build/arch/x86/boot/bzImage
	fi
	[[ -f $kernel ]] || die "no kernel $kernel"
	if [[ $ACCEL == tcg ]]; then
		accel=tcg,thread=multi
	else
		accel=$ACCEL
	fi
	: >"$log.raw"
	timeout --kill-after=20 "${TIMEOUT:-900}" qemu-system-x86_64 \
		-accel "$accel" -cpu "$CPU" -smp "${SMP:-2},cores=${SMP:-2},threads=1" \
		-m "${MEM:-2G}" \
		-display none -monitor none -no-reboot -nic none \
		-serial "file:$log.raw" \
		-kernel "$kernel" -initrd "$work/initramfs.gz" \
		-append "$append"
}

if [[ -z ${IMAGE:-} && -z ${BOOT_ONLY:-} ]]; then
	build
fi
[[ -z ${BUILD_ONLY:-} ]] || exit 0
pack
status=0
boot || status=$?
tr -d '\r' <"$log.raw" >"$log"
rm -- "$log.raw"
sed -n '/^=== the guest/,$p' "$log"
if grep -qE "$fault" "$log"; then
	grep -nE -m 1 -A 40 "$fault" "$log"
	die "the kernel reported a fault, see $log"
fi
if grep -q '^FAIL' "$log"; then
	die "a check failed, see $log"
fi
grep -qx 'nohz-poll-tick test: 0 checks failed' "$log" ||
	die "the guest did not pass (QEMU exit status $status), see $log"
echo 'nohz-poll-tick guest: passed'
