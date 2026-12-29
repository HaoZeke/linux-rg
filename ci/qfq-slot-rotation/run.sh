#!/usr/bin/env bash
# Build a kernel from TREE and run the QFQ slot-rotation reproducer.
#
#   ci/qfq-slot-rotation/run.sh TREE WORKDIR
#
# TREE is a Linux tree. KERNEL=new is the tree with 0130. KERNEL=old is
# the same tree without it. The configuration is defconfig,
# kvm_guest.config and guest.config. WORKDIR keeps the build and
# serial.log. From the environment:
#
#   ACCEL   kvm when /dev/kvm exists, otherwise tcg. tcg uses thread=multi
#   CPU     host with kvm, qemu64 with tcg
#   SMP     1. One vCPU keeps the kmalloc freelist still while the
#           guest places its classes.
#   MEM     2G
#   TIMEOUT of the guest, seconds, default 900. A timeout fails the run
#   LOG     WORKDIR/serial.log
#   IMAGE   boot this bzImage and do not build
#   BUILD_ONLY  1 does not start the guest
#   BOOT_ONLY   1 takes the kernel in WORKDIR, or IMAGE
#   EXPECT  bug or fixed. old defaults to bug, new to fixed
#   REPLAY_LOG     check this serial log and do not build or boot
#   REPLAY_STATUS  exit status to treat as QEMU's. 124 is a timeout
#
# The unpatched kernel must report KASAN slab-out-of-bounds in
# qfq_choose_next_agg from packet_sendmsg through tbf_dequeue. The
# patched kernel must finish the same sequence with no KASAN report and
# no lockdep report.
set -euo pipefail

export KBUILD_BUILD_USER=linux-rg
export KBUILD_BUILD_HOST=archlinux
export SOURCE_DATE_EPOCH=1766880000
export KBUILD_BUILD_TIMESTAMP
KBUILD_BUILD_TIMESTAMP=$(date -Ru -d "@${SOURCE_DATE_EPOCH}")
export KBUILD_BUILD_TIMESTAMP

here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
kernel_kind=${KERNEL:-new}
hard='KASAN:|UBSAN:|Oops:|BUG:|INFO: (task|rcu|possible|trying to register non-static key|lockdep is turned off)|\] WARNING:'
bug_line='KASAN: slab-out-of-bounds in qfq_choose_next_agg'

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

if [[ -z ${ACCEL:-} ]]; then
	if [[ -e /dev/kvm ]]; then
		ACCEL=kvm
	else
		ACCEL=tcg
	fi
fi
case $ACCEL in
tcg | kvm) ;;
*) die "ACCEL is tcg or kvm" ;;
esac

if [[ -z ${CPU:-} ]]; then
	if [[ $ACCEL == kvm ]]; then
		CPU=host
	else
		CPU=qemu64
	fi
fi

kmake() {
	make -C "$tree" O="$work/build" ARCH=x86 -s -j"${JOBS:-$(nproc)}" "$@"
}

