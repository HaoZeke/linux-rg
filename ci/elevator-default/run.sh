#!/usr/bin/env bash
# Build a KASAN and lockdep kernel and boot ci/elevator-default/init.
#
#   ci/elevator-default/run.sh TREE WORKDIR
#
# TREE is a Linux tree, with 0114 or without it. The configuration is
# defconfig, kvm_guest.config and guest.config. WORKDIR keeps the build
# and serial.log. From the environment:
#
#   KERNEL      new with 0114, old without it
#   IMAGE       boot this bzImage and do not build
#   ACCEL       tcg, or kvm
#   CPU         qemu64 with tcg, host with kvm
#   SMP         4
#   MEM         2G
#   TIMEOUT     of the guest, 1800 seconds
#   LOG         WORKDIR/serial.log
#   BUILD_ONLY  1 does not start the guest
#   BOOT_ONLY   1 takes the kernel that is in WORKDIR
set -euo pipefail

export KBUILD_BUILD_USER=linux-rg
export KBUILD_BUILD_HOST=archlinux
export SOURCE_DATE_EPOCH=1766880000
export KBUILD_BUILD_TIMESTAMP
KBUILD_BUILD_TIMESTAMP=$(date -Ru -d "@${SOURCE_DATE_EPOCH}")
export KBUILD_BUILD_TIMESTAMP

usage='usage: ci/elevator-default/run.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
log=${LOG:-$work/serial.log}
kernel_gen=${KERNEL:-new}
accel=${ACCEL:-tcg}
fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|Call Trace:|possible circular locking dependency|possible recursive locking|inconsistent lock state|suspicious RCU'

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

if [[ $kernel_gen != new && $kernel_gen != old ]]; then
	die "KERNEL must be new or old"
fi
if [[ $accel != kvm && $accel != tcg ]]; then
	die "ACCEL must be kvm or tcg"
fi
if [[ $accel == kvm && ! -c /dev/kvm ]]; then
	die '/dev/kvm is missing'
fi

kmake() {
	make -C "$tree" O="$work/build" ARCH=x86 -s -j"$(nproc)" "$@"
}

