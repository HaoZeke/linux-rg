#!/usr/bin/env bash
# Builds a kernel from the patched tree and runs ci/bore-cgroup-scale/init in it
# under QEMU.
#
#   ci/bore-cgroup-scale/run.sh TREE WORKDIR [FRAGMENT]...
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves. The
# configuration is defconfig, kvm_guest.config, guest.config and the fragments.
# WORKDIR keeps the build and serial.log. ACCEL (kvm), MEMORY (1G) and TIMEOUT
# (300 seconds) of the guest come from the environment.
set -euo pipefail

usage='usage: ci/bore-cgroup-scale/run.sh TREE WORKDIR [FRAGMENT]...'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
shift 2
fragments=("$here/guest.config" "$@")
log=$work/serial.log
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

pack() {
  local stage=$work/stage name
  rm -rf -- "$stage"
  mkdir -p "$stage"/{bin,dev,proc,sys,tmp}
  for name in $(busybox --list); do
    ln -s busybox "$stage/bin/$name"
  done
  install "$(command -v busybox)" "$stage/bin/busybox"
  gcc -O2 -Wall -Wextra -Werror -static -pthread \
    -o "$stage/bin/bore-worker-vcpu-test" "$here/../bore-worker-vcpu-test.c"
  gcc -O2 -Wall -Werror -static -o "$stage/bin/guest-helper" "$here/../guest-helper.c"
  install "$here/init" "$stage/init"
  (cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
  : >"$work/serial.raw"
  timeout --kill-after=10 "${TIMEOUT:-300}" qemu-system-x86_64 \
    -accel "${ACCEL:-kvm}" -cpu max -smp 4 -m "${MEMORY:-1G}" \
    -display none -monitor none -no-reboot -serial "file:$work/serial.raw" \
    -kernel "$work/build/arch/x86/boot/bzImage" -initrd "$work/initramfs.gz" \
    -append "console=ttyS0 panic=1 oops=panic loglevel=5"
}

build
pack
status=0
boot || status=$?
tr -d '\r' <"$work/serial.raw" >"$log"
sed -n '/^=== the guest/,$p' "$log"
if grep -qE "$fault" "$log"; then
  grep -nE -m 1 -A 60 "$fault" "$log"
  die "the kernel reported a fault, see $log"
fi
grep -qx 'bore-cgroup-scale test: 0 checks failed' "$log" ||
  die "the guest did not pass (QEMU exit status $status), see $log"
