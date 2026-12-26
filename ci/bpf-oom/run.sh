#!/usr/bin/env bash
# Builds a kernel from the tree, linux-rg-oomd with it, and runs
# ci/bpf-oom/guest under QEMU: once without a policy, and once with it.
#
#   ci/bpf-oom/run.sh TREE WORKDIR
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves. The
# configuration is defconfig, kvm_guest.config and guest.config. WORKDIR keeps
# the build, before.log and after.log. ROUNDS (10), ACCEL (kvm) and TIMEOUT
# (1200 seconds) of a guest come from the environment. A tree without 0088 has
# no hook for the policy, and only the first guest runs.
set -euo pipefail

usage='usage: ci/bpf-oom/run.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd -- "$here/../.." && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
stage=$work/stage
hook=0
[[ ! -e $tree/mm/bpf_oom.c ]] || hook=1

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

build_programs() {
  local include=$work/oomd/libbpf/include
  "$repo/oomd/build" "$work/oomd" "$tree" "$work/build/vmlinux"
  clang -O2 -g -target bpf -mcpu=v3 -D__TARGET_ARCH_x86 -Wall -Werror -Wno-missing-declarations \
    -I"$work/oomd/skel" -isystem "$include" \
    -c "$here/refused.bpf.c" -o "$work/oomd/refused.bpf.o"
  gcc -O2 -Wall -Wextra -Werror -isystem "$include" -o "$work/oomd/refused" \
    "$here/refused.c" "$work/oomd/libbpf/libbpf.a" -lelf -lz
}

install_bin() {
  local from=$1 lib
  install -D "$from" "$stage/bin/${from##*/}"
  { ldd "$from" || true; } | grep -o '/[^ ]*' | while read -r lib; do
    install -D "$lib" "$stage$lib"
  done
}

pack() {
  local name
  rm -rf -- "$stage"
  mkdir -p "$stage"/{bin,dev,proc,sys,tmp}
  for name in $(busybox --list); do
    ln -s busybox "$stage/bin/$name"
  done
  install "$(command -v busybox)" "$stage/bin/busybox"
  # The names tell the two apart in the kernel log.
  gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/seat-app" "$here/hog.c"
  cp -- "$stage/bin/seat-app" "$stage/bin/agent-worker"
  install_bin "$(command -v setfattr)"
  install_bin "$(command -v getfattr)"
  if ((hook)); then
    install_bin "$work/oomd/linux-rg-oomd"
    install_bin "$work/oomd/refused"
    install -m644 "$work/oomd/refused.bpf.o" "$stage/refused.bpf.o"
  fi
  install "$here/guest" "$stage/init"
  (cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

# boot NAME POLICY: runs the guest and checks NAME.log
boot() {
  local raw=$work/$1.raw log=$work/$1.log status=0
  : >"$raw"
  timeout --kill-after=10 "${TIMEOUT:-1200}" qemu-system-x86_64 \
    -accel "${ACCEL:-kvm}" -cpu max -smp 2 -m 1G \
    -display none -monitor none -no-reboot -nic none -serial "file:$raw" \
    -kernel "$work/build/arch/x86/boot/bzImage" -initrd "$work/initramfs.gz" \
    -append "console=ttyS0 panic=1 oops=panic loglevel=4 log_buf_len=16M policy=$2 rounds=${ROUNDS:-10}" ||
    status=$?
  tr -d '\r' <"$raw" >"$log"
  sed -n '/^=== the guest/,$p' "$log"
  grep -qx 'bpf-oom test: 0 checks failed' "$log" ||
    die "the guest did not pass (QEMU exit status $status), see $log"
}

build
((!hook)) || build_programs
pack
boot before none
((!hook)) || boot after oomd
