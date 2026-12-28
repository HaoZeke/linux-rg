#!/usr/bin/env bash
# Build a kernel from TREE and run the evicted-inode fsync crash, then the
# replay, under QEMU. The same boot also peeks the subvolume sync queue.
#
#   ci/btrfs-evict-fsync/run.sh TREE WORKDIR [FRAGMENT]
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves, with 0109
# or without it. The configuration is defconfig, kvm_guest.config,
# guest.config and FRAGMENT (debug.config in the workflow). WORKDIR keeps
# the build, the disk and serial.log. From the environment:
#
#   KERNEL      new. old is a tree without 0109
#   EXPECT      fixed or bug. new defaults to fixed, old to bug
#   ACCEL       tcg, with thread=multi. kvm is accepted
#   TIMEOUT     of one boot, seconds, default 1200
#   LOG         combined serial log, default WORKDIR/serial.log
#   BUILD_ONLY  1 does not start the guest
#   BOOT_ONLY   1 takes the kernel already in WORKDIR
set -euo pipefail

usage='usage: ci/btrfs-evict-fsync/run.sh TREE WORKDIR [FRAGMENT]'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
fragment=${3:-}
log=${LOG:-$work/serial.log}
kernel=${KERNEL:-new}
case $kernel in
  new) expect=${EXPECT:-fixed} ;;
  old) expect=${EXPECT:-bug} ;;
  *) printf 'FAIL: KERNEL is new or old\n' >&2; exit 2 ;;
esac
case $expect in
  fixed|bug) ;;
  *) printf 'FAIL: EXPECT is fixed or bug\n' >&2; exit 2 ;;
esac
fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|Call Trace:|possible .*deadlock|suspicious RCU'

die() {
  printf 'FAIL: %s\n' "$1" >&2
  exit 1
}

kmake() {
  make -C "$tree" O="$work/build" ARCH=x86 -s -j"$(nproc)" "$@"
}

build() {
  local config=$work/build/.config dropped
  kmake defconfig kvm_guest.config
  cat -- "$here/guest.config" ${fragment:+"$fragment"} >>"$config"
  kmake olddefconfig
  dropped=$(grep -h '^CONFIG_' -- "$here/guest.config" ${fragment:+"$fragment"} |
    grep -vxFf "$config" || true)
  [[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
  grep -q '^# CONFIG_BTRFS_EXPERIMENTAL is not set$' "$config" ||
    die "CONFIG_BTRFS_EXPERIMENTAL is set"
  kmake bzImage
}

pack() {
  local name stage=$work/stage
  rm -rf -- "$stage"
  mkdir -p "$stage"/{bin,dev,mnt,proc,sys,tmp}
  for name in $(busybox --list); do
    ln -s busybox "$stage/bin/$name"
  done
  install "$(command -v busybox)" "$stage/bin/busybox"
  gcc -O2 -Wall -Wextra -Werror -static -D__user= -D__EXPORTED_HEADERS__ \
    -isystem "$tree/include/uapi" -o "$stage/bin/probe" "$here/probe.c"
  install -m 755 "$here/init" "$stage/init"
  (cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

one_boot() {
  local phase=$1 raw=$work/serial-$phase.raw cpu accel
  accel=${ACCEL:-tcg}
  cpu=qemu64
  [[ $accel != kvm ]] || cpu=host
  rm -f -- "$raw"
  if [[ $accel == tcg ]]; then
    accel='tcg,thread=multi'
  fi
  timeout --kill-after=10 "${TIMEOUT:-1200}" qemu-system-x86_64 \
    -accel "$accel" -cpu "$cpu" -smp 4 -m 2G \
    -display none -monitor none -no-reboot \
    -serial "file:$raw" \
    -drive "file=$work/disk.img,if=virtio,format=raw,cache=writeback" \
    -kernel "$work/build/arch/x86/boot/bzImage" \
    -initrd "$work/initramfs.gz" \
    -append "console=ttyS0 panic=1 loglevel=7 evict.phase=$phase evict.expect=$expect evict.kernel=$kernel"
}

boot() {
  local phase status
  rm -f -- "$work/disk.img"
  truncate -s 256M "$work/disk.img"
  mkfs.btrfs -q -f --csum crc32c "$work/disk.img"
  : >"$log"
  for phase in cut check; do
    status=0
    one_boot "$phase" || status=$?
    tr -d '\r' <"$work/serial-$phase.raw" >>"$log"
    printf '\n' >>"$log"
    rm -f -- "$work/serial-$phase.raw"
    if [[ $status -eq 124 ]]; then
      die "QEMU timed out after ${TIMEOUT:-1200}s during the $phase boot, see $log"
    fi
  done
  sed -n '/^=== the guest/,$p' "$log"
  if grep -qE "$fault" "$log"; then
    grep -nE -m 1 -A 40 "$fault" "$log" >&2
    die "the kernel reported a fault, see $log"
  fi
  if grep -q '^FAIL\|^DIE ' "$log"; then
    die "a check failed, see $log"
  fi
  # Each boot prints the line. A splice of "reboot:" into it is not a pass.
  local passes
  passes=$(grep -c '^btrfs-evict-fsync test: 0 checks failed$' "$log" || true)
  [[ $passes -eq 2 ]] || die "the guest did not pass both boots, see $log"
  grep -q 'start tree-log replay' "$log" ||
    die "the check boot did not replay the tree log, see $log"
}

[[ -n ${BOOT_ONLY:-} ]] || build
[[ -z ${BUILD_ONLY:-} ]] || exit 0
pack
boot
