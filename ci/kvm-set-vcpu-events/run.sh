#!/usr/bin/env bash
# Build a kernel from TREE and reject a triple-fault vCPU event under QEMU.
#
#   ci/kvm-set-vcpu-events/run.sh TREE WORKDIR
#
# TREE is a Linux tree. KERNEL=new is the tree with 0137. KERNEL=old is
# the same tree without it. The configuration is defconfig, kvm_guest.config
# and guest.config. The guest kernel's own KVM serves the ioctls, so the
# machine needs nested virtualization when ACCEL=kvm. ACCEL=tcg emulates
# an AMD processor with SVM, and that guest still gets /dev/kvm.
# WORKDIR keeps the build and serial.log. From the environment:
#
#   ACCEL    kvm when /dev/kvm exists, otherwise tcg. tcg uses thread=multi
#   TIMEOUT  of the guest, seconds, default 1800. A timeout fails the run
#   LOG      WORKDIR/serial.log
#   IMAGE    boot this bzImage and do not build
#   BUILD_ONLY  1 does not start the guest
#   BOOT_ONLY   1 takes the kernel in WORKDIR, or IMAGE
#   REPLAY_LOG     check this serial log and do not build or boot
#   REPLAY_STATUS  exit status to treat as QEMU's. 124 and 137 are timeouts
#
# An existing WORKDIR/build/.config is kept. Delete it to configure again.
# The VM does not enable KVM_CAP_X86_TRIPLE_FAULT_EVENT. Both kernels must
# return -EINVAL (-22). The old kernel must then report nmi.pending 1.
# The new kernel must report the same events the first GET saved, with
# nmi.pending still 0. Neither kernel may report KASAN or lockdep.
set -euo pipefail

export KBUILD_BUILD_USER=linux-rg
export KBUILD_BUILD_HOST=archlinux
export SOURCE_DATE_EPOCH=1766880000
export KBUILD_BUILD_TIMESTAMP
KBUILD_BUILD_TIMESTAMP=$(date -Ru -d "@${SOURCE_DATE_EPOCH}")
export KBUILD_BUILD_TIMESTAMP

usage='usage: ci/kvm-set-vcpu-events/run.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
kernel_kind=${KERNEL:-new}
hard='KASAN:|UBSAN:|Oops:|BUG:|INFO: (task|rcu|possible|trying to register non-static key|lockdep is turned off)|\] WARNING:'
set_line='kvm-set-vcpu-events: set flags=33 nmi.pending=1 triple_fault.pending=1 exception.pending=1 exception.nr=13'

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

case $kernel_kind in
new | old) ;;
*) die "KERNEL is new or old" ;;
esac

is_int() {
	[[ $1 =~ ^-?[0-9]+$ ]]
}

