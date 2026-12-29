#!/usr/bin/env bash
# Compile virt/kvm/coalesced_mmio.o with W=1.
#
#   ci/kvm-coalesced-mmio/w1.sh TREE WORKDIR
#
# GCC, then LLVM=1. The configuration is defconfig, kvm_guest.config when
# that target exists, and guest.config, so KVM, generic KASAN and lockdep
# are on. make is piped to tee under pipefail. KCFLAGS=-Werror turns a
# warning into an error. A warning: or error: line also fails the run.
#
# W1_STUB_CMD runs that command instead of make. The selftest uses it.
set -euo pipefail

usage='usage: ci/kvm-coalesced-mmio/w1.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

compile_log() {
	local log=$1
	local -a pipe_status
	shift
	set +e
	set -o pipefail
	"$@" 2>&1 | tee "$log"
	pipe_status=("${PIPESTATUS[@]}")
	set -e
	[[ ${pipe_status[1]:-1} -eq 0 ]] || die "could not record the compiler log $log"
	[[ ${pipe_status[0]:-1} -eq 0 ]] ||
		die "W=1 compile exited ${pipe_status[0]}, see $log"
	if grep -n -i -E 'warning:|error:' "$log"; then
		die "W=1 reported a diagnostic, see $log"
	fi
}

if [[ -n ${W1_STUB_CMD:-} ]]; then
	mkdir -p -- "${2:?$usage}"
	work=$(cd -- "$2" && pwd)
	compile_log "$work/stub.log" bash -c "$W1_STUB_CMD"
	echo 'kvm-coalesced-mmio W=1: passed'
	exit 0
fi

tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}"
work=$(cd -- "$2" && pwd)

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
		if [[ -f $tree/kernel/configs/kvm_guest.config || -f $tree/arch/x86/configs/kvm_guest.config ]]; then
			make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" -j"$(nproc)" defconfig kvm_guest.config
		else
			make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" -j"$(nproc)" defconfig
		fi
		cat -- "$here/guest.config" >>"$config"
		make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" olddefconfig
	fi
	dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$config" || true)
	[[ -z $dropped ]] || die "$cc dropped options: $dropped"
	grep -qx 'CONFIG_KVM=y' "$config" || die "$cc left CONFIG_KVM unset"
	grep -qx 'CONFIG_KASAN_GENERIC=y' "$config" || die "$cc left generic KASAN unset"
	grep -qx 'CONFIG_PROVE_LOCKING=y' "$config" || die "$cc left lockdep unset"
	rm -f "$odir/virt/kvm/coalesced_mmio.o" "$odir/virt/kvm/.coalesced_mmio.o.cmd"
	# arch/x86/kvm pulls this file in through virt/kvm/Makefile.kvm. Building
	# that path is what marks the object as kernel code, so KASAN flags apply.
	compile_log "$log" make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" W=1 KCFLAGS=-Werror \
		-j"$(nproc)" arch/x86/kvm/../../../virt/kvm/coalesced_mmio.o
	grep -q 'coalesced_mmio.o' "$log" || die "$cc did not compile coalesced_mmio.o, see $log"
	grep -q 'fsanitize=kernel-address' "$odir/virt/kvm/.coalesced_mmio.o.cmd" ||
		die "$cc did not compile with KASAN"
	[[ -f $odir/virt/kvm/coalesced_mmio.o ]] || die "$cc did not produce coalesced_mmio.o"
	echo "ok: $cc has no warning"
}

for cc in gcc llvm; do
	one "$cc"
done
echo 'kvm-coalesced-mmio W=1: passed'
