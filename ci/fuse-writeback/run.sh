#!/usr/bin/env bash
# Build a kernel from TREE and boot the FUSE writeback guest.
#
#   ci/fuse-writeback/run.sh TREE WORKDIR
#
# TREE is a Linux tree, with 0119 or without it. The configuration is
# defconfig, kvm_guest.config and guest.config. WORKDIR keeps the build
# and serial.log. From the environment:
#
#   KERNEL   new with 0119, old without it. The guest expects fsync to
#            return EIO and the bad-inode store to raise SIGBUS, or
#            fsync to return 0 and the store to complete.
#   IMAGE    boot this bzImage and do not build
#   ACCEL    kvm or tcg. kvm when /dev/kvm exists, otherwise tcg
#   SMP      2
#   MEM      2G
#   TIMEOUT  of the guest, 900 seconds
#
# The serial line is console=ttyS0 only. Keeping the early console mixes
# its bytes into the guest output, so that console is not enabled. The guest lowers
# the console log level before the result lines and restores it after
# dmesg has been copied into the log. The log is read after QEMU exits.
# A timeout is a failed run.
set -euo pipefail

export KBUILD_BUILD_USER=linux-rg
export KBUILD_BUILD_HOST=archlinux
export SOURCE_DATE_EPOCH=1766880000
export KBUILD_BUILD_TIMESTAMP
KBUILD_BUILD_TIMESTAMP=$(date -Ru -d "@${SOURCE_DATE_EPOCH}")
export KBUILD_BUILD_TIMESTAMP

usage='usage: ci/fuse-writeback/run.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
log=$work/serial.log
kernel_mode=${KERNEL:-new}
fault='KASAN:|UBSAN:|Oops:|BUG:|INFO: (task|rcu|possible|trying to register non-static key|lockdep is turned off)|\] WARNING:'

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

case $kernel_mode in
new | old) ;;
*) die "KERNEL must be new or old" ;;
esac

for tool in busybox qemu-system-x86_64 cpio gcc timeout; do
	command -v "$tool" >/dev/null || die "$tool is missing"
done

if [[ -z ${ACCEL:-} ]]; then
	if [[ -c /dev/kvm ]]; then
		ACCEL=kvm
	else
		ACCEL=tcg
	fi
fi
case $ACCEL in
kvm)
	[[ -e /dev/kvm ]] || die "this run needs /dev/kvm"
	qemu_cpu=(-accel kvm -cpu host)
	;;
tcg)
	qemu_cpu=(-accel tcg,thread=multi -cpu qemu64)
	;;
*)
	die "ACCEL must be kvm or tcg"
	;;
esac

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
	grep -qx 'CONFIG_FUSE_FS=y' "$config" || die 'FUSE is not built in'
	grep -qx 'CONFIG_KASAN=y' "$config" || die 'CONFIG_KASAN is off'
	grep -qx 'CONFIG_KASAN_GENERIC=y' "$config" || die 'generic KASAN is off'
	grep -qx 'CONFIG_PROVE_LOCKING=y' "$config" || die 'lockdep is off'
	if grep -qx 'CONFIG_DEBUG_STACK_USAGE=y' "$config"; then
		die 'CONFIG_DEBUG_STACK_USAGE is on'
	fi
	kmake bzImage
}

