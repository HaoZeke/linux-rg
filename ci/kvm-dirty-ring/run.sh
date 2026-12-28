#!/usr/bin/env bash
# Builds a kernel from a patched tree and runs ci/kvm-dirty-ring/init in it
# under QEMU. The KVM of that kernel then runs a small VM, so the machine
# needs nested virtualization. Without /dev/kvm, ACCEL=tcg and the CPU model
# below emulate SVM and the guest still gets /dev/kvm.
#
#   ci/kvm-dirty-ring/run.sh TREE WORKDIR [FRAGMENT]
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves, with 0110 or
# without. The configuration is defconfig, kvm_guest.config, guest.config and
# FRAGMENT, for example debug.config. WORKDIR keeps the build and serial.log.
# From the environment come:
#
#   KERNEL     new. old is a tree without 0110
#   ACCEL      kvm. tcg emulates an AMD processor with SVM instead
#   TIMEOUT    of the guest, 3000 seconds. tcg with KASAN can need that
#   LOG        WORKDIR/serial.log
#   BUILD_ONLY 1 does not start the guest
#   BOOT_ONLY  1 takes the kernel that is in WORKDIR
set -euo pipefail

usage='usage: ci/kvm-dirty-ring/run.sh TREE WORKDIR [FRAGMENT]'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
fragment=${3:-}
log=${LOG:-$work/serial.log}
fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|Call Trace:|possible circular locking dependency|possible recursive locking|inconsistent lock state|suspicious RCU'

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

pack() {
  local name stage=$work/stage
  rm -rf -- "$stage"
  mkdir -p "$stage"/{bin,dev,proc,sys,tmp}
  for name in $(busybox --list); do
    ln -s busybox "$stage/bin/$name"
  done
  install "$(command -v busybox)" "$stage/bin/busybox"
  gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/ring" "$here/ring.c"
  install "$here/init" "$stage/init"
  (cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

# The unpatched kernel warns once in kvm_dirty_ring_push. That stack is the
# bug under test. Drop it, and keep every other fault.
scrub_old_warning() {
  awk '
    held != "" {
      if ($0 ~ /WARNING:/ && $0 ~ /kvm_dirty_ring_push/) {
        skip = 1
        held = ""
        next
      }
      print held
      held = ""
    }
    /------------\[ cut here \]------------/ && !skip {
      held = $0
      next
    }
    skip && (/^===/ || /^RESULT/ || /^ok    / || /^FAIL  / || /^\$ / ||
             /^kvm-dirty-ring/ || /---\[ end trace/) {
      if ($0 ~ /---\[ end trace/) {
        skip = 0
        next
      }
      skip = 0
    }
    skip { next }
    /WARNING:/ && /kvm_dirty_ring_push/ { skip = 1; next }
    { print }
    END { if (held != "") print held }
  '
}

boot() {
  local append="console=ttyS0 panic=1 oops=panic loglevel=5" cpu=host,migratable=no
  append+=" ring.kernel=${KERNEL:-new}"
  [[ ${ACCEL:-kvm} != tcg ]] || cpu=max,+svm,vendor=AuthenticAMD
  : >"$log.raw"
  timeout --kill-after=10 "${TIMEOUT:-3000}" qemu-system-x86_64 \
    -accel "${ACCEL:-kvm}" -cpu "$cpu" -smp 4 -m 2G \
    -display none -monitor none -no-reboot -nic none \
    -serial "file:$log.raw" \
    -kernel "$work/build/arch/x86/boot/bzImage" -initrd "$work/initramfs.gz" \
    -append "$append"
}

[[ -n ${BOOT_ONLY:-} ]] || build
[[ -z ${BUILD_ONLY:-} ]] || exit 0
pack
status=0
boot || status=$?
tr -d '\r' <"$log.raw" >"$log"
rm -- "$log.raw"
sed -n '/^=== the guest/,$p' "$log"
fault_log=$log
if [[ ${KERNEL:-new} == old ]]; then
  fault_log=$work/fault.log
  scrub_old_warning <"$log" >"$fault_log"
fi
if grep -qE "$fault" "$fault_log"; then
  grep -nE -m 1 -A 60 "$fault" "$fault_log"
  die "the kernel reported a fault, see $log"
fi
if grep -q '^FAIL' "$log"; then
  die "a check failed, see $log"
fi
grep -qx 'kvm-dirty-ring test: 0 checks failed' "$log" ||
  die "the guest did not pass (QEMU exit status $status), see $log"
