#!/usr/bin/env bash
# Compile net/sched/sch_qfq.c with W=1, generic KASAN and lockdep.
#
#   ci/qfq-slot-rotation/w1.sh TREE WORKDIR
#
# GCC, then LLVM=1. The configuration is defconfig plus guest.config, so
# QFQ is built in and the changed lines are compiled. A warning or an
# error in the compiler log fails the run.
set -euo pipefail

usage='usage: ci/qfq-slot-rotation/w1.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}"
work=$(cd -- "$2" && pwd)

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

if [[ -n ${W1_STUB_CMD:-} ]]; then
	log=$work/stub.log
	set +e
	bash -c "$W1_STUB_CMD" | tee "$log"
	status=${PIPESTATUS[0]}
	set -e
	[[ $status -eq 0 ]] || die "W=1 compile exited $status, see $log"
	if grep -E -n 'warning:|error:' "$log"; then
		die "W=1 reported a diagnostic, see $log"
	fi
	echo 'qfq-slot-rotation W=1: passed'
	exit 0
fi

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
		make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" -j"${JOBS:-$(nproc)}" defconfig
		cat -- "$here/guest.config" >>"$config"
		make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" -j"${JOBS:-$(nproc)}" olddefconfig
	fi
	dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$config" || true)
	[[ -z $dropped ]] || die "$cc dropped options: $dropped"
	grep -qx 'CONFIG_KASAN=y' "$config" || die "$cc left CONFIG_KASAN unset"
	grep -qx 'CONFIG_KASAN_GENERIC=y' "$config" || die "$cc left generic KASAN unset"
	grep -qx 'CONFIG_KASAN_STACK=y' "$config" || die "$cc left KASAN stack instrumentation unset"
	grep -qx 'CONFIG_PROVE_LOCKING=y' "$config" || die "$cc left lockdep unset"
	grep -qx 'CONFIG_NET_SCH_QFQ=y' "$config" || die "$cc left CONFIG_NET_SCH_QFQ unset"
	grep -qx 'CONFIG_NET_SCH_TBF=y' "$config" || die "$cc left CONFIG_NET_SCH_TBF unset"
	: >"$log"
	rm -f "$odir/net/sched/sch_qfq.o"
	set +e
	make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" W=1 -j"${JOBS:-$(nproc)}" \
		net/sched/sch_qfq.o 2>&1 | tee "$log"
	status=${PIPESTATUS[0]}
	set -e
	[[ $status -eq 0 ]] || die "$cc exited $status, see $log"
	grep -q 'fsanitize=kernel-address' "$odir/net/sched/.sch_qfq.o.cmd" ||
		die "$cc did not compile with KASAN, see $odir/net/sched/.sch_qfq.o.cmd"
	[[ -f $odir/net/sched/sch_qfq.o ]] || die "$cc did not produce sch_qfq.o"
	if grep -E -n 'warning:|error:' "$log"; then
		die "$cc has a diagnostic, see $log"
	fi
	echo "ok: $cc has no warning"
}

for cc in gcc llvm; do
	one "$cc"
done
echo 'qfq-slot-rotation W=1: passed'
