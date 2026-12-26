#!/usr/bin/env bash
# Builds a kernel from the patched tree and runs ci/memcg-bpf-ops/init in it
# under QEMU, with the memory policy of memcg-ops/.
#
#   ci/memcg-bpf-ops/run.sh TREE WORKDIR [FRAGMENT]
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves. The
# configuration is defconfig, kvm_guest.config, guest.config and FRAGMENT, for
# example debug.config. WORKDIR keeps the build and serial.log. From the
# environment come:
#
#   ACCEL      kvm. Without /dev/kvm, tcg,thread=single works
#   CPU        max. With tcg, max,-erms,-fsrm copies faster
#   TIMEOUT    of the guest, 600 seconds. tcg needs more
#   PARTS      all, or hooks, protection, server and reclaim with commas
#   TOOLS      the tools directory of an earlier run, for a kernel without 0087.
#              The programs cannot be built from that one, and the checks that
#              need the policy do not run
#   BOOT_ONLY  1 takes the kernel and the programs that are in WORKDIR
set -euo pipefail

usage='usage: ci/memcg-bpf-ops/run.sh TREE WORKDIR [FRAGMENT]'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd -- "$here/../.." && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
fragment=${3:-}
tools=${TOOLS:-$work/tools}
log=$work/serial.log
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

# The loader, and the test of the callbacks with its own BPF program.
programs() {
  local vmlinux=$work/build/vmlinux
  "$repo/memcg-ops/build" "$tools" "$tree" "$vmlinux"
  clang -O2 -g -target bpf -mcpu=v3 -D__TARGET_ARCH_x86 -Wall -Wextra -Werror \
    -Wno-unused-parameter -Wno-missing-declarations \
    -I"$here" -I"$tools/skel" -isystem "$tools/libbpf/include" \
    -c "$here/hooks.bpf.c" -o "$tools/skel/hooks.bpf.o"
  "$tools/bpftool/bootstrap/bpftool" gen skeleton "$tools/skel/hooks.bpf.o" \
    name hooks_bpf >"$tools/skel/hooks.skel.h"
  gcc -O2 -Wall -Wextra -Werror -I"$here" -I"$tools" \
    -isystem "$tools/libbpf/include" -o "$tools/hooks-test" \
    "$here/hooks-test.c" "$tools/libbpf/libbpf.a" -lelf -lz
  gcc -O2 -Wall -Wextra -Werror -static -o "$tools/memcg-load" "$here/memcg-load.c"
}

# Two files for the page cache. They are not sparse, so a read needs the disk.
disk() {
  local files=$work/files
  [[ ! -f $work/disk.img ]] || return 0
  mkdir -p "$files"
  head -c 900M /dev/urandom >"$files/hi"
  head -c 600M /dev/urandom >"$files/lo"
  mke2fs -q -t ext4 -d "$files" "$work/disk.tmp" 2G
  rm -r -- "$files"
  mv -- "$work/disk.tmp" "$work/disk.img"
}

pack() {
  local name library stage=$work/stage
  rm -rf -- "$stage"
  mkdir -p "$stage"/{bin,data,dev,proc,sys,tmp}
  for name in $(busybox --list); do
    ln -s busybox "$stage/bin/$name"
  done
  install "$(command -v busybox)" "$stage/bin/busybox"
  install -t "$stage/bin" "$tools"/{linux-rg-memcg,hooks-test,memcg-load}
  while read -r library; do
    install -D "$library" "$stage$library"
  done < <(ldd "$tools/linux-rg-memcg" "$tools/hooks-test" | grep -o '/[^ :]*\.so[^ :]*' | sort -u)
  install "$here/init" "$stage/init"
  (cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

# The disk reads 200 MB/s, so that a miss in the page cache costs the same on
# every machine. The guest writes to a snapshot of it.
boot() {
  : >"$work/serial.raw"
  timeout --kill-after=10 "${TIMEOUT:-600}" qemu-system-x86_64 \
    -accel "${ACCEL:-kvm}" -cpu "${CPU:-max}" -smp 4 -m 3G \
    -display none -monitor none -no-reboot -nic none \
    -serial "file:$work/serial.raw" \
    -drive "file=$work/disk.img,format=raw,if=virtio,snapshot=on,throttling.bps-read=200000000" \
    -kernel "$work/build/arch/x86/boot/bzImage" -initrd "$work/initramfs.gz" \
    -append "console=ttyS0 panic=1 oops=panic loglevel=5 memcg.parts=${PARTS:-all}"
}

[[ -n ${BOOT_ONLY:-} ]] || build
[[ -n ${TOOLS:-} || -n ${BOOT_ONLY:-} ]] || programs
disk
pack
status=0
boot || status=$?
tr -d '\r' <"$work/serial.raw" >"$log"
sed -n '/^=== the guest/,$p' "$log"
if grep -qE "$fault" "$log"; then
  grep -nE -m 1 -A 60 "$fault" "$log"
  die "the kernel reported a fault, see $log"
fi
if grep -q '^FAIL' "$log"; then
  die "a check failed, see $log"
fi
grep -qx 'memcg-bpf-ops test: 0 checks failed' "$log" ||
  die "the guest did not pass (QEMU exit status $status), see $log"
