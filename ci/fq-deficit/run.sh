#!/usr/bin/env bash
# Build a kernel from TREE and boot the deficit-refill guest.
#
#   ci/fq-deficit/run.sh TREE WORKDIR
#
# The configuration is defconfig, kvm_guest.config and guest.config.
# KASAN=1 appends kasan.config and gives the guest more memory.
# KERNEL, when set, is a bzImage to boot instead of building one.
# ACCEL is kvm or tcg. Naming kvm without /dev/kvm is a failure.
# REQUIRE_MAX_US, when set, fails a burst whose longest dequeue is
# slower than that many microseconds. FQ_CASES and FQ_FLOWS select
# a shorter guest run; the default runs every case.
set -euo pipefail

usage='usage: ci/fq-deficit/run.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|Call Trace:'
accel=${ACCEL:-kvm}
kasan=${KASAN:-0}

die() {
  printf 'FAIL: %s\n' "$1" >&2
  exit 1
}

if [[ $accel != kvm && $accel != tcg ]]; then
  die "ACCEL must be kvm or tcg"
fi
if [[ $accel == kvm && ! -c /dev/kvm ]]; then
  die '/dev/kvm is missing'
fi

kmake() {
  make -C "$tree" O="$work/build" ARCH=x86 -s -j"$(nproc)" "$@"
}

