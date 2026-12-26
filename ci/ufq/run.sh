#!/usr/bin/env bash
# Builds Linux with CONFIG_MQ_IOSCHED_UFQ=m, compiles linux-rg-ufq, and boots
# QEMU with an IOPS-throttled virtio-blk disk to benchmark none, mq-deadline,
# and ufq+PFQ under concurrent 4 KiB foreground reads + 128 KiB write flood,
# followed by live BPF attach/detach stress.
#
#   ci/ufq/run.sh TREE WORKDIR [FRAGMENT]...
#
# Environment variables:
#   ACCEL         kvm (default) or tcg
#   MEMORY        guest RAM (default 2G)
#   TIMEOUT       QEMU timeout in seconds (default 1800)
#   DISK_IOPS     virtio-blk total IOPS throttle (default 400)
#   BENCH_SEC     background write flood seconds per arm (default 12)
#   FG_SEC        foreground random-read seconds per arm (default 10)
#   ITERATIONS    benchmark iterations across all arms (default 3)
#   CYCLES        live attach/detach cycles (default 10)
#   PREBUILT_OUT  optional existing kernel O= directory with bzImage, vmlinux,
#                 block/ufq-iosched.ko, and drivers/scsi/scsi_debug.ko
set -euo pipefail

usage='usage: ci/ufq/run.sh TREE WORKDIR [FRAGMENT]...'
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

accel=${ACCEL:-kvm}
case "$accel" in
  kvm)
    [[ -e /dev/kvm ]] || die "/dev/kvm is missing (set ACCEL=tcg for software emulation)"
    qemu_accel=(-accel kvm -cpu host)
    ;;
  tcg)
    qemu_accel=(-accel tcg -cpu max)
    ;;
  *)
    die "unsupported ACCEL=$accel (expected kvm or tcg)"
    ;;
esac

command -v fio >/dev/null || die "fio is not installed"
command -v busybox >/dev/null || die "busybox is not installed"
command -v qemu-system-x86_64 >/dev/null || die "qemu-system-x86_64 is not installed"

kout=${PREBUILT_OUT:-$work/build}

kmake() {
  make -C "$tree" O="$kout" ARCH=x86 -s -j"$(nproc)" "$@"
}

