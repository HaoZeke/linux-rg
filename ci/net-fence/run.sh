#!/usr/bin/env bash
# Builds a kernel from the patched tree, linux-rg-fence with it, and runs the
# attacks of ci/net-fence/guest in it under QEMU.
#
#   ci/net-fence/run.sh TREE WORKDIR [FRAGMENT]...
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves. The
# configuration is defconfig, kvm_guest.config, guest.config and the fragments.
# WORKDIR keeps the build and serial.log. MEMORY (2G), TIMEOUT (900 seconds)
# and ACCEL (kvm) of the guest come from the environment.
#
# The tools that attack are those of the host: iw, wireless-tools, hostapd,
# tcpdump, iproute2 and libnl-utils.
set -euo pipefail

usage='usage: ci/net-fence/run.sh TREE WORKDIR [FRAGMENT]...'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd -- "$here/../.." && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
shift 2
fragments=("$here/guest.config" "$@")
log=$work/serial.log
# As in scripts/linux-rg-boot-test: what the kernel prints about a fault.
fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|Call Trace:'

die() {
  printf 'FAIL: %s\n' "$1" >&2
  exit 1
}

kmake() {
  make -C "$tree" O="$work/build" ARCH=x86 -s -j"$(nproc)" "$@"
}

configure() {
  local config=$work/build/.config dropped
  kmake defconfig kvm_guest.config
  cat -- "${fragments[@]}" >>"$config"
  kmake olddefconfig
  dropped=$(grep -h '^CONFIG_' "${fragments[@]}" | grep -vxFf "$config" || true)
  [[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
}

# add PROGRAM: a program of the host with its libraries
add() {
  local lib from
  from=$(PATH=$PATH:/usr/sbin:/sbin command -v "$1") || die "there is no $1"
  install -D "$from" "$stage/bin/${1##*/}"
  { ldd "$from" || true; } | grep -o '/[^ ]*' | while read -r lib; do
    install -D "$lib" "$stage$lib"
  done
}

pack() {
  local name
  stage=$work/stage
  rm -rf -- "$stage"
  mkdir -p "$stage"/{bin,dev,etc,proc,run,sys,tmp,var}
  for name in $(busybox --list); do
    ln -s busybox "$stage/bin/$name"
  done
  install "$(command -v busybox)" "$stage/bin/busybox"
  for name in iw iwconfig iwgetid iwlist iwevent hostapd tcpdump ip genl-ctrl-list \
    "$work/fence/linux-rg-fence"; do
    rm -f "$stage/bin/${name##*/}"
    add "$name"
  done
  gcc -O2 -Wall -Wextra -Werror -static -I"$repo/net-fence" \
    -o "$stage/bin/probe" "$here/probe.c"
  gcc -O2 -Wall -Wextra -Werror -I"$repo/net-fence" -isystem "$work/fence/libbpf/include" \
    -o "$work/fence/bt-live" "$repo/net-fence/bt-live.c" \
    "$work/fence/libbpf/libbpf.a" -lelf -lz
  add "$work/fence/bt-live"
  install -Dm644 "$work/fence/skel/bluetooth.bpf.o" "$stage/lib/bluetooth.bpf.o"
  printf '%s\n' interface=wlan0 driver=nl80211 ssid=fence-net hw_mode=g channel=6 \
    >"$stage/etc/ap.conf"
  install "$here/guest" "$stage/init"
  kmake INSTALL_MOD_PATH="$stage" INSTALL_MOD_STRIP=1 modules_install
  (cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
  : >"$work/serial.raw"
  timeout --kill-after=10 "${TIMEOUT:-900}" qemu-system-x86_64 \
    -accel "${ACCEL:-kvm}" -cpu max -smp 4 -m "${MEMORY:-2G}" \
    -display none -monitor none -no-reboot -serial "file:$work/serial.raw" \
    -kernel "$work/build/arch/x86/boot/bzImage" -initrd "$work/initramfs.gz" \
    -append "console=ttyS0 panic=1 oops=panic loglevel=5"
}

configure
kmake bzImage modules
"$repo/net-fence/build" "$work/fence" "$tree" "$work/build/vmlinux"
pack
status=0
boot || status=$?
tr -d '\r' <"$work/serial.raw" >"$log"
sed -n '/^=== the guest/,$p' "$log"
if grep -qE "$fault" "$log"; then
  grep -nE -m 1 -A 60 "$fault" "$log"
  die "the kernel reported a fault, see $log"
fi
grep -qx 'net-fence test: 0 checks failed' "$log" ||
  die "the guest did not pass (QEMU exit status $status), see $log"