build() {
	local config=$work/build/.config dropped
	kmake defconfig kvm_guest.config
	cat -- "$here/guest.config" >>"$config"
	kmake olddefconfig
	dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$config" || true)
	[[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
	grep -qx 'CONFIG_MQ_IOSCHED_DEADLINE=y' "$config" || die 'mq-deadline is not built in'
	grep -qx 'CONFIG_KASAN=y' "$config" || die 'CONFIG_KASAN is off'
	grep -qx 'CONFIG_KASAN_GENERIC=y' "$config" || die 'generic KASAN is off'
	grep -qx 'CONFIG_PROVE_LOCKING=y' "$config" || die 'lockdep is off'
	grep -qx 'CONFIG_SCSI_DEBUG=m' "$config" || die 'scsi_debug is not a module'
	grep -qx 'CONFIG_FUNCTION_GRAPH_TRACER=y' "$config" || die 'function_graph is off'
	grep -qx 'CONFIG_CRC_T10DIF=m' "$config" || die 'crc-t10dif is not a module'
	grep -qx '# CONFIG_BLK_DEV_LOOP is not set' "$config" || die 'the loop driver is built in'
	grep -qx '# CONFIG_MQ_IOSCHED_KYBER is not set' "$config" || die 'kyber is built in'
	kmake bzImage modules
}

pack() {
	local name stage=$work/stage crc debug
	crc=$work/build/lib/crc/crc-t10dif.ko
	debug=$work/build/drivers/scsi/scsi_debug.ko
	[[ -f $crc ]] || die "no module $crc"
	[[ -f $debug ]] || die "no module $debug"
	rm -rf -- "$stage"
	mkdir -p "$stage"/{bin,dev,proc,sys,tmp}
	for name in $(busybox --list); do
		ln -s busybox "$stage/bin/$name"
	done
	install "$(command -v busybox)" "$stage/bin/busybox"
	install "$crc" "$stage/crc-t10dif.ko"
	install "$debug" "$stage/scsi_debug.ko"
	install "$here/init" "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

result() {
	local key=$1
	grep -E -o "RESULT ${key}=-?[0-9]+" "$log" | tail -n 1 | cut -d= -f2
}

boot() {
	local append cpu=qemu64 kernel
	append="earlyprintk=serial,ttyS0,115200 console=ttyS0,115200"
	append+=" panic=1 oops=panic loglevel=8 ignore_loglevel mitigations=off"
	append+=" elv.kernel=${kernel_gen}"
	if [[ $accel == kvm ]]; then
		cpu=host
	fi
	if [[ -n ${IMAGE:-} ]]; then
		kernel=$IMAGE
	else
		kernel=$work/build/arch/x86/boot/bzImage
	fi
	[[ -f $kernel ]] || die "no kernel $kernel"
	: >"$log.raw"
	set +e
	timeout --kill-after=20 "${TIMEOUT:-1800}" qemu-system-x86_64 \
		-accel "$accel" -cpu "$cpu" -smp "${SMP:-4}" -m "${MEM:-2G}" \
		-display none -monitor none -no-reboot -nic none \
		-serial "file:$log.raw" \
		-kernel "$kernel" -initrd "$work/initramfs.gz" \
		-append "$append"
	status=$?
	set -e
	tr -d '\r' <"$log.raw" >"$log"
	rm -f -- "$log.raw"
	printf 'qemu_exit=%s\n' "$status" >>"$log"
	sed -n '/^=== the guest/,$p' "$log"
	if grep -qE "$fault" "$log"; then
		grep -nE -m 1 -A 40 "$fault" "$log" >&2 || true
		die "the kernel reported a fault, see $log"
	fi
	if grep -q '^FAIL' "$log"; then
		die "a check failed, see $log"
	fi
	[[ $status == 0 ]] || die "qemu exited $status, see $log"
	grep -qx 'elevator-default test: 0 checks failed' "$log" ||
		die "the guest did not pass, see $log"

	local trace sd deadline overrun under outside calls
	trace=$(sed -n '/^=== trace$/,/^=== trace end$/p' "$log")
	[[ -n $trace ]] || die 'the guest printed no trace'
	python3 "$here/count_trace.py" <<<"$trace" | tee "$work/counts.txt"
	sd=$(result sd)
	deadline=$(result deadline)
	overrun=$(result overrun)
	under=$(awk '/^quiesce_under / { print $2 }' "$work/counts.txt")
	outside=$(awk '/^quiesce_outside / { print $2 }' "$work/counts.txt")
	calls=$(awk '/^set_default / { print $2 }' "$work/counts.txt")
	[[ -n $sd && -n $deadline && -n $overrun && -n $under && -n $calls ]] ||
		die 'a result line is missing'
	[[ $overrun == 0 ]] || die "the trace buffer dropped $overrun events"
	[[ $sd -ge 8 ]] || die "registered $sd disks, want at least 8"
	[[ $deadline == "$sd" ]] || die "mq-deadline on $deadline of $sd new disks"
	[[ $calls == "$sd" ]] || die "elevator_set_default ran $calls times for $sd disks"
	[[ $outside == 0 ]] || die "blk_mq_quiesce_queue ran $outside times outside elevator_set_default"
	if [[ $kernel_gen == old ]]; then
		[[ $under == "$sd" ]] || die "quiesce under elevator_set_default was $under, want one per disk ($sd)"
	else
		[[ $under == 0 ]] || die "quiesce under elevator_set_default was $under, want 0"
	fi
	echo "RESULT set_default=$calls"
	echo "RESULT quiesce_under=$under"
	echo "RESULT quiesce_outside=$outside"
	echo "elevator-default ($kernel_gen): 0 checks failed"
}

if [[ -z ${BOOT_ONLY:-} && -z ${IMAGE:-} ]]; then
	build
fi
[[ -z ${BUILD_ONLY:-} ]] || exit 0
pack
boot
