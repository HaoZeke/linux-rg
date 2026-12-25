#!/usr/bin/env bash
# Builds a kernel from the patched tree and runs ci/irq-timing/init in it under
# QEMU, which presses a key twice per second.
#
#   ci/irq-timing/run.sh TREE WORKDIR
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves. The
# configuration is defconfig, kvm_guest.config and guest.config. WORKDIR keeps
# the build and serial.log. ACCEL (kvm) and TIMEOUT (300 seconds) of the guest
# come from the environment. The programs top, ps, vmstat and htop are those of
# the host.
set -euo pipefail

usage='usage: ci/irq-timing/run.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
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
  cat -- "$here/guest.config" >>"$config"
  kmake olddefconfig
  dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$config" || true)
  [[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
  kmake bzImage
}

# add PROGRAM: a program of the host with its libraries
add() {
  local lib from
  from=$(command -v "$1") || die "there is no $1"
  rm -f "$stage/bin/$1"
  install -D "$from" "$stage/bin/$1"
  { ldd "$from" || true; } | grep -o '/[^ ]*' | while read -r lib; do
    install -D "$lib" "$stage$lib"
  done
}

pack() {
  local name lib
  stage=$work/stage
  rm -rf -- "$stage"
  mkdir -p "$stage"/{bin,dev,etc,proc,sys,tmp}
  for name in $(busybox --list); do
    ln -s busybox "$stage/bin/$name"
  done
  install "$(command -v busybox)" "$stage/bin/busybox"
  for name in top ps vmstat htop; do add "$name"; done
  # htop draws on a vt100, and top without a terminal takes dumb.
  for name in v/vt100 d/dumb; do
    lib=/usr/share/terminfo/$name
    [[ -e $lib ]] || lib=/lib/terminfo/$name
    install -D -m 644 "$lib" "$stage/lib/terminfo/$name"
  done
  gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/perf-open" "$here/perf-open.c"
  install "$here/init" "$stage/init"
  (cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

press_keys() {
  while echo 'sendkey a'; do sleep 0.5; done 2>/dev/null
}

boot() {
  : >"$work/serial.raw"
  timeout --kill-after=10 "${TIMEOUT:-300}" qemu-system-x86_64 \
    -accel "${ACCEL:-kvm}" -cpu max -smp 2 -m 1G \
    -display none -monitor stdio -no-reboot -serial "file:$work/serial.raw" \
    -kernel "$work/build/arch/x86/boot/bzImage" -initrd "$work/initramfs.gz" \
    -append "console=ttyS0 panic=1 oops=panic loglevel=5" \
    < <(press_keys) >"$work/monitor.log"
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
grep -qx 'irq-timing test: 0 checks failed' "$log" ||
  die "the guest did not pass (QEMU exit status $status), see $log"
