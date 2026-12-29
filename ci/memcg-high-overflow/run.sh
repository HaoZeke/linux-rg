#!/usr/bin/env bash
# Build a kernel from TREE and boot the memory.high overflow guest.
#
#   ci/memcg-high-overflow/run.sh TREE WORKDIR
#
# TREE is a Linux tree, with 0120 or without it. The configuration is
# defconfig, kvm_guest.config and guest.config. WORKDIR keeps the build
# and serial.log. From the environment:
#
#   MODE     new with 0120, old without it
#   IMAGE    boot this bzImage and do not build
#   ACCEL    kvm when /dev/kvm exists, otherwise tcg
#   CPU      max with kvm, qemu64 with tcg
#   SMP      2
#   MEM      2G
#   TIMEOUT  of the guest, 900 seconds
#   LOG      WORKDIR/serial.log
#   BUILD_ONLY  1 does not start the guest
#   BOOT_ONLY   1 takes the kernel that is in WORKDIR, or IMAGE
set -euo pipefail

export KBUILD_BUILD_USER=linux-rg
export KBUILD_BUILD_HOST=archlinux
export SOURCE_DATE_EPOCH=1766880000
export KBUILD_BUILD_TIMESTAMP
KBUILD_BUILD_TIMESTAMP=$(date -Ru -d "@${SOURCE_DATE_EPOCH}")
export KBUILD_BUILD_TIMESTAMP

usage='usage: ci/memcg-high-overflow/run.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
log=${LOG:-$work/serial.log}
mode=${MODE:-new}
fault='KASAN:|UBSAN:|Oops:|BUG:|INFO: (task|rcu)|possible .*deadlock|\] WARNING:'

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

if [[ -z ${ACCEL:-} ]]; then
	if [[ -c /dev/kvm ]]; then
		ACCEL=kvm
	else
		ACCEL=tcg
	fi
fi
if [[ -z ${CPU:-} ]]; then
	if [[ $ACCEL == kvm ]]; then
		CPU=max
	else
		CPU=qemu64
	fi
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
	grep -qx 'CONFIG_MEMCG=y' "$config" || die 'CONFIG_MEMCG is off'
	grep -qx 'CONFIG_HZ_1000=y' "$config" || die 'CONFIG_HZ_1000 is off'
	grep -qx 'CONFIG_HZ=1000' "$config" || die 'CONFIG_HZ is not 1000'
	grep -qx 'CONFIG_KASAN=y' "$config" || die 'CONFIG_KASAN is off'
	grep -qx 'CONFIG_KASAN_GENERIC=y' "$config" || die 'generic KASAN is off'
	grep -qx 'CONFIG_PROVE_LOCKING=y' "$config" || die 'lockdep is off'
	grep -qx 'CONFIG_KPROBE_EVENTS=y' "$config" || die 'kprobe events are off'
	grep -qx 'CONFIG_FUNCTION_GRAPH_TRACER=y' "$config" || die 'function_graph is off'
	grep -qx '# CONFIG_SWAP is not set' "$config" || die 'swap is on'
	grep -qx '# CONFIG_TRANSPARENT_HUGEPAGE is not set' "$config" || die 'THP is on'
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
	gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/high-touch" \
		"$here/high-touch.c"
	gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/console-drain" \
		"$here/console-drain.c"
	install "$here/init" "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
	local append="earlyprintk=serial,ttyS0,115200 console=ttyS0,115200" kernel accel
	append+=" panic=1 oops=panic loglevel=7 tsc=reliable mitigations=off"
	append+=" hung_task_timeout_secs=600"
	if [[ -n ${IMAGE:-} ]]; then
		kernel=$IMAGE
	else
		kernel=$work/build/arch/x86/boot/bzImage
	fi
	[[ -f $kernel ]] || die "no kernel $kernel"
	if [[ $ACCEL == tcg ]]; then
		accel=tcg,thread=multi
	else
		accel=$ACCEL
	fi
	: >"$log.raw"
	timeout --kill-after=20 "${TIMEOUT:-900}" qemu-system-x86_64 \
		-accel "$accel" -cpu "$CPU" -smp "${SMP:-2},cores=${SMP:-2},threads=1" \
		-m "${MEM:-2G}" \
		-display none -monitor none -no-reboot -nic none \
		-serial "file:$log.raw" \
		-kernel "$kernel" -initrd "$work/initramfs.gz" \
		-append "$append"
}

field() {
	sed -n "s/^memcg-high-overflow: $1=//p" "$log" | head -n 1
}

if [[ -z ${IMAGE:-} && -z ${BOOT_ONLY:-} ]]; then
	build
fi
[[ -z ${BUILD_ONLY:-} ]] || exit 0
pack
status=0
boot || status=$?
tr -d '\r' <"$log.raw" >"$log"
rm -- "$log.raw"
sed -n '/^=== the guest/,$p' "$log"
if [[ $status -eq 124 || $status -eq 137 ]]; then
	die "QEMU timed out after ${TIMEOUT:-900}s, see $log"
fi
if grep -qE "$fault" "$log"; then
	grep -nE -m 1 -A 40 "$fault" "$log"
	die "the kernel reported a fault, see $log"
fi
if grep -q 'memcg-high-overflow: FAIL' "$log"; then
	die "a check failed, see $log"
fi
grep -qx 'memcg-high-overflow: kasan on' "$log" || die 'kasan was off'
grep -qx 'memcg-high-overflow: lockdep on' "$log" || die 'lockdep was off'
grep -qx 'memcg-high-overflow: debug_locks=1' "$log" || die 'lockdep turned off during the run'
grep -qx 'memcg-high-overflow: hz=1000' "$log" || die 'HZ is not 1000'
grep -qx 'memcg-high-overflow: memcg on' "$log" || die 'memcg was off'
grep -qx 'memcg-high-overflow: swap off' "$log" || die 'swap was on'
grep -qx 'memcg-high-overflow: thp off' "$log" || die 'THP was on'
grep -qx 'memcg-high-overflow: guest exit 0' "$log" ||
	die "the guest did not pass (QEMU exit status $status), see $log"

calls=$(field calls)
timeout_arg=$(field timeout)
usage=$(field usage_pages)
high=$(field high_bytes)
[[ -n $calls && -n $timeout_arg && -n $usage && -n $high ]] ||
	die "the result lines are incomplete, see $log"
[[ $usage == 2049 && $high == 4096 ]] ||
	die "the fault was not 2048 pages over memory.high of 4096, see $log"
case $mode in
new)
	[[ $calls == 1 && $timeout_arg == 2000 ]] ||
		die "patched kernel did not sleep for 2*HZ, calls=$calls timeout=$timeout_arg"
	;;
old)
	[[ $calls == 0 && $timeout_arg == none ]] ||
		die "unpatched kernel did not skip the sleep, calls=$calls timeout=$timeout_arg"
	;;
*)
	die "MODE must be new or old"
	;;
esac
echo "memcg-high-overflow guest: passed mode=$mode calls=$calls timeout=$timeout_arg usage=$usage high=$high"
