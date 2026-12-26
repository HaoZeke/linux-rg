#!/usr/bin/env bash
# Boot the kernel and exercise KVM_CREATE_GUEST_MEMFD.
#
#   run.sh build TREE OUT
#   run.sh guest OUT WORKDIR
#   run.sh check CONSOLE
#
# build configures TREE and compiles the image and the probe. guest runs that
# image. The probe is the first process and uses the kernel's own KVM.
# WORKDIR/console is the transcript. check fails unless that transcript shows
# the create, map, punch-hole and bind lifecycle, and in-place conversion on
# a software-protected VM.
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|Call Trace:'

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

build() {
	local tree out dropped ldd_out
	tree=$(cd -- "$1" && pwd)
	mkdir -p "$2"
	out=$(cd -- "$2" && pwd)
	kmake() { make -C "$tree" O="$out" ARCH=x86 -s -j"$(nproc)" "$@"; }
	kmake defconfig kvm_guest.config
	cat "$here/guest.config" >>"$out/.config"
	echo 'CONFIG_LOCALVERSION="-guest-memfd"' >>"$out/.config"
	kmake olddefconfig
	dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$out/.config" || true)
	[[ -z $dropped ]] || die "the configuration dropped: $dropped"
	grep -qx 'CONFIG_LOCALVERSION="-guest-memfd"' "$out/.config" ||
		die "LOCALVERSION did not survive"
	grep -qx '^CONFIG_KVM_GUEST_MEMFD=y$' "$out/.config" ||
		die "KVM_GUEST_MEMFD is not built in"
	grep -qx '^CONFIG_KVM_SW_PROTECTED_VM=y$' "$out/.config" ||
		die "KVM_SW_PROTECTED_VM is not enabled"
	grep -qx '^# CONFIG_KVM_PRIVATE_MEMATTR_VM is not set$' "$out/.config" ||
		die "per-VM memory attributes stayed enabled"
	# SEV and TDX are omitted when their dependencies are off. Either form
	# keeps the in-place conversion path, which is the one this test runs.
	if grep -qx '^CONFIG_KVM_AMD_SEV=y$' "$out/.config"; then
		die "SEV stayed enabled"
	fi
	if grep -qx '^CONFIG_KVM_INTEL_TDX=y$' "$out/.config"; then
		die "TDX stayed enabled"
	fi
	kmake bzImage
	gcc -std=gnu11 -O2 -Wall -Wextra -Werror -static \
		-o "$out/probe" "$here/probe.c"
	# ldd exits 1 after it says a static binary is not dynamic. pipefail
	# would treat that exit as a failed test.
	ldd_out=$(ldd "$out/probe" 2>&1 || true)
	case $ldd_out in
	*"not a dynamic executable"*) ;;
	*)
		printf '%s\n' "$ldd_out" >&2
		die "the probe is not a static binary"
		;;
	esac
}

pack() {
	(cd "$1" && find . | cpio -o -H newc -R 0:0 --quiet | gzip) >"$2"
}

guest() {
	local out work stage status=0
	out=$(cd -- "$1" && pwd)
	mkdir -p "$2"
	work=$(cd -- "$2" && pwd)
	[[ -r /dev/kvm && -w /dev/kvm ]] || die "KVM is not available"
	grep -qE '^[1Y]' /sys/module/kvm_{amd,intel}/parameters/nested 2>/dev/null ||
		die "KVM of this machine has no nested virtualization"
	stage=$work/stage
	rm -rf -- "$stage"
	mkdir -p "$stage"
	install -m 755 "$out/probe" "$stage/init"
	pack "$stage" "$work/initrd.gz"
	cp "$out/arch/x86/boot/bzImage" "$work/bzImage"
	timeout --kill-after=10 "${TIMEOUT:-300}" qemu-system-x86_64 \
		-accel kvm -cpu host -smp 2 -m 2048 \
		-display none -monitor none -no-reboot \
		-serial "file:$work/console.raw" \
		-kernel "$work/bzImage" -initrd "$work/initrd.gz" \
		-append "console=ttyS0 quiet panic=-1 oops=panic rdinit=/init" ||
		status=$?
	tr -d '\r' <"$work/console.raw" >"$work/console"
	if grep -qE "$fault" "$work/console"; then
		grep -nE -m 1 -A 40 "$fault" "$work/console" >&2
		die "the kernel reported a fault, see $work/console"
	fi
	if grep -q '^guest_memfd: FAIL ' "$work/console"; then
		grep '^guest_memfd: FAIL ' "$work/console" >&2
		die "the probe failed, see $work/console"
	fi
	grep -qx 'guest_memfd: end' "$work/console" || {
		tail -n 40 "$work/console" >&2
		die "the guest did not finish (QEMU status $status), see $work/console"
	}
}

require_line() {
	local line=$1
	if grep -qxF -- "$line" "$console"; then
		printf 'ok    %s\n' "$line"
	else
		printf 'FAIL  missing: %s\n' "$line"
		failed=1
	fi
}

require_pattern() {
	local what=$1 pattern=$2
	if grep -qE -- "$pattern" "$console"; then
		printf 'ok    %s\n' "$what"
	else
		printf 'FAIL  missing: %s\n' "$what"
		failed=1
	fi
}

check() {
	local console=$1 types bits
	local failed=0
	[[ -f $console ]] || die "no transcript at $console"
	if grep -qE "$fault" "$console"; then
		printf 'FAIL  the kernel reported a fault\n'
		failed=1
	fi
	if grep -q '^guest_memfd: FAIL ' "$console"; then
		printf 'FAIL  the probe reported a failure\n'
		failed=1
	fi
	require_pattern "the kernel release" '^guest_memfd: release '
	require_pattern "the page size" '^guest_memfd: page_size [0-9]+$'
	require_line 'guest_memfd: begin'
	require_line 'guest_memfd: cap guest_memfd 0x1'
	require_line 'guest_memfd: cap system_flags 0x3'
	require_line 'guest_memfd: cap system_attributes 0x8'
	require_line 'guest_memfd: cap memory_attributes 0x0'
	require_line 'guest_memfd: cap default_flags 0x3'
	require_line 'guest_memfd: cap default_attributes 0x0'
	require_line 'guest_memfd: phase lifecycle'
	require_line 'guest_memfd: default attributes refused'
	require_line 'guest_memfd: lifecycle ok'
	require_line 'guest_memfd: cap sw_protected_flags 0x3'
	require_line 'guest_memfd: cap sw_protected_attributes 0x8'
	require_line 'guest_memfd: phase conversion'
	require_line 'guest_memfd: conversion ok'
	require_line 'guest_memfd: end'
	if grep -qx 'guest_memfd: conversion not offered' "$console"; then
		printf 'FAIL  conversion was not offered\n'
		failed=1
	fi
	types=$(grep -E '^guest_memfd: cap vm_types 0x[0-9a-f]+$' "$console" | head -n 1 || true)
	if [[ -z $types ]]; then
		printf 'FAIL  missing: vm types\n'
		failed=1
	else
		bits=${types##* }
		if (( (bits & 3) != 3 )); then
			printf 'FAIL  vm types %s omit the normal or software-protected VM\n' "$bits"
			failed=1
		else
			printf 'ok    %s\n' "$types"
		fi
	fi
	return "$failed"
}

case ${1:-}/$# in
build/3 | guest/3 | check/2) "$@" ;;
*)
	sed -n '3,5s/^# *//p' "$0" >&2
	exit 2
	;;
esac
