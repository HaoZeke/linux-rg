#!/usr/bin/env bash
# Builds a kernel from a source tree and runs ci/erofs-dontcache/init in it
# under QEMU, with an LZ4 and an uncompressed EROFS image of the same file.
#
#   ci/erofs-dontcache/run.sh TREE WORKDIR [FRAGMENT]
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves, or the same
# without 0100, to compare with. The configuration is defconfig,
# kvm_guest.config, guest.config and FRAGMENT, for example debug.config. WORKDIR
# keeps the build and the log. From the environment come:
#
#   ACCEL      kvm. Without /dev/kvm, tcg works, and is about 10 times slower
#   CPU        max. With tcg, max,-erms,-fsrm copies faster
#   TIMEOUT    of the guest, 600 seconds. tcg and KASAN need more
#   IMAGES     the directory of the images, WORKDIR/images. Two runs can share it
#   SIZE       MiB of the file in the images, when they are made. 1024
#   PARTS      checks,speed
#   ROUNDS     how often speed reads each image in both ways, 1
#   FIRST      cached, or dontcache to begin with that way
#   MIXED      seconds of the reads in both ways at once, 5
#   LOG        WORKDIR/serial.log
#   BUILD_ONLY 1 does not start the guest
#   BOOT_ONLY  1 takes the kernel that is in WORKDIR
set -euo pipefail

usage='usage: ci/erofs-dontcache/run.sh TREE WORKDIR [FRAGMENT]'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
fragment=${3:-}
images=${IMAGES:-$work/images}
log=${LOG:-$work/serial.log}
fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|Call Trace:|possible .*deadlock|suspicious RCU|\] erofs.*(error|failed|corrupt)'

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
  kmake bzImage modules
}

# The images as block devices, and both again as files in ext4.
pack_images() {
  [[ ! -f $images/ext4.img ]] || return 0
  rm -rf -- "$images"
  mkdir -p "$images"/{root,files}
  "$work/erofs-read" gen "$images/root/data" "${SIZE:-1024}"
  sha256sum <"$images/root/data" | cut -d' ' -f1 >"$images/sum"
  mkfs.erofs --quiet --all-root -zlz4 "$images/files/lz4.erofs" "$images/root"
  mkfs.erofs --quiet --all-root "$images/files/plain.erofs" "$images/root"
  du -m --apparent-size "$images/files"/*
  rm -r -- "$images/root"
  mke2fs -q -t ext4 -d "$images/files" "$images/ext4.tmp" "$((${SIZE:-1024} * 5 / 2))M"
  mv -- "$images/ext4.tmp" "$images/ext4.img"
}

pack() {
  local name stage=$work/stage
  rm -rf -- "$stage"
  mkdir -p "$stage"/{bin,dev,proc,sys,tmp,mnt}
  for name in $(busybox --list); do
    ln -s busybox "$stage/bin/$name"
  done
  install "$(command -v busybox)" "$stage/bin/busybox"
  install "$work/erofs-read" "$stage/bin/erofs-read"
  install -m 644 "$images/sum" "$stage/sum"
  install "$here/init" "$stage/init"
  kmake modules_install INSTALL_MOD_PATH="$stage" INSTALL_MOD_STRIP=1
  (cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
  local image drives=()
  for image in files/lz4.erofs files/plain.erofs ext4.img; do
    drives+=(-drive "file=$images/$image,format=raw,if=virtio,snapshot=on")
  done
  : >"$log.raw"
  timeout --kill-after=10 "${TIMEOUT:-600}" qemu-system-x86_64 \
    -accel "${ACCEL:-kvm}" -cpu "${CPU:-max}" -smp 2 -m 2G \
    -display none -monitor none -no-reboot -nic none \
    -serial "file:$log.raw" "${drives[@]}" \
    -kernel "$work/build/arch/x86/boot/bzImage" -initrd "$work/initramfs.gz" \
    -append "console=ttyS0 panic=1 oops=panic loglevel=5 test.parts=${PARTS:-checks,speed} test.rounds=${ROUNDS:-1} test.first=${FIRST:-cached} test.mixed=${MIXED:-5}"
}

gcc -O2 -Wall -Wextra -Werror -static -pthread -o "$work/erofs-read" "$here/erofs-read.c"
pack_images
if [[ -z ${BOOT_ONLY:-} ]]; then
  build
  pack
fi
[[ -z ${BUILD_ONLY:-} ]] || exit 0
status=0
boot || status=$?
tr -d '\r' <"$log.raw" >"$log"
rm -- "$log.raw"
sed -n '/^=== the guest/,$p' "$log"
if grep -qE "$fault" "$log"; then
  grep -nE -m 1 -A 60 "$fault" "$log"
  die "the kernel reported a fault, see $log"
fi
if grep -q '^FAIL' "$log"; then
  die "a check failed, see $log"
fi
grep -qx 'erofs-dontcache test: 0 checks failed' "$log" ||
  die "the guest did not pass (QEMU exit status $status), see $log"
