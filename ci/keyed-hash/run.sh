#!/usr/bin/env bash
# Build the patched Linux 7.4 tree, verify zero W=1 warnings on the patched
# files, boot it under QEMU (KVM or TCG), and run the futex and POSIX timer
# bucket collision probe with rg_keyed_kernel_hash=1 (two separate boots to
# confirm fresh per-boot randomization) and rg_keyed_kernel_hash=0.
#
#   ci/keyed-hash/run.sh TREE WORKDIR SRCDEST
#
# ACCEL=kvm (the default) uses /dev/kvm. ACCEL=tcg boots without it.
set -euo pipefail
export LC_ALL=C

usage='usage: ci/keyed-hash/run.sh TREE WORKDIR SRCDEST'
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

# Every C file touched by patch 0068 must compile cleanly at W=1.
kmake prepare
rm -f -- "$work/build/kernel/sysctl.o" \
	"$work/build/kernel/futex/core.o" \
	"$work/build/kernel/time/posix-timers.o"
kmake W=1 kernel/sysctl.o kernel/futex/core.o kernel/time/posix-timers.o 2>&1 |
	tee "$work/w1.log"
[[ ! -s $work/w1.log ]] || die "make W=1 printed warnings for patched files"
echo "ok: make W=1 kernel/sysctl.o kernel/futex/core.o kernel/time/posix-timers.o printed nothing"
kmake bzImage

stage=$work/stage
rm -rf -- "$stage"
mkdir -p -- "$stage"/{bin,dev,proc,sys}
install -- "$(command -v busybox)" "$stage/bin/busybox"
for applet in sh mount cat dmesg sed head poweroff; do
	ln -s busybox "$stage/bin/$applet"
done
gcc -O2 -Wall -Wextra -Werror -pthread -static -o "$stage/bin/probe" "$here/probe.c"
install -m755 -- "$here/init" "$stage/init"
(cd -- "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"

fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|Call Trace:'

boot_guest() {
	local tag=$1
	local extra_args=$2
	local raw="$work/serial-${tag}.raw"
	local log="$work/serial-${tag}.log"
	local status=0

	: >"$raw"
	timeout --kill-after=10 "${TIMEOUT:-180}" qemu-system-x86_64 \
		"${qemu_cpu[@]}" -smp 2 -m 1G \
		-display none -monitor none -no-reboot -nic none \
		-serial "file:$raw" \
		-kernel "$work/build/arch/x86/boot/bzImage" \
		-initrd "$work/initramfs.gz" \
		-append "console=ttyS0,115200 panic=1 oops=panic loglevel=5 $extra_args" || status=$?
	tr -d '\r' <"$raw" >"$log"
	printf '=== boot %s ===\n' "$tag"
	grep '^kh:' "$log" || true

	if grep -qE "$fault" "$log"; then
		grep -nE -m 1 -A 40 "$fault" "$log" >&2
		die "kernel fault during boot $tag, see $log"
	fi
	grep -q '^kh: version Linux version 7\.4' "$log" ||
		die "guest is not Linux 7.4 on boot $tag (QEMU status $status)"
	if grep -q '^kh: FAIL' "$log"; then
		die "probe failed on boot $tag, see $log"
	fi
	if ! grep -qx 'kh: ok' "$log" || ! grep -qx 'kh: probe_status 0' "$log"; then
		die "probe did not finish cleanly on boot $tag (QEMU status $status)"
	fi
}

boot_guest "enabled-1" "kh_expect=enabled"
boot_guest "enabled-2" "kh_expect=enabled"
boot_guest "disabled" "rg_keyed_kernel_hash=0 kh_expect=disabled"

set1=$(grep '^kh: private_futex_obs_set' "$work/serial-enabled-1.log" || true)
set2=$(grep '^kh: private_futex_obs_set' "$work/serial-enabled-2.log" || true)
[[ -n $set1 && -n $set2 ]] || die "missing private_futex_obs_set output"
if [[ $set1 == "$set2" ]]; then
	die "boot-1 and boot-2 observed identical private futex bucket sets: $set1"
fi
echo "ok: boot-to-boot bucket sets differ ($set1 vs $set2)"
echo "ok: keyed SipHash enabled by default, randomized per boot, and disabled cleanly with rg_keyed_kernel_hash=0"
