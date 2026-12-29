#!/usr/bin/env bash
# Build a kernel from TREE and remount an XFS filesystem after shutdown.
#
#   ci/xfs-shutdown-remount/run.sh TREE WORKDIR
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves, with
# 0127 or without it. The configuration is defconfig, kvm_guest.config
# and guest.config. WORKDIR keeps the build, the disk and serial.log.
# From the environment:
#
#   KERNEL    new with 0127, old without it
#   EXPECT    fixed or bug. new defaults to fixed, old to bug
#   ACCEL     tcg (the default) or kvm. tcg uses qemu64 and thread=multi
#   TIMEOUT   of one boot, seconds, default 900. A timeout fails the run
#   BUILD_ONLY  1 does not start the guest
#   BOOT_ONLY   1 takes the kernel already in WORKDIR, or IMAGE
#   IMAGE     boot this bzImage and do not build
#   REPLAY_LOG    check this serial log and do not build or boot
#   REPLAY_STATUS exit status to treat as QEMU's. 124 is a timeout
#
# The guest mounts XFS on virtio-blk, writes one dirty page, shuts the
# filesystem down, and checks that a later write returns EIO. It then
# calls mount(2) the way mount -o remount,ro and mount -o remount,rw do.
# Unpatched, remount,ro returns -EIO and the mount stays rw. Patched,
# remount,ro succeeds and the mount is ro, and remount,rw returns -EIO
# while the mount stays ro.
set -euo pipefail

usage='usage: ci/xfs-shutdown-remount/run.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}"
work=$(cd -- "$2" && pwd)
log=${LOG:-$work/serial.log}
kernel_kind=${KERNEL:-new}
hard='KASAN:|UBSAN:|Oops:|BUG:|INFO: (task|rcu|possible|trying to register non-static key|lockdep is turned off)|\] WARNING:|possible circular locking|possible recursive locking|possible irq lock inversion'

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

line_no() {
	local key=$1 n
	n=$(grep -n -m 1 -F "$key" "$2" | cut -d: -f1)
	[[ -n $n ]] || die "missing line: $key"
	printf '%s\n' "$n"
}

check_log() {
	local log_path=$1 status=$2
	local line shutdown_ret shutdown_errno write_ret write_errno
	local ro_ret ro_errno ro_flag rw_ret rw_errno rw_flag
	local n_guest n_lock n_kasan n_result n_probe n_dmesg n_debug n_init
	local re count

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
	grep -qx 'xfs-shutdown-remount: lockdep on' "$log_path" || die 'lockdep was off'
	grep -qx 'xfs-shutdown-remount: kasan on' "$log_path" || die 'kasan was off'
	grep -qx 'xfs-shutdown-remount: debug_locks=1' "$log_path" || die 'lockdep turned off during the run'
	grep -qx 'xfs-shutdown-remount: probe 0 checks failed' "$log_path" ||
		die "the probe failed, see $log_path"
	grep -qx 'xfs-shutdown-remount: init 0 checks failed' "$log_path" ||
		die "the guest init failed, see $log_path"
	if grep -q '^FAIL' "$log_path"; then
		die "a check failed, see $log_path"
	fi

	count=$(grep -c '^xfs-shutdown-remount: result ' "$log_path" || true)
	[[ $count -eq 1 ]] || die "want one result line, found $count"
	line=$(grep -m 1 '^xfs-shutdown-remount: result ' "$log_path")
	re='^xfs-shutdown-remount: result shutdown_ret=(-?[0-9]+) shutdown_errno=([0-9]+) write_ret=(-?[0-9]+) write_errno=([0-9]+) remount_ro_ret=(-?[0-9]+) remount_ro_errno=([0-9]+) remount_ro_flag=(ro|rw) remount_rw_ret=(-?[0-9]+) remount_rw_errno=([0-9]+) remount_rw_flag=(ro|rw)$'
	[[ $line =~ $re ]] || die "the result line is incomplete: $line"
	shutdown_ret=${BASH_REMATCH[1]}
	shutdown_errno=${BASH_REMATCH[2]}
	write_ret=${BASH_REMATCH[3]}
	write_errno=${BASH_REMATCH[4]}
	ro_ret=${BASH_REMATCH[5]}
	ro_errno=${BASH_REMATCH[6]}
	ro_flag=${BASH_REMATCH[7]}
	rw_ret=${BASH_REMATCH[8]}
	rw_errno=${BASH_REMATCH[9]}
	rw_flag=${BASH_REMATCH[10]}

	n_guest=$(line_no '=== the guest' "$log_path")
	n_lock=$(line_no 'xfs-shutdown-remount: lockdep on' "$log_path")
	n_kasan=$(line_no 'xfs-shutdown-remount: kasan on' "$log_path")
	n_result=$(line_no 'xfs-shutdown-remount: result ' "$log_path")
	n_probe=$(line_no 'xfs-shutdown-remount: probe 0 checks failed' "$log_path")
	n_dmesg=$(line_no '=== dmesg' "$log_path")
	n_debug=$(line_no 'xfs-shutdown-remount: debug_locks=1' "$log_path")
	n_init=$(line_no 'xfs-shutdown-remount: init 0 checks failed' "$log_path")
	[[ $n_guest -lt $n_lock && $n_lock -lt $n_kasan && $n_kasan -lt $n_result &&
		$n_result -lt $n_probe && $n_probe -lt $n_dmesg &&
		$n_dmesg -lt $n_debug && $n_debug -lt $n_init ]] ||
		die "guest markers are out of order, see $log_path"

	[[ $shutdown_ret -eq 0 && $shutdown_errno -eq 0 ]] ||
		die "shutdown returned ret=$shutdown_ret errno=$shutdown_errno, want 0"
	[[ $write_ret -eq -1 && $write_errno -eq 5 ]] ||
		die "the write after shutdown returned ret=$write_ret errno=$write_errno, want -1 and 5"

	case $expect in
	fixed)
		[[ $ro_ret -eq 0 && $ro_errno -eq 0 && $ro_flag == ro ]] ||
			die "mount -o remount,ro returned ret=$ro_ret errno=$ro_errno flag=$ro_flag, want ret 0 errno 0 flag ro"
		[[ $rw_ret -eq -1 && $rw_errno -eq 5 && $rw_flag == ro ]] ||
			die "mount -o remount,rw returned ret=$rw_ret errno=$rw_errno flag=$rw_flag, want ret -1 errno 5 flag ro"
		# A kernel that skips the xfs_remount_rw() shutdown check still
		# reaches that function. The per-AG reserve that follows returns
		# EIO, so the remount result alone does not show the skip.
		if grep -q 'reserving per-AG metadata' "$log_path"; then
			die 'patched remount,rw reached xfs_remount_rw without the shutdown check: reserving per-AG metadata'
		fi
		;;
	bug)
		[[ $ro_ret -eq -1 && $ro_errno -eq 5 && $ro_flag == rw ]] ||
			die "mount -o remount,ro returned ret=$ro_ret errno=$ro_errno flag=$ro_flag, want ret -1 errno 5 flag rw"
		[[ $rw_ret -eq 0 && $rw_errno -eq 0 && $rw_flag == rw ]] ||
			die "mount -o remount,rw returned ret=$rw_ret errno=$rw_errno flag=$rw_flag, want ret 0 errno 0 flag rw"
		;;
	esac
	echo "ok: EXPECT=$expect remount_ro_ret=$ro_ret remount_ro_errno=$ro_errno remount_ro_flag=$ro_flag remount_rw_ret=$rw_ret remount_rw_errno=$rw_errno remount_rw_flag=$rw_flag"
}

