#!/usr/bin/env bash
# Compile mm/vmscan.c and mm/memcontrol.c, the files 0155 edits, with W=1,
# generic KASAN and lockdep. 0155 also edits include/linux/mmzone.h, which
# both include. Its other half is for a kernel without CONFIG_LRU_GEN, so
# both files are compiled that way too. mm/vmscan.c is also compiled
# without CONFIG_MEMCG.
#
#   ci/mglru-reparent/w1.sh TREE WORKDIR
#   ci/mglru-reparent/w1.sh --selftest
#
# GCC, then LLVM=1. The configuration is defconfig, kvm_guest.config and
# guest.config. make is piped to tee under pipefail. A warning or an
# error in the compiler log fails the run.
set -euo pipefail

usage='usage: ci/mglru-reparent/w1.sh TREE WORKDIR'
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
	printf 'CC mm/vmscan.o\n' >"$clean"
	printf 'vmscan.c:1:1: warning: unused variable\n' >"$warn"
	printf 'vmscan.c:1:1: error: unused variable\n' >"$err"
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
	echo 'mglru-reparent W=1 selftest: passed'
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
	echo 'mglru-reparent W=1: passed'
	exit 0
fi

tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}"
work=$(cd -- "$2" && pwd)

# one NAME COMPILER OPTION OBJECT... turns OPTION off, or nothing for -.
one() {
	local name=$1 cc=$2 off=$3 odir llvm=() log dropped config obj cmd
	shift 3
	local objects=("$@")
	odir=$work/$name
	log=$work/$name.log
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
		[[ $off == - ]] || "$tree/scripts/config" --file "$config" -d "$off"
		make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" -j"${JOBS:-$(nproc)}" \
			olddefconfig
	fi
	if [[ $off == - ]]; then
		dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$config" || true)
		[[ -z $dropped ]] || die "$name dropped options: $dropped"
	elif grep -q "^CONFIG_$off=" "$config"; then
		die "$name left CONFIG_$off set"
	fi
	grep -qx 'CONFIG_KASAN_GENERIC=y' "$config" || die "$name left generic KASAN unset"
	grep -qx 'CONFIG_KASAN_STACK=y' "$config" || die "$name left KASAN stack instrumentation unset"
	grep -qx 'CONFIG_PROVE_LOCKING=y' "$config" || die "$name left lockdep unset"
	: >"$log"
	for obj in "${objects[@]}"; do
		rm -f "$odir/$obj"
	done
	set -o pipefail
	make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" W=1 -j"${JOBS:-$(nproc)}" \
		"${objects[@]}" 2>&1 | tee "$log" || die "$name did not compile, see $log"
	for obj in "${objects[@]}"; do
		cmd=$odir/$(dirname "$obj")/.$(basename "$obj").cmd
		grep -q 'fsanitize=kernel-address' "$cmd" ||
			die "$name did not compile $obj with KASAN, see $cmd"
		[[ -f $odir/$obj ]] || die "$name did not produce $obj"
	done
	if grep -E -n 'warning:|error:' "$log"; then
		die "$name has a warning or an error, see $log"
	fi
	echo "ok: $name has no warning"
}

for cc in gcc llvm; do
	one "$cc" "$cc" - mm/vmscan.o mm/memcontrol.o
	one "$cc-no-lru-gen" "$cc" LRU_GEN mm/vmscan.o mm/memcontrol.o
	one "$cc-no-memcg" "$cc" MEMCG mm/vmscan.o
done
echo 'mglru-reparent W=1: passed'