build() {
  local config=$work/build/.config dropped fragment
  if [[ -n ${KERNEL:-} ]]; then
    return 0
  fi
  kmake defconfig kvm_guest.config
  cat -- "$here/guest.config" >>"$config"
  fragment=$here/guest.config
  if [[ $kasan == 1 ]]; then
    cat -- "$here/kasan.config" >>"$config"
    fragment=$work/fragment
    cat -- "$here/guest.config" "$here/kasan.config" >"$fragment"
  fi
  kmake olddefconfig
  dropped=$(grep '^CONFIG_' "$fragment" | grep -vxFf "$config" || true)
  [[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
  kmake bzImage
}

pack() {
  local name stage=$work/stage lib
  rm -rf -- "$stage"
  mkdir -p "$stage"/{bin,dev,proc,sys,tmp}
  for name in $(busybox --list); do
    ln -s busybox "$stage/bin/$name"
  done
  install "$(command -v busybox)" "$stage/bin/busybox"
  for name in ip tc; do
    command -v "$name" >/dev/null || die "missing $name"
    install "$(command -v "$name")" "$stage/bin/$name"
    ldd "$stage/bin/$name" | grep -o '/[^ ]*' | while read -r lib; do
      install -D "$lib" "$stage$lib"
    done
  done
  if [[ -d /etc/iproute2 ]]; then
    mkdir -p "$stage/etc"
    cp -a /etc/iproute2 "$stage/etc/iproute2"
  fi
  gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/fq-burst" "$here/burst.c"
  install "$here/init" "$stage/init"
  (cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot_one() {
  local raw=$work/guest.raw kernel append extra='' mem
  if [[ -n ${KERNEL:-} ]]; then
    kernel=$KERNEL
  else
    kernel=$work/build/arch/x86/boot/bzImage
  fi
  [[ -f $kernel ]] || die "no kernel $kernel"
  if [[ -n ${FQ_CASES:-} ]]; then
    extra+=" fq.cases=${FQ_CASES}"
  fi
  if [[ -n ${FQ_FLOWS:-} ]]; then
    extra+=" fq.flows=${FQ_FLOWS}"
  fi
  if [[ $kasan == 1 ]]; then
    mem=2048M
  else
    mem=${MEMORY:-1024M}
  fi
  append="earlyprintk=serial,ttyS0,115200,keep console=ttyS0,115200 panic=1 oops=panic loglevel=8 ignore_loglevel mitigations=off${extra}"
  : >"$raw"
  printf '+ qemu-system-x86_64 -accel %s -cpu qemu64 -m %s -append %q\n' "$accel" "$mem" "$append"
  set +e
  timeout --kill-after=20 "${TIMEOUT:-600}" qemu-system-x86_64 \
    -accel "$accel" -cpu qemu64 -smp 2 -m "$mem" \
    -display none -monitor none -no-reboot -nic none \
    -serial "file:$raw" \
    -kernel "$kernel" -initrd "$work/initramfs.gz" \
    -append "$append"
  local status=$?
  set -e
  tr -d '\r' <"$raw" >"$work/guest.log"
  printf 'qemu_exit=%s\n' "$status" >>"$work/guest.log"
  [[ $status == 0 ]] || die "qemu exited $status, see $work/guest.log"
}

check_log() {
  local log=$work/guest.log line max
  if grep -qE "$fault" "$log"; then
    grep -nE -m 1 -A 40 "$fault" "$log"
    die "the kernel reported a fault, see $log"
  fi
  grep -F -q '=== the guest done' "$log" || die "the guest did not finish"
  grep -F -q 'ok fq-burst' "$log" || die "fq-burst did not pass"
  if grep -E '(^| )FAIL ' "$log"; then
    die "the guest printed FAIL"
  fi
  grep -E '^RESULT ' "$log" || die "no RESULT line"
  while IFS= read -r line; do
    case $line in
      *'mode=burst'*)
        [[ $line == *'drops=0'* ]] || die "burst dropped packets: $line"
        local backlog deq flows qdisc
        backlog=$(printf '%s\n' "$line" | sed -n 's/.*backlog=\([0-9]*\).*/\1/p')
        deq=$(printf '%s\n' "$line" | sed -n 's/.*dequeues=\([0-9]*\).*/\1/p')
        flows=$(printf '%s\n' "$line" | sed -n 's/.*flows=\([0-9]*\).*/\1/p')
        qdisc=$(printf '%s\n' "$line" | sed -n 's/.*qdisc=\([^ ]*\).*/\1/p')
        [[ -n $deq && $deq != 0 ]] || die "no traced dequeue: $line"
        if [[ -z ${FQ_FLOWS:-} ]]; then
          [[ -n $backlog && $backlog -ge 10000 ]] || die "backlog too small: $line"
        else
          [[ -n $backlog && $backlog -ge 100 ]] || die "backlog too small: $line"
        fi
        if [[ -z ${FQ_FLOWS:-} ]]; then
          [[ -n $flows && $flows -ge 6000 ]] || die "too few flows: $line"
        fi
        if [[ -n ${REQUIRE_MAX_US:-} ]]; then
          max=$(printf '%s\n' "$line" | sed -n 's/.*max_us=\([0-9]*\).*/\1/p')
          [[ -n $max && $max -le $REQUIRE_MAX_US ]] || die "dequeue slower than ${REQUIRE_MAX_US} us: $line"
        fi
        ;;
      *'mode=normal'*)
        [[ $line == *'drops=0'* ]] || die "normal traffic dropped packets: $line"
        [[ $line == *'reorder=0'* ]] || die "reordered packets: $line"
        ;;
      *'mode=drr'*)
        [[ $line == *'drops=0'* ]] || die "drr dropped packets: $line"
        local deq max
        deq=$(printf '%s\n' "$line" | sed -n 's/.*dequeues=\([0-9]*\).*/\1/p')
        [[ -n $deq && $deq != 0 ]] || die "no traced drr dequeue: $line"
        if [[ -n ${REQUIRE_MAX_US:-} ]]; then
          max=$(printf '%s\n' "$line" | sed -n 's/.*max_us=\([0-9]*\).*/\1/p')
          [[ -n $max && $max -le $REQUIRE_MAX_US ]] || die "drr dequeue slower than ${REQUIRE_MAX_US} us: $line"
        fi
        ;;
      *)
        die "unknown RESULT line: $line"
        ;;
    esac
  done < <(grep -E '^RESULT ' "$log")
  grep -E '^RESULT ' "$log"
}

build
pack
boot_one
check_log
echo 'fq-deficit guest: passed'
