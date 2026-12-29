#!/usr/bin/env bash
# Compile drivers/block/zram/zram_drv.o with W=1.
#
#   ci/zram-writeback/w1.sh TREE WORKDIR
#   ci/zram-writeback/w1.sh --selftest
#
# GCC, then LLVM=1. The configuration is defconfig, kvm_guest.config when
# that target exists, and guest.config, so generic KASAN and lockdep are
# on. make is piped to tee under pipefail. A warning or an error in the
# log fails the run, including when the compiler prints it as error:
# because the configuration turns warnings into errors.
set -euo pipefail

usage='usage: ci/zram-writeback/w1.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

log_is_clean() {
	local log=$1
	! grep -q -i -E 'warning:|error:' "$log"
}

w1_selftest() {
	local tmp with without clean warn err
	tmp=$(mktemp -d)
	clean=$tmp/clean.log
	warn=$tmp/warn.log
	err=$tmp/err.log
	printf 'CC drivers/block/zram/zram_drv.o\n' >"$clean"
	printf 'zram_drv.c:1:1: warning: unused variable\n' >"$warn"
	printf 'zram_drv.c:1:1: error: unused variable\n' >"$err"
	log_is_clean "$clean" || die 'a clean log was rejected'
	if log_is_clean "$warn"; then
		die 'a warning was accepted'
	fi
	if log_is_clean "$err"; then
		die 'an error was accepted'
	fi
	with=$(
		set +e
		set -o pipefail
		{ echo 'error: boom'; exit 1; } | tee "$tmp/with" >/dev/null
		printf '%s' "$?"
	)
	without=$(
		set +e
		set +o pipefail
		{ echo 'error: boom'; exit 1; } | tee "$tmp/without" >/dev/null
		printf '%s' "$?"
	)
	[[ $with != 0 ]] || die "pipefail hid a failed compile (status $with)"
	[[ $without == 0 ]] || die "the comparison pipeline was already failing"
	rm -rf -- "$tmp"
	echo 'zram-writeback W=1 selftest: passed'
}

if [[ ${1:-} == --selftest ]]; then
	w1_selftest
	exit 0
fi

tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}"
work=$(cd -- "$2" && pwd)

one() {
	local cc=$1 odir llvm=() log dropped config status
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
	grep -qx 'CONFIG_ZRAM=y' "$config" || die "$cc left CONFIG_ZRAM unset"
	grep -qx 'CONFIG_ZRAM_WRITEBACK=y' "$config" || die "$cc left writeback unset"
	grep -qx 'CONFIG_KASAN_GENERIC=y' "$config" || die "$cc left generic KASAN unset"
	grep -qx 'CONFIG_PROVE_LOCKING=y' "$config" || die "$cc left lockdep unset"
	: >"$log"
	rm -f "$odir/drivers/block/zram/zram_drv.o"
	status=0
	make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" W=1 -j"$(nproc)" \
		drivers/block/zram/zram_drv.o 2>&1 | tee "$log" || status=$?
	if [[ $status != 0 ]]; then
		die "$cc did not compile (status $status), see $log"
	fi
	if ! log_is_clean "$log"; then
		grep -n -i -E 'warning:|error:' "$log" >&2 || true
		die "$cc has a compiler diagnostic, see $log"
	fi
	[[ -f $odir/drivers/block/zram/zram_drv.o ]] || die "$cc did not produce zram_drv.o"
	grep -q 'fsanitize=kernel-address' "$odir/drivers/block/zram/.zram_drv.o.cmd" ||
		die "$cc did not compile with KASAN"
	echo "ok: $cc has no warning"
}

for cc in gcc llvm; do
	one "$cc"
done
echo 'zram-writeback W=1: passed'
