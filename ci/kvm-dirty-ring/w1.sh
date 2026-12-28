#!/usr/bin/env bash
# Compile virt/kvm/dirty_ring.c with W=1.
#
#   ci/kvm-dirty-ring/w1.sh TREE WORKDIR
#
# GCC, then LLVM=1. A warning in the compiler log fails the run.
set -euo pipefail

usage='usage: ci/kvm-dirty-ring/w1.sh TREE WORKDIR'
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
	"$tree/scripts/config" --file "$odir/.config" -e KVM -e KVM_INTEL -e KVM_AMD
	make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" olddefconfig
	grep -qE '^CONFIG_KVM=[ym]$' "$odir/.config" || die "$cc left CONFIG_KVM unset"
	: >"$log"
	rm -f "$odir/virt/kvm/dirty_ring.o"
	make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" W=1 -j"$(nproc)" \
		virt/kvm/dirty_ring.o >"$log" 2>&1 || {
		cat "$log"
		die "$cc did not compile"
	}
	if grep -i -n 'warning:' "$log"; then
		die "$cc has a warning, see $log"
	fi
	[[ -f $odir/virt/kvm/dirty_ring.o ]] || die "$cc did not produce dirty_ring.o"
	echo "ok: $cc has no warning"
}

for cc in gcc llvm; do
	one "$cc"
done
echo 'kvm-dirty-ring W=1: passed'