field() {
	local key=$1 line=$2 rest
	rest=${line#*" ${key}="}
	if [[ $rest == "$line" ]]; then
		die "no ${key} in: $line"
	fi
	printf '%s\n' "${rest%% *}"
}

check_log() {
	local log_path=$1 status=$2
	local result api cap enabled set_ret nmi_before nmi_after
	local exc_nr_before exc_nr_after exc_pending_before exc_pending_after
	local triple_before triple_after flags_before flags_after same kasan lockdep

	if grep -qE "$hard" "$log_path"; then
		grep -nE -m 1 -A 40 "$hard" "$log_path" >&2 || true
		die "the kernel reported a fault, see $log_path"
	fi
	if [[ $status -eq 124 || $status -eq 137 ]]; then
		die "QEMU timed out after ${TIMEOUT:-1800}s (status $status), see $log_path"
	fi
	if [[ $status -ne 0 ]]; then
		die "qemu exited $status, see $log_path"
	fi
	grep -qx 'kvm-set-vcpu-events: lockdep on' "$log_path" || die 'lockdep was off'
	grep -qx 'kvm-set-vcpu-events: kasan on' "$log_path" || die 'kasan was off'
	grep -qx 'kvm-set-vcpu-events: debug_locks=1' "$log_path" ||
		die 'lockdep turned off during the run'
	grep -qx 'kvm-set-vcpu-events test: 0 checks failed' "$log_path" ||
		die "the guest did not pass, see $log_path"
	if grep -q '^FAIL' "$log_path"; then
		die "a check failed, see $log_path"
	fi
	if grep -q '^kvm-set-vcpu-events: kvm_amd npt ' "$log_path"; then
		:
	elif grep -q '^kvm-set-vcpu-events: kvm_intel ept ' "$log_path"; then
		:
	else
		die "kvm_amd and kvm_intel were absent, see $log_path"
	fi
	grep -qx "$set_line" "$log_path" ||
		die "the set line is not the triple-fault input, see $log_path"
	[[ $(grep -c '^kvm-set-vcpu-events: result ' "$log_path") -eq 1 ]] ||
		die "the guest did not print one result line, see $log_path"
	result=$(grep -m 1 '^kvm-set-vcpu-events: result ' "$log_path")
	api=$(field api "$result")
	cap=$(field cap "$result")
	enabled=$(field enabled "$result")
	set_ret=$(field set "$result")
	nmi_before=$(field nmi_before "$result")
	nmi_after=$(field nmi_after "$result")
	exc_nr_before=$(field exc_nr_before "$result")
	exc_nr_after=$(field exc_nr_after "$result")
	exc_pending_before=$(field exc_pending_before "$result")
	exc_pending_after=$(field exc_pending_after "$result")
	triple_before=$(field triple_before "$result")
	triple_after=$(field triple_after "$result")
	flags_before=$(field flags_before "$result")
	flags_after=$(field flags_after "$result")
	same=$(field same "$result")
	kasan=$(field kasan "$result")
	lockdep=$(field lockdep "$result")
	is_int "$api" && is_int "$cap" && is_int "$enabled" && is_int "$set_ret" &&
		is_int "$nmi_before" && is_int "$nmi_after" &&
		is_int "$exc_nr_before" && is_int "$exc_nr_after" &&
		is_int "$exc_pending_before" && is_int "$exc_pending_after" &&
		is_int "$triple_before" && is_int "$triple_after" &&
		is_int "$flags_before" && is_int "$flags_after" &&
		is_int "$same" && is_int "$kasan" && is_int "$lockdep" ||
		die "a result field is not a number: $result"
	[[ $api -eq 12 && $cap -eq 1 && $enabled -eq 0 && $set_ret -eq -22 &&
		$nmi_before -eq 0 && $kasan -eq 0 && $lockdep -eq 0 ]] ||
		die "KVM or the fault counts are wrong: $result"
	grep -qx "kvm-set-vcpu-events: cap=${cap}" "$log_path" ||
		die "the cap line does not match the result"
	grep -qx "kvm-set-vcpu-events: triple fault event enabled=${enabled}" "$log_path" ||
		die "the enabled line does not match the result"
	grep -qx "kvm-set-vcpu-events: set ret=${set_ret}" "$log_path" ||
		die "the set ret line does not match the result"
	grep -qx "kvm-set-vcpu-events: nmi.pending before=${nmi_before} after=${nmi_after}" "$log_path" ||
		die "the nmi line does not match the result"
	case $kernel_kind in
	old)
		[[ $nmi_after -eq 1 && $same -eq 0 ]] ||
			die "nmi.pending after a rejected set is ${nmi_after} (same=${same}), want 1 and a changed event block"
		;;
	new)
		[[ $nmi_after -eq "$nmi_before" && $same -eq 1 ]] ||
			die "nmi.pending after a rejected set is ${nmi_after} (same=${same}), want ${nmi_before} and the saved events"
		;;
	esac
	echo "kvm-set-vcpu-events guest: passed ($result)"
}

if [[ -n ${REPLAY_LOG:-} ]]; then
	check_log "$REPLAY_LOG" "${REPLAY_STATUS:-0}"
	exit 0
