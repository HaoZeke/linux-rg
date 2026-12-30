#!/usr/bin/env bash
# Build a kernel from TREE and read virtio-blk cache_type after a reset.
#
#   ci/virtio-blk-cache-restore/run.sh TREE WORKDIR
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves, with
# 0133 or without it. The configuration is defconfig, kvm_guest.config
# and guest.config. WORKDIR keeps the build, the disk and serial.log.
# From the environment:
#
#   KERNEL    new with 0133, old without it
#   EXPECT    fixed or bug. new defaults to fixed, old to bug
#   ACCEL     kvm (the default) or tcg. tcg uses qemu64 and thread=multi
#   TRIGGER   flr (the default), s2idle, or both
#   ALARM     seconds ahead of the RTC for s2idle, default 30
#   TIMEOUT   of one boot, seconds, default 900. A timeout fails the run
#   BUILD_ONLY  1 does not start the guest
#   BOOT_ONLY   1 takes the kernel already in WORKDIR, or IMAGE
#   IMAGE     boot this bzImage and do not build
#   REPLAY_LOG    check this serial log and do not build or boot
#   REPLAY_STATUS exit status to treat as QEMU's. 124 is a timeout
#
# The guest boots with virtio-blk-pci advertising a writable write cache.
# cache_type starts as write back. The guest stores write through, then
# either resets the PCI function or enters s2idle and wakes from the RTC.
# Unpatched, cache_type reads write back afterwards. Patched, it stays
# write through. queue/write_cache stays write through either way.
set -euo pipefail

usage='usage: ci/virtio-blk-cache-restore/run.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}"
work=$(cd -- "$2" && pwd)
log=${LOG:-$work/serial.log}
kernel_kind=${KERNEL:-new}
trigger=${TRIGGER:-flr}
alarm=${ALARM:-30}
hard='KASAN:|UBSAN:|Oops:|BUG:|INFO: (task|rcu|possible|trying to register non-static key|lockdep is turned off)|\] WARNING:|possible circular locking|possible recursive locking|possible irq lock inversion|Kernel panic'

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

case $kernel_kind in
new) expect=${EXPECT:-fixed} ;;
old) expect=${EXPECT:-bug} ;;
*) die "KERNEL is new or old" ;;
esac
case $expect in
fixed | bug) ;;
*) die "EXPECT is fixed or bug" ;;
esac
case $trigger in
flr | s2idle | both) ;;
*) die "TRIGGER is flr, s2idle, or both" ;;
esac
case $alarm in
'' | *[!0-9]*) die "ALARM is a number of seconds" ;;
esac

line_no() {
	local key=$1 n
	n=$(grep -n -m 1 -F "$key" "$2" | cut -d: -f1)
	[[ -n $n ]] || die "missing line: $key"
	printf '%s\n' "$n"
}

want_after() {
	case $expect in
	fixed) printf '%s\n' 'write through' ;;
	bug) printf '%s\n' 'write back' ;;
	esac
}

check_one() {
	local line=$1 want=$2
	local got_trigger initial armed after qbefore qafter reset_ret
	local re

	re='^virtio-blk-cache: result trigger=(flr|s2idle) initial="(write back|write through)" armed="(write back|write through)" after="(write back|write through|missing)" queue_before="(write back|write through|missing)" queue_after="(write back|write through|missing)" reset_ret=(-?[0-9]+)$'
	[[ $line =~ $re ]] || die "the result line is incomplete: $line"
	got_trigger=${BASH_REMATCH[1]}
	initial=${BASH_REMATCH[2]}
	armed=${BASH_REMATCH[3]}
	after=${BASH_REMATCH[4]}
	qbefore=${BASH_REMATCH[5]}
	qafter=${BASH_REMATCH[6]}
	reset_ret=${BASH_REMATCH[7]}
	[[ $initial == 'write back' ]] ||
		die "cache_type started as $initial, want write back"
	[[ $armed == 'write through' ]] ||
		die "cache_type after the store was $armed, want write through"
	[[ $qbefore == 'write through' && $qafter == 'write through' ]] ||
		die "queue/write_cache was $qbefore then $qafter, want write through both times"
	[[ $reset_ret -eq 0 ]] ||
		die "$got_trigger returned $reset_ret, want 0"
	[[ $after == "$want" ]] ||
		die "cache_type after $got_trigger was $after, want $want"
	printf '%s\n' "$got_trigger"
}

