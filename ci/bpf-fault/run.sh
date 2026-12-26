#!/usr/bin/env bash
# Builds a kernel from the patched tree, the programs of this directory with
# it, and runs them in it under QEMU, with 4 vCPUs.
#
#   ci/bpf-fault/run.sh TREE WORKDIR [FRAGMENT]...
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves. The
# configuration is defconfig, kvm_guest.config, guest.config and the fragments.
# WORKDIR keeps the build and serial.log. ACCEL (kvm), MEMORY (4G) and TIMEOUT
# (900 seconds) of the guest come from the environment, and so does BENCH, the
# number of runs and of rounds of fault-bench ("5 50"). With BENCH empty there
# is no benchmark.
#
# Needs clang, gcc, busybox, QEMU, pahole, and the headers of libelf and zlib.
set -euo pipefail

usage='usage: ci/bpf-fault/run.sh TREE WORKDIR [FRAGMENT]...'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}"/{build,bpftool,libbpf}
work=$(cd -- "$2" && pwd)
shift 2
fragments=("$here/guest.config" "$@")
log=$work/serial.log
warnings=(-Wall -Wextra -Werror)
# As in scripts/linux-rg-boot-test: what the kernel prints about a fault.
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
  cat -- "${fragments[@]}" >>"$config"
  kmake olddefconfig
  dropped=$(grep -h '^CONFIG_' "${fragments[@]}" | grep -vxFf "$config" || true)
  [[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
  kmake bzImage
}

programs() {
  local name bpftool=$work/bpftool/bootstrap/bpftool
  make -s -C "$tree/tools/bpf/bpftool" OUTPUT="$work/bpftool/" VMLINUX_BTF= \
    VMLINUX_H= bootstrap
  make -s -C "$tree/tools/lib/bpf" OUTPUT="$work/libbpf/" \
    DESTDIR="$work/libbpf/" prefix= "$work/libbpf/libbpf.a" install_headers
  "$bpftool" btf dump file "$work/build/vmlinux" format c >"$work/vmlinux.h"
  # BPF_PROG gives each program all arguments, also those that it leaves alone.
  clang -O2 -g -target bpf -mcpu=v3 -D__TARGET_ARCH_x86 "${warnings[@]}" \
    -Wno-unused-parameter -Wno-missing-declarations \
    -I"$work" -isystem "$work/libbpf/include" \
    -c "$here/fault.bpf.c" -o "$work/fault.bpf.o"
  "$bpftool" gen skeleton "$work/fault.bpf.o" name fault_bpf >"$work/fault.skel.h"
  for name in fault-test fault-bench; do
    gcc -O2 "${warnings[@]}" -I"$work" -isystem "$work/libbpf/include" \
      -isystem "$tree/tools/include/uapi" -o "$work/$name" "$here/$name.c" \
      "$work/libbpf/libbpf.a" -lelf -lz -lpthread
  done
}

# add PROGRAM: a program of the host with its libraries
add() {
  local lib
  install -D "$1" "$stage/bin/${1##*/}"
  { ldd "$1" || true; } | grep -o '/[^ ]*' | while read -r lib; do
    install -D "$lib" "$stage$lib"
  done
}

pack() {
  local name
  stage=$work/stage
  rm -rf -- "$stage"
  mkdir -p "$stage"/{bin,dev,etc,proc,sys,tmp,mnt/ramfs,mnt/ext2}
  for name in $(busybox --list); do
    ln -s busybox "$stage/bin/$name"
  done
  install "$(command -v busybox)" "$stage/bin/busybox"
  add "$work/fault-test"
  add "$work/fault-bench"
  printf '%s\n' "${BENCH-5 50}" >"$stage/etc/bench"
  install "$here/init" "$stage/init"
  (cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
  : >"$work/serial.raw"
  timeout --kill-after=10 "${TIMEOUT:-900}" qemu-system-x86_64 \
    -accel "${ACCEL:-kvm}" -cpu max -smp 4 -m "${MEMORY:-4G}" \
    -display none -monitor none -no-reboot -nic none \
    -serial "file:$work/serial.raw" \
    -kernel "$work/build/arch/x86/boot/bzImage" -initrd "$work/initramfs.gz" \
    -append "console=ttyS0 panic=1 oops=panic loglevel=5"
}

build
programs
pack
status=0
boot || status=$?
tr -d '\r' <"$work/serial.raw" >"$log"
sed -n '/^=== the guest/,$p' "$log"
if grep -qE "$fault" "$log"; then
  grep -nE -m 1 -A 60 "$fault" "$log"
  die "the kernel reported a fault, see $log"
fi
grep -qx 'bpf-fault test: 0 checks failed' "$log" ||
  die "the guest did not pass (QEMU exit status $status), see $log"
[[ -z ${BENCH-5 50} ]] || grep -qx 'fault-bench: done' "$log" ||
  die "the benchmark did not finish (QEMU exit status $status), see $log"
