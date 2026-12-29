#!/usr/bin/env bash
# Compile net/sched/sch_htb.c with W=1, generic KASAN and lockdep.
#
#   ci/htb-dequeue-spin/w1.sh TREE WORKDIR
#   ci/htb-dequeue-spin/w1.sh --selftest
#
# GCC, then LLVM=1. The configuration is defconfig, kvm_guest.config when
# that target exists, and guest.config, so CONFIG_NET_SCH_HTB is on and
# the new lines are compiled. make is piped to tee under pipefail. A
# warning or an error in the log fails the run.
set -euo pipefail

usage='usage: ci/htb-dequeue-spin/w1.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

log_is_clean() {
	local log=$1
	! grep -q -E 'warning:|error:' "$log"
}

w1_selftest() {
	local tmp with without clean warn err
	tmp=$(mktemp -d)
	clean=$tmp/clean.log
	warn=$tmp/warn.log
	err=$tmp/err.log
	printf 'CC net/sched/sch_htb.o\n' >"$clean"
	printf 'sch_htb.c:1:1: warning: unused variable\n' >"$warn"
	printf 'sch_htb.c:1:1: error: unused variable\n' >"$err"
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
	echo 'htb-dequeue-spin W=1 selftest: passed'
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
			make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" -j"${JOBS:-$(nproc)}" defconfig kvm_guest.config
		else
			make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" -j"${JOBS:-$(nproc)}" defconfig
		fi
		cat -- "$here/guest.config" >>"$config"
		make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" olddefconfig
	fi
	dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$config" || true)
	[[ -z $dropped ]] || die "$cc dropped options: $dropped"
	grep -qx 'CONFIG_NET_SCH_HTB=y' "$config" || die "$cc left CONFIG_NET_SCH_HTB unset"
	grep -qx 'CONFIG_KASAN_GENERIC=y' "$config" || die "$cc left generic KASAN unset"
	grep -qx 'CONFIG_PROVE_LOCKING=y' "$config" || die "$cc left lockdep unset"
	: >"$log"
	rm -f "$odir/net/sched/sch_htb.o"
	status=0
	make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" W=1 -j"${JOBS:-$(nproc)}" \
		net/sched/sch_htb.o 2>&1 | tee "$log" || status=$?
	if [[ $status != 0 ]]; then
		die "$cc did not compile (status $status), see $log"
	fi
	if ! log_is_clean "$log"; then
		grep -n -E 'warning:|error:' "$log" >&2 || true
		die "$cc has a compiler diagnostic, see $log"
	fi
	[[ -f $odir/net/sched/sch_htb.o ]] || die "$cc did not produce sch_htb.o"
	grep -q 'fsanitize=kernel-address' "$odir/net/sched/.sch_htb.o.cmd" ||
		die "$cc did not compile with KASAN"
	echo "ok: $cc has no warning"
}

for cc in gcc llvm; do
	one "$cc"
done
echo 'htb-dequeue-spin W=1: passed'
