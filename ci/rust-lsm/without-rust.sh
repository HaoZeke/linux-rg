#!/usr/bin/env bash
# Builds the kernel of ci/rust-lsm with CONFIG_RUST=n, as LINUX_RG_LLVM=1 does,
# and fails when there is a warning or when the module in Rust left a trace.
#
#   ci/rust-lsm/without-rust.sh TREE WORKDIR [LLVM=1]
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves. WORKDIR keeps
# the build and its logs. LLVM=1 builds with Clang in place of GCC.
set -euo pipefail

usage='usage: ci/rust-lsm/without-rust.sh TREE WORKDIR [LLVM=1]'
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

# quiet LOG: the build in LOG has no warning
quiet() {
  if grep -i 'warning:' "$1"; then
    die "there is a warning, see $1"
  fi
}

toolchain=("$@")
kmake -s defconfig kvm_guest.config
cat -- "$here/guest.config" >>"$config"
# The test of remote events counts its arguments with __COUNT_ARGS(), which the
# patch changes.
"$tree/scripts/config" --file "$config" -d RUST -m TRACE_REMOTE_TEST
kmake -s olddefconfig
# Without a usable rustc and bindgen, the file does not name the option at all.
if grep -q '^CONFIG_RUST=y$' "$config"; then
  die 'CONFIG_RUST is still on'
fi
if grep RG_RUST_LSM "$config"; then
  die 'the module does not depend on Rust'
fi

kmake -s bzImage 2>&1 | tee "$work/build.log"
quiet "$work/build.log"
if nm "$work/build/vmlinux" | grep -i 'rust_helper\|rg_rust_lsm'; then
  die 'the kernel has symbols of Rust'
fi

rm -f -- "$work"/build/security/*.o
kmake W=1 security/ kernel/trace/remote_test.o 2>&1 | tee "$work/w1.log"
grep -q 'CC .*security/lsm_init.o' "$work/w1.log" || die 'W=1 built nothing'
grep -q 'CC .*kernel/trace/remote_test.o' "$work/w1.log" ||
  die 'the test of remote events was not built'
quiet "$work/w1.log"
echo "ok: no warning and no trace of the module ($(sed -n 's/^CONFIG_CC_VERSION_TEXT=//p' "$config"))"
