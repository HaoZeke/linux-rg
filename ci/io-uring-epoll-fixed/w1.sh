#!/usr/bin/env bash
# Compile io_uring/epoll.c and io_uring/opdef.c with W=1.
#
#   ci/io-uring-epoll-fixed/w1.sh TREE WORKDIR
#
# GCC, then LLVM=1. The configuration is defconfig plus guest.config, so
# generic KASAN and lockdep are on. A warning in the compiler log fails
# the run.
set -euo pipefail

usage='usage: ci/io-uring-epoll-fixed/w1.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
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
		cat -- "$here/guest.config" >>"$odir/.config"
		make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" olddefconfig
	fi
	grep -q '^CONFIG_KASAN_GENERIC=y$' "$odir/.config" || die "$cc left generic KASAN unset"
	grep -q '^CONFIG_PROVE_LOCKING=y$' "$odir/.config" || die "$cc left lockdep unset"
	grep -q '^CONFIG_IO_URING=y$' "$odir/.config" || die "$cc left io_uring unset"
	: >"$log"
	rm -f "$odir/io_uring/epoll.o" "$odir/io_uring/opdef.o"
	make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" W=1 -j"$(nproc)" \
		io_uring/epoll.o io_uring/opdef.o >"$log" 2>&1 || {
		cat "$log"
		die "$cc did not compile"
	}
	if grep -i -n 'warning:' "$log"; then
		die "$cc has a warning, see $log"
	fi
	[[ -f $odir/io_uring/epoll.o && -f $odir/io_uring/opdef.o ]] ||
		die "$cc did not produce both objects"
	echo "ok: $cc has no warning"
}

for cc in gcc llvm; do
	one "$cc"
done
echo 'epoll-fixed W=1: passed'