configure() {
  local config=$kout/.config dropped sym
  kmake defconfig kvm_guest.config
  cat -- "${fragments[@]}" >>"$config"
  kmake olddefconfig
  dropped=$(grep -h '^CONFIG_' "${fragments[@]}" | grep -vxFf "$config" || true)
  [[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
  for sym in MODULE_SIG MODULE_SIG_FORCE; do
    if grep -q "^CONFIG_${sym}=" "$config"; then
      die "$sym is set"
    fi
  done
}

stage_file() {
  local src=$1 dest=$2
  [[ -e $src ]] || die "missing $src"
  mkdir -p "$(dirname -- "$dest")"
  cp -a "$(readlink -f "$src")" "$dest"
}

stage_bin() {
  local from=$1 bin lib
  bin=$(readlink -f "$from")
  stage_file "$bin" "$stage/bin/${from##*/}"
  while IFS= read -r lib; do
    case "$lib" in
      "" | linux-vdso.so*) continue ;;
    esac
    stage_file "$lib" "$stage$lib"
  done < <({ ldd "$bin" || true; } | awk '/\// { for (i = 1; i <= NF; i++) if ($i ~ /^\//) { print $i; break } }')
}

pack() {
  local name
  stage=$work/stage
  rm -rf -- "$stage"
  mkdir -p "$stage"/{bin,dev,etc,lib/modules,lib/ufq,proc,sys,tmp}
  for name in $(busybox --list); do
    ln -s busybox "$stage/bin/$name"
  done
  install "$(command -v busybox)" "$stage/bin/busybox"
  rm -f "$stage/bin/linux-rg-ufq" "$stage/bin/ufq-faulty-attach" "$stage/bin/fio"
  stage_bin "$work/ufq/linux-rg-ufq"
  stage_bin "$work/ufq/ufq-faulty-attach"
  stage_bin "$(command -v fio)"
  install -D "$work/ufq/faulty-never-dispatch.bpf.o" "$stage/lib/ufq/faulty-never-dispatch.bpf.o"
  install -D "$work/ufq/faulty-far-vtime.bpf.o" "$stage/lib/ufq/faulty-far-vtime.bpf.o"
  install -D "$work/ufq/faulty-head-starve.bpf.o" "$stage/lib/ufq/faulty-head-starve.bpf.o"
  install -D "$work/ufq/faulty-fb-starve.bpf.o" "$stage/lib/ufq/faulty-fb-starve.bpf.o"
  install -D "$work/ufq/faulty-qid-starve.bpf.o" "$stage/lib/ufq/faulty-qid-starve.bpf.o"
  if [[ -f /etc/ld.so.cache ]]; then
    cp -a /etc/ld.so.cache "$stage/etc/"
  fi
  install -D "$kout/block/ufq-iosched.ko" "$stage/lib/modules/ufq-iosched.ko"
  if [[ -s $kout/lib/crc/crc-t10dif.ko ]]; then
    install -D "$kout/lib/crc/crc-t10dif.ko" "$stage/lib/modules/crc-t10dif.ko"
  fi
  install -D "$kout/drivers/scsi/scsi_debug.ko" "$stage/lib/modules/scsi_debug.ko"
  install "$here/init" "$stage/init"
  (cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
  local iops=${DISK_IOPS:-400}
  local bench_sec=${BENCH_SEC:-12}
  local fg_sec=${FG_SEC:-10}
  local iterations=${ITERATIONS:-3}
  local cycles=${CYCLES:-10}

  rm -f "$work/disk.img"
  truncate -s 128M "$work/disk.img"
  : >"$work/serial.raw"

  timeout --kill-after=10 "${TIMEOUT:-1800}" qemu-system-x86_64 \
    "${qemu_accel[@]}" -smp 4 -m "${MEMORY:-2G}" \
    -display none -monitor none -no-reboot -serial "file:$work/serial.raw" \
    -drive "file=$work/disk.img,format=raw,if=none,id=ufqdisk,cache=writeback,aio=threads,throttling.iops-total=$iops,throttling.iops-size=16384" \
    -device "virtio-blk-pci,drive=ufqdisk,num-queues=2,queue-size=128" \
    -kernel "$kout/arch/x86/boot/bzImage" -initrd "$work/initramfs.gz" \
    -append "console=ttyS0 panic=1 oops=panic loglevel=5 ufq.bench_sec=$bench_sec ufq.fg_sec=$fg_sec ufq.iterations=$iterations ufq.cycles=$cycles"
}

if [[ -z ${PREBUILT_OUT:-} ]]; then
  configure
  kmake bzImage modules
fi
[[ -s $kout/arch/x86/boot/bzImage ]] || die "bzImage missing in $kout"
[[ -s $kout/vmlinux ]] || die "vmlinux missing in $kout"
[[ -s $kout/block/ufq-iosched.ko ]] || die "block/ufq-iosched.ko missing in $kout"
[[ -s $kout/drivers/scsi/scsi_debug.ko ]] || die "drivers/scsi/scsi_debug.ko missing in $kout"

"$repo/ufq/build" "$work/ufq" "$tree" "$kout/vmlinux"
clang -O2 -g -target bpf -mcpu=v3 -D__TARGET_ARCH_x86 -Wall -Wextra -Werror \
  -Wno-unused-parameter -Wno-missing-declarations \
  -I"$work/ufq/skel" -isystem "$work/ufq/libbpf/include" \
  -c "$here/faulty.bpf.c" -o "$work/ufq/faulty-never-dispatch.bpf.o"
clang -O2 -g -target bpf -mcpu=v3 -D__TARGET_ARCH_x86 -DFAULTY_MODE_FAR_VTIME \
  -Wall -Wextra -Werror -Wno-unused-parameter -Wno-missing-declarations \
  -I"$work/ufq/skel" -isystem "$work/ufq/libbpf/include" \
  -c "$here/faulty.bpf.c" -o "$work/ufq/faulty-far-vtime.bpf.o"
clang -O2 -g -target bpf -mcpu=v3 -D__TARGET_ARCH_x86 -DFAULTY_MODE_HEAD_STARVE \
  -Wall -Wextra -Werror -Wno-unused-parameter -Wno-missing-declarations \
  -I"$work/ufq/skel" -isystem "$work/ufq/libbpf/include" \
  -c "$here/faulty.bpf.c" -o "$work/ufq/faulty-head-starve.bpf.o"
clang -O2 -g -target bpf -mcpu=v3 -D__TARGET_ARCH_x86 -DFAULTY_MODE_FB_STARVE \
  -Wall -Wextra -Werror -Wno-unused-parameter -Wno-missing-declarations \
  -I"$work/ufq/skel" -isystem "$work/ufq/libbpf/include" \
  -c "$here/faulty.bpf.c" -o "$work/ufq/faulty-fb-starve.bpf.o"
clang -O2 -g -target bpf -mcpu=v3 -D__TARGET_ARCH_x86 -DFAULTY_MODE_QID_STARVE \
  -Wall -Wextra -Werror -Wno-unused-parameter -Wno-missing-declarations \
  -I"$work/ufq/skel" -isystem "$work/ufq/libbpf/include" \
  -c "$here/faulty.bpf.c" -o "$work/ufq/faulty-qid-starve.bpf.o"
gcc -O2 -Wall -Wextra -Werror -isystem "$work/ufq/libbpf/include" \
  -o "$work/ufq/ufq-faulty-attach" "$here/faulty-attach.c" \
  "$work/ufq/libbpf/libbpf.a" -lelf -lz
pack

status=0
boot || status=$?
tr -d '\r' <"$work/serial.raw" >"$log"
sed -n '/^=== the guest ===/,$p' "$log"
if grep -qE "$fault" "$log"; then
  grep -nE -m 1 -A 60 "$fault" "$log"
  die "the kernel reported a fault, see $log"
fi
grep -qx 'ufq test: 0 checks failed' "$log" ||
  die "the guest did not pass (QEMU exit status $status), see $log"