check_log() {
	local log_path=$1 status=$2
	local want count n_guest n_lock n_kasan n_result n_probe n_dmesg n_debug n_init
	local -a lines got
	local line name

	if grep -qE "$hard" "$log_path"; then
		grep -nE -m 1 -A 40 "$hard" "$log_path" >&2 || true
		die "the kernel reported a fault, see $log_path"
	fi
	if [[ $status -eq 124 ]]; then
		die "QEMU timed out after ${TIMEOUT:-900}s, see $log_path"
	fi
	if [[ $status -ne 0 ]]; then
		die "qemu exited $status, see $log_path"
	fi
	grep -qx 'virtio-blk-cache: lockdep on' "$log_path" || die 'lockdep was off'
	grep -qx 'virtio-blk-cache: kasan on' "$log_path" || die 'kasan was off'
	grep -qx 'virtio-blk-cache: debug_locks=1' "$log_path" || die 'lockdep turned off during the run'
	grep -qx 'virtio-blk-cache: probe 0 checks failed' "$log_path" ||
		die "the probe failed, see $log_path"
	grep -qx 'virtio-blk-cache: init 0 checks failed' "$log_path" ||
		die "the guest init failed, see $log_path"
	if grep -q '^FAIL' "$log_path"; then
		die "a check failed, see $log_path"
	fi

	want=$(want_after)
	mapfile -t lines < <(grep '^virtio-blk-cache: result ' "$log_path" || true)
	if [[ $trigger == both ]]; then
		[[ ${#lines[@]} -eq 2 ]] || die "want two result lines, found ${#lines[@]}"
	else
		[[ ${#lines[@]} -eq 1 ]] || die "want one result line, found ${#lines[@]}"
	fi
	got=()
	for line in "${lines[@]}"; do
		name=$(check_one "$line" "$want") || exit 1
		got+=("$name")
	done
	if [[ $trigger == both ]]; then
		[[ ${got[0]} == s2idle && ${got[1]} == flr ]] ||
			die "want s2idle then flr, got ${got[*]}"
	else
		[[ ${got[0]} == "$trigger" ]] ||
			die "result trigger was ${got[0]}, want $trigger"
	fi

	n_guest=$(line_no '=== the guest' "$log_path")
	n_lock=$(line_no 'virtio-blk-cache: lockdep on' "$log_path")
	n_kasan=$(line_no 'virtio-blk-cache: kasan on' "$log_path")
	n_result=$(line_no 'virtio-blk-cache: result ' "$log_path")
	n_probe=$(line_no 'virtio-blk-cache: probe 0 checks failed' "$log_path")
	n_dmesg=$(line_no '=== dmesg' "$log_path")
	n_debug=$(line_no 'virtio-blk-cache: debug_locks=1' "$log_path")
	n_init=$(line_no 'virtio-blk-cache: init 0 checks failed' "$log_path")
	[[ $n_guest -lt $n_lock && $n_lock -lt $n_kasan && $n_kasan -lt $n_result &&
		$n_result -lt $n_probe && $n_probe -lt $n_dmesg &&
		$n_dmesg -lt $n_debug && $n_debug -lt $n_init ]] ||
		die "guest markers are out of order, see $log_path"

	count=$(grep -c '^virtio-blk-cache: result ' "$log_path" || true)
	echo "ok: EXPECT=$expect trigger=$trigger lines=$count after=\"$want\""
}

if [[ -n ${REPLAY_LOG:-} ]]; then
	check_log "$REPLAY_LOG" "${REPLAY_STATUS:-0}"
	exit 0
fi

jobs=${JOBS:-$(nproc)}

kmake() {
	make -C "$tree" O="$work/build" ARCH=x86 -s -j"$jobs" "$@"
}

build() {
	local config=$work/build/.config dropped
	mkdir -p -- "$work/build"
	kmake defconfig kvm_guest.config
	cat -- "$here/guest.config" >>"$config"
	kmake olddefconfig
	dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$config" || true)
	[[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
	grep -qx 'CONFIG_VIRTIO_BLK=y' "$config" || die 'CONFIG_VIRTIO_BLK is off'
	grep -qx 'CONFIG_VIRTIO_PCI=y' "$config" || die 'CONFIG_VIRTIO_PCI is off'
	grep -qx 'CONFIG_PM_SLEEP=y' "$config" || die 'CONFIG_PM_SLEEP is off'
	grep -qx 'CONFIG_SUSPEND=y' "$config" || die 'CONFIG_SUSPEND is off'
	grep -qx 'CONFIG_RTC_DRV_CMOS=y' "$config" || die 'the CMOS RTC is off'
	grep -qx 'CONFIG_KASAN=y' "$config" || die 'CONFIG_KASAN is off'
	grep -qx 'CONFIG_KASAN_GENERIC=y' "$config" || die 'generic KASAN is off'
	grep -qx 'CONFIG_PROVE_LOCKING=y' "$config" || die 'lockdep is off'
	kmake bzImage
}

pack() {
	local name stage=$work/stage
	rm -rf -- "$stage"
	mkdir -p -- "$stage"/{bin,dev,mnt,proc,sys,tmp}
	for name in $(busybox --list); do
		ln -s busybox "$stage/bin/$name"
	done
	install "$(command -v busybox)" "$stage/bin/busybox"
	gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/probe" "$here/probe.c"
	install -m 755 "$here/init" "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
	local image=$1 accel cpu status=0
	# q35 makes virtio-blk-pci a PCIe function, so sysfs reset is FLR.
	# Under TCG the IO-APIC timer check fails and the kernel panics.
	# no_timer_check skips that check. The TSC still becomes the
	# clocksource. KVM does not need the option.
	timer_arg=
	case ${ACCEL:-kvm} in
	kvm)
		[[ -r /dev/kvm && -w /dev/kvm ]] || die 'this run needs /dev/kvm'
		accel=kvm
		cpu=host
		;;
	tcg)
		accel='tcg,thread=multi'
		cpu=qemu64
		timer_arg=no_timer_check
		;;
	*)
		die 'ACCEL is tcg or kvm'
		;;
	esac
	rm -f -- "$work/disk.img"
	truncate -s 64M "$work/disk.img"
	: >"$work/serial.raw"
	# config-wce advertises a writable write cache. write-cache=on is
	# the device default, which sysfs calls write back.
	timeout --kill-after=20 "${TIMEOUT:-900}" qemu-system-x86_64 \
		-accel "$accel" -cpu "$cpu" -smp 2 -m 2G -M q35 \
		-display none -monitor none -no-reboot -nic none \
		-rtc base=utc,clock=host \
		-serial "file:$work/serial.raw" \
		-drive "if=none,id=disk0,file=$work/disk.img,format=raw,cache=writeback" \
		-device "pcie-root-port,port=0x10,chassis=1,id=rp0,bus=pcie.0" \
		-device "virtio-blk-pci,bus=rp0,disable-legacy=on,drive=disk0,config-wce=on,write-cache=on,id=vblk" \
		-kernel "$image" -initrd "$work/initramfs.gz" \
		-append "earlyprintk=serial,ttyS0,115200 console=ttyS0,115200 panic=1 oops=panic loglevel=7 tsc=reliable mitigations=off sysctl.kernel.hung_task_timeout_secs=600 ${timer_arg} virtio_blk_cache.trigger=${trigger} virtio_blk_cache.alarm=${alarm}" || status=$?
	tr -d '\r' <"$work/serial.raw" >"$log"
	rm -f -- "$work/serial.raw" "$work/disk.img"
	sed -n '/^=== the guest/,$p' "$log"
	check_log "$log" "$status"
}

for tool in busybox qemu-system-x86_64 cpio gcc timeout; do
	command -v "$tool" >/dev/null || die "$tool is missing"
done

image=${IMAGE:-}
if [[ -z ${BOOT_ONLY:-} && -z $image ]]; then
	build
	image=$work/build/arch/x86/boot/bzImage
elif [[ -z $image ]]; then
	image=$work/build/arch/x86/boot/bzImage
fi
[[ -z ${BUILD_ONLY:-} ]] || exit 0
[[ -f $image ]] || die "no kernel image at $image"
pack
boot "$image"
