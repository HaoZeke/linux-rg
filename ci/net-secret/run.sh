#!/usr/bin/env bash
# Builds the series of this checkout twice, with 0061 and without it, and runs
# ci/net-secret/guest on both kernels under KVM.
#
#   ci/net-secret/run.sh WORKDIR SRCDEST
#
# The run without the patch also has the sysctl files without the two lines
# that came with it. WORKDIR keeps the build, before.log and after.log.
# SRCDEST holds the kernel tarball. The configuration is defconfig,
# kvm_guest.config and guest.config. MEMORY (2G), TIMEOUT (300 seconds) and
# ACCEL (kvm) come from the environment.
set -euo pipefail

usage='usage: ci/net-secret/run.sh WORKDIR SRCDEST'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd -- "$here/../.." && pwd)
mkdir -p -- "${1:?$usage}" "${2:?$usage}"
work=$(cd -- "$1" && pwd)
srcdest=$(cd -- "$2" && pwd)
patch=$repo/0061-net-icmp-timestamp-and-netns-secret.patch
# As in scripts/linux-rg-boot-test: what the kernel prints about a fault.
fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|Call Trace:'

die() {
  printf 'FAIL: %s\n' "$1" >&2
  exit 1
}

kmake() {
  make -C "$tree" O="$build" ARCH=x86 -s -j"$(nproc)" "$@"
}

configure() {
  local config=$build/.config dropped
  mkdir -p -- "$build"
  kmake defconfig kvm_guest.config
  cat -- "$here/guest.config" >>"$config"
  kmake olddefconfig
  dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$config" || true)
  [[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
}

# add FILE: a program of the host with its libraries
add() {
  local lib
  install -D "$1" "$stage/bin/${1##*/}"
  { ldd "$1" || true; } | grep -o '/[^ ]*' | while read -r lib; do
    install -D "$lib" "$stage$lib"
  done
}

pack() {
  local name file
  stage=$work/stage
  rm -rf -- "$stage"
  mkdir -p "$stage"/{bin,dev,etc,proc,run,sys,tmp,usr/lib/sysctl.d,var}
  for name in $(busybox --list); do
    ln -s busybox "$stage/bin/$name"
  done
  rm -f "$stage/bin/busybox" "$stage/bin/ip"
  install "$(command -v busybox)" "$stage/bin/busybox"
  add "$(PATH=$PATH:/usr/sbin:/sbin command -v ip)"
  add /usr/lib/systemd/systemd-sysctl
  gcc -O2 -Wall -Wextra -Werror -static -pthread -o "$stage/bin/probe" "$here/probe.c"
  install "$here/guest" "$stage/init"
  for file in "$repo"/51-linux-rg-net-*.conf; do
    if [[ $1 == with ]]; then
      cat -- "$file"
    else
      sed '/^net\.ipv4\.\(icmp_timestamp_ignore_all\|ip_local_port_step_width\) = /d' "$file"
    fi >"$stage/usr/lib/sysctl.d/${file##*/}"
  done
  (cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/$1.img"
}

boot() {
  local series=$1 log=$2 status=0
  : >"$work/serial.raw"
  timeout --kill-after=10 "${TIMEOUT:-300}" qemu-system-x86_64 \
    -accel "${ACCEL:-kvm}" -cpu max -smp 4 -m "${MEMORY:-2G}" \
    -display none -monitor none -no-reboot -nic none \
    -serial "file:$work/serial.raw" \
    -kernel "$build/arch/x86/boot/bzImage" -initrd "$work/$series.img" \
    -append "console=ttyS0 panic=1 oops=panic loglevel=5 series=$series" || status=$?
  tr -d '\r' <"$work/serial.raw" >"$log"
  printf '\n##### series %s 0061\n' "$series"
  sed -n '/^=== the guest/,$p' "$log"
  if grep -qE "$fault" "$log"; then
    grep -nE -m 1 -A 60 "$fault" "$log"
    die "the kernel reported a fault, see $log"
  fi
  ! grep -qE '^FAIL ' "$log" || die "a check failed, see $log"
  grep -qx 'net secret test: 0 checks failed' "$log" ||
    die "the guest did not finish (QEMU exit status $status), see $log"
}

[[ ${ACCEL:-kvm} != kvm || -c /dev/kvm ]] || die "this run needs /dev/kvm"

"$repo/scripts/linux-rg-ci-replay" "$srcdest" "$work/replay"
tree=$(printf '%s\n' "$work"/replay/linux-*)
build=$work/build
configure
kmake bzImage
pack with
# The kernel of the package has to pass before the comparison means anything.
boot with "$work/after.log"

command patch -d "$tree" -Rp1 -F0 --batch <"$patch"
kmake bzImage
pack without
boot without "$work/before.log"
