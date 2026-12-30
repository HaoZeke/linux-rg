#!/usr/bin/env bash
# Build a kernel from TREE and pread past EOF on btrfs.
#
#   ci/iomap-dio-past-eof/run.sh TREE WORKDIR
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves, with
# 0141 or without it. The configuration is defconfig, kvm_guest.config
# and guest.config. WORKDIR keeps the build, the disk and serial.log.
# From the environment:
#
#   KERNEL    new with 0141, old without it
#   EXPECT    fixed or bug. new defaults to fixed, old to bug
#   ACCEL     tcg or kvm. When unset, kvm if /dev/kvm is readable and
#             writable, else tcg
#   TIMEOUT   of one boot, seconds, default 900. A timeout fails the run
#   JOBS      make jobs, default nproc
#   BUILD_ONLY  1 does not start the guest
#   BOOT_ONLY   1 takes the kernel already in WORKDIR
#   IMAGE     boot this bzImage and do not build
#   REPLAY_LOG    check this serial log and do not build or boot
#   REPLAY_STATUS exit status to treat as QEMU's. 124 is a timeout
#
# The file is 8192 bytes. pread at offset 4096 asks for 8192. The second
# page of that buffer is PROT_NONE. A second pread uses two writable pages.
set -euo pipefail

usage='usage: ci/iomap-dio-past-eof/run.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}"
work=$(cd -- "$2" && pwd)
log=${LOG:-$work/serial.log}
kernel_kind=${KERNEL:-new}
njobs=${JOBS:-$(nproc)}
hard='KASAN:|UBSAN:|Oops:|BUG:|INFO: (task|rcu|possible|trying to register non-static key|lockdep is turned off)|\] WARNING:|possible circular locking|possible recursive locking|possible irq lock inversion|Kernel panic'

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

if [[ -z ${ACCEL:-} ]]; then
	if [[ -r /dev/kvm && -w /dev/kvm ]]; then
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
result = first(lambda line: line.startswith("iomap-dio-past-eof: result "))
probe = first(lambda line: line == "iomap-dio-past-eof: probe 0 checks failed")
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
	local result_count result
	local fault_ret fault_errno fault_match fault_head
	local good_ret good_errno good_match good_tail
	local file_size read_off read_len

	if [[ $status -eq 124 ]]; then
		die "QEMU timed out after ${TIMEOUT:-900}s, see $log_path"
	fi
	if [[ $status -ne 0 ]]; then
		die "qemu exited $status, see $log_path"
	fi
	grep -qx 'iomap-dio-past-eof: lockdep on' "$log_path" || die 'lockdep was off'
	grep -qx 'iomap-dio-past-eof: kasan on' "$log_path" || die 'kasan was off'
	grep -qx 'iomap-dio-past-eof: btrfs on' "$log_path" || die 'btrfs was off'
	grep -qx 'iomap-dio-past-eof: probe 0 checks failed' "$log_path" ||
		die "the probe failed, see $log_path"
	grep -qx 'iomap-dio-past-eof: init 0 checks failed' "$log_path" ||
		die "the guest init failed, see $log_path"
	if grep -q '^FAIL\|^iomap-dio-past-eof: error ' "$log_path"; then
		die "a check failed, see $log_path"
	fi
	result_count=$(grep -c '^iomap-dio-past-eof: result ' "$log_path" || true)
	[[ $result_count -eq 1 ]] || die "result line count is ${result_count}"
	result=$(grep '^iomap-dio-past-eof: result ' "$log_path")
	fault_ret=$(field fault_ret "$result")
	fault_errno=$(field fault_errno "$result")
	fault_match=$(field fault_match "$result")
	fault_head=$(field fault_head "$result")
	good_ret=$(field good_ret "$result")
	good_errno=$(field good_errno "$result")
	good_match=$(field good_match "$result")
	good_tail=$(field good_tail "$result")
	file_size=$(field file_size "$result")
	read_off=$(field read_off "$result")
	read_len=$(field read_len "$result")
	is_int "$fault_ret" && is_uint "$fault_errno" && is_uint "$fault_match" &&
		is_uint "$fault_head" && is_int "$good_ret" && is_uint "$good_errno" &&
		is_uint "$good_match" && is_uint "$good_tail" && is_uint "$file_size" &&
		is_uint "$read_off" && is_uint "$read_len" ||
		die "a result field is not a number, see $log_path"
	[[ $file_size -eq 8192 && $read_off -eq 4096 && $read_len -eq 8192 ]] ||
		die "the read geometry is file_size=$file_size read_off=$read_off read_len=$read_len"
	[[ $good_ret -eq 4096 && $good_errno -eq 0 && $good_match -eq 1 ]] ||
		die "writable read returned $good_ret errno $good_errno match $good_match"
	# btrfs passes IOMAP_DIO_PARTIAL, so the PROT_NONE pread is a short
	# read on both kernels. The patch stops the zero-fill of the writable
	# page past that count.
	[[ $fault_ret -eq 4096 && $fault_errno -eq 0 && $fault_match -eq 1 ]] ||
		die "crossing read returned $fault_ret errno $fault_errno match $fault_match"
	check_order "$log_path"
	if grep -qE "$hard" "$log_path"; then
		grep -nE -m 1 -A 20 "$hard" "$log_path" >&2 || true
		die "the kernel reported a fault, see $log_path"
	fi
	if grep -q 'Disabling lock debugging due to kernel taint' "$log_path"; then
		die 'lock debugging was disabled'
	fi
	grep -qx 'iomap-dio-past-eof: debug_locks=1' "$log_path" ||
		die 'debug_locks is not 1'

	case $expect in
	fixed)
		[[ $good_tail -eq 238 ]] ||
			die "past-EOF page was $good_tail"
		;;
	bug)
		[[ $good_tail -eq 0 ]] ||
			die "unpatched tail was $good_tail"
		;;
	esac
	echo "ok: EXPECT=$expect fault_ret=$fault_ret fault_errno=$fault_errno fault_match=$fault_match fault_head=$fault_head good_ret=$good_ret good_errno=$good_errno good_match=$good_match good_tail=$good_tail"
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
	if [[ ! -f $config ]]; then
		kmake defconfig kvm_guest.config
		cat -- "$here/guest.config" >>"$config"
		kmake olddefconfig
	fi
	dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$config" || true)
	[[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
	require_line "$config" 'CONFIG_BTRFS_FS=y'
	require_line "$config" '# CONFIG_BTRFS_EXPERIMENTAL is not set'
	require_line "$config" '# CONFIG_BTRFS_ASSERT is not set'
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
	gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/probe" "$here/probe.c"
	install -m 755 "$here/init" "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
	local image=$1 accel cpu status=0
	case ${ACCEL:-tcg} in
	kvm)
		[[ -r /dev/kvm && -w /dev/kvm ]] || die 'this run needs /dev/kvm'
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
		-append "console=ttyS0 panic=0 loglevel=5 kasan_multi_shot sysctl.kernel.hung_task_timeout_secs=600" || status=$?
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
