#!/usr/bin/env bash
# Builds a kernel from a patched tree and runs ci/gup-fast-batch/init in it
# under QEMU.
#
#   ci/gup-fast-batch/run.sh TREE WORKDIR [FRAGMENT]
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves, with 0102 or
# without. The configuration is defconfig, kvm_guest.config, guest.config and
# FRAGMENT, for example debug.config. WORKDIR keeps the build and serial.log.
# From the environment come:
#
#   KERNEL     new. old is a tree without 0102, which takes page by page
#   PARTS      all, or write, splice, partial, race and speed with commas
#   ACCEL      kvm. Without /dev/kvm, tcg works
#   CPU        max
#   TIMEOUT    of the guest, 900 seconds. tcg with KASAN can need more
#   SECONDS_NR time of each of the two race loads, 20
#   ROUNDS     of each measurement of the speed, 15
#   LOG        WORKDIR/serial.log
#   BUILD_ONLY 1 does not start the guest
#   BOOT_ONLY  1 takes the kernel that is in WORKDIR
set -euo pipefail

usage='usage: ci/gup-fast-batch/run.sh TREE WORKDIR [FRAGMENT]'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
fragment=${3:-}
log=${LOG:-$work/serial.log}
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

pack() {
  local name stage=$work/stage
  rm -rf -- "$stage"
  mkdir -p "$stage"/{bin,dev,proc,sys,tmp}
  for name in $(busybox --list); do
    ln -s busybox "$stage/bin/$name"
  done
  install "$(command -v busybox)" "$stage/bin/busybox"
  gcc -O2 -Wall -Wextra -Werror -static -pthread -o "$stage/bin/gup-load" \
    "$here/gup-load.c"
  gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/console-drain" \
    "$here/console-drain.c"
  install "$here/init" "$stage/init"
  (cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
  local append="console=ttyS0 panic=1 oops=panic loglevel=5"
  append+=" gup.kernel=${KERNEL:-new} gup.parts=${PARTS:-all}"
  append+=" gup.seconds=${SECONDS_NR:-20} gup.rounds=${ROUNDS:-15}"
  truncate -s 64M "$work/disk.img"
  : >"$log.raw"
  timeout --kill-after=10 "${TIMEOUT:-900}" qemu-system-x86_64 \
    -accel "${ACCEL:-kvm}" -cpu "${CPU:-max}" -smp 4 -m 2G \
    -display none -monitor none -no-reboot -nic none \
    -serial "file:$log.raw" \
    -drive "file=$work/disk.img,format=raw,if=virtio,snapshot=on" \
    -kernel "$work/build/arch/x86/boot/bzImage" -initrd "$work/initramfs.gz" \
    -append "$append"
}

[[ -n ${BOOT_ONLY:-} ]] || build
[[ -z ${BUILD_ONLY:-} ]] || exit 0
pack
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
grep -qx 'gup-fast-batch test: 0 checks failed' "$log" ||
  die "the guest did not pass (QEMU exit status $status), see $log"
