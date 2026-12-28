#!/usr/bin/env bash
# Compiles io_uring/ with W=1 for the packaged config and for the KASAN and
# lockdep guest, with GCC and Clang. Fails when there is a warning.
#
#   ci/io-uring-queue-fixes/w1.sh TREE WORKDIR
set -euo pipefail

usage='usage: ci/io-uring-queue-fixes/w1.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}"
work=$(cd -- "$2" && pwd)
failed=0

compile() {
  local name=$1-$2 build=$work/$1-$2 llvm=() warnings status=0
  [[ $2 != clang ]] || llvm=(LLVM=1)
  mkdir -p "$build"
  kmake() { make -C "$tree" O="$build" ARCH=x86 "${llvm[@]}" -j"$(nproc)" "$@"; }
  if [[ $1 == package ]]; then
    cp -- "$here/../../config.x86_64" "$build/.config"
  else
    kmake -s defconfig kvm_guest.config
    cat -- "$here/guest.config" "$here/debug.config" >>"$build/.config"
  fi
  # Kconfig warns about each option that the fragments set again.
  kmake -s olddefconfig 2>"$build/config.log" || { cat "$build/config.log"; exit 1; }
  rm -rf -- "$build/io_uring"
  kmake W=1 io_uring/ >"$build/w1.log" 2>&1 || status=$?
  for object in cancel io-wq io_uring net waitid zcrx splice; do
    grep -q "CC .*io_uring/$object.o" "$build/w1.log" || status=1
  done
  warnings=$(grep -ci 'warning:' "$build/w1.log" || true)
  printf '%-16s exit status %s, %s files of io_uring/, %s warnings\n' "$name" \
    "$status" "$(grep -c ' CC .*io_uring/' "$build/w1.log" || true)" "$warnings"
  if ((status || warnings)); then
    grep -iE -A 8 'warning:|error:' "$build/w1.log" || tail -n 20 "$build/w1.log"
    failed=1
  fi
}

compile package gcc
compile package clang
compile debug gcc
compile debug clang
exit "$failed"
