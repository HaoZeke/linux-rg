#!/usr/bin/env bash
# Compile block/elevator.c with W=1, generic KASAN, and lockdep.
#
#   ci/elevator-default/w1.sh TREE WORKDIR
#
# GCC, then LLVM=1. CONFIG_MQ_IOSCHED_DEADLINE is on. A warning in the
# compiler log fails the run.
set -euo pipefail

usage='usage: ci/elevator-default/w1.sh TREE WORKDIR'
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
	"$tree/scripts/config" --file "$odir/.config" \
		-e DEBUG_KERNEL \
		-e KASAN \
		-e KASAN_GENERIC \
		-e PROVE_LOCKING \
		-e MQ_IOSCHED_DEADLINE \
		-d DEBUG_INFO \
		-e DEBUG_INFO_NONE
	make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" olddefconfig
	grep -qx 'CONFIG_KASAN=y' "$odir/.config" || die "$cc left CONFIG_KASAN unset"
	grep -qx 'CONFIG_KASAN_GENERIC=y' "$odir/.config" || die "$cc left generic KASAN unset"
	grep -qx 'CONFIG_PROVE_LOCKING=y' "$odir/.config" || die "$cc left lockdep unset"
	grep -qx 'CONFIG_MQ_IOSCHED_DEADLINE=y' "$odir/.config" || die "$cc left mq-deadline unset"
	: >"$log"
	rm -f "$odir/block/elevator.o"
	make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" W=1 -j"$(nproc)" \
		block/elevator.o >"$log" 2>&1 || {
		cat "$log"
		die "$cc did not compile"
	}
	if grep -i -n 'warning:' "$log"; then
		die "$cc has a warning, see $log"
	fi
	[[ -f $odir/block/elevator.o ]] || die "$cc did not produce elevator.o"
	echo "ok: $cc has no warning"
}

for cc in gcc llvm; do
	one "$cc"
done
echo 'elevator-default W=1: passed'
