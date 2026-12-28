#!/usr/bin/env bash
# Compile kernel/sched/build_policy.o with W=1.
# deadline.c is included from that unit, so it is not a target of its own.
#
#   ci/sched-deadline/w1.sh TREE WORKDIR
#
# GCC, then LLVM=1. A warning in the compiler log fails the run.
set -euo pipefail

usage='usage: ci/sched-deadline/w1.sh TREE WORKDIR'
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
	: >"$log"
	rm -f "$odir/kernel/sched/build_policy.o"
	make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" W=1 -j"$(nproc)" \
		kernel/sched/build_policy.o >"$log" 2>&1 || {
		cat "$log"
		die "$cc did not compile"
	}
	if grep -i -n 'warning:' "$log"; then
		die "$cc has a warning, see $log"
	fi
	[[ -f $odir/kernel/sched/build_policy.o ]] || die "$cc did not produce build_policy.o"
	echo "ok: $cc has no warning"
}

for cc in gcc llvm; do
	one "$cc"
done
echo 'sched-deadline W=1: passed'
