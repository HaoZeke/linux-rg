#!/usr/bin/env bash
# Builds a kernel from a patched tree and runs ci/mglru-fg/init in it under
# QEMU.
#
#   ci/mglru-fg/run.sh TREE WORKDIR [FRAGMENT]
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves, with 0097 or
# without. The configuration is defconfig, kvm_guest.config, guest.config and
# FRAGMENT, for example debug.config. WORKDIR keeps the build and serial.log.
# From the environment come:
#
#   KERNEL     new. old is a tree without 0097: the loads run, not the checks
#   PARTS      all, or refs, zipf, rotate and stress with commas
#   ACCEL      kvm. Without /dev/kvm, tcg works
#   CPU        max. With tcg, max,-erms,-fsrm copies faster
#   TIMEOUT    of the guest, 900 seconds. tcg needs more
#   WARMUP     operations of the zipf load before the measured ones, 1000000
#   OPS        measured operations of the zipf load, 1000000
#   GROUPS_NR  cgroups of the rotate load, 1500
#   SECONDS_NR time of the rotate and of the stress load, 20
#   DISK       the disk image, WORKDIR/disk.img. Two kernels can share one
#   BUILD_ONLY 1 does not start the guest
#   BOOT_ONLY  1 takes the kernel that is in WORKDIR
set -euo pipefail

usage='usage: ci/mglru-fg/run.sh TREE WORKDIR [FRAGMENT]'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
fragment=${3:-}
image=${DISK:-$work/disk.img}
log=$work/serial.log
fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|Call Trace:|possible .*deadlock|suspicious RCU|vmstat_refresh:|page dumped'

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
  dropped=$(cat -- "$here/guest.config" ${fragment:+"$fragment"} |
    grep '^CONFIG_' | grep -vxFf "$config" || true)
  [[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
  kmake bzImage
}

# Two files for the page cache. They are not sparse, so a read needs the disk.
disk() {
  local files=$work/files
  [[ ! -f $image ]] || return 0
  mkdir -p "$files"
  head -c 512M /dev/urandom >"$files/blob"
  head -c 32M /dev/urandom >"$files/small"
  mke2fs -q -t ext4 -d "$files" "$image.tmp" 700M
  rm -r -- "$files"
  mv -- "$image.tmp" "$image"
}

pack() {
  local name stage=$work/stage
  rm -rf -- "$stage"
  mkdir -p "$stage"/{bin,data,dev,proc,sys,tmp}
  for name in $(busybox --list); do
    ln -s busybox "$stage/bin/$name"
  done
  install "$(command -v busybox)" "$stage/bin/busybox"
  gcc -O2 -Wall -Wextra -Werror -static -pthread -o "$stage/bin/fg-load" \
    "$here/fg-load.c" -lm
  install "$here/init" "$stage/init"
  (cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

# The disk takes 4000 reads a second, so that a miss in the page cache costs
# the same on every machine. The guest writes to a snapshot of it.
boot() {
  local append="console=ttyS0 panic=1 oops=panic loglevel=5"
  append+=" fg.kernel=${KERNEL:-new} fg.parts=${PARTS:-all}"
  append+=" fg.warmup=${WARMUP:-1000000} fg.ops=${OPS:-1000000}"
  append+=" fg.groups=${GROUPS_NR:-1500} fg.seconds=${SECONDS_NR:-20}"
  : >"$work/serial.raw"
  timeout --kill-after=10 "${TIMEOUT:-900}" qemu-system-x86_64 \
    -accel "${ACCEL:-kvm}" -cpu "${CPU:-max}" -smp 4 -m 2G \
    -display none -monitor none -no-reboot -nic none \
    -serial "file:$work/serial.raw" \
    -drive "file=$image,format=raw,if=virtio,snapshot=on,throttling.iops-read=4000" \
    -kernel "$work/build/arch/x86/boot/bzImage" -initrd "$work/initramfs.gz" \
    -append "$append"
}

[[ -n ${BOOT_ONLY:-} ]] || build
[[ -z ${BUILD_ONLY:-} ]] || exit 0
disk
pack
status=0
boot || status=$?
tr -d '\r' <"$work/serial.raw" >"$log"
sed -n '/^=== the guest/,$p' "$log"
if grep -qE "$fault" "$log"; then
  grep -nE -m 1 -A 60 "$fault" "$log"
  die "the kernel reported a fault, see $log"
fi
if grep -q '^FAIL' "$log"; then
  die "a check failed, see $log"
fi
grep -qx 'mglru-fg test: 0 checks failed' "$log" ||
  die "the guest did not pass (QEMU exit status $status), see $log"
