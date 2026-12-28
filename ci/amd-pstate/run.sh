#!/usr/bin/env bash
# Builds a kernel from the patched tree and boots it under QEMU.
#
#   ci/amd-pstate/run.sh TREE WORKDIR
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves. The
# configuration is defconfig, kvm_guest.config and guest.config. A recorder
# is linked into amd-pstate.c for this boot only. It is not part of the
# package patch. WORKDIR keeps the build and the serial logs. ACCEL (kvm)
# and TIMEOUT (300 seconds) come from the environment.
set -euo pipefail

usage='usage: ci/amd-pstate/run.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|Call Trace:'
accel=${ACCEL:-kvm}

die() {
  printf 'FAIL: %s\n' "$1" >&2
  exit 1
}

if [[ $accel == kvm && ! -c /dev/kvm ]]; then
  die '/dev/kvm is missing'
fi

kmake() {
  make -C "$tree" O="$work/build" ARCH=x86 -s -j"$(nproc)" "$@"
}

build() {
  local config=$work/build/.config dropped
  cp -- "$here/amd-pstate-synthetic.c" "$tree/drivers/cpufreq/amd-pstate-synthetic.c"
  if ! grep -q 'amd-pstate-synthetic.c' "$tree/drivers/cpufreq/amd-pstate.c"; then
    patch -Np1 -F0 -d "$tree" < "$here/synthetic.hook.patch"
  fi
  kmake defconfig kvm_guest.config
  cat -- "$here/guest.config" >>"$config"
  kmake olddefconfig
  dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$config" || true)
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
  gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/console-drain" \
    "$here/console-drain.c"
  install "$here/init" "$stage/init"
  (cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot_one() {
  local tag=$1 extra=$2 raw append
  raw=$work/$tag.raw
  # No "keep": the early console and ttyS0 would both write this UART and
  # drop bytes of the later results. Early lines stay in the ring buffer
  # and are printed again when the real console is registered.
  append="earlyprintk=serial,ttyS0,115200 console=ttyS0,115200 panic=1 oops=panic loglevel=8 ignore_loglevel ${extra}"
  : >"$raw"
  printf '+ qemu-system-x86_64 -accel %s -cpu qemu64 -append %q\n' "$accel" "$append"
  set +e
  timeout --kill-after=15 "${TIMEOUT:-300}" qemu-system-x86_64 \
    -accel "$accel" -cpu qemu64 -smp 2 -m 512M \
    -display none -monitor none -no-reboot -nic none \
    -serial "file:$raw" \
    -kernel "$work/build/arch/x86/boot/bzImage" -initrd "$work/initramfs.gz" \
    -append "$append"
  local status=$?
  set -e
  tr -d '\r' <"$raw" >"$work/$tag.log"
  printf 'qemu_exit=%s\n' "$status" >>"$work/$tag.log"
}

require_lines() {
  local log=$1 line
  shift
  for line in "$@"; do
    grep -F -q -- "$line" "$log" || die "missing [$line] in $log"
  done
}

build
pack
boot_one initcall ""
boot_one cmdline "amd_prefcore"

for tag in initcall cmdline; do
  sed -n '/amd-pstate synthetic:/p;/Malformed early option/p;/=== the guest/p' "$work/$tag.log"
  if grep -qE "$fault" "$work/$tag.log"; then
    grep -nE -m 1 -A 40 "$fault" "$work/$tag.log"
    die "the kernel reported a fault in $tag, see $work/$tag.log"
  fi
done

require_lines "$work/initcall.log" \
  'amd-pstate synthetic: adjust min=46 des=46 max=46' \
  'amd-pstate synthetic: resume min=46 des=46 max=46' \
  'amd-pstate synthetic: prefcore NULL ret=-22' \
  'amd-pstate synthetic: 0 checks failed' \
  '=== the guest done'
require_lines "$work/cmdline.log" \
  "Malformed early option 'amd_prefcore'" \
  'amd-pstate synthetic: 0 checks failed' \
  '=== the guest done'
echo 'amd-pstate guest: passed'