pack() {
	local name stage=$work/stage
	rm -rf -- "$stage"
	mkdir -p -- "$stage"/{bin,dev,proc,sys,tmp,mnt}
	for name in $(busybox --list); do
		ln -s busybox "$stage/bin/$name"
	done
	install "$(command -v busybox)" "$stage/bin/busybox"
	gcc -O2 -Wall -Wextra -Werror -static -iquote "$tree/include/uapi" \
		-o "$stage/bin/fuse-wb" "$here/fuse-wb.c"
	install "$here/init" "$stage/init"
	chmod 755 "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
	local image=$1 status=0
	: >"$work/serial.raw"
	timeout --kill-after=20 "${TIMEOUT:-900}" qemu-system-x86_64 \
		"${qemu_cpu[@]}" -smp "${SMP:-2}" -m "${MEM:-2G}" \
		-display none -monitor none -no-reboot -nic none \
		-serial "file:$work/serial.raw" \
		-kernel "$image" -initrd "$work/initramfs.gz" \
		-append "console=ttyS0 panic=1 oops=panic loglevel=5 sysctl.kernel.hung_task_timeout_secs=600 tsc=reliable mitigations=off fusewb.kernel=${kernel_mode}" || status=$?
	tr -d '\r' <"$work/serial.raw" >"$log"
	rm -f -- "$work/serial.raw"
	return "$status"
}

field() {
	sed -n "s/.*$1=\\([0-9][0-9]*\\).*/\\1/p" <<<"$2"
}

image=${IMAGE:-}
if [[ ${BUILD:-1} == 1 && -z $image ]]; then
	build
	image=$work/build/arch/x86/boot/bzImage
elif [[ -z $image ]]; then
	image=$work/build/arch/x86/boot/bzImage
fi
[[ -f $image ]] || die "no kernel image at $image"
pack
boot_status=0
boot "$image" || boot_status=$?
sed -n '/^=== the guest/,$p' "$log"
if grep -qE "$fault" "$log"; then
	grep -nE -m 1 -A 40 "$fault" "$log" >&2
	die "the kernel reported a fault, see $log"
fi
[[ $boot_status == 0 ]] || die "qemu exited $boot_status, see $log"
grep -q '^fuse-wb: lockdep on$' "$log" || die "lockdep was off"
grep -q '^fuse-wb: debug_locks=1$' "$log" || die "lockdep turned off during the run"
grep -q '^fuse-wb: kasan on$' "$log" || die "kasan was off"
grep -qx 'fuse-wb test: 0 checks failed' "$log" ||
	die "the guest test failed, see $log"
grep -qx 'fuse-wb: init 0 checks failed' "$log" ||
	die "the guest init failed, see $log"

result=$(grep -m 1 '^RESULT ' "$log" || true)
write_line=$(grep -m 1 '^fuse-wb: WRITE file=short ' "$log" || true)
short_count=$(grep -c '^fuse-wb: WRITE file=short ' "$log" || true)
[[ -n $result && -n $write_line ]] || die "the result lines are incomplete, see $log"
pwrite=$(field pwrite "$result")
pread=$(field pread "$result")
fsync_errno=$(field fsync_errno "$result")
mark_errno=$(field mark_errno "$result")
sigbus=$(field sigbus "$result")
offset=$(field offset "$write_line")
length=$(field length "$write_line")
cache=$(field cache "$write_line")
reply=$(field reply "$write_line")
[[ -n $pwrite && -n $pread && -n $fsync_errno && -n $mark_errno && -n $sigbus &&
	-n $offset && -n $length && -n $cache && -n $reply ]] ||
	die "the result lines are incomplete, see $log"
[[ $pwrite == 4096 && $pread == 4096 && $mark_errno == 5 ]] ||
	die "pwrite=$pwrite pread=$pread mark_errno=$mark_errno"
[[ $short_count == 1 && $offset == 0 && $length == 4096 && $cache == 1 && $reply == 2048 ]] ||
	die "short writeback was $short_count offset=$offset length=$length cache=$cache reply=$reply"

case $kernel_mode in
old)
	[[ $fsync_errno == 0 && $sigbus == 0 ]] ||
		die "unpatched fsync_errno=$fsync_errno sigbus=$sigbus, want 0 and 0"
	;;
new)
	[[ $fsync_errno == 5 && $sigbus == 1 ]] ||
		die "patched fsync_errno=$fsync_errno sigbus=$sigbus, want 5 and 1"
	;;
esac
echo "ok: fuse writeback KERNEL=$kernel_mode fsync_errno=$fsync_errno sigbus=$sigbus reply=$reply"
