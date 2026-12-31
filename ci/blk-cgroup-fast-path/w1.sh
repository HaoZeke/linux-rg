#!/usr/bin/env bash
# Compile the files 0154 edits with W=1, generic KASAN and lockdep.
#
#   ci/blk-cgroup-fast-path/w1.sh TREE WORKDIR
#   ci/blk-cgroup-fast-path/w1.sh --selftest
#
# GCC, then LLVM=1. The configuration is defconfig, kvm_guest.config and
# guest.config. make is piped to tee under pipefail. A warning or an
# error in the compiler log fails the run. The probe hooks are not
# applied: this builds the series sources.
set -euo pipefail

usage='usage: ci/blk-cgroup-fast-path/w1.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
objects=(
	block/blk-cgroup.o
	block/blk-cgroup-fc-appid.o
	block/blk-ioprio.o
	block/blk-throttle.o
	block/bfq-cgroup.o
)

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
	printf 'CC block/blk-cgroup.o\n' >"$clean"
	printf 'blk-cgroup.c:1:1: warning: unused variable\n' >"$warn"
	printf 'blk-cgroup.c:1:1: error: unused variable\n' >"$err"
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
	echo 'blkcg-fast-path W=1 selftest: passed'
}

if [[ ${1:-} == --selftest ]]; then
	w1_selftest
	exit 0
fi

if [[ -n ${W1_STUB_CMD:-} ]]; then
	mkdir -p -- "${2:?$usage}"
	work=$(cd -- "$2" && pwd)
	log=$work/stub.log
	set +e
	set -o pipefail
	bash -c "$W1_STUB_CMD" | tee "$log"
	status=${PIPESTATUS[0]}
	set -e
	[[ $status -eq 0 ]] || die "W=1 compile exited $status, see $log"
	if grep -E -n 'warning:|error:' "$log"; then
		die "W=1 reported a diagnostic, see $log"
	fi
	echo 'blkcg-fast-path W=1: passed'
	exit 0
fi

tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}"
work=$(cd -- "$2" && pwd)

one() {
	local cc=$1 odir llvm=() log dropped config obj cmd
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
	grep -qx 'CONFIG_KASAN=y' "$config" || die "$cc left CONFIG_KASAN unset"
	grep -qx 'CONFIG_KASAN_GENERIC=y' "$config" || die "$cc left generic KASAN unset"
	grep -qx 'CONFIG_KASAN_STACK=y' "$config" || die "$cc left KASAN stack instrumentation unset"
	grep -qx 'CONFIG_PROVE_LOCKING=y' "$config" || die "$cc left lockdep unset"
	grep -qx 'CONFIG_BLK_CGROUP=y' "$config" || die "$cc left blk-cgroup unset"
	grep -qx 'CONFIG_BLK_DEV_THROTTLING=y' "$config" || die "$cc left blk-throttle unset"
	grep -qx 'CONFIG_BLK_CGROUP_IOPRIO=y' "$config" || die "$cc left blk-ioprio unset"
	grep -qx 'CONFIG_BLK_CGROUP_FC_APPID=y' "$config" || die "$cc left fc appid unset"
	grep -qx 'CONFIG_IOSCHED_BFQ=y' "$config" || die "$cc left bfq unset"
	: >"$log"
	for obj in "${objects[@]}"; do
		rm -f "$odir/$obj"
	done
	set -o pipefail
	make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" W=1 -j"${JOBS:-$(nproc)}" \
		"${objects[@]}" 2>&1 | tee "$log" || die "$cc did not compile, see $log"
	for obj in "${objects[@]}"; do
		cmd=$odir/$(dirname "$obj")/.$(basename "$obj").cmd
		grep -q 'fsanitize=kernel-address' "$cmd" ||
			die "$cc did not compile $obj with KASAN, see $cmd"
		[[ -f $odir/$obj ]] || die "$cc did not produce $obj"
	done
	if grep -E -n 'warning:|error:' "$log"; then
		die "$cc has a warning or an error, see $log"
	fi
	echo "ok: $cc has no warning"
}

for cc in gcc llvm; do
	one "$cc"
done
echo 'blkcg-fast-path W=1: passed'
