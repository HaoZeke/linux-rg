#!/usr/bin/env bash
# Compile kernel/sched/psi.c with W=1, generic KASAN and lockdep.
#
# psi.c is #included by kernel/sched/build_utility.c. It is not
# part-of-builtin, so a bare `make kernel/sched/psi.o` omits
# -fsanitize=kernel-address. KASAN_SANITIZE_psi.o=y puts that flag on
# this translation unit. The booted image still instruments psi.c
# through build_utility.o.
#
#   ci/psi-trigger-last-byte/w1.sh TREE WORKDIR
#   ci/psi-trigger-last-byte/w1.sh --selftest
#
# GCC, then LLVM=1, unless W1_CC is gcc or llvm. The configuration is
# defconfig, kvm_guest.config and guest.config. make is piped to tee
# under pipefail. A warning or an error in the compiler log fails the
# run. W1_STUB_CMD runs that command instead of make. The selftest uses
# it.
set -euo pipefail

usage='usage: ci/psi-trigger-last-byte/w1.sh TREE WORKDIR'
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
	local tmp clean warn err with without
	tmp=$(mktemp -d)
	clean=$tmp/clean.log
	warn=$tmp/warn.log
	err=$tmp/err.log
	printf 'CC kernel/sched/psi.o\n' >"$clean"
	printf 'psi.c:1:1: warning: unused variable\n' >"$warn"
	printf 'psi.c:1:1: error: unused variable\n' >"$err"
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
	[[ $with != 0 ]] || die 'pipefail did not see the compiler failure'
	[[ $without == 0 ]] || die 'the pipefail control did not return 0'
	rm -rf -- "$tmp"
	echo 'psi-trigger W=1 selftest: passed'
}

if [[ ${1:-} == --selftest ]]; then
	w1_selftest
	exit 0
fi

tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}"
work=$(cd -- "$2" && pwd)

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
	if grep -n -E 'warning:|error:' "$log"; then
		die "W=1 reported a diagnostic, see $log"
	fi
}

if [[ -n ${W1_STUB_CMD:-} ]]; then
	compile_log "$work/stub.log" bash -c "$W1_STUB_CMD"
	echo 'psi-trigger W=1: passed'
	exit 0
fi

case ${W1_CC:-both} in
both) compilers=(gcc llvm) ;;
gcc | llvm) compilers=("$W1_CC") ;;
*) die "W1_CC is gcc, llvm, or both" ;;
esac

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
		make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" -j"${JOBS:-$(nproc)}" \
			defconfig kvm_guest.config
		cat -- "$here/guest.config" >>"$config"
		make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" -j"${JOBS:-$(nproc)}" \
			olddefconfig
	fi
	dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$config" || true)
	[[ -z $dropped ]] || die "$cc dropped options: $dropped"
	grep -qx 'CONFIG_PSI=y' "$config" || die "$cc left CONFIG_PSI unset"
	grep -qx 'CONFIG_KASAN=y' "$config" || die "$cc left CONFIG_KASAN unset"
	grep -qx 'CONFIG_KASAN_GENERIC=y' "$config" || die "$cc left generic KASAN unset"
	grep -qx 'CONFIG_KASAN_STACK=y' "$config" || die "$cc left KASAN stack instrumentation unset"
	grep -qx 'CONFIG_PROVE_LOCKING=y' "$config" || die "$cc left lockdep unset"
	: >"$log"
	rm -f "$odir/kernel/sched/psi.o"
	compile_log "$log" make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" W=1 \
		KASAN_SANITIZE_psi.o=y -j"${JOBS:-$(nproc)}" kernel/sched/psi.o
	grep -q 'fsanitize=kernel-address' "$odir/kernel/sched/.psi.o.cmd" ||
		die "$cc did not compile with KASAN, see $odir/kernel/sched/.psi.o.cmd"
	[[ -f $odir/kernel/sched/psi.o ]] || die "$cc did not produce psi.o"
	echo "ok: $cc has no warning"
}

for cc in "${compilers[@]}"; do
	one "$cc"
done
echo 'psi-trigger W=1: passed'
