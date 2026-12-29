#!/usr/bin/env bash
# Build a kernel from TREE and remount an inode32 XFS filesystem.
#
#   ci/xfs-inode32-remount/run.sh TREE WORKDIR
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves, with
# 0135 or without it. The configuration is defconfig, kvm_guest.config
# and guest.config. WORKDIR keeps the build, the disk and serial.log.
# From the environment:
#
#   KERNEL    new with 0135, old without it
#   EXPECT    fixed or bug. new defaults to fixed, old to bug
#   ACCEL     tcg (the default) or kvm. tcg uses qemu64 and thread=multi
#   TIMEOUT   of one boot, seconds, default 900. A timeout fails the run
#   BUILD_ONLY  1 does not start the guest
#   BOOT_ONLY   1 takes the kernel already in WORKDIR, or IMAGE
#   IMAGE     boot this bzImage and do not build
#   REPLAY_LOG    check this serial log and do not build or boot
#   REPLAY_STATUS exit status to treat as QEMU's. 124 is a timeout
#
# The guest mounts XFS with inode32 on virtio-blk, then calls mount(2)
# with source /dev/vda, MS_REMOUNT|MS_NOATIME, and no filesystem data.
# That is the request mount -o remount,noatime /dev/vda makes. Unpatched,
# /proc/mounts then says inode64. Patched, it stays inode32. A second
# remount that names inode32 stays inode32 on both kernels. That second
# remount is not the gate.
set -euo pipefail

usage='usage: ci/xfs-inode32-remount/run.sh TREE WORKDIR'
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

one_line() {
	local key=$1 path=$2 count
	count=$(grep -c -F "$key" "$path" || true)
	[[ $count -eq 1 ]] || die "want one $key line, found $count"
	grep -m 1 -F "$key" "$path"
}

check_log() {
	local log_path=$1 status=$2
	local line before after noatime named
	local mount_ret mount_errno remount_ret remount_errno
	local named_ret named_errno
	local line_before line_after line_named
	local n_guest n_lock n_kasan n_result n_probe n_dmesg n_debug n_init
	local re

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
	grep -qx 'xfs-inode32-remount: lockdep on' "$log_path" || die 'lockdep was off'
	grep -qx 'xfs-inode32-remount: kasan on' "$log_path" || die 'kasan was off'
	grep -qx 'xfs-inode32-remount: debug_locks=1' "$log_path" || die 'lockdep turned off during the run'
	grep -qx 'xfs-inode32-remount: probe 0 checks failed' "$log_path" ||
		die "the probe failed, see $log_path"
	grep -qx 'xfs-inode32-remount: init 0 checks failed' "$log_path" ||
		die "the guest init failed, see $log_path"
	if grep -q '^FAIL' "$log_path"; then
		die "a check failed, see $log_path"
	fi

	line=$(one_line 'xfs-inode32-remount: result ' "$log_path")
	re='^xfs-inode32-remount: result mount_ret=(-?[0-9]+) mount_errno=([0-9]+) before=(inode32|inode64|missing) remount_ret=(-?[0-9]+) remount_errno=([0-9]+) after=(inode32|inode64|missing) noatime=([01]) named_ret=(-?[0-9]+) named_errno=([0-9]+) named=(inode32|inode64|missing)$'
	[[ $line =~ $re ]] || die "the result line is incomplete: $line"
	mount_ret=${BASH_REMATCH[1]}
	mount_errno=${BASH_REMATCH[2]}
	before=${BASH_REMATCH[3]}
	remount_ret=${BASH_REMATCH[4]}
	remount_errno=${BASH_REMATCH[5]}
	after=${BASH_REMATCH[6]}
	noatime=${BASH_REMATCH[7]}
	named_ret=${BASH_REMATCH[8]}
	named_errno=${BASH_REMATCH[9]}
	named=${BASH_REMATCH[10]}

	line_before=$(one_line 'xfs-inode32-remount: line-before ' "$log_path")
	line_after=$(one_line 'xfs-inode32-remount: line-after ' "$log_path")
	line_named=$(one_line 'xfs-inode32-remount: line-named ' "$log_path")
	[[ $line_before == *'/dev/vda /mnt xfs '* ]] || die "line-before is not the virtio mount: $line_before"
	[[ $line_after == *'/dev/vda /mnt xfs '* ]] || die "line-after is not the virtio mount: $line_after"
	[[ $line_named == *'/dev/vda /mnt xfs '* ]] || die "line-named is not the virtio mount: $line_named"
	[[ $line_before == *",${before},"* || $line_before == *",${before} "* ]] ||
		die "line-before does not name $before: $line_before"
	[[ $line_after == *",${after},"* || $line_after == *",${after} "* ]] ||
		die "line-after does not name $after: $line_after"
	[[ $line_named == *",${named},"* || $line_named == *",${named} "* ]] ||
		die "line-named does not name $named: $line_named"

	n_guest=$(line_no '=== the guest' "$log_path")
	n_lock=$(line_no 'xfs-inode32-remount: lockdep on' "$log_path")
	n_kasan=$(line_no 'xfs-inode32-remount: kasan on' "$log_path")
	n_result=$(line_no 'xfs-inode32-remount: result ' "$log_path")
	n_probe=$(line_no 'xfs-inode32-remount: probe 0 checks failed' "$log_path")
	n_dmesg=$(line_no '=== dmesg' "$log_path")
	n_debug=$(line_no 'xfs-inode32-remount: debug_locks=1' "$log_path")
	n_init=$(line_no 'xfs-inode32-remount: init 0 checks failed' "$log_path")
	[[ $n_guest -lt $n_lock && $n_lock -lt $n_kasan && $n_kasan -lt $n_result &&
		$n_result -lt $n_probe && $n_probe -lt $n_dmesg &&
		$n_dmesg -lt $n_debug && $n_debug -lt $n_init ]] ||
		die "guest markers are out of order, see $log_path"

	[[ $mount_ret -eq 0 && $mount_errno -eq 0 && $before == inode32 ]] ||
		die "inode32 mount returned ret=$mount_ret errno=$mount_errno before=$before, want ret 0 errno 0 before inode32"
	[[ $remount_ret -eq 0 && $remount_errno -eq 0 && $noatime -eq 1 ]] ||
		die "device-path remount returned ret=$remount_ret errno=$remount_errno noatime=$noatime, want ret 0 errno 0 noatime 1"
	[[ $named_ret -eq 0 && $named_errno -eq 0 && $named == inode32 ]] ||
		die "a remount that names inode32 returned ret=$named_ret errno=$named_errno named=$named, want ret 0 errno 0 named inode32"
	[[ $line_after == *',noatime,'* || $line_after == *',noatime '* ]] ||
		die "line-after has no noatime token: $line_after"

	case $expect in
	fixed)
		[[ $after == inode32 ]] ||
			die "mount -o remount,noatime /dev/vda left $after, want inode32"
		;;
	bug)
		[[ $after == inode64 ]] ||
			die "mount -o remount,noatime /dev/vda left $after, want inode64"
		;;
	esac
	echo "ok: EXPECT=$expect before=$before after=$after noatime=$noatime named=$named"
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
