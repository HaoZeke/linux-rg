#!/usr/bin/env bash
# Builds a kernel from TREE and runs ci/dst-cacheline/init under QEMU.
#
#   ci/dst-cacheline/run.sh TREE WORKDIR
#
# TREE is a Linux tree, with 0104 or without it. The script copies
# dst_line_probe.c into that tree so the booted kernel prints the offsets
# it was compiled with. The configuration is defconfig, kvm_guest.config
# and guest.config. WORKDIR keeps the build and serial.log.
# From the environment:
#
#   KERNEL     new with 0104, old without it
#   ACCEL      kvm when /dev/kvm exists, otherwise tcg
#   CPU        max with kvm, qemu64 with tcg
#   SMP        4
#   MEM        3G
#   TIMEOUT    of the guest, 900 seconds
#   THREADS       loopback connections, 4
#   LOAD_SECONDS  of the loopback run, 5. Not SECONDS: bash counts with that name.
#   LOG        WORKDIR/serial.log
#   BUILD_ONLY 1 does not start the guest
#   BOOT_ONLY  1 takes the kernel that is in WORKDIR
set -euo pipefail

export KBUILD_BUILD_USER=linux-rg
export KBUILD_BUILD_HOST=archlinux
export SOURCE_DATE_EPOCH=1766880000
export KBUILD_BUILD_TIMESTAMP
KBUILD_BUILD_TIMESTAMP=$(date -Ru -d "@${SOURCE_DATE_EPOCH}")

usage='usage: ci/dst-cacheline/run.sh TREE WORKDIR'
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

prepare_tree() {
	cp -- "$here/dst_line_probe.c" "$tree/net/core/dst_line_probe.c"
	if ! grep -q 'dst_line_probe\.o' "$tree/net/core/Makefile"; then
		printf '\nobj-y += dst_line_probe.o\n' >>"$tree/net/core/Makefile"
	fi
}

build() {
	local config=$work/build/.config dropped
	prepare_tree
	kmake defconfig kvm_guest.config
	cat -- "$here/guest.config" >>"$config"
	kmake olddefconfig
	dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$config" || true)
	[[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
	grep -qx 'CONFIG_IP_ROUTE_CLASSID=y' "$config" || die 'CONFIG_IP_ROUTE_CLASSID is off'
	grep -qx 'CONFIG_KASAN=y' "$config" || die 'CONFIG_KASAN is off'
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
	gcc -O2 -Wall -Wextra -Werror -static -pthread -o "$stage/bin/loopback-load" \
		"$here/loopback-load.c"
	install "$here/init" "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
	local append="console=ttyS0 panic=1 oops=panic loglevel=7 tsc=reliable"
	append+=" dst.kernel=${KERNEL:-new} dst.threads=${THREADS:-4}"
	append+=" dst.seconds=${LOAD_SECONDS:-5}"
	: >"$log.raw"
	timeout --kill-after=10 "${TIMEOUT:-900}" qemu-system-x86_64 \
		-accel "$ACCEL" -cpu "$CPU" -smp "${SMP:-4}" -m "${MEM:-3G}" \
		-display none -monitor none -no-reboot -nic none \
		-serial "file:$log.raw" \
		-kernel "$work/build/arch/x86/boot/bzImage" -initrd "$work/initramfs.gz" \
		-append "$append"
}

[[ -n ${BOOT_ONLY:-} ]] || build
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
grep -qx 'dst-cacheline test: 0 checks failed' "$log" ||
	die "the guest did not pass (QEMU exit status $status), see $log"
