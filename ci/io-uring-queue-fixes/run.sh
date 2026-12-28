#!/usr/bin/env bash
# Builds a guest kernel from TREE and runs ci/io-uring-queue-fixes/init under
# QEMU.
#
#   ci/io-uring-queue-fixes/run.sh TREE WORKDIR bug|fixed [EXTRA_APPEND]
#
# TREE is a Linux 7.4 tree with this series, without patch 0106 (bug) or with it
# (fixed). WORKDIR keeps the build, the tools and serial.log. ACCEL (kvm),
# TIMEOUT (900) and SKIP_BUILD (0) come from the environment.
set -euo pipefail

usage='usage: ci/io-uring-queue-fixes/run.sh TREE WORKDIR bug|fixed [EXTRA_APPEND]'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
expect=${3:?$usage}
extra_append=${4:-}
[[ $expect == bug || $expect == fixed ]] || { echo "$usage" >&2; exit 2; }
fault='\] WARNING:|BUG:|KASAN:.* in |UBSAN:|Oops|INFO: rcu|INFO: possible|possible .*deadlock|suspicious RCU'

die() {
  printf 'FAIL: %s\n' "$1" >&2
  exit 1
}

kmake() {
  make -C "$tree" O="$work/build" ARCH=x86 -s -j"$(nproc)" "$@"
}

build_kernel() {
  local config=$work/build/.config dropped
  kmake defconfig kvm_guest.config
  cat -- "$here/guest.config" "$here/debug.config" >>"$config"
  kmake olddefconfig
  dropped=$(cat -- "$here/guest.config" "$here/debug.config" |
    grep '^CONFIG_' | grep -vxFf "$config" || true)
  [[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
  kmake bzImage
}

pack_initramfs() {
  local name stage=$work/stage
  rm -rf -- "$stage"
  mkdir -p "$stage"/{bin,dev,proc,sys,tmp,disk}
  for name in $(busybox --list); do
    ln -s busybox "$stage/bin/$name"
  done
  install "$(command -v busybox)" "$stage/bin/busybox"
  kmake headers_install INSTALL_HDR_PATH="$work/uapi"
  # The 32-bit test needs static memory below 4 GiB.
  gcc -O2 -Wall -Wextra -Werror -static -no-pie -pthread \
    -isystem "$work/uapi/include" -o "$stage/bin/probe" "$here/probe.c"
  install -m 755 "$here/init" "$stage/init"
  (cd "$stage" && find . -print0 | cpio --null -o -H newc --quiet) |
    gzip -1 >"$work/initramfs.cpio.gz"
}

boot_guest() {
  local rc=0
  rm -f -- "$work"/{ext4,nvme}.img
  truncate -s 256M "$work/ext4.img"
  mke2fs -q -t ext4 -F "$work/ext4.img"
  truncate -s 64M "$work/nvme.img"
  : >"$work/serial.raw"
  # No virtual IOMMU: DMA addresses are the physical ones. All memory is below
  # 4 GiB, where the 32-bit DMA of the e1000 reaches it.
  timeout --kill-after=10 "${TIMEOUT:-900}" qemu-system-x86_64 \
    -accel "${ACCEL:-kvm}" -cpu max -smp 4 -m 3G \
    -display none -monitor none -no-reboot -serial "file:$work/serial.raw" \
    -nic user,model=e1000 \
    -drive "file=$work/ext4.img,if=virtio,format=raw" \
    -drive "file=$work/nvme.img,if=none,id=nvme,format=raw" \
    -device nvme,serial=rg,drive=nvme \
    -kernel "$work/build/arch/x86/boot/bzImage" \
    -initrd "$work/initramfs.cpio.gz" \
    -append "console=ttyS0 panic=-1 null_blk.queue_mode=2 null_blk.poll_queues=1 null_blk.gb=1 queue.expect=$expect $extra_append" || rc=$?
  rm -f -- "$work"/{ext4,nvme}.img
  tr -d '\r' <"$work/serial.raw" >"$work/serial.log"
  awk '/=== the guest is up ===/ {show = 1} show' "$work/serial.log"
  if grep -nE "$fault" "$work/serial.log" >&2; then
    die "kernel fault in guest, see $work/serial.log"
  fi
  grep -qx 'io-uring-queue-fixes test: 0 checks failed' "$work/serial.log" ||
    die "the guest did not pass (QEMU exit status $rc), see $work/serial.log"
}

[[ ${SKIP_BUILD:-0} == 1 ]] || build_kernel
pack_initramfs
boot_guest
