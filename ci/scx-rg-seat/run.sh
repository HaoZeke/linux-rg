#!/usr/bin/env bash
# Builds a Linux 7.4 guest kernel and scx_rg_seat, and runs
# ci/scx-rg-seat/init under QEMU.
#
#   ci/scx-rg-seat/run.sh TREE WORKDIR [EXTRA_APPEND [EXTRA_CONFIG]]
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves. WORKDIR keeps
# the build, scx_rg_seat artifacts, and serial.log. EXTRA_CONFIG is a file with
# more options for the kernel. ACCEL (kvm), MEMORY (1G),
# SMP (4), TIMEOUT (900), and SKIP_BUILD (0) come from the environment.
set -euo pipefail

usage='usage: ci/scx-rg-seat/run.sh TREE WORKDIR [EXTRA_APPEND [EXTRA_CONFIG]]'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd -- "$here/../.." && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
extra_append=${3:-}
configs=("$here/guest.config")
[[ -z ${4:-} ]] || configs+=("$(realpath -- "$4")")
log=$work/serial.log
fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|Call Trace:'

die() {
  printf 'FAIL: %s\n' "$1" >&2
  exit 1
}

kmake() {
  make -C "$tree" O="$work/build" ARCH=x86 -s -j"$(nproc)" "$@"
}

build_kernel() {
  local config=$work/build/.config dropped
  kmake defconfig kvm_guest.config
  cat -- "${configs[@]}" >>"$config"
  kmake olddefconfig
  dropped=$(grep -h '^CONFIG_' "${configs[@]}" | grep -vxFf "$config" || true)
  [[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
  kmake bzImage modules
}

install_bin() {
  local from=$1 lib
  install -D "$from" "$stage/bin/${from##*/}"
  { ldd "$from" || true; } | grep -o '/[^ ]*' | while read -r lib; do
    install -D "$lib" "$stage$lib"
  done
}

build_kspin() {
  local kdir=$work/kspin
  rm -rf -- "$kdir"
  mkdir -p "$kdir"
  cp "$here/kspin.c" "$kdir/kspin.c"
  printf 'obj-m += kspin.o\n' >"$kdir/Makefile"
  make -C "$work/build" M="$kdir" ARCH=x86 -s W=1 KCFLAGS=-Werror modules
  install -m644 "$kdir/kspin.ko" "$stage/kspin.ko"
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
  "$repo/scx/rg_seat/build" "$work/scx-rg-seat" "$tree" "$work/build/vmlinux"
  rm -f "$stage/bin/scx_rg_seat"
  install_bin "$work/scx-rg-seat/scx_rg_seat"
  kmake headers
  gcc -O2 -Wall -Wextra -Werror -static -isystem "$work/build/usr/include" \
    -o "$stage/bin/probe" "$here/probe.c"
  build_kspin
  install "$here/init" "$stage/init"
  (cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
  local append="console=ttyS0 panic=1 oops=panic loglevel=5"
  if [[ -n $extra_append ]]; then
    append="$append $extra_append"
  fi
  : >"$work/serial.raw"
  timeout --kill-after=10 "${TIMEOUT:-900}" qemu-system-x86_64 \
    -accel "${ACCEL:-kvm}" -cpu max -smp "${SMP:-4}" -m "${MEMORY:-1G}" \
    -display none -monitor none -no-reboot -serial "file:$work/serial.raw" \
    -kernel "$work/build/arch/x86/boot/bzImage" -initrd "$work/initramfs.gz" \
    -append "$append"
}

if [[ ${SKIP_BUILD:-0} != 1 ]]; then
  build_kernel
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
grep -qx 'scx-rg-seat test: 0 checks failed' "$log" ||
  die "the guest did not pass (QEMU exit status $status), see $log"
