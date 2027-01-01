#!/usr/bin/env bash
# Compile block/blk-merge.o with W=1.
#
#   ci/bio-merge-adj/w1.sh TREE WORKDIR
#   ci/bio-merge-adj/w1.sh --selftest
#
# GCC, then LLVM=1. First the boot configuration, then generic KASAN and
# lockdep. A warning or an error in the compiler log fails the run.
set -euo pipefail

usage='usage: ci/bio-merge-adj/w1.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
obj=block/blk-merge.o

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

# The log needs a line that names the object, so an empty log fails.
log_is_clean() {
	grep -q "$obj" "$1" && ! grep -n -E 'warning:|error:' "$1"
}

if [[ ${1:-} == --selftest ]]; then
	tmp=$(mktemp -d)
	trap 'rm -rf -- "$tmp"' EXIT
	printf '  CC      %s\n' "$obj" >"$tmp/clean"
	log_is_clean "$tmp/clean" || die 'a clean log was rejected'
	for word in warning error; do
		{ cat "$tmp/clean"; echo "blk-merge.c:1:1: $word: unused"; } >"$tmp/bad"
		! log_is_clean "$tmp/bad" >/dev/null || die "a log with $word: was accepted"
	done
	: >"$tmp/empty"
	! log_is_clean "$tmp/empty" || die 'an empty log was accepted'
	echo 'bio-merge-adj W=1 selftest: passed'
	exit 0
fi

tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}"
work=$(cd -- "$2" && pwd)
grep -q 'Check for a contiguous or discard merge first' "$tree/block/blk-merge.c" ||
	die 'TREE does not have 0162'

one() {
	local cc=$1 kind=$2 fragment=$3
	local odir=$work/$cc-$kind log=$work/$cc-$kind.log llvm=() config dropped
	[[ $cc == gcc ]] || llvm=(LLVM=1)
	config=$odir/.config
	mkdir -p "$odir"
	kmake() {
		make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" -j"${JOBS:-$(nproc)}" "$@"
	}
	if [[ ! -f $config ]]; then
		kmake defconfig kvm_guest.config
		cat -- "$fragment" >>"$config"
		kmake olddefconfig
	fi
	dropped=$(grep '^CONFIG_' "$fragment" | grep -vxFf "$config" || true)
	[[ -z $dropped ]] || die "$cc $kind dropped options: $dropped"
	rm -f "$odir/$obj"
	kmake W=1 "$obj" 2>&1 | tee "$log" || die "$cc $kind did not compile, see $log"
	if [[ $kind == kasan ]]; then
		grep -q 'fsanitize=kernel-address' "$odir/block/.blk-merge.o.cmd" ||
			die "$cc did not compile $obj with KASAN"
	else
		if grep -q 'fsanitize=kernel-address' "$odir/block/.blk-merge.o.cmd"; then
			die "$cc compiled the boot object with KASAN"
		fi
	fi
	log_is_clean "$log" || die "$cc $kind has a warning or an error, see $log"
	echo "ok: $cc $kind has no warning"
}

for cc in gcc llvm; do
	one "$cc" boot "$here/guest.config"
	one "$cc" kasan "$here/w1.config"
done
echo 'bio-merge-adj W=1: passed'