fi

tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
log=${LOG:-$work/serial.log}

for tool in busybox qemu-system-x86_64 cpio gcc timeout; do
	command -v "$tool" >/dev/null || die "$tool is missing"
done

if [[ -z ${ACCEL:-} ]]; then
	if [[ -e /dev/kvm ]]; then
		ACCEL=kvm
	else
		ACCEL=tcg
	fi
fi
case $ACCEL in
kvm | tcg) ;;
*) die "ACCEL is kvm or tcg" ;;
esac

kmake() {
	make -C "$tree" O="$work/build" ARCH=x86 -s -j"${JOBS:-$(nproc)}" "$@"
}

build() {
	local config=$work/build/.config dropped
	if [[ ! -f $config ]]; then
		if [[ -f $tree/kernel/configs/kvm_guest.config || -f $tree/arch/x86/configs/kvm_guest.config ]]; then
			kmake defconfig kvm_guest.config
		else
			kmake defconfig
		fi
		cat -- "$here/guest.config" >>"$config"
		kmake olddefconfig
	fi
	dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$config" || true)
	[[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
	grep -qx 'CONFIG_KVM=y' "$config" || die 'CONFIG_KVM is off'
	grep -qx 'CONFIG_KVM_AMD=y' "$config" || die 'CONFIG_KVM_AMD is off'
	grep -qx 'CONFIG_KVM_INTEL=y' "$config" || die 'CONFIG_KVM_INTEL is off'
	grep -qx 'CONFIG_KVM_SMM=y' "$config" || die 'CONFIG_KVM_SMM is off'
	grep -qx 'CONFIG_KASAN=y' "$config" || die 'CONFIG_KASAN is off'
	grep -qx 'CONFIG_KASAN_GENERIC=y' "$config" || die 'generic KASAN is off'
	grep -qx 'CONFIG_PROVE_LOCKING=y' "$config" || die 'lockdep is off'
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
	gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/events" "$here/events.c"
	gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/console-drain" \
		"$here/console-drain.c"
	install -m 755 "$here/init" "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
	local append image accel cpu status=0
	append="earlyprintk=serial,ttyS0,115200 console=ttyS0,115200"
	append+=" panic=1 oops=panic loglevel=7 tsc=reliable mitigations=off"
	append+=" sysctl.kernel.hung_task_timeout_secs=600"
	accel=$ACCEL
	if [[ $accel == kvm ]]; then
		[[ -e /dev/kvm ]] || die 'this run needs /dev/kvm'
		cpu=host
	else
		accel='tcg,thread=multi'
		cpu='max,+svm,vendor=AuthenticAMD'
	fi
	if [[ -n ${IMAGE:-} ]]; then
		image=$IMAGE
	else
		image=$work/build/arch/x86/boot/bzImage
	fi
	[[ -f $image ]] || die "no kernel $image"
	: >"$work/serial.raw"
	printf '+ qemu-system-x86_64 accel=%s cpu=%s smp=2 mem=2G kernel=%s\n' \
		"$ACCEL" "$cpu" "$kernel_kind"
	timeout --kill-after=20 "${TIMEOUT:-1800}" qemu-system-x86_64 \
		-accel "$accel" -cpu "$cpu" -smp 2 -m 2G \
		-display none -monitor none -no-reboot -nic none \
		-serial "file:$work/serial.raw" \
		-kernel "$image" -initrd "$work/initramfs.gz" \
		-append "$append" || status=$?
	tr -d '\r' <"$work/serial.raw" >"$log"
	rm -f -- "$work/serial.raw"
	return "$status"
}

if [[ -z ${IMAGE:-} && -z ${BOOT_ONLY:-} ]]; then
	build
fi
[[ -z ${BUILD_ONLY:-} ]] || exit 0
pack
boot_status=0
boot || boot_status=$?
if [[ -f $log ]]; then
	sed -n '/^=== the guest/,$p' "$log"
fi
check_log "$log" "$boot_status"
