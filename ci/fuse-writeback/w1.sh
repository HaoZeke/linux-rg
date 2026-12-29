#!/usr/bin/env bash
# Compile fs/fuse/file.c with W=1.
#
#   ci/fuse-writeback/w1.sh TREE WORKDIR
#
# GCC, then LLVM=1. A warning or an error in the compiler log fails
# the run. The guest job compiles the same file again, with generic
# KASAN and lockdep, and that log is the one the measurement uses.
set -euo pipefail

usage='usage: ci/fuse-writeback/w1.sh TREE WORKDIR'
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}"
work=$(cd -- "$2" && pwd)

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

one() {
	local cc=$1 odir llvm=() log
	odir=$work/$cc
	log=$work/$cc.log
	case $cc in
	gcc) ;;
	llvm) llvm=(LLVM=1) ;;
	*) die "unknown compiler $cc" ;;
	esac
	mkdir -p "$odir"
	if [[ ! -f $odir/.config ]]; then
		make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" -j"$(nproc)" defconfig
	fi
	"$tree/scripts/config" --file "$odir/.config" -e FUSE_FS
	make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" olddefconfig
	grep -q '^CONFIG_FUSE_FS=y$' "$odir/.config" || die "$cc left CONFIG_FUSE_FS unset"
	rm -f "$odir/fs/fuse/file.o"
	make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" W=1 KCFLAGS=-Werror \
		-j"$(nproc)" fs/fuse/file.o >"$log" 2>&1 || {
		cat "$log"
		die "$cc did not compile"
	}
	if grep -n -i -E 'warning:|error:' "$log"; then
		die "$cc has a compiler diagnostic, see $log"
	fi
	[[ -f $odir/fs/fuse/file.o ]] || die "$cc did not produce file.o"
	echo "ok: $cc has no warning"
}

for cc in gcc llvm; do
	one "$cc"
done
echo 'fuse-writeback W=1: passed'
