#!/usr/bin/env bash
# Builds a guest kernel from TREE and runs ci/scx-fair-wake-node/init under QEMU.
#
#   ci/scx-fair-wake-node/run.sh TREE WORKDIR [EXTRA_APPEND] [FRAGMENT]
#
# TREE is a Linux 7.4 tree with patch 0103 or without it. WORKDIR keeps the
# build, the tools and serial.log. ACCEL (kvm), TIMEOUT (600) and SKIP_BUILD (0)
# come from the environment.
set -euo pipefail

usage='usage: ci/scx-fair-wake-node/run.sh TREE WORKDIR [EXTRA_APPEND] [FRAGMENT]'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
extra_append=${3:-}
fragment=${4:-}
tools=$work/tools
log=$work/serial.log
fault='\] WARNING:|BUG:|KASAN:.* in |UBSAN:|Oops|INFO: (task|rcu|possible)|Call Trace:|possible .*deadlock|suspicious RCU|runnable task stall|sched_ext:.*disabled \((runtime error|watchdog|error|stalled)'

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
  cat -- "$here/guest.config" ${fragment:+"$fragment"} >>"$config"
  kmake olddefconfig
  dropped=$(cat -- "$here/guest.config" ${fragment:+"$fragment"} |
    grep '^CONFIG_' | grep -vxFf "$config" || true)
  [[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
  kmake bzImage vmlinux modules_prepare
}

build_tools() {
  mkdir -p "$tools"/{libbpf,bpftool,skel,module}
  make -C "$tree/tools/lib/bpf" O="$tools/libbpf" \
    OBJDIR="$tools/libbpf" DESTDIR="$tools/libbpf/install" \
    prefix= INCLUDEDIR=/include LIBDIR=/lib \
    EXTRA_CFLAGS='-O2 -fno-lto' -j"$(nproc)" \
    "$tools/libbpf/libbpf.a" install_headers >/dev/null
  make -C "$tree/tools/bpf/bpftool" OUTPUT="$tools/bpftool/" \
    EXTRA_CFLAGS='-O2 -fno-lto' EXTRA_LDFLAGS='-fno-lto' \
    -j"$(nproc)" bootstrap >/dev/null
  "$tools/bpftool/bootstrap/bpftool" btf dump file "$work/build/vmlinux" \
    format c >"$tools/skel/vmlinux.h"
  clang -O2 -g -target bpf -mcpu=v3 -D__TARGET_ARCH_x86 \
    -Wall -Wextra -Werror -Wno-unused-parameter -Wno-missing-declarations \
    -I"$tools/skel" -isystem "$tree/tools/sched_ext/include" \
    -isystem "$tools/libbpf/install/include" \
    -c "$here/fwn_probe.bpf.c" -o "$tools/skel/fwn_probe.bpf.o"
  "$tools/bpftool/bootstrap/bpftool" gen skeleton \
    "$tools/skel/fwn_probe.bpf.o" name fwn_probe >"$tools/skel/fwn_probe.skel.h"
  gcc -O2 -fno-lto -Wall -Wextra -Werror \
    -I"$tools/skel" -isystem "$tree/tools/sched_ext/include" \
    -isystem "$tools/libbpf/install/include" \
    -o "$tools/fwn-probe" "$here/fwn-probe.c" "$tools/libbpf/libbpf.a" -lelf -lz

  cp -- "$here/freqscale.c" "$tools/module/"
  printf 'obj-m := freqscale.o\n' >"$tools/module/Makefile"
  kmake M="$tools/module" KBUILD_EXTRA_SYMBOLS="$work/build/vmlinux.symvers" modules
}

pack_initramfs() {
  local name library stage=$work/stage
  rm -rf -- "$stage"
  mkdir -p "$stage"/{bin,dev,proc,sys,tmp}
  for name in $(busybox --list); do
    ln -s busybox "$stage/bin/$name"
  done
  install "$(command -v busybox)" "$stage/bin/busybox"
  install -t "$stage/bin" "$tools/fwn-probe"
  install -m 644 -t "$stage" "$tools/module/freqscale.ko"
  while read -r library; do
    install -D "$library" "$stage$library"
  done < <(ldd "$tools/fwn-probe" | awk '/=> \// {print $3} $1 ~ /^\// {print $1}' | sort -u)
  install -m 755 "$here/init" "$stage/init"
  (cd "$stage" && find . -print0 | cpio --null -o -H newc --quiet) |
    gzip -1 >"$work/initramfs.cpio.gz"
}

boot_guest() {
  local rc=0
  : >"$work/serial.raw"
  timeout --kill-after=10 "${TIMEOUT:-600}" qemu-system-x86_64 \
    -accel "${ACCEL:-kvm}" -cpu max -m 3G \
    -smp 4,sockets=2,cores=2,threads=1 \
    -object memory-backend-ram,id=m0,size=1536M \
    -object memory-backend-ram,id=m1,size=1G \
    -object memory-backend-ram,id=m2,size=512M \
    -numa node,nodeid=0,cpus=0-1,memdev=m0 \
    -numa node,nodeid=1,cpus=2-3,memdev=m1 \
    -numa node,nodeid=2,memdev=m2 \
    -numa dist,src=0,dst=1,val=20 -numa dist,src=0,dst=2,val=15 \
    -numa dist,src=1,dst=2,val=20 \
    -display none -monitor none -no-reboot -serial "file:$work/serial.raw" \
    -kernel "$work/build/arch/x86/boot/bzImage" \
    -initrd "$work/initramfs.cpio.gz" \
    -append "console=ttyS0 panic=-1 $extra_append" || rc=$?
  tr -d '\r' <"$work/serial.raw" >"$log"
  awk '/=== the guest is up ===/ {show = 1} show' "$log"
  if grep -nE "$fault" "$log" >&2; then
    die "kernel fault in guest, see $log"
  fi
  grep -q '^scx-fair-wake-node test: 0 checks failed$' "$log" ||
    die "the guest did not pass (QEMU exit status $rc), see $log"
}

[[ ${SKIP_BUILD:-0} == 1 ]] || build_kernel
build_tools
pack_initramfs
boot_guest