if [[ -n ${REPLAY_LOG:-} ]]; then
	check_log "$REPLAY_LOG" "${REPLAY_STATUS:-0}"
	exit 0
fi

if [[ -f $tree/fs/xfs/libxfs/xfs_fs.h ]]; then
	hdr=$tree/fs/xfs/libxfs/xfs_fs.h
	grep -F 'XFS_IOC_GOINGDOWN' "$hdr" | grep -F "_IOR ('X', 125, uint32_t)" >/dev/null ||
		die 'XFS_IOC_GOINGDOWN is not the value the probe calls'
	grep -F 'XFS_FSOP_GOING_FLAGS_LOGFLUSH' "$hdr" | grep -F '0x1' >/dev/null ||
		die 'XFS_FSOP_GOING_FLAGS_LOGFLUSH is not 1'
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
	grep -qx 'CONFIG_XFS_FS=y' "$config" || die 'CONFIG_XFS_FS is off'
	grep -qx 'CONFIG_KASAN=y' "$config" || die 'CONFIG_KASAN is off'
	grep -qx 'CONFIG_KASAN_GENERIC=y' "$config" || die 'generic KASAN is off'
	grep -qx 'CONFIG_PROVE_LOCKING=y' "$config" || die 'lockdep is off'
	grep -qx 'CONFIG_VIRTIO_BLK=y' "$config" || die 'virtio-blk is off'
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
	case ${ACCEL:-tcg} in
	kvm)
		[[ -e /dev/kvm ]] || die 'this run needs /dev/kvm'
		accel=kvm
		cpu=host
		;;
	tcg)
		accel='tcg,thread=multi'
		cpu=qemu64
		;;
	*)
		die 'ACCEL is tcg or kvm'
		;;
	esac
	rm -f -- "$work/disk.img"
	truncate -s 512M "$work/disk.img"
	mkfs.xfs -f -q "$work/disk.img"
	: >"$work/serial.raw"
	timeout --kill-after=20 "${TIMEOUT:-900}" qemu-system-x86_64 \
		-accel "$accel" -cpu "$cpu" -smp 2 -m 2G \
		-display none -monitor none -no-reboot -nic none \
		-serial "file:$work/serial.raw" \
		-drive "file=$work/disk.img,if=virtio,format=raw,cache=writeback" \
		-kernel "$image" -initrd "$work/initramfs.gz" \
		-append "earlyprintk=serial,ttyS0,115200 console=ttyS0,115200 panic=1 oops=panic loglevel=7 tsc=reliable mitigations=off hung_task_timeout_secs=600" || status=$?
	tr -d '\r' <"$work/serial.raw" >"$log"
	rm -f -- "$work/serial.raw" "$work/disk.img"
	sed -n '/^=== the guest/,$p' "$log"
	check_log "$log" "$status"
}

for tool in busybox qemu-system-x86_64 cpio gcc mkfs.xfs timeout; do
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
