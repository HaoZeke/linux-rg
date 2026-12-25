#!/usr/bin/env bash
# Builds the guest kernel with CONFIG_RUST=n (GCC or Clang LLVM=1), matching
# LINUX_RG_LLVM=1 FineIBT-BHI builds, and verifies zero warnings and that
# CONFIG_RG_SHMRING is cleanly absent when CONFIG_RUST=n.
#
#   ci/rg-shmring/without-rust.sh TREE WORKDIR [LLVM=1]
set -euo pipefail

usage='usage: ci/rg-shmring/without-rust.sh TREE WORKDIR [LLVM=1]'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
shift 2
config=$work/build/.config

die() {
  printf 'FAIL: %s\n' "$1" >&2
  exit 1
}

kmake() {
  make -C "$tree" O="$work/build" ARCH=x86 -j"$(nproc)" "${toolchain[@]}" "$@"
}

quiet() {
  if grep -iE '^(warning|error)|(warning|error):' "$1"; then
    die "there is a warning or error, see $1"
  fi
}

toolchain=("$@")
kmake -s defconfig kvm_guest.config
cat -- "$here/guest.config" >>"$config"
"$tree/scripts/config" --file "$config" -d RUST -m RG_SHMRING
kmake -s olddefconfig

if grep -q '^CONFIG_RUST=y$' "$config"; then
  die 'CONFIG_RUST is still on'
fi
if grep -q '^CONFIG_RG_SHMRING=' "$config"; then
  die 'CONFIG_RG_SHMRING survived CONFIG_RUST=n'
fi

rm -f -- "$work"/build/drivers/misc/*.o
kmake W=1 drivers/misc/ 2>&1 | tee "$work/w1.log"
quiet "$work/w1.log"
if [ -e "$work/build/drivers/misc/rg_shmring.o" ] || [ -e "$work/build/drivers/misc/rg_shmring.ko" ]; then
  die 'rg_shmring object was built under CONFIG_RUST=n'
fi
echo "ok: CONFIG_RUST=n clean with zero warnings ($(sed -n 's/^CONFIG_CC_VERSION_TEXT=//p' "$config"))"
