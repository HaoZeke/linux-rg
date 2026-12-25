#!/usr/bin/env bash
# Builds a kernel from the tree, linux-rg-sandbox with it, and runs
# ci/sandbox/guest under QEMU. KVM only: a software guest is not this test.
#
#   ci/sandbox/run.sh TREE WORKDIR [FRAGMENT]...
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves. The
# configuration is defconfig, kvm_guest.config, guest.config and the fragments.
# WORKDIR keeps the build and serial.log. MEMORY (2G) and TIMEOUT (2400
# seconds) come from the environment.
set -euo pipefail

usage='usage: ci/sandbox/run.sh TREE WORKDIR [FRAGMENT]...'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd -- "$here/../.." && pwd)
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

[[ ${ACCEL:-kvm} == kvm ]] || die "this run is kvm only"
[[ -e /dev/kvm ]] || die "/dev/kvm is missing"

kmake() {
  make -C "$tree" O="$work/build" ARCH=x86 -s -j"$(nproc)" "$@"
}

configure() {
  local config=$work/build/.config dropped sym
  kmake defconfig kvm_guest.config
  cat -- "${fragments[@]}" >>"$config"
  kmake olddefconfig
  dropped=$(grep -h '^CONFIG_' "${fragments[@]}" | grep -vxFf "$config" || true)
  [[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
  # An enforced signature rejects the fixture, and a signature warning fails
  # the fault scan. A cpufreq driver that stays built-in is fine: the fixture
  # uses the policy that driver already published.
  for sym in MODULE_SIG MODULE_SIG_FORCE; do
    if grep -q "^CONFIG_${sym}=" "$config"; then
      die "$sym is set"
    fi
  done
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
  stage=$work/stage
  rm -rf -- "$stage"
  mkdir -p "$stage"/{bin,proc,sys,tmp}
  for name in $(busybox --list); do
    ln -s busybox "$stage/bin/$name"
  done
  install "$(command -v busybox)" "$stage/bin/busybox"
  rm -f "$stage/bin/linux-rg-sandbox" "$stage/bin/probe" \
    "$stage/bin/bash" "$stage/bin/linux-rg-ctl"
  install_bin "$work/sandbox/linux-rg-sandbox"
  install_bin "$(command -v bash)"
  # The guest has no /usr/bin/env. The host shebang cannot start there.
  sed '1s|^#!/usr/bin/env bash|#!/bin/bash|' \
    "$repo/scripts/linux-rg-ctl" >"$stage/bin/linux-rg-ctl"
  chmod 0755 "$stage/bin/linux-rg-ctl"
  gcc -O2 -Wall -Wextra -Werror -static -I"$repo/sandbox" \
    -o "$stage/bin/probe" "$here/probe.c"
  install -D "$work/fixture/rg-sandbox-fixture.ko" "$stage/fixture.ko"
  install "$here/guest" "$stage/init"
  (cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
  : >"$work/serial.raw"
  timeout --kill-after=10 "${TIMEOUT:-2400}" qemu-system-x86_64 \
    -accel kvm -cpu max -smp 2 -m "${MEMORY:-2G}" \
    -display none -monitor none -no-reboot -serial "file:$work/serial.raw" \
    -kernel "$work/build/arch/x86/boot/bzImage" -initrd "$work/initramfs.gz" \
    -append "console=ttyS0 panic=1 oops=panic loglevel=5"
}

configure
kmake bzImage
kmake headers_install INSTALL_HDR_PATH="$work/headers"
gcc -O2 -Wall -Wextra -Werror -I"$work/headers/include" -I"$repo/sandbox" \
  -o "$work/uapi-selfcheck" "$here/uapi-selfcheck.c"
"$work/uapi-selfcheck"
"$repo/sandbox/build" "$work/sandbox" "$tree" "$work/build/vmlinux"
rm -rf -- "$work/fixture"
mkdir -p "$work/fixture"
cp -- "$here/rg-sandbox-fixture.c" "$here/Kbuild" "$work/fixture/"
# The final link of an out-of-tree module needs scripts/module.lds, which
# bzImage does not build. It also reads Module.symvers. bzImage's modpost
# writes that list as vmlinux.symvers.
kmake modules_prepare
if [[ ! -s $work/build/Module.symvers ]]; then
  if [[ -s $work/build/vmlinux.symvers ]]; then
    cp -a -- "$work/build/vmlinux.symvers" "$work/build/Module.symvers"
  else
    : >"$work/build/modules.order"
    kmake KBUILD_MODULES=1 modpost
  fi
fi
[[ -s $work/build/Module.symvers ]] || die "Module.symvers was not written"
[[ -s $work/build/scripts/module.lds ]] || die "scripts/module.lds was not written"
kmake M="$work/fixture" modules
pack
status=0
boot || status=$?
tr -d '\r' <"$work/serial.raw" >"$log"
sed -n '/^=== the guest/,$p' "$log"
if grep -qE "$fault" "$log"; then
  grep -nE -m 1 -A 60 "$fault" "$log"
  die "the kernel reported a fault, see $log"
fi
grep -qx 'sandbox test: 0 checks failed' "$log" ||
  die "the guest did not pass (QEMU exit status $status), see $log"
