#!/usr/bin/env bash
# Compile net/ipv6/tcp_ipv6.c with W=1, generic KASAN and lockdep.
#
#   ci/tcp-v6-reconnect/w1.sh TREE WORKDIR
#
# GCC, then LLVM=1. The configuration is defconfig plus guest.config, so
# CONFIG_TCP_MD5SIG and CONFIG_TCP_AO are on and the new lines are compiled.
# A warning or an error in the compiler log fails the run.
set -euo pipefail

usage='usage: ci/tcp-v6-reconnect/w1.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}"
work=$(cd -- "$2" && pwd)

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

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
	grep -qx 'CONFIG_TCP_MD5SIG=y' "$config" || die "$cc left CONFIG_TCP_MD5SIG unset"
	grep -qx 'CONFIG_TCP_AO=y' "$config" || die "$cc left CONFIG_TCP_AO unset"
	: >"$log"
	rm -f "$odir/net/ipv6/tcp_ipv6.o"
	# pipefail makes a compiler failure fail this pipeline. tee keeps the log.
	make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" W=1 -j"${JOBS:-$(nproc)}" \
		net/ipv6/tcp_ipv6.o 2>&1 | tee "$log" || die "$cc did not compile, see $log"
	grep -q 'fsanitize=kernel-address' "$odir/net/ipv6/.tcp_ipv6.o.cmd" ||
		die "$cc did not compile with KASAN, see $odir/net/ipv6/.tcp_ipv6.o.cmd"
	if grep -E -n 'warning:|error:' "$log"; then
		die "$cc has a warning or an error, see $log"
	fi
	[[ -f $odir/net/ipv6/tcp_ipv6.o ]] || die "$cc did not produce tcp_ipv6.o"
	echo "ok: $cc has no warning"
}

for cc in gcc llvm; do
	one "$cc"
done
echo 'tcp-v6-reconnect W=1: passed'
