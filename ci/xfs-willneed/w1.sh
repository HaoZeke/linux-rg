#!/usr/bin/env bash
# Compile fs/xfs/xfs_file.c with W=1, generic KASAN and lockdep.
#
#   ci/xfs-willneed/w1.sh TREE WORKDIR
#
# GCC, then LLVM=1. The configuration is defconfig plus guest.config.
# A warning in the compiler log fails the run.
set -euo pipefail

usage='usage: ci/xfs-willneed/w1.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}"
work=$(cd -- "$2" && pwd)

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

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
		make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" -j"$(nproc)" defconfig
		cat -- "$here/guest.config" >>"$config"
		make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" olddefconfig
	fi
	dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$config" || true)
	[[ -z $dropped ]] || die "$cc dropped options: $dropped"
	grep -qx 'CONFIG_XFS_FS=y' "$config" || die "$cc left CONFIG_XFS_FS unset"
	grep -qx 'CONFIG_KASAN_GENERIC=y' "$config" || die "$cc left generic KASAN unset"
	grep -qx 'CONFIG_PROVE_LOCKING=y' "$config" || die "$cc left lockdep unset"
	: >"$log"
	rm -f "$odir/fs/xfs/xfs_file.o"
	make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" W=1 -j"$(nproc)" \
		fs/xfs/xfs_file.o >"$log" 2>&1 || {
		cat "$log"
		die "$cc did not compile"
	}
	grep -q 'fsanitize=kernel-address' "$odir/fs/xfs/.xfs_file.o.cmd" ||
		die "$cc did not compile with KASAN, see $odir/fs/xfs/.xfs_file.o.cmd"
	if grep -i -n 'warning:' "$log"; then
		die "$cc has a warning, see $log"
	fi
	[[ -f $odir/fs/xfs/xfs_file.o ]] || die "$cc did not produce xfs_file.o"
	echo "ok: $cc has no warning"
}

for cc in gcc llvm; do
	one "$cc"
done
echo 'xfs-willneed W=1: passed'