build() {
	local config=$work/build/.config dropped
	if [[ ! -f $config ]]; then
		kmake defconfig kvm_guest.config
		cat -- "$here/guest.config" >>"$config"
		kmake olddefconfig
	fi
	dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$config" || true)
	[[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
	grep -qx 'CONFIG_KASAN=y' "$config" || die 'CONFIG_KASAN is off'
	grep -qx 'CONFIG_KASAN_GENERIC=y' "$config" || die 'generic KASAN is off'
	grep -qx 'CONFIG_KASAN_STACK=y' "$config" || die 'KASAN stack instrumentation is off'
	grep -qx 'CONFIG_PROVE_LOCKING=y' "$config" || die 'lockdep is off'
	grep -qx 'CONFIG_NET_SCH_QFQ=y' "$config" || die 'CONFIG_NET_SCH_QFQ is off'
	grep -qx 'CONFIG_NET_SCH_TBF=y' "$config" || die 'CONFIG_NET_SCH_TBF is off'
	grep -qx 'CONFIG_VETH=y' "$config" || die 'CONFIG_VETH is off'
	grep -qx 'CONFIG_PACKET=y' "$config" || die 'CONFIG_PACKET is off'
	kmake bzImage
}

pack() {
	local name stage=$work/stage
	rm -rf -- "$stage"
	mkdir -p "$stage"/{bin,dev,proc,sys,tmp}
	for name in $(busybox --list); do
		ln -s busybox "$stage/bin/$name"
	done
	install "$(command -v busybox)" "$stage/bin/busybox"
	gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/qfq-rotate" \
		"$here/qfq-rotate.c"
	gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/console-drain" \
		"$here/console-drain.c"
	install "$here/init" "$stage/init"
	find "$stage" -exec touch -d "@${SOURCE_DATE_EPOCH}" {} +
	(cd "$stage" && find . | LC_ALL=C sort | cpio -o -H newc -R 0:0 --quiet | gzip -1) \
		>"$work/initramfs.gz"
}

boot() {
	local append image accel cpu
	append="console=ttyS0,115200"
	append+=" panic=1 panic_on_warn=0 loglevel=7 tsc=reliable mitigations=off"
	append+=" nokaslr"
	accel=$ACCEL
	cpu=$CPU
	if [[ $accel == tcg ]]; then
		accel='tcg,thread=multi'
	fi
	if [[ -n ${IMAGE:-} ]]; then
		image=$IMAGE
	else
		image=$work/build/arch/x86/boot/bzImage
	fi
	[[ -f $image ]] || die "no kernel $image"
	: >"$work/serial.raw"
	timeout --kill-after=20 "${TIMEOUT:-900}" qemu-system-x86_64 \
		-accel "$accel" -cpu "$cpu" -smp "${SMP:-1}" -m "${MEM:-2G}" \
		-display none -monitor none -no-reboot -nic none \
		-serial "file:$work/serial.raw" \
		-kernel "$image" -initrd "$work/initramfs.gz" \
		-append "$append"
}

check_log() {
	local log_path=$1 status=$2

	if [[ $status -eq 124 ]]; then
		die "QEMU timed out after ${TIMEOUT:-900}s, see $log_path"
	fi
	# The unpatched guest panics from the bad pointer and reboots.
	# panic=1 makes QEMU exit; the report is already in the serial log.
	if [[ $expect == fixed && $status -ne 0 ]]; then
		die "qemu exited $status, see $log_path"
	fi
	grep -q '^qfq-slot-rotation: kasan on$' "$log_path" || die 'kasan was off'
	grep -q '^qfq-slot-rotation: lockdep on$' "$log_path" || die 'lockdep was off'
	grep -q 'qfq-slot-rotation: phase advance ' "$log_path" ||
		die "the advance phase did not run, see $log_path"
	grep -q 'qfq-slot-rotation: phase drop-b ' "$log_path" ||
		die "the class removal did not run, see $log_path"

	if [[ $expect == bug ]]; then
		grep -q "$bug_line" "$log_path" ||
			die "unpatched kernel did not report slab-out-of-bounds in qfq_choose_next_agg, see $log_path"
		grep -q 'packet_sendmsg' "$log_path" ||
			die "the report does not include packet_sendmsg, see $log_path"
		grep -q 'tbf_dequeue' "$log_path" ||
			die "the report does not include tbf_dequeue, see $log_path"
		echo 'ok: EXPECT=bug'
		return 0
	fi

	if grep -qE "$hard" "$log_path"; then
		grep -nE -m 1 -A 40 "$hard" "$log_path" >&2
		die "patched kernel reported a fault, see $log_path"
	fi
	grep -q '^qfq-slot-rotation: done ' "$log_path" ||
		die "patched kernel did not finish the sequence, see $log_path"
	grep -qx 'qfq-slot-rotation: debug_locks=1' "$log_path" ||
		die 'lockdep turned off during the run'
	grep -qx 'qfq-slot-rotation test: 0 checks failed' "$log_path" ||
		die "the guest did not pass, see $log_path"
	if grep -q '^FAIL' "$log_path"; then
		die "a check failed, see $log_path"
	fi
	echo 'ok: EXPECT=fixed'
}

if [[ -n ${REPLAY_LOG:-} ]]; then
	check_log "$REPLAY_LOG" "${REPLAY_STATUS:-0}"
	exit 0
fi

usage='usage: ci/qfq-slot-rotation/run.sh TREE WORKDIR'
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
log=${LOG:-$work/serial.log}

if [[ -z ${IMAGE:-} && -z ${BOOT_ONLY:-} ]]; then
	build
fi
[[ -z ${BUILD_ONLY:-} ]] || exit 0
pack
status=0
boot || status=$?
tr -d '\r' <"$work/serial.raw" >"$log"
rm -f -- "$work/serial.raw"
sed -n '/^=== the guest/,$p' "$log"
check_log "$log" "$status"
