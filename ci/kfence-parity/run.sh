#!/usr/bin/env bash
# Build the patched Linux 7.4 tree, compile mm/kfence/core.o at W=1, boot the
# kernel in QEMU with kfence.skip_no_merge=1 and kfence.interval_jitter_pct=25,
# and verify zero SLAB_NO_MERGE (cred_jar) KFENCE allocations under stress plus
# non-constant jittered inter-sample intervals.
#
#   ci/kfence-parity/run.sh TREE WORKDIR SRCDEST
#
# ACCEL=kvm (the default) uses /dev/kvm. ACCEL=tcg boots without it.
set -euo pipefail
export LC_ALL=C

usage='usage: ci/kfence-parity/run.sh TREE WORKDIR SRCDEST'
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}"
work=$(cd -- "$2" && pwd)
mkdir -p -- "${3:?$usage}"
srcdest=$(cd -- "$3" && pwd)
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)

die() {
  printf 'FAIL: %s\n' "$1" >&2
  exit 1
}

for tool in busybox qemu-system-x86_64 cpio gcc; do
  command -v "$tool" >/dev/null || die "$tool is missing"
done
case ${ACCEL:-kvm} in
  kvm)
    [[ -e /dev/kvm ]] || die "this run needs /dev/kvm"
    qemu_cpu=( -accel kvm -cpu host )
    ;;
  tcg)
    qemu_cpu=( -accel tcg -cpu max )
    ;;
  *)
    die "ACCEL must be kvm or tcg"
    ;;
esac

bash "$tree/scripts/linux-rg-ci-replay" "$srcdest" "$work/replay"
src=$(printf '%s\n' "$work/replay"/linux-*)
[[ -d $src ]] || die "no kernel tree in $work/replay"

kmake() {
  make -C "$src" O="$work/build" ARCH=x86 -s -j"$(nproc)" "$@"
}

mkdir -p -- "$work/build"
kmake defconfig kvm_guest.config
cat -- "$here/guest.config" >>"$work/build/.config"
kmake olddefconfig
dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$work/build/.config" || true)
[[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
grep -qx '# CONFIG_SLAB_MERGE_DEFAULT is not set' "$work/build/.config" ||
  die "CONFIG_SLAB_MERGE_DEFAULT stayed enabled"

# Verify the patched object compiles cleanly with W=1.
kmake prepare
rm -f -- "$work/build/mm/kfence/core.o"
kmake W=1 mm/kfence/core.o 2>&1 | tee "$work/w1.log"
[[ ! -s $work/w1.log ]] || die "make W=1 mm/kfence/core.o printed warnings"
echo "ok: make W=1 mm/kfence/core.o printed nothing"
kmake bzImage

stage=$work/stage
rm -rf -- "$stage"
mkdir -p -- "$stage"/{bin,dev,proc,sys}
install -- "$(command -v busybox)" "$stage/bin/busybox"
for applet in sh mount grep poweroff; do
  ln -s busybox "$stage/bin/$applet"
done
gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/probe" "$here/probe.c"
install -m755 -- "$here/init" "$stage/init"
(cd -- "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"

raw=$work/serial.raw
log=$work/serial.log
: >"$raw"
status=0
timeout --kill-after=10 "${TIMEOUT:-240}" qemu-system-x86_64 \
  "${qemu_cpu[@]}" -smp 2 -m 1G \
  -display none -monitor none -no-reboot -nic none \
  -serial "file:$raw" \
  -kernel "$work/build/arch/x86/boot/bzImage" -initrd "$work/initramfs.gz" \
  -append "console=ttyS0,115200 panic=1 oops=panic loglevel=5 kfence.sample_interval=40 kfence.deferrable=0 kfence.skip_no_merge=1 kfence.interval_jitter_pct=25 kfence_probe_enforce=1 kfence_probe_check_modes=1" || status=$?
tr -d '\r' <"$raw" >"$log"
grep '^kfence:' "$log" || true

fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|Call Trace:'
if grep -qE "$fault" "$log"; then
  grep -nE -m 1 -A 40 "$fault" "$log" >&2
  die "the kernel reported a fault, see $log"
fi
grep -q '^kfence: version Linux version 7\.4\.' "$log" ||
  die "the guest is not Linux 7.4 (QEMU status $status)"
if grep -q '^kfence: FAIL' "$log"; then
  die "a check failed, see $log"
fi
if ! grep -qx 'kfence: ok' "$log" || ! grep -qx 'kfence: probe_status 0' "$log"; then
  die "the probe did not finish cleanly (QEMU status $status)"
fi

echo "ok: kfence.skip_no_merge=1 excluded SLAB_NO_MERGE caches and interval_jitter_pct=25 jittered sampling"
