#!/usr/bin/env bash
# Builds a kernel from the patched tree and runs ci/snapbpf/init in it under
# QEMU, with the working set on a virtio disk.
#
#   ci/snapbpf/run.sh TREE WORKDIR
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves. The
# configuration is defconfig, kvm_guest.config and guest.config. WORKDIR keeps
# the build, the disk image and serial.log. ACCEL (kvm) and TIMEOUT (900
# seconds) come from the environment. SKIP_BUILD=1 uses a bzImage already in
# WORKDIR/build. REBUILD=1 links that tree again without reconfiguring it.
set -euo pipefail

usage='usage: ci/snapbpf/run.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd -- "$here/../.." && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
log=$work/serial.log
fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|Call Trace:'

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
  cat -- "$here/guest.config" >>"$config"
  kmake olddefconfig
  dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$config" || true)
  [[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
  kmake bzImage
}

install_bin() {
  local from=$1 lib
  install -D "$from" "$stage/bin/${from##*/}"
  { ldd "$from" || true; } | grep -o '/[^ ]*' | while read -r lib; do
    install -D "$lib" "$stage$lib"
  done
}

pack() {
  local name
  stage=$work/stage
  "$repo/tools/snapbpf/build" "$work/snapbpf-out" "$tree" "$work/build/vmlinux"
  rm -rf -- "$stage"
  mkdir -p "$stage"/{bin,dev,etc,proc,sys,tmp,disk}
  for name in $(busybox --list); do
    ln -s busybox "$stage/bin/$name"
  done
  install "$(command -v busybox)" "$stage/bin/busybox"
  install_bin "$work/snapbpf-out/snapbpf"
  gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/willneed-probe" \
    "$here/willneed-probe.c"
  gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/snap-load" \
    "$here/snap-load.c"
  install "$here/init" "$stage/init"
  (cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
  truncate -s 512M "$work/disk.img"
  mkfs.ext4 -F -q "$work/disk.img"
}

boot() {
  : >"$work/serial.raw"
  timeout --kill-after=20 "${TIMEOUT:-900}" qemu-system-x86_64 \
    -accel "${ACCEL:-kvm}" -cpu max -smp 2 -m 2G \
    -display none -monitor none -no-reboot -nic none \
    -serial "file:$work/serial.raw" \
    -drive "file=$work/disk.img,if=virtio,format=raw" \
    -kernel "$work/build/arch/x86/boot/bzImage" -initrd "$work/initramfs.gz" \
    -append "console=ttyS0 panic=1 oops=panic loglevel=5"
}

if [[ ${REBUILD:-0} == 1 ]]; then
  kmake bzImage
elif [[ ${SKIP_BUILD:-0} != 1 ]]; then
  build
fi
[[ -f $work/build/arch/x86/boot/bzImage ]] || die "no bzImage in $work/build"
pack
status=0
boot || status=$?
tr -d '\r' <"$work/serial.raw" >"$log"
sed -n '/^=== the guest/,$p' "$log"
if grep -qE "$fault" "$log"; then
  grep -nE -m 1 -A 60 "$fault" "$log"
  die "the kernel reported a fault, see $log"
fi
if [[ ${REQUIRE_PASS:-1} == 1 ]]; then
  grep -qx 'snapbpf test: 0 checks failed' "$log" ||
    die "the guest did not pass (QEMU exit status $status), see $log"
fi
