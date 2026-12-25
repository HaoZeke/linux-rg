#!/usr/bin/env bash
# Builds the series of this checkout twice, with 0084 and without it, and runs
# ci/diag-owner-only/guest on both kernels under QEMU.
#
#   ci/diag-owner-only/run.sh WORKDIR SRCDEST
#
# WORKDIR keeps the build, before.log and after.log. SRCDEST holds the kernel
# tarball. ACCEL (kvm or tcg), MEMORY (1G) and TIMEOUT (300 seconds) come from
# the environment.
set -euo pipefail

usage='usage: ci/diag-owner-only/run.sh WORKDIR SRCDEST'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd -- "$here/../.." && pwd)
mkdir -p -- "${1:?$usage}" "${2:?$usage}"
work=$(cd -- "$1" && pwd)
srcdest=$(cd -- "$2" && pwd)
patch=$repo/0084-net-owner-only-sock-diag-and-proc-net.patch
fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|Call Trace:'

die() {
  printf 'FAIL: %s\n' "$1" >&2
  exit 1
}

kmake() {
  make -C "$tree" O="$build" ARCH=x86 -s -j"$(nproc)" "$@"
}

configure() {
  local config=$build/.config dropped
  mkdir -p -- "$build"
  kmake defconfig kvm_guest.config
  cat -- "$here/guest.config" >>"$config"
  kmake olddefconfig
  dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$config" || true)
  [[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
}

add() {
  local from lib
  from=$(PATH=$PATH:/usr/sbin:/sbin command -v "$1") || die "missing $1"
  rm -f "$stage/bin/$1"
  install -D "$from" "$stage/bin/$1"
  { ldd "$from" || true; } | grep -o '/[^ ]*' | while read -r lib; do
    install -D "$lib" "$stage$lib"
  done
}

pack() {
  local name
  stage=$work/stage
  rm -rf -- "$stage"
  mkdir -p "$stage"/{bin,dev,etc,proc,run,sys,tmp,var}
  for name in $(busybox --list); do
    ln -s busybox "$stage/bin/$name"
  done
  rm -f "$stage/bin/busybox"
  install "$(command -v busybox)" "$stage/bin/busybox"
  for name in ip ss; do
    add "$name"
  done
  gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/probe" "$here/probe.c"
  install -m 755 "$here/guest" "$stage/init"
  (cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
  local mode=$1 log=$2 status=0
  : >"$work/serial.raw"
  timeout --kill-after=10 "${TIMEOUT:-300}" qemu-system-x86_64 \
    -accel "${ACCEL:-kvm}" -cpu max -smp 2 -m "${MEMORY:-1G}" \
    -display none -monitor none -no-reboot -nic none \
    -serial "file:$work/serial.raw" \
    -kernel "$build/arch/x86/boot/bzImage" -initrd "$work/initramfs.gz" \
    -append "console=ttyS0 panic=1 oops=panic loglevel=5 mode=$mode" || status=$?
  tr -d '\r' <"$work/serial.raw" >"$log"
  printf '\n##### mode %s 0084\n' "$mode"
  sed -n '/^=== the guest/,$p' "$log"
  if grep -qE "$fault" "$log"; then
    grep -nE -m 1 -A 60 "$fault" "$log"
    die "the kernel reported a fault, see $log"
  fi
  ! grep -qE '^FAIL ' "$log" || die "a check failed, see $log"
  grep -qx 'diag-owner-only test: 0 checks failed' "$log" ||
    die "the guest did not finish (QEMU exit status $status), see $log"
}

[[ ${ACCEL:-kvm} != kvm || -c /dev/kvm ]] || die "this run needs /dev/kvm"

"$repo/scripts/linux-rg-ci-replay" "$srcdest" "$work/replay"
tree=$(printf '%s\n' "$work"/replay/linux-*)
build=$work/build
configure
kmake bzImage
pack
boot after "$work/after.log"

command patch -d "$tree" -Rp1 -F0 --batch <"$patch"
kmake bzImage
boot before "$work/before.log"
