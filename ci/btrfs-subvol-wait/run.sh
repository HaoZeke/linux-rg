#!/usr/bin/env bash
# Build a kernel from TREE and run the subvolume-wait and label checks.
#
#   ci/btrfs-subvol-wait/run.sh TREE WORKDIR
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves, with
# 0121 or without it. The configuration is defconfig, kvm_guest.config
# and guest.config. WORKDIR keeps the build, the disk and serial.log.
# From the environment:
#
#   KERNEL    new with 0121, old without it
#   EXPECT    fixed or bug. new defaults to fixed, old to bug
#   ACCEL     kvm (the default) or tcg. kvm needs /dev/kvm
#   TIMEOUT   of one boot, seconds, default 900. A timeout fails the run
#   BUILD_ONLY  1 does not start the guest
#   BOOT_ONLY   1 takes the kernel already in WORKDIR
#   IMAGE     boot this bzImage and do not build
#   REPLAY_LOG    check this serial log and do not build or boot
#   REPLAY_STATUS exit status to treat as QEMU's. 124 is a timeout
#
# The probe fills an FSLABEL_MAX buffer with X, sets the label rg121, and
# calls FS_IOC_GETFSLABEL. It also deletes a subvolume and calls
# BTRFS_IOC_SUBVOL_SYNC_WAIT with BTRFS_SUBVOL_SYNC_WAIT_FOR_ONE. An id
# that never existed is 999999.
set -euo pipefail

usage='usage: ci/btrfs-subvol-wait/run.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}"
work=$(cd -- "$2" && pwd)
log=${LOG:-$work/serial.log}
kernel_kind=${KERNEL:-new}
hard='KASAN:|UBSAN:|Oops:|BUG:|INFO: (task|rcu|possible|trying to register non-static key|lockdep is turned off)|\] WARNING:'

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

field() {
	local key=$1 line=$2 rest
	rest=${line#*" ${key}="}
	if [[ $rest == "$line" ]]; then
		die "no ${key} in: $line"
	fi
	printf '%s\n' "${rest%% *}"
}

is_int() {
	[[ $1 =~ ^-?[0-9]+$ ]]
}

check_log() {
	local log_path=$1 status=$2
	local wait_line miss_line label_line
	local id queued_before queued_after attempts ret errno copied usec
	local miss_ret miss_errno term next hex

	if grep -qE "$hard" "$log_path"; then
		grep -nE -m 1 -A 40 "$hard" "$log_path" >&2
		die "the kernel reported a fault, see $log_path"
	fi
	if [[ $status -eq 124 ]]; then
		die "QEMU timed out after ${TIMEOUT:-900}s, see $log_path"
	fi
	if [[ $status -ne 0 ]]; then
		die "qemu exited $status, see $log_path"
	fi
	grep -qx 'btrfs-subvol-wait: lockdep on' "$log_path" || die 'lockdep was off'
	grep -qx 'btrfs-subvol-wait: kasan on' "$log_path" || die 'kasan was off'
	grep -qx 'btrfs-subvol-wait: debug_locks=1' "$log_path" || die 'lockdep turned off during the run'
	grep -qx 'btrfs-subvol-wait: probe 0 checks failed' "$log_path" ||
		die "the probe failed, see $log_path"
	grep -qx 'btrfs-subvol-wait: init 0 checks failed' "$log_path" ||
		die "the guest init failed, see $log_path"
	if grep -q '^FAIL\|^DIE ' "$log_path"; then
		die "a check failed, see $log_path"
	fi

	wait_line=$(grep -m 1 '^btrfs-subvol-wait: wait ' "$log_path" || true)
	miss_line=$(grep -m 1 '^btrfs-subvol-wait: missing ' "$log_path" || true)
	label_line=$(grep -m 1 '^btrfs-subvol-wait: label ' "$log_path" || true)
	[[ -n $wait_line && -n $miss_line && -n $label_line ]] ||
		die "the result lines are incomplete, see $log_path"

	id=$(field id "$wait_line")
	queued_before=$(field queued_before "$wait_line")
	queued_after=$(field queued_after "$wait_line")
	attempts=$(field attempts "$wait_line")
	ret=$(field ret "$wait_line")
	errno=$(field errno "$wait_line")
	copied=$(field copied "$wait_line")
	usec=$(field usec "$wait_line")
	miss_ret=$(field ret "$miss_line")
	miss_errno=$(field errno "$miss_line")
	term=$(field term "$label_line")
	next=$(field next "$label_line")
	hex=$(field hex "$label_line")
	is_int "$id" && is_int "$queued_before" && is_int "$queued_after" &&
		is_int "$attempts" && is_int "$ret" && is_int "$errno" &&
		is_int "$copied" && is_int "$usec" && is_int "$miss_ret" &&
		is_int "$miss_errno" && is_int "$term" && is_int "$next" &&
		[[ $hex =~ ^[0-9a-f]{16}$ ]] ||
		die "a result field is not a number, see $log_path"

	[[ $queued_after -gt $queued_before ]] ||
		die "the deleted subvolume was not queued"
	[[ $usec -ge 100000 ]] ||
		die "the wait returned in ${usec} us, before the cleaner could be the cause"
	[[ $attempts -ge 1 && $attempts -le 8 ]] ||
		die "attempts=$attempts is outside 1..8"
	[[ $miss_ret -eq -1 && $miss_errno -eq 2 ]] ||
		die "an id that never existed returned $miss_ret errno $miss_errno, want -1 and 2"
	[[ $(field id "$miss_line") == 999999 ]] ||
		die "the missing-id check did not use 999999"

	case $expect in
	fixed)
		[[ $ret -eq 0 && $errno -eq 0 ]] ||
			die "WAIT_FOR_ONE returned $ret errno $errno, want 0"
		[[ $copied == "$id" ]] ||
			die "the waited id was not copied back (id=$id copied=$copied)"
		[[ $term -eq 0 && $next -eq 88 ]] ||
			die "the label terminator is $term and the next byte is $next, want 0 and 88"
		[[ $hex == 7267313231005858 ]] ||
			die "label bytes $hex, want 7267313231005858"
		;;
	bug)
		[[ $ret -eq -1 && $errno -eq 2 ]] ||
			die "WAIT_FOR_ONE returned $ret errno $errno, want -1 and 2"
		[[ $term -eq 88 && $next -eq 88 ]] ||
			die "the label terminator is $term and the next byte is $next, want 88 and 88"
		[[ $hex == 7267313231585858 ]] ||
			die "label bytes $hex, want 7267313231585858"
		;;
	esac
	echo "ok: EXPECT=$expect id=$id ret=$ret errno=$errno usec=$usec term=$term next=$next hex=$hex"
}

