#!/usr/bin/env bash
# Builds a kernel from the patched tree and runs ci/zswap-mthp/init in it under
# QEMU.
#
#   ci/zswap-mthp/run.sh TREE WORKDIR
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves. The
# configuration is defconfig, kvm_guest.config and guest.config, and with
# DEBUG=1 also debug.config. WORKDIR keeps the build and serial.log. ACCEL
# (kvm), CPU (max), TIMEOUT (900 seconds), REGION (512 MiB) and STRESS (20
# seconds) of the guest come from the environment. BUILD=0 boots the kernel
# that an earlier run left in WORKDIR.
set -euo pipefail

usage='usage: ci/zswap-mthp/run.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
log=$work/serial.log
fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|Call Trace:'
fragments=("$here/guest.config")
[[ ${DEBUG:-0} == 0 ]] || fragments+=("$here/debug.config")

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
  cat -- "${fragments[@]}" >>"$config"
  kmake olddefconfig
  dropped=$(cat -- "${fragments[@]}" | grep '^CONFIG_' | grep -vxFf "$config" || true)
  [[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
  kmake bzImage
}

pack() {
  local name stage=$work/stage
  rm -rf -- "$stage"
  mkdir -p "$stage"/{bin,dev,proc,sys,tmp}
  for name in $(busybox --list); do
    ln -s busybox "$stage/bin/$name"
  done
  install "$(command -v busybox)" "$stage/bin/busybox"
  gcc -O2 -Wall -Wextra -Werror -pthread -static -o "$stage/bin/zswap-mthp-test" \
    "$here/zswap-mthp-test.c"
  install "$here/init" "$stage/init"
  (cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
  rm -f -- "$work"/{swap,files}.img
  truncate -s 2G "$work/swap.img" "$work/files.img"
  mkfs.ext4 -q -F "$work/files.img"
}

boot() {
  : >"$work/serial.raw"
  timeout --kill-after=10 "${TIMEOUT:-900}" qemu-system-x86_64 \
    -accel "${ACCEL:-kvm}" -cpu "${CPU:-max}" -smp 2 -m 2G \
    -display none -monitor none -no-reboot -nic none \
    -serial "file:$work/serial.raw" \
    -drive "file=$work/swap.img,format=raw,if=virtio,cache=unsafe" \
    -drive "file=$work/files.img,format=raw,if=virtio,cache=unsafe" \
    -kernel "$work/build/arch/x86/boot/bzImage" -initrd "$work/initramfs.gz" \
    -append "console=ttyS0 panic=1 oops=panic loglevel=5 zswap.enabled=1 zswap.compressor=zstd zswap_test.mb=${REGION:-512} zswap_test.stress=${STRESS:-20}"
}

[[ ${BUILD:-1} == 0 ]] || build
pack
status=0
boot || status=$?
rm -f -- "$work"/{swap,files}.img
tr -d '\r' <"$work/serial.raw" >"$log"
sed -n '/^=== the guest/,$p' "$log"
if grep -qE "$fault" "$log"; then
  grep -nE -m 1 -A 60 "$fault" "$log"
  die "the kernel reported a fault, see $log"
fi
grep -qx 'zswap-mthp test: 0 checks failed' "$log" ||
  die "the guest did not pass (QEMU exit status $status), see $log"
