#!/usr/bin/env bash
# Build a kernel from TREE and race a nowait buffered write with a read.
#
#   ci/btrfs-nowait-folio/run.sh TREE WORKDIR
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves, with
# 0134 or without it. The configuration is defconfig, kvm_guest.config
# and guest.config. WORKDIR keeps the build, the disk and serial.log.
# From the environment:
#
#   KERNEL    new with 0134, old without it
#   EXPECT    fixed or bug. new defaults to fixed, old to bug
#   ACCEL     tcg or kvm. When unset, kvm if /dev/kvm exists, else tcg
#   TIMEOUT   of one boot, seconds, default 900. A timeout fails the run
#   JOBS      make jobs, default nproc
#   BUILD_ONLY  1 does not start the guest
#   BOOT_ONLY   1 takes the kernel already in WORKDIR
#   IMAGE     boot this bzImage and do not build
#   REPLAY_LOG    check this serial log and do not build or boot
#   REPLAY_STATUS exit status to treat as QEMU's. 124 is a timeout
#
# The guest puts btrfs on dm-delay. A pread holds the folio lock until
# a 3000 ms read delay completes. pwritev2 of that page uses RWF_NOWAIT.
set -euo pipefail

usage='usage: ci/btrfs-nowait-folio/run.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}"
work=$(cd -- "$2" && pwd)
log=${LOG:-$work/serial.log}
kernel_kind=${KERNEL:-new}
njobs=${JOBS:-$(nproc)}
immediate_ms=800
blocked_ms=1500
delay_ms=3000
hard='KASAN:|UBSAN:|Oops:|BUG:|INFO: (task|rcu|possible|trying to register non-static key|lockdep is turned off)|\] WARNING:'

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

if [[ -z ${ACCEL:-} ]]; then
	if [[ -e /dev/kvm ]]; then
		ACCEL=kvm
	else
		ACCEL=tcg
	fi
fi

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

is_uint() {
	[[ $1 =~ ^[0-9]+$ ]]
}

is_int() {
	[[ $1 =~ ^-?[0-9]+$ ]]
}

check_order() {
	local log_path=$1 msg rc
	set +e
	msg=$(python3 - "$log_path" << 'PY'
import sys

lines = open(sys.argv[1], errors="replace").read().splitlines()

def first(pred):
    for i, line in enumerate(lines):
        if pred(line):
            return i
    return -1

guest = first(lambda line: line == "=== the guest")
result = first(lambda line: line.startswith("btrfs-nowait-folio: result "))
probe = first(lambda line: line == "btrfs-nowait-folio: probe 0 checks failed")
dump = first(lambda line: line == "=== dmesg")
if min(guest, result, probe, dump) < 0:
    print("a marker is missing")
    raise SystemExit(1)
if not (guest < result < probe < dump):
    print("markers are out of order")
    raise SystemExit(1)
kasan = first(lambda line: "KASAN:" in line)
if kasan >= 0 and kasan <= dump:
    print("KASAN reached the console before the dmesg dump")
    raise SystemExit(1)
raise SystemExit(0)
PY
)
	rc=$?
	set -e
	[[ $rc -eq 0 ]] || die "${msg:-log order}"
}

