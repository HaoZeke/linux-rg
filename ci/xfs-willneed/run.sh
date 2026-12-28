#!/usr/bin/env bash
# Build a kernel from TREE and time 40 POSIX_FADV_WILLNEED calls on XFS.
#
#   ci/xfs-willneed/run.sh TREE WORKDIR
#
# TREE is a Linux tree, with 0117 or without it. The configuration is
# defconfig, kvm_guest.config and guest.config. WORKDIR keeps the build,
# the disk and serial.log. From the environment:
#
#   KERNEL   new with 0117, old without it. CHECK=0 prints the sum and
#            does not compare it. With CHECK=1, new must finish in under
#            3 s and old must take over 5 s. A slow host can take about
#            1.1 s with the patch, so the patched ceiling is 3 s.
#   PEER_LOG the other kernel's serial log. The unpatched sum must be at
#            least 4 times the patched sum.
#   BYTES    file size, default 18874368 (18 MiB). A 6 MiB file waited
#            3.130 s without the patch on a fast host, under the 5 s bar.
#   IMAGE    boot this bzImage and do not build
#   ACCEL    tcg, with thread=multi. kvm is accepted
#   CPU      qemu64 with tcg, host with kvm
#   SMP      2
#   MEM      2G
#   TIMEOUT  of the guest, seconds, default 900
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

usage='usage: ci/xfs-willneed/run.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
log=${LOG:-$work/serial.log}
kernel_kind=${KERNEL:-new}
bytes=${BYTES:-18874368}
fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|Call Trace:|possible .*deadlock|suspicious RCU'

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

case $kernel_kind in
new | old) ;;
*) die "KERNEL is new or old" ;;
esac

case ${ACCEL:-tcg} in
tcg | kvm) ;;
*) die "ACCEL is tcg or kvm" ;;
esac

if [[ -z ${CPU:-} ]]; then
	if [[ ${ACCEL:-tcg} == kvm ]]; then
		CPU=host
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
	grep -qx 'CONFIG_XFS_FS=y' "$config" || die 'CONFIG_XFS_FS is not built in'
	grep -qx 'CONFIG_KASAN=y' "$config" || die 'CONFIG_KASAN is off'
	grep -qx 'CONFIG_KASAN_GENERIC=y' "$config" || die 'generic KASAN is off'
	grep -qx 'CONFIG_PROVE_LOCKING=y' "$config" || die 'lockdep is off'
	grep -qx 'CONFIG_VIRTIO_BLK=y' "$config" || die 'virtio-blk is off'
	kmake bzImage
}

pack() {
	local name stage=$work/stage
	rm -rf -- "$stage"
	mkdir -p "$stage"/{bin,dev,mnt,proc,sys,tmp}
	for name in $(busybox --list); do
		ln -s busybox "$stage/bin/$name"
	done
	install "$(command -v busybox)" "$stage/bin/busybox"
	gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/willneed" \
		"$here/willneed.c"
	install "$here/init" "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
	local append image accel cpu
	append="earlyprintk=serial,ttyS0,115200,keep console=ttyS0,115200"
	append+=" panic=1 oops=panic loglevel=7 tsc=reliable mitigations=off"
	append+=" hung_task_timeout_secs=600"
	append+=" willneed.kernel=${kernel_kind} willneed.bytes=${bytes}"
	accel=${ACCEL:-tcg}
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
	rm -f -- "$work/disk.img"
	truncate -s 512M "$work/disk.img"
	mkfs.xfs -f -q "$work/disk.img"
	: >"$work/serial.raw"
	timeout --kill-after=20 "${TIMEOUT:-900}" qemu-system-x86_64 \
		-accel "$accel" -cpu "$cpu" -smp "${SMP:-2}" -m "${MEM:-2G}" \
		-display none -monitor none -no-reboot -nic none \
		-serial "file:$work/serial.raw" \
		-drive "file=$work/disk.img,if=virtio,format=raw,cache=writeback" \
		-kernel "$image" -initrd "$work/initramfs.gz" \
		-append "$append"
}

if [[ -z ${IMAGE:-} && -z ${BOOT_ONLY:-} ]]; then
	build
fi
[[ -z ${BUILD_ONLY:-} ]] || exit 0
pack
status=0
boot || status=$?
tr -d '\r' <"$work/serial.raw" >"$log"
rm -f -- "$work/serial.raw" "$work/disk.img"
sed -n '/^=== the guest/,$p' "$log"
if grep -qE "$fault" "$log"; then
	grep -nE -m 1 -A 40 "$fault" "$log" >&2
	die "the kernel reported a fault, see $log"
fi
if grep -q '^FAIL' "$log"; then
	die "a check failed, see $log"
fi
grep -qx 'xfs-willneed test: 0 checks failed' "$log" ||
	die "the guest did not pass (QEMU exit status $status), see $log"
grep -q '^xfs-willneed: lockdep on$' "$log" || die 'lockdep was off'
grep -q '^xfs-willneed: kasan on$' "$log" || die 'kasan was off'
result=$(grep -m 1 '^xfs-willneed: result ' "$log" || true)
[[ -n $result ]] || die 'the guest printed no result'
sum_us=$(sed -n 's/.*sum_us=\([0-9][0-9]*\).*/\1/p' <<<"$result")
calls=$(sed -n 's/.*calls=\([0-9][0-9]*\).*/\1/p' <<<"$result")
advise_fail=$(sed -n 's/.*advise_fail=\([0-9][0-9]*\).*/\1/p' <<<"$result")
[[ -n $sum_us && $calls == 40 && $advise_fail == 0 ]] ||
	die "the result line is incomplete: $result"
if [[ ${CHECK:-1} == 1 ]]; then
	if [[ $kernel_kind == old ]]; then
		[[ $sum_us -gt 5000000 ]] ||
			die "40 WILLNEED calls took ${sum_us} us, not over 5 s"
	else
		[[ $sum_us -lt 3000000 ]] ||
			die "40 WILLNEED calls took ${sum_us} us, not under 3 s"
	fi
	if [[ -n ${PEER_LOG:-} ]]; then
		peer_us=$(sed -n '/sum_us=/{s/.*sum_us=\([0-9][0-9]*\).*/\1/p;q;}' "$PEER_LOG")
		[[ -n $peer_us && $peer_us -gt 0 ]] ||
			die "PEER_LOG has no sum: $PEER_LOG"
		if [[ $kernel_kind == old ]]; then
			old_us=$sum_us
			new_us=$peer_us
		else
			new_us=$sum_us
			old_us=$peer_us
		fi
		[[ $old_us -ge $((new_us * 4)) ]] ||
			die "unpatched ${old_us} us is under 4 times patched ${new_us} us"
	fi
fi
echo "xfs-willneed guest: passed ($result)"
