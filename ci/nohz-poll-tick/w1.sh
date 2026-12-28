#!/usr/bin/env bash
# Compile the tick and idle objects with W=1.
# idle.c is included from kernel/sched/build_policy.c.
#
#   ci/nohz-poll-tick/w1.sh TREE WORKDIR
#
# GCC, then LLVM=1. The configuration is defconfig plus guest.config, so
# generic KASAN, lockdep, CONFIG_NO_HZ_FULL and CONFIG_NO_HZ are on.
# The patch edits four files: include/linux/tick.h, tick-sched.c,
# context_tracking.c, and idle.c. A warning in tick-sched.c,
# context_tracking.c, or idle.c fails the run. A warning in tick.h
# does not.
set -euo pipefail

usage='usage: ci/nohz-poll-tick/w1.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}"
work=$(cd -- "$2" && pwd)

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

one() {
	local cc=$1 odir llvm=() log dropped ours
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
	dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$odir/.config" || true)
	[[ -z $dropped ]] || die "$cc dropped options: $dropped"
	grep -qx 'CONFIG_NO_HZ_FULL=y' "$odir/.config" || die "$cc left CONFIG_NO_HZ_FULL unset"
	grep -qx 'CONFIG_NO_HZ=y' "$odir/.config" || die "$cc left CONFIG_NO_HZ unset"
	grep -qx 'CONFIG_KASAN_GENERIC=y' "$odir/.config" || die "$cc left generic KASAN unset"
	grep -qx 'CONFIG_PROVE_LOCKING=y' "$odir/.config" || die "$cc left lockdep unset"
	: >"$log"
	rm -f "$odir/kernel/time/tick-sched.o" \
		"$odir/kernel/context_tracking.o" \
		"$odir/kernel/sched/build_policy.o"
	make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" W=1 -j"$(nproc)" \
		kernel/time/tick-sched.o \
		kernel/context_tracking.o \
		kernel/sched/build_policy.o >"$log" 2>&1 || {
		cat "$log"
		die "$cc did not compile"
	}
	# build_policy.o also compiles other scheduler files. The patch edits
	# four files. A warning in tick-sched.c, context_tracking.c, or
	# idle.c fails the run. A warning in include/linux/tick.h does not.
	ours=$(grep -n -E 'warning:' "$log" | grep -E 'tick-sched\.c|context_tracking\.c|idle\.c' || true)
	if [[ -n $ours ]]; then
		printf '%s\n' "$ours"
		die "$cc has a warning, see $log"
	fi
	[[ -f $odir/kernel/time/tick-sched.o ]] || die "$cc did not produce tick-sched.o"
	[[ -f $odir/kernel/context_tracking.o ]] || die "$cc did not produce context_tracking.o"
	[[ -f $odir/kernel/sched/build_policy.o ]] || die "$cc did not produce build_policy.o"
	echo "ok: $cc has no warning in the patched files"
}

for cc in gcc llvm; do
	one "$cc"
done
echo 'nohz-poll-tick W=1: passed'
