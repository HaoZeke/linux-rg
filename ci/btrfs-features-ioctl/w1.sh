#!/usr/bin/env bash
# Compile fs/btrfs/super.c with W=1.
#
#   ci/btrfs-features-ioctl/w1.sh TREE WORKDIR
#
# GCC, then LLVM=1. The configuration is defconfig, kvm_guest.config when
# that target exists, and guest.config, so btrfs, generic KASAN and lockdep
# are on. make is piped to tee under pipefail. A warning: or error: line
# fails the run, and so does a non-zero compiler status.
#
# W1_STUB_CMD runs that command instead of make. The selftest uses it.
set -euo pipefail

usage='usage: ci/btrfs-features-ioctl/w1.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

compile_log() {
	local log=$1
	local -a pipe_status
	shift
	set +e
	set -o pipefail
	"$@" 2>&1 | tee "$log"
	pipe_status=("${PIPESTATUS[@]}")
	set -e
	[[ ${pipe_status[1]:-1} -eq 0 ]] || die "could not record the compiler log $log"
	[[ ${pipe_status[0]:-1} -eq 0 ]] ||
		die "W=1 compile exited ${pipe_status[0]}, see $log"
	if grep -n -i -E 'warning:|error:' "$log"; then
		die "W=1 reported a diagnostic, see $log"
	fi
}

if [[ -n ${W1_STUB_CMD:-} ]]; then
	mkdir -p -- "${2:?$usage}"
	work=$(cd -- "$2" && pwd)
	compile_log "$work/stub.log" bash -c "$W1_STUB_CMD"
	echo 'btrfs-features-ioctl W=1: passed'
	exit 0
fi

tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}"
work=$(cd -- "$2" && pwd)

one() {
	local cc=$1 odir llvm=() log dropped config
	odir=$work/$cc
	log=$work/$cc.log
	config=$odir/.config
	case $cc in
	gcc) ;;
	llvm) llvm=(LLVM=1) ;;
	*) die "unknown compiler $cc" ;;
	esac
	mkdir -p "$odir"
	if [[ ! -f $config ]]; then
		if [[ -f $tree/kernel/configs/kvm_guest.config || -f $tree/arch/x86/configs/kvm_guest.config ]]; then
			make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" -j"$(nproc)" defconfig kvm_guest.config
		else
			make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" -j"$(nproc)" defconfig
		fi
		cat -- "$here/guest.config" >>"$config"
		make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" olddefconfig
	fi
	dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$config" || true)
	[[ -z $dropped ]] || die "$cc dropped options: $dropped"
	grep -qx 'CONFIG_BTRFS_FS=y' "$config" || die "$cc left CONFIG_BTRFS_FS unset"
	grep -qx 'CONFIG_KASAN_GENERIC=y' "$config" || die "$cc left generic KASAN unset"
	grep -qx 'CONFIG_KASAN_STACK=y' "$config" || die "$cc left KASAN stack instrumentation unset"
	grep -qx 'CONFIG_PROVE_LOCKING=y' "$config" || die "$cc left lockdep unset"
	if grep -qx 'CONFIG_BTRFS_EXPERIMENTAL=y' "$config"; then
		die "$cc turned on experimental btrfs"
	fi
	rm -f "$odir/fs/btrfs/super.o" "$odir/fs/btrfs/.super.o.cmd"
	compile_log "$log" make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" W=1 \
		-j"$(nproc)" fs/btrfs/super.o
	grep -q 'fs/btrfs/super.o' "$log" || die "$cc did not compile super.o, see $log"
	grep -q 'fsanitize=kernel-address' "$odir/fs/btrfs/.super.o.cmd" ||
		die "$cc did not compile super.o with KASAN"
	[[ -f $odir/fs/btrfs/super.o ]] || die "$cc did not produce super.o"
	echo "ok: $cc has no warning"
}

for cc in gcc llvm; do
	one "$cc"
done
echo 'btrfs-features-ioctl W=1: passed'
