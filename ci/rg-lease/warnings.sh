#!/usr/bin/env bash
# Compiles what 0072 adds with W=1 and fails on any warning, once with Rust and
# once without.
#
#   ci/rg-lease/warnings.sh TREE WORKDIR
#
# WORKDIR is the one that run.sh used. Its build has Rust and the driver. The
# build without Rust goes to WORKDIR/build-norust. It has no driver, so a module
# that calls rg_lease_active() stands for the C code that would.
set -euo pipefail

usage='usage: ci/rg-lease/warnings.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
work=$(cd -- "${2:?$usage}" && pwd)
driver=drivers/misc/rg_lease

die() {
  printf 'FAIL: %s\n' "$1" >&2
  exit 1
}

kmake() {
  make -C "$tree" ARCH=x86 -j"$(nproc)" "$@"
}

# quiet LOG: the build ran every object that it names, without a warning
quiet() {
  local log=$1 object
  shift
  for object in "$@"; do
    grep -qE "(CC|RUSTC|CLIPPY)( \[M\])? .*$object" "$log" || die "$object was not built, see $log"
  done
  if grep -iE '(^|[^-])warning[:[]' "$log"; then
    die "the build warns, see $log"
  fi
}

rustfmt --check --config-path "$tree/.rustfmt.toml" "$tree/$driver.rs" ||
  die 'rustfmt would change the driver'

build=$work/build
grep -qx 'CONFIG_RG_AGENT_LEASE=y' "$build/.config" || die 'the build has no driver'
rm -f -- "$build/$driver.o" "$build/${driver}_export.o"
kmake O="$build" W=1 "$driver.o" "${driver}_export.o" 2>&1 | tee "$work/w1-rust.log"
quiet "$work/w1-rust.log" rg_lease.o rg_lease_export.o
rm -f -- "$build/$driver.o"
kmake O="$build" W=1 CLIPPY=1 "$driver.o" 2>&1 | tee "$work/w1-clippy.log"
quiet "$work/w1-clippy.log" rg_lease.o
# Clippy leaves an object without code behind.
rm -f -- "$build/$driver.o"

build=$work/build-norust
mkdir -p "$build"
kmake O="$build" -s defconfig kvm_guest.config
"$tree/scripts/config" --file "$build/.config" -d RUST -e RG_AGENT_LEASE
kmake O="$build" -s olddefconfig
if grep -E '^CONFIG_(RUST|RG_AGENT_LEASE)=' "$build/.config"; then
  die 'the build without Rust has Rust or the driver'
fi
kmake O="$build" -s modules_prepare
rm -rf -- "$work/probe-norust"
mkdir -p "$work/probe-norust"
cp -- "$here"/{lease-probe.c,Kbuild} "$work/probe-norust/"
{
  kmake O="$build" W=1 drivers/misc/
  # There is no Module.symvers without a full build, so the module is compiled
  # and not linked.
  kmake O="$build" W=1 M="$work/probe-norust" lease-probe.o
} 2>&1 | tee "$work/w1-norust.log"
quiet "$work/w1-norust.log" lease-probe.o
if nm "$work/probe-norust/lease-probe.o" | grep -w rg_lease_active; then
  die 'the stub is not an inline'
fi
echo 'rg-lease warnings: none'
