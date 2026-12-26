#!/usr/bin/env bash
# Builds a kernel from the patched tree and runs ci/drm-dmem-cgroup/init in it
# under QEMU: once as it is, and once with the fair policy of the GPU scheduler,
# which drm.weight needs.
#
#   ci/drm-dmem-cgroup/run.sh TREE WORKDIR
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves. The
# configuration is defconfig, kvm_guest.config and guest.config. WORKDIR keeps
# the build and the logs, serial-default.log and serial-fair.log. ACCEL (kvm) and
# TIMEOUT (900 seconds for each boot) come from the environment.
set -euo pipefail

usage='usage: ci/drm-dmem-cgroup/run.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
stage=$work/stage
fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|Call Trace:|possible (circular|recursive)'

die() {
  printf 'FAIL: %s\n' "$1" >&2
  exit 1
}

kmake() {
  make -C "$tree" O="$work/build" ARCH=x86 -s -j"$(nproc)" "$@"
}

build() {
  local config=$work/build/.config line option
  kmake defconfig kvm_guest.config
  cat -- "$here/guest.config" >>"$config"
  kmake olddefconfig
  while IFS= read -r line; do
    grep -qxF -- "$line" "$config" && continue
    option=${line#CONFIG_}
    option=${option%%=*}
    if grep -rqE --include='Kconfig*' "^(menu)?config $option\$" "$tree"; then
      die "this option did not survive olddefconfig: $line"
    fi
    printf 'this tree has no CONFIG_%s\n' "$option"
  done < <(grep '^CONFIG_' "$here/guest.config")
  kmake bzImage modules
  rm -rf -- "$work/fixture"
  cp -r -- "$here" "$work/fixture"
  kmake M="$work/fixture/modules" W=1 modules
}

pack() {
  local name
  rm -rf -- "$stage"
  mkdir -p "$stage"/{bin,dev,etc,modules,proc,sys,tmp}
  for name in $(busybox --list); do
    ln -s busybox "$stage/bin/$name"
  done
  install "$(command -v busybox)" "$stage/bin/busybox"
  kmake INSTALL_MOD_PATH="$stage" INSTALL_MOD_STRIP=1 modules_install
  cp -- "$work"/fixture/modules/mock_*.ko "$stage/modules"
  kmake INSTALL_HDR_PATH="$work/headers" headers_install
  gcc -O2 -Wall -Wextra -Werror -static -idirafter "$work/headers/include" \
    -o "$stage/bin/gpu-load" "$here/gpu-load.c"
  install "$here/init" "$stage/init"
  (cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

# boot NAME KERNEL-ARGUMENT...
boot() {
  local log=$work/serial-$1.log status=0
  shift
  : >"$work/serial.raw"
  timeout --kill-after=10 "${TIMEOUT:-900}" qemu-system-x86_64 \
    -accel "${ACCEL:-kvm}" -cpu max -smp 4 -m 2G \
    -display none -monitor none -no-reboot -nic none \
    -serial "file:$work/serial.raw" \
    -kernel "$work/build/arch/x86/boot/bzImage" -initrd "$work/initramfs.gz" \
    -append "console=ttyS0 panic=1 oops=panic loglevel=5 log_buf_len=4M $*" ||
    status=$?
  tr -d '\r' <"$work/serial.raw" >"$log"
  sed -n '/^=== the guest/,$p' "$log"
  # One of the KUnit tests of drm_sched warns when a job takes less than its
  # duration. The mock GPU does that after a late timer, so a slow guest has it
  # with and without the patch.
  sed '/WARNING: .*tests\/tests_scheduler\.c:/,/end trace/d' "$log" >"$work/checked.log"
  if grep -qE "$fault" "$work/checked.log"; then
    grep -nE -m 1 -A 60 "$fault" "$work/checked.log"
    printf 'FAIL: the kernel reported a fault, see %s\n' "$log" >&2
    failed=1
  fi
  grep -qxE 'drm-dmem-cgroup test, policy [12]: 0 checks failed' "$log" && return
  printf 'FAIL: the guest did not pass (QEMU exit status %s), see %s\n' "$status" "$log" >&2
  failed=1
}

build
pack
failed=0
boot default
boot fair gpu_sched.sched_policy=2
exit "$failed"
