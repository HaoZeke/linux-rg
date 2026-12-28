#!/usr/bin/env bash
# Compile net/sched/sch_api.c with W=1.
#
#   ci/qdisc-stab/w1.sh TREE WORKDIR
#
# GCC, then LLVM=1. A warning in the compiler log fails the run.
set -euo pipefail

usage='usage: ci/qdisc-stab/w1.sh TREE WORKDIR'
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
	"$tree/scripts/config" --file "$odir/.config" -e NET_SCHED
	make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" olddefconfig
	grep -q '^CONFIG_NET_SCHED=y$' "$odir/.config" || die "$cc left CONFIG_NET_SCHED unset"
	: >"$log"
	rm -f "$odir/net/sched/sch_api.o"
	make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" W=1 -j"$(nproc)" \
		net/sched/sch_api.o >"$log" 2>&1 || {
		cat "$log"
		die "$cc did not compile"
	}
	if grep -i -n 'warning:' "$log"; then
		die "$cc has a warning, see $log"
	fi
	[[ -f $odir/net/sched/sch_api.o ]] || die "$cc did not produce sch_api.o"
	echo "ok: $cc has no warning"
}

for cc in gcc llvm; do
	one "$cc"
done
echo 'qdisc-stab W=1: passed'
