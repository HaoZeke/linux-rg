#!/usr/bin/env bash
# Build and boot Linux 7.4 without and with patch 0099
# (IORING_OP_COPY_FILE_RANGE), plus a KASAN + lockdep debug guest, and run
# GCC + Clang W=1 warning checks on the touched io_uring objects.
#
#   ci/io-uring-copy-file-range/run.sh TREE WORKDIR SRCDEST [MODE]...
#
# MODE is one or more of: base, patched, debug, w1 (default: base patched debug w1).
#
# Environment variables:
#   ACCEL      kvm (default) or tcg
#   CPU        host (kvm) or max (tcg)
#   TIMEOUT    per-guest timeout in seconds (default 600)
#   BENCH_MIB  btrfs benchmark file size in MiB (default 64)
#   ROUNDS     benchmark rounds per arm (default 5)
#   REPLAY_DIR optional pre-replayed linux-7.4 source tree (skips re-extract)
set -euo pipefail
export LC_ALL=C

usage='usage: ci/io-uring-copy-file-range/run.sh TREE WORKDIR SRCDEST [base|patched|debug|w1]...'
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}"
work=$(cd -- "$2" && pwd)
mkdir -p -- "${3:?$usage}"
srcdest=$(cd -- "$3" && pwd)
shift 3
[[ $# -gt 0 ]] || set -- base patched debug w1

here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
patch_file=$tree/0099-io-uring-copy-file-range.patch
fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|Call Trace:|possible .*deadlock|suspicious RCU'

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

for tool in busybox qemu-system-x86_64 cpio mkfs.btrfs mke2fs gcc; do
	command -v "$tool" >/dev/null || die "$tool is missing"
done

case ${ACCEL:-kvm} in
kvm)
	[[ -e /dev/kvm ]] || die "this run needs /dev/kvm"
	qemu_cpu=( -accel kvm -cpu "${CPU:-host}" )
	;;
tcg)
	qemu_cpu=( -accel tcg -cpu "${CPU:-max}" )
	;;
*)
	die "ACCEL must be kvm or tcg"
	;;
esac

export KBUILD_BUILD_USER=linux-rg KBUILD_BUILD_HOST=guest

prepare_trees() {
	if [[ -n ${REPLAY_DIR:-} && -d ${REPLAY_DIR} ]]; then
		src_patched=$REPLAY_DIR
	else
		bash "$tree/scripts/linux-rg-ci-replay" "$srcdest" "$work/replay"
		src_patched=$(printf '%s\n' "$work/replay"/linux-*)
	fi
	[[ -d $src_patched ]] || die "no patched kernel tree"

	src_base=$work/src-base
	if [[ ! -d $src_base ]]; then
		cp -a --reflink=auto "$src_patched" "$src_base"
		if [[ -f $patch_file ]]; then
			patch -d "$src_base" -R -Np1 -F0 -s --batch <"$patch_file" ||
				die "failed to reverse-apply $patch_file for base tree"
		fi
	fi
}

