#!/usr/bin/env bash
# Builds a Linux 7.4 guest kernel + minimal sched_ext throttle probe and runs
# ci/scx-idle-accounting/init under QEMU.
#
#   ci/scx-idle-accounting/run.sh TREE WORKDIR [EXTRA_APPEND] [FRAGMENT]
#
# TREE is the source tree (base 7.4 or patched by scripts/linux-rg-ci-replay).
# WORKDIR keeps the build, tools, and serial.log. ACCEL (kvm), MEMORY (1G),
# SMP (4), TIMEOUT (180), and SKIP_BUILD (0) come from the environment.
set -euo pipefail

usage='usage: ci/scx-idle-accounting/run.sh TREE WORKDIR [EXTRA_APPEND] [FRAGMENT]'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
extra_append=${3:-}
fragment=${4:-}
log=$work/serial.log
fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu|possible)|Call Trace:|possible .*deadlock|suspicious RCU|scx_bpf_error|runnable task stall|sched_ext:.*disabled \((runtime error|watchdog|error|stalled)'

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
  kmake bzImage vmlinux
}

build_tools() {
  local tools=$work/tools
  local vmlinux=$work/build/vmlinux
  mkdir -p "$tools"/{libbpf,bpftool,skel}

  if [[ ! -f $tools/libbpf/libbpf.a || ! -f $tools/libbpf/install/include/bpf/libbpf.h ]]; then
    make -C "$tree/tools/lib/bpf" O="$tools/libbpf" \
      OBJDIR="$tools/libbpf" DESTDIR="$tools/libbpf/install" \
      prefix= INCLUDEDIR=/include LIBDIR=/lib \
      EXTRA_CFLAGS='-O2 -fno-lto' -j"$(nproc)" \
      "$tools/libbpf/libbpf.a" install_headers >/dev/null
  fi

  if [[ ! -x $tools/bpftool/bootstrap/bpftool ]]; then
    make -C "$tree/tools/bpf/bpftool" OUTPUT="$tools/bpftool/" \
      EXTRA_CFLAGS='-O2 -fno-lto' EXTRA_LDFLAGS='-fno-lto' \
      -j"$(nproc)" bootstrap >/dev/null
  fi

  "$tools/bpftool/bootstrap/bpftool" btf dump file "$vmlinux" format c \
    >"$tools/skel/vmlinux.h"

  clang -O2 -g -target bpf -mcpu=v3 -D__TARGET_ARCH_x86 \
    -Wall -Wextra -Werror -Wno-unused-parameter -Wno-missing-declarations \
    -I"$tools/skel" -isystem "$tree/tools/sched_ext/include" \
    -isystem "$tools/libbpf/install/include" \
    -c "$here/scx_throttle_probe.bpf.c" \
    -o "$tools/skel/scx_throttle_probe.bpf.o"

  "$tools/bpftool/bootstrap/bpftool" gen skeleton \
    "$tools/skel/scx_throttle_probe.bpf.o" \
    name scx_throttle_probe_bpf >"$tools/skel/scx_throttle_probe.skel.h"

  gcc -O2 -fno-lto -Wall -Wextra -Werror \
    -I"$tools/skel" -isystem "$tree/tools/sched_ext/include" \
    -isystem "$tools/libbpf/install/include" \
    -o "$tools/scx_throttle_probe" \
    "$here/scx_throttle_probe.c" "$tools/libbpf/libbpf.a" -lelf -lz

  gcc -O2 -Wall -Wextra -Werror -pthread -static -o "$tools/probe" "$here/probe.c"
}

pack_initramfs() {
  local name library stage=$work/stage
  local tools=$work/tools
  rm -rf -- "$stage"
  mkdir -p "$stage"/{bin,dev,proc,sys,tmp}
  for name in $(busybox --list); do
    ln -s busybox "$stage/bin/$name"
  done
  install "$(command -v busybox)" "$stage/bin/busybox"
  install -t "$stage/bin" "$tools/scx_throttle_probe" "$tools/probe"
  while read -r library; do
    [[ -n $library ]] || continue
    install -D "$library" "$stage$library"
  done < <(ldd "$tools/scx_throttle_probe" | awk '/=> \// {print $3} $1 ~ /^\// {print $1}' | sort -u)
  install -m 755 "$here/init" "$stage/init"
  (cd "$stage" && find . -print0 | cpio --null -o -H newc --quiet) |
    gzip -1 >"$work/initramfs.cpio.gz"
}

boot_guest() {
  local append rc=0
  append="console=ttyS0 panic=-1 clocksource=hpet tsc=unstable no-kvmclock"
  if [[ -n $extra_append ]]; then
    append="$append $extra_append"
  fi
  : >"$work/serial.raw"
  timeout --kill-after=10 "${TIMEOUT:-180}" qemu-system-x86_64 \
    -accel "${ACCEL:-kvm}" -cpu max -smp "${SMP:-4}" -m "${MEMORY:-1G}" \
    -display none -monitor none -no-reboot -serial "file:$work/serial.raw" \
    -kernel "$work/build/arch/x86/boot/bzImage" \
    -initrd "$work/initramfs.cpio.gz" \
    -append "$append" || rc=$?
  tr -d '\r' <"$work/serial.raw" >"$log"
  awk '/=== the guest is up ===/ {show = 1} show' "$log"
  if grep -qE "$fault" "$log"; then
    grep -nE "$fault" "$log" | head -n 30 >&2
    die "kernel fault in guest, see $log"
  fi
  if ! grep -q '^scx-idle-accounting test: 0 checks failed$' "$log"; then
    die "the guest did not pass (QEMU exit status $rc), see $log"
  fi
}

if [[ ${SKIP_BUILD:-0} != 1 ]]; then
  build_kernel
fi
build_tools
pack_initramfs
boot_guest
