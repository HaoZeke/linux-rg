#!/usr/bin/env bash
# Builds a Linux 7.4 kernel with Rust and CONFIG_RG_SHMRING=m from the patched
# tree and boots ci/rg-shmring/init under QEMU to run functional tests and the
# 1,000,000-message two-process IPC benchmark.
#
#   ci/rg-shmring/run.sh TREE WORKDIR
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves. WORKDIR keeps
# the build, initramfs, and serial.log. ACCEL (kvm), TIMEOUT (600 seconds), and
# RG_SHMRING_MSGS (1000000) come from the environment.
set -euo pipefail

usage='usage: ci/rg-shmring/run.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|Call Trace:|rust_kernel: panicked'

die() {
  printf 'FAIL: %s\n' "$1" >&2
  exit 1
}

kmake() {
  make -C "$tree" O="$work/build" ARCH=x86 -s -j"$(nproc)" "$@"
}

build() {
  local config=$work/build/.config dropped
  kmake rustavailable
  kmake defconfig kvm_guest.config
  cat -- "$here/guest.config" >>"$config"
  kmake olddefconfig
  dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$config" || true)
  [[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
  kmake bzImage modules
}

pack() {
  local name stage uapi
  stage=$work/stage
  uapi=$work/uapi
  rm -rf -- "$stage" "$uapi"
  mkdir -p "$stage"/{bin,dev,etc,lib/modules,proc,sys,tmp} "$uapi/linux"
  cp -- "$tree/include/uapi/linux/rg_shmring.h" "$uapi/linux/rg_shmring.h"
  for name in $(busybox --list); do
    ln -s busybox "$stage/bin/$name"
  done
  install "$(command -v busybox)" "$stage/bin/busybox"
  gcc -static -O2 -Wall -Wextra -Werror -I"$uapi" \
    -o "$stage/bin/shmring-bench" "$here/shmring-bench.c"
  install -m 0644 "$work/build/drivers/misc/rg_shmring.ko" \
    "$stage/lib/modules/rg_shmring.ko"
  install -m 0755 "$here/init" "$stage/init"
  (cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
  local raw=$work/serial.raw log=$work/serial.log status=0
  local msgs=${RG_SHMRING_MSGS:-1000000}
  : >"$raw"
  timeout --kill-after=10 "${TIMEOUT:-600}" qemu-system-x86_64 \
    -accel "${ACCEL:-kvm}" -cpu max -smp 2 -m 1G \
    -display none -monitor none -no-reboot -serial "file:$raw" \
    -kernel "$work/build/arch/x86/boot/bzImage" -initrd "$work/initramfs.gz" \
    -append "console=ttyS0 panic=1 oops=panic loglevel=5 rg_shmring_msgs=$msgs" || status=$?
  tr -d '\r' <"$raw" >"$log"
  sed -n '/^=== the guest/,$p' "$log"
  if grep -qE "$fault" "$log"; then
    grep -nE -m 1 -A 60 "$fault" "$log"
    die "the kernel reported a fault, see $log"
  fi
  grep -qx 'rg-shmring test: 0 checks failed' "$log" ||
    die "the guest did not pass (QEMU exit status $status), see $log"
}

build
pack
boot