build_kernel() {
	local source=$1 out=$2 fragment=${3:-} dropped
	mkdir -p -- "$out"
	kmake() { make -C "$source" O="$out" ARCH=x86 -s -j"$(nproc)" "$@"; }
	if [[ ! -f $out/.config ]]; then
		kmake defconfig kvm_guest.config
		cat -- "$here/guest.config" ${fragment:+"$fragment"} >>"$out/.config"
		kmake olddefconfig
		dropped=$(cat -- "$here/guest.config" ${fragment:+"$fragment"} |
			grep '^CONFIG_' | grep -vxFf "$out/.config" || true)
		[[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
	fi
	kmake bzImage
}

run_w1_checks() {
	local out_gcc=$work/build-patched
	local out_clang=$work/build-w1-clang
	local objs=(io_uring/splice.o io_uring/opdef.o)

	[[ -f $out_gcc/.config ]] || build_kernel "$src_patched" "$out_gcc"
	make -C "$src_patched" O="$out_gcc" ARCH=x86 -s -j"$(nproc)" prepare
	rm -f -- "$out_gcc/io_uring/splice.o" "$out_gcc/io_uring/opdef.o"
	make -C "$src_patched" O="$out_gcc" ARCH=x86 W=1 -j"$(nproc)" \
		"${objs[@]}" 2>&1 | tee "$work/w1-gcc.log"
	grep -q 'CC .*io_uring/splice.o' "$work/w1-gcc.log" ||
		die "GCC W=1 did not compile io_uring/splice.o"
	grep -q 'CC .*io_uring/opdef.o' "$work/w1-gcc.log" ||
		die "GCC W=1 did not compile io_uring/opdef.o"
	! grep -i 'warning:' "$work/w1-gcc.log" ||
		die "GCC W=1 emitted warnings, see $work/w1-gcc.log"
	echo "ok: GCC make W=1 compiled io_uring/splice.o and io_uring/opdef.o with 0 warnings"

	if command -v clang >/dev/null && command -v ld.lld >/dev/null; then
		mkdir -p -- "$out_clang"
		if [[ ! -f $out_clang/.config ]]; then
			make -C "$src_patched" O="$out_clang" ARCH=x86 LLVM=1 -s -j"$(nproc)" \
				defconfig kvm_guest.config
			cat -- "$here/guest.config" >>"$out_clang/.config"
			make -C "$src_patched" O="$out_clang" ARCH=x86 LLVM=1 -s -j"$(nproc)" \
				olddefconfig
		fi
		make -C "$src_patched" O="$out_clang" ARCH=x86 LLVM=1 -s -j"$(nproc)" prepare
		rm -f -- "$out_clang/io_uring/splice.o" "$out_clang/io_uring/opdef.o"
		make -C "$src_patched" O="$out_clang" ARCH=x86 LLVM=1 W=1 -j"$(nproc)" \
			"${objs[@]}" 2>&1 | tee "$work/w1-clang.log"
		grep -q 'CC .*io_uring/splice.o' "$work/w1-clang.log" ||
			die "Clang W=1 did not compile io_uring/splice.o"
		grep -q 'CC .*io_uring/opdef.o' "$work/w1-clang.log" ||
			die "Clang W=1 did not compile io_uring/opdef.o"
		! grep -i 'warning:' "$work/w1-clang.log" ||
			die "Clang W=1 emitted warnings, see $work/w1-clang.log"
		echo "ok: Clang LLVM=1 make W=1 compiled io_uring/splice.o and io_uring/opdef.o with 0 warnings"
	else
		die "clang or ld.lld missing for Clang W=1 check"
	fi
}

build_initramfs() {
	local stage=$work/stage
	rm -rf -- "$stage"
	mkdir -p -- "$stage"/{bin,dev,mnt/btrfs,mnt/ext4,proc,sys,tmp}
	install -- "$(command -v busybox)" "$stage/bin/busybox"
	for applet in sh mount umount cat mkdir poweroff; do
		ln -s busybox "$stage/bin/$applet"
	done
	gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/probe" "$here/probe.c"
	install -m755 -- "$here/init" "$stage/init"
	(cd -- "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

make_disks() {
	local btrfs_img=$1 ext4_img=$2
	rm -f -- "$btrfs_img" "$ext4_img"
	truncate -s 512M "$btrfs_img"
	mkfs.btrfs -q -f "$btrfs_img" >/dev/null
	truncate -s 64M "$ext4_img"
	mke2fs -q -t ext4 -F "$ext4_img" >/dev/null
}

boot_guest() {
	local mode=$1 image=$2 bench_mib=$3 rounds=$4
	local log=$work/$mode.log raw=$work/$mode.raw
	local btrfs_img=$work/btrfs-$mode.img ext4_img=$work/ext4-$mode.img
	local status=0

	make_disks "$btrfs_img" "$ext4_img"
	: >"$raw"
	timeout --kill-after=10 "${TIMEOUT:-600}" qemu-system-x86_64 \
		"${qemu_cpu[@]}" -smp 2 -m 2G \
		-display none -monitor none -no-reboot -nic none \
		-serial "file:$raw" \
		-drive "file=$btrfs_img,if=virtio,format=raw" \
		-drive "file=$ext4_img,if=virtio,format=raw" \
		-kernel "$image" -initrd "$work/initramfs.gz" \
		-append "console=ttyS0,115200 panic=1 oops=panic loglevel=5 cfr.mode=$mode cfr.bench_mib=$bench_mib cfr.rounds=$rounds" || status=$?
	rm -f -- "$btrfs_img" "$ext4_img"
	tr -d '\r' <"$raw" >"$log"
	rm -f -- "$raw"

	echo "== $mode =="
	sed -n '/^=== the guest ===/,$p' "$log"
	if grep -qE "$fault" "$log"; then
		grep -nE -m 1 -A 60 "$fault" "$log" >&2
		die "the kernel reported a fault in $mode, see $log"
	fi
	if grep -q '^FAIL:' "$log"; then
		die "a check failed in $mode, see $log"
	fi
	grep -qx 'io-uring-copy-file-range probe: 0 checks failed' "$log" ||
		die "the probe did not pass in $mode (QEMU status $status), see $log"
	grep -qx 'io-uring-copy-file-range guest_status=0' "$log" ||
		die "guest_status was non-zero in $mode (QEMU status $status), see $log"
}

prepare_trees
build_initramfs

for mode in "$@"; do
	case $mode in
	base)
		build_kernel "$src_base" "$work/build-base"
		boot_guest base "$work/build-base/arch/x86/boot/bzImage" \
			"${BENCH_MIB:-64}" "${ROUNDS:-5}"
		;;
	patched)
		build_kernel "$src_patched" "$work/build-patched"
		boot_guest patched "$work/build-patched/arch/x86/boot/bzImage" \
			"${BENCH_MIB:-64}" "${ROUNDS:-5}"
		;;
	debug)
		build_kernel "$src_patched" "$work/build-debug" "$here/debug.config"
		boot_guest debug "$work/build-debug/arch/x86/boot/bzImage" \
			"${DEBUG_BENCH_MIB:-16}" "${DEBUG_ROUNDS:-2}"
		;;
	w1)
		run_w1_checks
		;;
	*)
		die "$usage"
		;;
	esac
done
