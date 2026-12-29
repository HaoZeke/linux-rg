#!/usr/bin/env bash
# Compile fs/btrfs/volumes.c with W=1, generic KASAN and lockdep.
#
#   ci/btrfs-shrink-enospc/w1.sh TREE WORKDIR
#
# GCC, then LLVM=1. The configuration is defconfig, kvm_guest.config and
# guest.config. A warning or an error in the compiler log fails the run.
# make is piped to tee under pipefail, so a compiler failure is not hidden
# by the log capture. KCFLAGS=-Werror turns a warning into that failure.
set -euo pipefail

usage='usage: ci/btrfs-shrink-enospc/w1.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}"
work=$(cd -- "$2" && pwd)

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

one() {
	local cc=$1 odir llvm=() log dropped config status=0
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
		make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" -j"$(nproc)" defconfig kvm_guest.config
		cat -- "$here/guest.config" >>"$config"
		make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" olddefconfig
	fi
	dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$config" || true)
	[[ -z $dropped ]] || die "$cc dropped options: $dropped"
	grep -qx 'CONFIG_BTRFS_FS=y' "$config" || die "$cc left CONFIG_BTRFS_FS unset"
	grep -qx 'CONFIG_KASAN_GENERIC=y' "$config" || die "$cc left generic KASAN unset"
	grep -qx 'CONFIG_PROVE_LOCKING=y' "$config" || die "$cc left lockdep unset"
	rm -f "$odir/fs/btrfs/volumes.o" "$odir/fs/btrfs/.volumes.o.cmd"
	: >"$log"
	# pipefail is on for the whole script, so tee cannot hide make's status.
	make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" W=1 KCFLAGS=-Werror \
		-j"$(nproc)" fs/btrfs/volumes.o 2>&1 | tee "$log" || status=$?
	if [[ $status -ne 0 ]]; then
		die "$cc did not compile fs/btrfs/volumes.o (exit $status), see $log"
	fi
	grep -q 'fsanitize=kernel-address' "$odir/fs/btrfs/.volumes.o.cmd" ||
		die "$cc did not compile with KASAN, see $odir/fs/btrfs/.volumes.o.cmd"
	if grep -n -i -E 'warning:|error:' "$log"; then
		die "$cc has a compiler diagnostic, see $log"
	fi
	[[ -f $odir/fs/btrfs/volumes.o ]] || die "$cc did not produce volumes.o"
	echo "ok: $cc has no warning"
}

for cc in gcc llvm; do
	one "$cc"
done
echo 'btrfs-shrink-enospc W=1: passed'
