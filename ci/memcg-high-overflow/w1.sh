#!/usr/bin/env bash
# Compile mm/memcontrol.o with W=1.
#
#   ci/memcg-high-overflow/w1.sh TREE WORKDIR
#
# GCC, then LLVM=1. The configuration is defconfig plus guest.config, so
# generic KASAN, lockdep, CONFIG_MEMCG and HZ 1000 are on. A warning in
# mm/memcontrol.c fails the run.
set -euo pipefail

usage='usage: ci/memcg-high-overflow/w1.sh TREE WORKDIR'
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
	grep -qx 'CONFIG_MEMCG=y' "$odir/.config" || die "$cc left CONFIG_MEMCG unset"
	grep -qx 'CONFIG_HZ_1000=y' "$odir/.config" || die "$cc left CONFIG_HZ_1000 unset"
	grep -qx 'CONFIG_KASAN_GENERIC=y' "$odir/.config" || die "$cc left generic KASAN unset"
	grep -qx 'CONFIG_PROVE_LOCKING=y' "$odir/.config" || die "$cc left lockdep unset"
	: >"$log"
	rm -f "$odir/mm/memcontrol.o"
	set -o pipefail
	make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" W=1 -j"$(nproc)" \
		mm/memcontrol.o 2>&1 | tee "$log"
	ours=$(grep -n -E 'warning:|error:' "$log" | grep -E 'memcontrol\.c' || true)
	if [[ -n $ours ]]; then
		printf '%s\n' "$ours"
		die "$cc has a warning, see $log"
	fi
	[[ -f $odir/mm/memcontrol.o ]] || die "$cc did not produce memcontrol.o"
	echo "ok: $cc has no warning in mm/memcontrol.c"
}

for cc in gcc llvm; do
	one "$cc"
done
echo 'memcg-high-overflow W=1: passed'
