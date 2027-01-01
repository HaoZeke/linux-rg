#!/usr/bin/env bash
# Compile the files 0165 edits with W=1, generic KASAN and lockdep.
#
#   ci/bfq-pos-tree-move/w1.sh TREE WORKDIR
#   ci/bfq-pos-tree-move/w1.sh --selftest
#
# GCC, then LLVM=1. The configuration is defconfig, kvm_guest.config and
# guest.config. A warning or an error in the compiler log fails the run.
set -euo pipefail

usage='usage: ci/bfq-pos-tree-move/w1.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
objs=(block/bfq-cgroup.o block/bfq-iosched.o block/blk-mq.o)

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

# The log needs a line that names each object, so an empty log fails.
log_is_clean() {
	local obj
	for obj in "${objs[@]}"; do
		grep -q "CC .*$obj" "$1" || return 1
	done
	! grep -n -E 'warning:|error:' "$1"
}

if [[ ${1:-} == --selftest ]]; then
	tmp=$(mktemp -d)
	trap 'rm -rf -- "$tmp"' EXIT
	printf '  CC      %s\n' "${objs[@]}" >"$tmp/clean"
	log_is_clean "$tmp/clean" || die 'a clean log was rejected'
	for word in warning error; do
		{ cat "$tmp/clean"; echo "bfq-iosched.c:1:1: $word: unused"; } >"$tmp/bad"
		! log_is_clean "$tmp/bad" >/dev/null || die "a log with $word: was accepted"
	done
	: >"$tmp/empty"
	! log_is_clean "$tmp/empty" || die 'an empty log was accepted'
	head -n 1 "$tmp/clean" >"$tmp/half"
	! log_is_clean "$tmp/half" || die 'a log with one object of three was accepted'
	echo 'bfq-pos-tree W=1 selftest: passed'
	exit 0
fi

tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}"
work=$(cd -- "$2" && pwd)
grep -q 'blk_mq_delay_run_hw_queues(bfqd->queue, 0)' "$tree/block/bfq-iosched.c" ||
	die 'TREE does not have 0165'
grep -q 'if (msecs && delayed_work_pending(&hctx->run_work))' "$tree/block/blk-mq.c" ||
	die 'TREE has an older 0165'

one() {
	local cc=$1 odir=$work/$1 log=$work/$1.log llvm=() config dropped obj
	[[ $cc == gcc ]] || llvm=(LLVM=1)
	config=$odir/.config
	mkdir -p "$odir"
	kmake() {
		make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" -j"${JOBS:-$(nproc)}" "$@"
	}
	if [[ ! -f $config ]]; then
		kmake defconfig kvm_guest.config
		cat -- "$here/guest.config" >>"$config"
		kmake olddefconfig
	fi
	dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$config" || true)
	[[ -z $dropped ]] || die "$cc dropped options: $dropped"
	rm -f "${objs[@]/#/$odir/}"
	kmake W=1 "${objs[@]}" 2>&1 | tee "$log" || die "$cc did not compile, see $log"
	for obj in "${objs[@]}"; do
		grep -q 'fsanitize=kernel-address' "$odir/block/.${obj#block/}.cmd" ||
			die "$cc did not compile $obj with KASAN"
	done
	log_is_clean "$log" || die "$cc has a warning or an error, see $log"
	echo "ok: $cc has no warning"
}

for cc in gcc llvm; do
	one "$cc"
done
echo 'bfq-pos-tree W=1: passed'