check_log() {
	local log_path=$1 status=$2
	local result_count result delay read_ms write_ms write_ret write_errno
	local read_ret read_errno read_alive read_state data follow_ret
	local follow_errno follow_ms

	if [[ $status -eq 124 ]]; then
		die "QEMU timed out after ${TIMEOUT:-900}s, see $log_path"
	fi
	if [[ $status -ne 0 ]]; then
		die "qemu exited $status, see $log_path"
	fi
	grep -qx 'btrfs-nowait-folio: lockdep on' "$log_path" || die 'lockdep was off'
	grep -qx 'btrfs-nowait-folio: kasan on' "$log_path" || die 'kasan was off'
	grep -qx 'btrfs-nowait-folio: dm-delay on' "$log_path" || die 'dm-delay was off'
	grep -qx 'btrfs-nowait-folio: probe 0 checks failed' "$log_path" ||
		die "the probe failed, see $log_path"
	grep -qx 'btrfs-nowait-folio: init 0 checks failed' "$log_path" ||
		die "the guest init failed, see $log_path"
	if grep -q '^FAIL\|^btrfs-nowait-folio: error ' "$log_path"; then
		die "a check failed, see $log_path"
	fi
	result_count=$(grep -c '^btrfs-nowait-folio: result ' "$log_path" || true)
	[[ $result_count -eq 1 ]] || die "result line count is ${result_count}"
	result=$(grep '^btrfs-nowait-folio: result ' "$log_path")
	delay=$(field delay_ms "$result")
	read_ms=$(field read_ms "$result")
	write_ms=$(field write_ms "$result")
	write_ret=$(field write_ret "$result")
	write_errno=$(field write_errno "$result")
	read_ret=$(field read_ret "$result")
	read_errno=$(field read_errno "$result")
	read_alive=$(field read_alive "$result")
	read_state=$(field read_state "$result")
	data=$(field data "$result")
	follow_ret=$(field follow_ret "$result")
	follow_errno=$(field follow_errno "$result")
	follow_ms=$(field follow_ms "$result")
	is_uint "$delay" && is_uint "$read_ms" && is_uint "$write_ms" &&
		is_int "$write_ret" && is_uint "$write_errno" && is_int "$read_ret" &&
		is_uint "$read_errno" && is_uint "$read_alive" && is_uint "$follow_ms" &&
		is_int "$follow_ret" && is_uint "$follow_errno" ||
		die "a result field is not a number, see $log_path"
	[[ $data =~ ^[0-9a-f]{2}$ ]] || die "data is $data"
	[[ $read_state =~ ^[DRSZx]$ ]] || die "read state is $read_state"
	[[ $delay -eq $delay_ms ]] || die "delay is $delay"
	[[ $read_ret -eq 4096 && $read_errno -eq 0 ]] || die "read returned $read_ret errno $read_errno"
	[[ $read_ms -ge $blocked_ms ]] || die "the read finished in ${read_ms} ms"
	[[ $follow_ms -lt $immediate_ms ]] || die "the later nowait write took ${follow_ms} ms"
	check_order "$log_path"
	if grep -qE "$hard" "$log_path"; then
		grep -nE -m 1 -A 20 "$hard" "$log_path" >&2 || true
		die "the kernel reported a fault, see $log_path"
	fi
	if grep -q 'Disabling lock debugging due to kernel taint' "$log_path"; then
		die 'lock debugging was disabled'
	fi
	grep -qx 'btrfs-nowait-folio: debug_locks=1' "$log_path" ||
		die 'debug_locks is not 1'

	case $expect in
	fixed)
		[[ $write_ret -eq -1 && $write_errno -eq 11 ]] ||
			die "nowait write returned $write_ret errno $write_errno"
		[[ $write_ms -lt $immediate_ms ]] || die "nowait write took ${write_ms} ms"
		[[ $write_ms -lt $read_ms ]] || die "nowait write outlasted the read"
		[[ $read_alive -eq 1 && $read_state == D ]] ||
			die "the read was not still in disk sleep"
		[[ $data == a1 ]] || die "the racing write changed the page to $data"
		[[ $follow_ret -eq 4096 && $follow_errno -eq 0 ]] ||
			die "the later nowait write returned $follow_ret errno $follow_errno"
		;;
	bug)
		[[ $write_ret -eq 4096 && $write_errno -eq 0 ]] ||
			die "blocking write returned $write_ret errno $write_errno"
		[[ $write_ms -ge $blocked_ms ]] || die "blocking write took ${write_ms} ms"
		[[ $data == b2 ]] || die "the blocking write left the page as $data"
		;;
	esac
	echo "ok: EXPECT=$expect delay_ms=$delay read_ms=$read_ms write_ms=$write_ms write_ret=$write_ret write_errno=$write_errno read_alive=$read_alive read_state=$read_state data=$data follow_ms=$follow_ms"
}

if [[ -n ${REPLAY_LOG:-} ]]; then
	check_log "$REPLAY_LOG" "${REPLAY_STATUS:-0}"
	exit 0
fi

kmake() {
	make -C "$tree" O="$work/build" ARCH=x86 \
		KBUILD_BUILD_USER=linux-rg KBUILD_BUILD_HOST=archlinux \
		-s -j"$njobs" "$@"
}

require_line() {
	local config=$1 line=$2
	grep -qx "$line" "$config" || die "config missing: $line"
}

build() {
	local config=$work/build/.config dropped
	mkdir -p -- "$work/build"
	kmake defconfig kvm_guest.config
	cat -- "$here/guest.config" >>"$config"
	kmake olddefconfig
	dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$config" || true)
	[[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
	require_line "$config" 'CONFIG_BTRFS_FS=y'
	require_line "$config" '# CONFIG_BTRFS_EXPERIMENTAL is not set'
	require_line "$config" '# CONFIG_BTRFS_ASSERT is not set'
	require_line "$config" 'CONFIG_BLK_DEV_DM=y'
	require_line "$config" 'CONFIG_DM_DELAY=y'
	require_line "$config" 'CONFIG_KASAN_GENERIC=y'
	require_line "$config" 'CONFIG_PROVE_LOCKING=y'
	require_line "$config" 'CONFIG_VIRTIO_BLK=y'
	require_line "$config" 'CONFIG_LOG_BUF_SHIFT=21'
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
		-append "console=ttyS0 panic=0 loglevel=5 kasan_multi_shot" || status=$?
	tr -d '\r' <"$work/serial.raw" >"$log"
	rm -f -- "$work/serial.raw" "$work/disk.img"
	sed -n '/^=== the guest/,$p' "$log"
	check_log "$log" "$status"
}

for tool in busybox qemu-system-x86_64 cpio gcc mkfs.btrfs timeout python3; do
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