if [[ -n ${REPLAY_LOG:-} ]]; then
	check_log "$REPLAY_LOG" "${REPLAY_STATUS:-0}"
	exit 0
fi

kmake() {
	make -C "$tree" O="$work/build" ARCH=x86 -s -j"$(nproc)" "$@"
}

build() {
	local config=$work/build/.config dropped
	mkdir -p -- "$work/build"
	kmake defconfig kvm_guest.config
	cat -- "$here/guest.config" >>"$config"
	kmake olddefconfig
	dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$config" || true)
	[[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
	grep -qx 'CONFIG_BTRFS_FS=y' "$config" || die 'CONFIG_BTRFS_FS is off'
	grep -qx '# CONFIG_BTRFS_EXPERIMENTAL is not set' "$config" ||
		die 'CONFIG_BTRFS_EXPERIMENTAL is set'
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
	gcc -O2 -Wall -Wextra -Werror -static -D__user= -D__EXPORTED_HEADERS__ \
		-isystem "$tree/include/uapi" -o "$stage/bin/probe" "$here/probe.c"
	install -m 755 "$here/init" "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
	local image=$1 accel cpu status=0
	case ${ACCEL:-kvm} in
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
		die 'ACCEL is kvm or tcg'
		;;
	esac
	rm -f -- "$work/disk.img"
	truncate -s 256M "$work/disk.img"
	mkfs.btrfs -q -f --csum crc32c "$work/disk.img"
	: >"$work/serial.raw"
	timeout --kill-after=20 "${TIMEOUT:-900}" qemu-system-x86_64 \
		-accel "$accel" -cpu "$cpu" -smp 2 -m 2G \
		-display none -monitor none -no-reboot -nic none \
		-serial "file:$work/serial.raw" \
		-drive "file=$work/disk.img,if=virtio,format=raw,cache=writeback" \
		-kernel "$image" -initrd "$work/initramfs.gz" \
		-append "console=ttyS0 panic=1 oops=panic loglevel=5 sysctl.kernel.hung_task_timeout_secs=600" || status=$?
	tr -d '\r' <"$work/serial.raw" >"$log"
	rm -f -- "$work/serial.raw" "$work/disk.img"
	sed -n '/^=== the guest/,$p' "$log"
	check_log "$log" "$status"
}

for tool in busybox qemu-system-x86_64 cpio gcc mkfs.btrfs timeout; do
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
