#!/usr/bin/env bash
# Builds a kernel from the patched tree and runs ci/rg-lease/init in it under
# QEMU.
#
#   ci/rg-lease/run.sh TREE WORKDIR
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves. The
# configuration is defconfig, kvm_guest.config and guest.config. WORKDIR keeps
# the build and serial.log. ACCEL (kvm) and TIMEOUT (300 seconds) of the guest
# come from the environment. rustc, rust-src and bindgen are those that
# "make rustavailable" accepts.
#
# A tree without the driver builds and boots too, without the module that
# calls it, and the guest then fails. That is the comparison with a kernel
# before the patch.
set -euo pipefail

usage='usage: ci/rg-lease/run.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
log=$work/serial.log
fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|possible (circular|recursive|irq)|rust_kernel: panicked|Call Trace:'
# Not the default of the driver, so the guest also shows that it is read.
max_ttl_ms=120000

die() {
  printf 'FAIL: %s\n' "$1" >&2
  exit 1
}

kmake() {
  make -C "$tree" O="$work/build" ARCH=x86 -s -j"$(nproc)" "$@"
}

build() {
  local config=$work/build/.config dropped
  cp -- "$here/guest.config" "$work/wanted.config"
  if [[ -f $tree/drivers/misc/rg_lease.rs ]]; then
    echo 'CONFIG_RG_AGENT_LEASE=y' >>"$work/wanted.config"
  fi
  kmake defconfig kvm_guest.config
  cat -- "$work/wanted.config" >>"$config"
  kmake olddefconfig
  dropped=$(grep '^CONFIG_' "$work/wanted.config" | grep -vxFf "$config" || true)
  [[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
  kmake bzImage modules
  if [[ -f $tree/include/linux/rg_lease.h ]]; then
    rm -rf -- "$work/probe"
    mkdir -p "$work/probe"
    cp -- "$here"/{lease-probe.c,Kbuild} "$work/probe/"
    kmake M="$work/probe" W=1 modules
  fi
  # The test speaks the ABI of the patch, also to a kernel without it.
  mkdir -p "$work/uapi/linux"
  sed -n '\,^+++ b/include/uapi/linux/rg_lease.h$,,/^diff /{/^+++/d;s/^+//p}' \
    "$here"/../../0072-misc-rust-rg-lease-broker.patch \
    >"$work/uapi/linux/rg_lease.h"
  gcc -static -O2 -Wall -Wextra -Werror -I "$work/uapi" \
    -o "$work/lease-test" "$here/lease-test.c"
}

pack() {
  local name stage=$work/stage
  rm -rf -- "$stage"
  mkdir -p "$stage"/{bin,dev,etc,proc,sys,tmp}
  for name in $(busybox --list); do
    ln -s busybox "$stage/bin/$name"
  done
  install "$(command -v busybox)" "$stage/bin/busybox"
  install "$work/lease-test" "$stage/bin/lease-test"
  install "$here/init" "$stage/init"
  install -m 644 "$work/build/.config" "$stage/kernel.config"
  if [[ -f $work/probe/lease-probe.ko ]]; then
    install -m 644 "$work/probe/lease-probe.ko" "$stage/lease-probe.ko"
  fi
  (cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
  : >"$work/serial.raw"
  timeout --kill-after=10 "${TIMEOUT:-300}" qemu-system-x86_64 \
    -accel "${ACCEL:-kvm}" -cpu max -smp 2 -m 1G \
    -display none -monitor none -no-reboot -serial "file:$work/serial.raw" \
    -kernel "$work/build/arch/x86/boot/bzImage" -initrd "$work/initramfs.gz" \
    -append "console=ttyS0 panic=1 oops=panic loglevel=5 log_buf_len=16M rg_lease.max_ttl_ms=$max_ttl_ms"
}

build
pack
status=0
boot || status=$?
tr -d '\r' <"$work/serial.raw" >"$log"
sed -n '/^=== the guest/,$p' "$log"
if grep -qE "$fault" "$log"; then
  grep -nE -m 1 -A 60 "$fault" "$log"
  die "the kernel reported a fault, see $log"
fi
grep -qx 'rg-lease test: 0 checks failed' "$log" ||
  die "the guest did not pass (QEMU exit status $status), see $log"
