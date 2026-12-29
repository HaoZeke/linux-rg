#!/usr/bin/env bash
# Build a kernel from TREE and race quota off/on against qgroup sysfs reads.
#
#   ci/btrfs-qgroup-sysfs/run.sh TREE WORKDIR
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves, with
# 0129 or without it. The configuration is defconfig, kvm_guest.config
# and guest.config. WORKDIR keeps the build, the disk and serial.log.
# From the environment:
#
#   KERNEL    new with 0129, old without it
#   EXPECT    fixed or bug. new defaults to fixed, old to bug
#   ACCEL     tcg (the default) or kvm. kvm needs /dev/kvm
#   TIMEOUT   of one boot, seconds, default 900. A timeout fails the run
#   JOBS      make jobs, default nproc
#   BUILD_ONLY  1 does not start the guest
#   BOOT_ONLY   1 takes the kernel already in WORKDIR
#   IMAGE     boot this bzImage and do not build
#   REPLAY_LOG    check this serial log and do not build or boot
#   REPLAY_STATUS exit status to treat as QEMU's. 124 is a timeout
#
# The probe turns quota off and on four times while another task reads
# qgroups/0_<id>/referenced. The guest delays kobject release.
# qgroup_release() is a tail call into memset, so the report would name
# the caller. KCFLAGS keeps that frame.
set -euo pipefail

usage='usage: ci/btrfs-qgroup-sysfs/run.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}"
work=$(cd -- "$2" && pwd)
log=${LOG:-$work/serial.log}
kernel_kind=${KERNEL:-new}
njobs=${JOBS:-$(nproc)}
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

is_uint() {
	[[ $1 =~ ^[0-9]+$ ]]
}

check_frees() {
	local log_path=$1 msg rc
	set +e
	msg=$(python3 - "$log_path" << 'PY'
import sys

lines = open(sys.argv[1], errors="replace").read().splitlines()
start = lines.index("=== dmesg")
for i, line in enumerate(lines[start + 1:], start + 1):
    if "Freed by task" not in line:
        continue
    window = "\n".join(lines[i:i + 18])
    if "btrfs_free_qgroup_config" not in window and "btrfs_remove_qgroup" not in window:
        print("a free was not a qgroup")
        raise SystemExit(1)
PY
)
	rc=$?
	set -e
	[[ $rc -eq 0 ]] || die "${msg:-a free was not a qgroup}"
}

check_order() {
	local log_path=$1 msg rc
	set +e
	msg=$(python3 - "$log_path" << 'PY'
import re
import sys

lines = open(sys.argv[1], errors="replace").read().splitlines()

def first(pred):
	for i, line in enumerate(lines):
		if pred(line):
			return i
	return -1

guest = first(lambda line: line == "=== the guest")
result = first(lambda line: line.startswith("btrfs-qgroup-sysfs: result "))
probe = first(lambda line: line == "btrfs-qgroup-sysfs: probe 0 checks failed")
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
for line in lines[dump + 1:]:
	if re.search(r"kobject: '0_[0-9]+'", line) and "(delayed " in line:
		raise SystemExit(0)
print("delayed qgroup release did not run")
raise SystemExit(1)
PY
)
	rc=$?
	set -e
	[[ $rc -eq 0 ]] || die "${msg:-log order}"
}

