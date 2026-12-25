#!/usr/bin/env bash
# Builds a kernel from the patched tree and runs ci/mdwe-priv-wx/init in it
# under QEMU.
#
#   ci/mdwe-priv-wx/run.sh TREE WORKDIR
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves. The
# configuration is defconfig, kvm_guest.config and guest.config. WORKDIR keeps
# the build and serial.log. ACCEL (kvm when /dev/kvm exists, else tcg) and
# TIMEOUT (300 seconds) come from the environment.
set -euo pipefail

usage='usage: ci/mdwe-priv-wx/run.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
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

pack() {
  local name stage=$work/stage
  rm -rf -- "$stage"
  mkdir -p "$stage"/{bin,dev,etc,proc,sys,tmp}
  for name in $(busybox --list); do
    ln -s busybox "$stage/bin/$name"
  done
  install "$(command -v busybox)" "$stage/bin/busybox"
  gcc -O2 -Wall -Wextra -Werror -pthread -static -o "$stage/bin/mdwe-priv-wx-test" \
    "$here/mdwe-priv-wx-test.c"
  install -m 0755 "$here/init" "$stage/init"
  (cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
  local accel=${ACCEL:-}
  if [[ -z $accel ]]; then
    if [[ -c /dev/kvm && -r /dev/kvm && -w /dev/kvm ]]; then
      accel=kvm
    else
      accel=tcg
    fi
  fi
  : >"$work/serial.raw"
  timeout --kill-after=10 "${TIMEOUT:-300}" qemu-system-x86_64 \
    -accel "$accel" -cpu max -smp 2 -m 1G \
    -display none -monitor none -no-reboot -nic none \
    -serial "file:$work/serial.raw" \
    -kernel "$work/build/arch/x86/boot/bzImage" -initrd "$work/initramfs.gz" \
    -append "console=ttyS0 panic=1 oops=panic loglevel=5"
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
grep -qx 'mdwe-priv-wx test: 0 checks failed' "$log" ||
  die "the guest did not pass (QEMU exit status $status), see $log"
