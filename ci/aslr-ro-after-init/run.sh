#!/usr/bin/env bash
# Builds a small kernel from the patched tree and runs ci/aslr-ro-after-init/init
# in it under QEMU.
#
#   ci/aslr-ro-after-init/run.sh TREE WORKDIR
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves. The
# configuration is defconfig, kvm_guest.config and guest.config. WORKDIR keeps
# the build and serial.log. ACCEL (kvm) and TIMEOUT (300 seconds) come from
# the environment. Set SKIP_BUILD=1 to reuse an existing WORKDIR/build/arch/x86/boot/bzImage.
set -euo pipefail

usage='usage: ci/aslr-ro-after-init/run.sh TREE WORKDIR'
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

# add PROGRAM: a program with its shared libraries
add() {
  local lib from
  from=$1
  if [[ $from != /* ]]; then
    from=$(PATH=$PATH:/usr/sbin:/sbin command -v "$from") || die "there is no $1"
  fi
  rm -f "$stage/bin/$(basename "$from")"
  install -D "$from" "$stage/bin/$(basename "$from")"
  { ldd "$from" || true; } | grep -o '/[^ ]*' | while read -r lib; do
    install -D "$lib" "$stage$lib"
  done
}

pack() {
  local name
  stage=$work/stage
  rm -rf -- "$stage"
  mkdir -p "$stage"/{bin,dev,etc,proc,sys,tmp}
  for name in $(busybox --list); do
    ln -s busybox "$stage/bin/$name"
  done
  install "$(command -v busybox)" "$stage/bin/busybox"
  gcc -O2 -Wall -Wextra -Werror "$here/probe.c" -o "$work/probe"
  add "$work/probe"
  as --32 "$here/probe32.S" -o "$work/probe32.o"
  ld -m elf_i386 -s "$work/probe32.o" -o "$work/probe32"
  install -D "$work/probe32" "$stage/bin/probe32"
  install "$here/init" "$stage/init"
  (cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
  : >"$work/serial.raw"
  timeout --kill-after=10 "${TIMEOUT:-300}" qemu-system-x86_64 \
    -accel "${ACCEL:-kvm}" -cpu max -smp 2 -m 1G \
    -display none -monitor none -no-reboot -serial "file:$work/serial.raw" \
    -kernel "$work/build/arch/x86/boot/bzImage" -initrd "$work/initramfs.gz" \
    -append "console=ttyS0 panic=1 oops=panic loglevel=5"
}

if [[ ${SKIP_BUILD:-0} != 1 ]]; then
  build
fi
pack
status=0
boot || status=$?
tr -d '\r' <"$work/serial.raw" >"$log"
sed -n '/^=== the guest/,$p' "$log"
if grep -qE "$fault" "$log"; then
  grep -nE -m 1 -A 60 "$fault" "$log"
  die "the kernel reported a fault, see $log"
fi
grep -qx 'aslr-ro-after-init test: 0 checks failed' "$log" ||
  die "the guest did not pass (QEMU exit status $status), see $log"