check_log() {
	local log_path=$1 status=$2
	local result_count result cycles reads span ms id referenced paths
	local kasan_re bad other

	if [[ $status -eq 124 ]]; then
		die "QEMU timed out after ${TIMEOUT:-900}s, see $log_path"
	fi
	if [[ $status -ne 0 ]]; then
		die "qemu exited $status, see $log_path"
	fi
	grep -qx 'btrfs-qgroup-sysfs: lockdep on' "$log_path" || die 'lockdep was off'
	grep -qx 'btrfs-qgroup-sysfs: kasan on' "$log_path" || die 'kasan was off'
	grep -qx 'btrfs-qgroup-sysfs: delayed-release on' "$log_path" || die 'delayed kobject release was off'
	grep -qx 'btrfs-qgroup-sysfs: probe 0 checks failed' "$log_path" ||
		die "the probe failed, see $log_path"
	grep -qx 'btrfs-qgroup-sysfs: init 0 checks failed' "$log_path" ||
		die "the guest init failed, see $log_path"
	if grep -q '^FAIL\|^btrfs-qgroup-sysfs: error ' "$log_path"; then
		die "a check failed, see $log_path"
	fi
	result_count=$(grep -c '^btrfs-qgroup-sysfs: result ' "$log_path" || true)
	[[ $result_count -eq 1 ]] || die "result line count is ${result_count}"
	result=$(grep '^btrfs-qgroup-sysfs: result ' "$log_path")
	cycles=$(field cycles "$result")
	reads=$(field reads "$result")
	span=$(field span "$result")
	ms=$(field ms "$result")
	id=$(field id "$result")
	referenced=$(field referenced "$result")
	paths=$(field paths "$result")
	is_uint "$cycles" && is_uint "$reads" && is_uint "$span" && is_uint "$ms" &&
		is_uint "$id" && is_uint "$referenced" && is_uint "$paths" ||
		die "a result field is not a number, see $log_path"
	[[ $cycles -eq 4 ]] || die "cycles is $cycles"
	[[ $span -ge 4 ]] || die "the race span is $span"
	[[ $reads -ge $span ]] || die "reads $reads is below span $span"
	[[ $ms -ge 1 ]] || die "the race duration is ${ms} ms"
	[[ $id -gt 0 ]] || die "qgroup id is $id"
	[[ $paths -ge 1 ]] || die "qgroup path count is $paths"
	check_order "$log_path"

	case $expect in
	fixed)
		if grep -qE "$hard" "$log_path"; then
			grep -nE -m 1 -A 20 "$hard" "$log_path" >&2 || true
			die "the kernel reported a fault, see $log_path"
		fi
		if grep -q 'Disabling lock debugging due to kernel taint' "$log_path"; then
			die 'lock debugging was disabled'
		fi
		grep -qx 'btrfs-qgroup-sysfs: debug_locks=1' "$log_path" ||
			die 'debug_locks is not 1'
		;;
	bug)
		if ! grep -qE 'KASAN: (slab-)?use-after-free in qgroup_release' "$log_path"; then
			die 'old kernel did not report KASAN use-after-free in qgroup_release'
		fi
		bad=$(grep 'KASAN:' "$log_path" | grep -Ev 'KASAN: (slab-)?use-after-free' || true)
		if [[ -n $bad ]]; then
			printf '%s\n' "$bad" >&2
			die 'old kernel has a KASAN report outside the qgroup release'
		fi
		other=$(grep -E 'UBSAN:|Oops:|BUG:|INFO: (task|rcu|possible|trying to register non-static key|lockdep is turned off)|\] WARNING:' "$log_path" |
			grep -Ev 'BUG: KASAN: (slab-)?use-after-free' || true)
		if [[ -n $other ]]; then
			printf '%s\n' "$other" >&2
			die 'old kernel has a warning outside the qgroup release'
		fi
		check_frees "$log_path"
		grep -qE '^btrfs-qgroup-sysfs: debug_locks=(0|1)$' "$log_path" ||
			die 'debug_locks is missing'
		;;
	esac
	echo "ok: EXPECT=$expect cycles=$cycles span=$span reads=$reads ms=$ms id=$id referenced=$referenced paths=$paths"
}

if [[ -n ${REPLAY_LOG:-} ]]; then
	check_log "$REPLAY_LOG" "${REPLAY_STATUS:-0}"
	exit 0
fi

kmake() {
	make -C "$tree" O="$work/build" ARCH=x86 \
		KBUILD_BUILD_USER=linux-rg KBUILD_BUILD_HOST=archlinux \
		KCFLAGS=-fno-optimize-sibling-calls \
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
	require_line "$config" '# CONFIG_BTRFS_DEBUG is not set'
	require_line "$config" 'CONFIG_KASAN_GENERIC=y'
	require_line "$config" 'CONFIG_PROVE_LOCKING=y'
	require_line "$config" 'CONFIG_VIRTIO_BLK=y'
	require_line "$config" 'CONFIG_DEBUG_OBJECTS=y'
	require_line "$config" 'CONFIG_DEBUG_OBJECTS_TIMERS=y'
	require_line "$config" 'CONFIG_DEBUG_KOBJECT_RELEASE=y'
	require_line "$config" '# CONFIG_DEBUG_OBJECTS_FREE is not set'
	require_line "$config" 'CONFIG_LOG_BUF_SHIFT=23'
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
