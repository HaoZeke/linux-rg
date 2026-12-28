#!/usr/bin/env bash
# Builds a kernel from a patched tree and runs
# ci/kvm-ioeventfd-post-write/init in it under QEMU. The KVM of that kernel then
# runs a small VM, so the machine needs nested virtualization.
#
#   ci/kvm-ioeventfd-post-write/run.sh TREE WORKDIR [FRAGMENT]
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves, with 0107 or
# without. The configuration is defconfig, kvm_guest.config, guest.config and
# FRAGMENT, for example debug.config. WORKDIR keeps the build and serial.log.
# From the environment come:
#
#   KERNEL     new. old is a tree without 0107
#   PARTS      all, or count, checks, race and speed with commas
#   NUMBER     of doorbells in each measurement, 10000
#   ACCEL      kvm. tcg emulates an AMD processor with SVM instead
#   TIMEOUT    of the guest, 900 seconds. tcg with KASAN can need more
#   SECONDS_NR time of the race, 20
#   ROUNDS     of each measurement of the speed, 15
#   LOG        WORKDIR/serial.log
#   BUILD_ONLY 1 does not start the guest
#   BOOT_ONLY  1 takes the kernel that is in WORKDIR
set -euo pipefail

usage='usage: ci/kvm-ioeventfd-post-write/run.sh TREE WORKDIR [FRAGMENT]'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
fragment=${3:-}
log=${LOG:-$work/serial.log}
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
  gcc -O2 -Wall -Wextra -Werror -static -pthread -o "$stage/bin/doorbell" \
    "$here/doorbell.c"
  install "$here/init" "$stage/init"
  (cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
  local append="console=ttyS0 panic=1 oops=panic loglevel=5" cpu=host,migratable=no
  append+=" bell.kernel=${KERNEL:-new} bell.parts=${PARTS:-all}"
  append+=" bell.number=${NUMBER:-10000} bell.seconds=${SECONDS_NR:-20} bell.rounds=${ROUNDS:-15}"
  [[ ${ACCEL:-kvm} != tcg ]] || cpu=max,+svm,vendor=AuthenticAMD
  : >"$log.raw"
  timeout --kill-after=10 "${TIMEOUT:-900}" qemu-system-x86_64 \
    -accel "${ACCEL:-kvm}" -cpu "$cpu" -smp 4 -m 2G \
    -display none -monitor none -no-reboot -nic none \
    -serial "file:$log.raw" \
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
grep -qx 'kvm-ioeventfd-post-write test: 0 checks failed' "$log" ||
  die "the guest did not pass (QEMU exit status $status), see $log"
