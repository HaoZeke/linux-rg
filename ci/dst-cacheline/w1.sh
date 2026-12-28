#!/usr/bin/env bash
# Compiles net/core/dst.o and net/ipv4/route.o with W=1. One build uses
# config.x86_64. The other adds generic KASAN and lockdep. Fails when
# either object build warns or fails.
#
#   ci/dst-cacheline/w1.sh TREE WORKDIR
set -euo pipefail

usage='usage: ci/dst-cacheline/w1.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd -- "$here/../.." && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}"
work=$(cd -- "$2" && pwd)
failed=0

compile() {
	local name=$1 build=$work/$1 status=0 warnings
	shift
	mkdir -p "$build"
	cp -- "$repo/config.x86_64" "$build/.config"
	if [[ $name == kasan ]]; then
		cat -- "$here/debug-w1.config" >>"$build/.config"
	fi
	make -C "$tree" O="$build" ARCH=x86 -s olddefconfig
	if [[ $name == kasan ]]; then
		grep -qx 'CONFIG_KASAN=y' "$build/.config" || {
			echo "FAIL: $name left KASAN off"
			failed=1
		}
		grep -qx 'CONFIG_PROVE_LOCKING=y' "$build/.config" || {
			echo "FAIL: $name left lockdep off"
			failed=1
		}
	fi
	grep -qx 'CONFIG_IP_ROUTE_CLASSID=y' "$build/.config" || {
		echo "FAIL: $name left CONFIG_IP_ROUTE_CLASSID off"
		failed=1
	}
	make -C "$tree" O="$build" ARCH=x86 W=1 -j"$(nproc)" \
		net/core/dst.o net/ipv4/route.o >"$build/w1.log" 2>&1 || status=$?
	grep -q 'CC .*net/core/dst.o' "$build/w1.log" || status=1
	grep -q 'CC .*net/ipv4/route.o' "$build/w1.log" || status=1
	warnings=$(grep -Eci 'warning:.*(dst\.c|dst\.h|route\.c)|(dst\.c|dst\.h|route\.c).*warning:' \
		"$build/w1.log" || true)
	errors=$(grep -Eci 'error:.*(dst\.c|dst\.h|route\.c)|(dst\.c|dst\.h|route\.c).*error:' \
		"$build/w1.log" || true)
	printf '%s exit status %s, %s warnings, %s errors\n' "$name" "$status" "$warnings" "$errors"
	if ((status || warnings || errors)); then
		grep -iE -A 6 'warning:|error:' "$build/w1.log" || true
		failed=1
	fi
}

compile distro
compile kasan
exit "$failed"
