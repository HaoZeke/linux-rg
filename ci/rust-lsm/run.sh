#!/usr/bin/env bash
# Builds a kernel with Rust from the patched tree and runs ci/rust-lsm/init in
# it under QEMU: once with the module, and once with an lsm= that leaves it out.
#
#   ci/rust-lsm/run.sh TREE WORKDIR
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves. The
# configuration is defconfig, kvm_guest.config and guest.config. WORKDIR keeps
# the build, serial.log and serial-absent.log. ACCEL (kvm) and TIMEOUT (300
# seconds) of a guest come from the environment. rustc, bindgen and busybox are
# those of the host.
set -euo pipefail

usage='usage: ci/rust-lsm/run.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|Call Trace:|rust_kernel: panicked'
others=landlock,lockdown,yama,integrity,bpf,warp

die() {
  printf 'FAIL: %s\n' "$1" >&2
  exit 1
}

kmake() {
  make -C "$tree" O="$work/build" ARCH=x86 -s -j"$(nproc)" "$@"
}

build() {
  local config=$work/build/.config dropped
  kmake rustavailable
  kmake defconfig kvm_guest.config
  cat -- "$here/guest.config" >>"$config"
  kmake olddefconfig
  dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$config" || true)
  [[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
  kmake bzImage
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
  gcc -static -O2 -Wall -Wextra -Werror -o "$stage/bin/probe" "$here/probe.c"
  install "$here/init" "$stage/init"
  (cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

# boot NAME ARGUMENT...: runs the guest and checks NAME.log
boot() {
  local raw=$work/$1.raw log=$work/$1.log status=0
  shift
  : >"$raw"
  timeout --kill-after=10 "${TIMEOUT:-300}" qemu-system-x86_64 \
    -accel "${ACCEL:-kvm}" -cpu max -smp 2 -m 1G \
    -display none -monitor none -no-reboot -serial "file:$raw" \
    -kernel "$work/build/arch/x86/boot/bzImage" -initrd "$work/initramfs.gz" \
    -append "console=ttyS0 panic=1 oops=panic loglevel=5 $*" || status=$?
  tr -d '\r' <"$raw" >"$log"
  sed -n '/^=== the guest/,$p' "$log"
  if grep -qE "$fault" "$log"; then
    grep -nE -m 1 -A 60 "$fault" "$log"
    die "the kernel reported a fault, see $log"
  fi
  grep -qx 'rust-lsm test: 0 checks failed' "$log" ||
    die "the guest did not pass (QEMU exit status $status), see $log"
}

build
pack
boot serial
boot serial-absent "lsm=$others" rust_lsm_test=absent
