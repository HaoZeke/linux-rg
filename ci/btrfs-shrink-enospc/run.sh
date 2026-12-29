#!/usr/bin/env bash
# Build a kernel from the patched tree and run a btrfs shrink under QEMU.
#
#   ci/btrfs-shrink-enospc/run.sh TREE WORKDIR
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves. The
# configuration is defconfig, kvm_guest.config and guest.config: btrfs and
# virtio-blk built in, generic KASAN and lockdep. WORKDIR keeps the build
# and serial.log. KERNEL is new (with 0122) or old (without it).
#
# The guest fills a 2 GiB single-profile filesystem until its data chunks
# are full and the device can still hold another chunk, then resizes the
# device to 256 MiB. Both kernels have to return ENOSPC from that resize
# and restore the device size. The following write does not fit in the
# data chunks. It returns ENOSPC on an old kernel and allocates a chunk
# on a new one.
#
# BUILD=0 boots IMAGE, or the bzImage an earlier run left in WORKDIR.
# ACCEL is kvm, tcg, or auto. auto uses kvm when /dev/kvm exists. A QEMU
# timeout fails the run. The serial console is a file, with carriage
# returns stripped.
set -euo pipefail

usage='usage: ci/btrfs-shrink-enospc/run.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}"
work=$(cd -- "$2" && pwd)
log=$work/serial.log
kernel_kind=${KERNEL:?KERNEL must be old or new}
disk=${DISK:-2G}
accel_req=${ACCEL:-auto}

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

case $kernel_kind in
old | new) ;;
*) die "KERNEL must be old or new" ;;
esac

for tool in busybox qemu-system-x86_64 cpio gcc timeout mkfs.btrfs truncate; do
	command -v "$tool" >/dev/null || die "$tool is missing"
done

case $accel_req in
auto)
	if [[ -e /dev/kvm ]]; then
		accel=kvm
	else
		accel=tcg
	fi
	;;
kvm | tcg) accel=$accel_req ;;
*) die "ACCEL must be kvm, tcg, or auto" ;;
esac

case $accel in
kvm)
	[[ -e /dev/kvm ]] || die "this run needs /dev/kvm"
	qemu_cpu=(-accel kvm -cpu host)
	;;
tcg)
	qemu_cpu=(-accel tcg,thread=multi -cpu qemu64)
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
	grep -qx 'CONFIG_BTRFS_FS=y' "$config" || die "CONFIG_BTRFS_FS did not stick"
	grep -qx 'CONFIG_KASAN_GENERIC=y' "$config" || die "generic KASAN did not stick"
	grep -qx 'CONFIG_PROVE_LOCKING=y' "$config" || die "lockdep did not stick"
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
	gcc -O2 -Wall -Wextra -Werror -static -D__user= -D__EXPORTED_HEADERS__ \
		-isystem "$tree/include/uapi" -o "$stage/bin/shrink" "$here/shrink.c"
	gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/console-drain" \
		"$here/console-drain.c"
	install -m 755 "$here/init" "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
	local image=$1 status=0 append
	rm -f -- "$work/disk.img"
	truncate -s "$disk" "$work/disk.img"
	mkfs.btrfs -q -f -d single -m single "$work/disk.img"
	# No "keep": the early console and ttyS0 would both write this UART.
	append="earlyprintk=serial,ttyS0,115200 console=ttyS0,115200"
	append+=" panic=1 oops=panic loglevel=7"
	append+=" sysctl.kernel.hung_task_timeout_secs=600"
	append+=" shrink.kernel=${kernel_kind}"
	: >"$work/serial.raw"
	printf '+ qemu-system-x86_64 accel=%s smp=2 mem=2G disk=%s kernel=%s\n' \
		"$accel" "$disk" "$kernel_kind"
	timeout --kill-after=20 "${TIMEOUT:-1800}" qemu-system-x86_64 \
		"${qemu_cpu[@]}" -smp 2 -m 2G \
		-display none -monitor none -no-reboot -nic none \
		-serial "file:$work/serial.raw" \
		-drive "file=$work/disk.img,if=virtio,format=raw" \
		-kernel "$image" -initrd "$work/initramfs.gz" \
		-append "$append" || status=$?
	tr -d '\r' <"$work/serial.raw" >"$log"
	rm -f -- "$work/serial.raw" "$work/disk.img"
	return "$status"
}

field() {
	sed -n "s/.*[[:space:]]$1=\\([0-9][0-9]*\\).*/\\1/p" <<<"$2"
}

image=${IMAGE:-}
if [[ ${BUILD:-1} == 1 ]]; then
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
hard='KASAN:|UBSAN:|Oops:|BUG:|INFO: (task|rcu|possible|trying to register non-static key|lockdep is turned off)|\] WARNING:'
if grep -qE "$hard" "$log"; then
	grep -nE -m 1 -A 40 "$hard" "$log" >&2
	die "the kernel reported a fault, see $log"
fi
if [[ $boot_status -eq 124 ]]; then
	die "QEMU timed out after ${TIMEOUT:-1800}s, see $log"
fi
[[ $boot_status -eq 0 ]] || die "qemu exited $boot_status, see $log"
grep -qx 'btrfs-shrink: lockdep on' "$log" || die "lockdep was off"
grep -qx 'btrfs-shrink: kasan on' "$log" || die "kasan was off"
grep -qx 'btrfs-shrink: debug_locks=1' "$log" || die "lockdep turned off during the run"
if grep -q '^FAIL\|^DIE ' "$log"; then
	die "a check failed, see $log"
fi
grep -qx 'btrfs-shrink test: 0 checks failed' "$log" ||
	die "the guest did not pass, see $log"

result=$(grep -m 1 '^RESULT ' "$log" || true)
[[ -n $result ]] || die "the guest printed no RESULT line, see $log"
got_kernel=$(sed -n 's/^RESULT kernel=\([^ ]*\).*/\1/p' <<<"$result")
shrink_errno=$(field shrink_errno "$result")
size_before=$(field size_before "$result")
size_after=$(field size_after "$result")
unallocated=$(field unallocated "$result")
data_total=$(field data_total "$result")
data_used=$(field data_used "$result")
data_free=$(field data_free "$result")
chunk=$(field chunk "$result")
request=$(field request "$result")
write_errno=$(field write_errno "$result")
write_bytes=$(field write_bytes "$result")
data_total_after=$(field data_total_after "$result")
fsync_errno=$(field fsync_errno "$result")
[[ -n $got_kernel && -n $shrink_errno && -n $size_before && -n $size_after &&
	-n $unallocated && -n $data_total && -n $data_used && -n $data_free &&
	-n $chunk && -n $request && -n $write_errno && -n $write_bytes &&
	-n $data_total_after && -n $fsync_errno ]] ||
	die "the RESULT line is incomplete: $result"

printf 'btrfs-shrink host: accel=%s kernel=%s shrink_errno=%s size_before=%s size_after=%s unallocated=%s data_total=%s data_used=%s data_free=%s chunk=%s request=%s write_errno=%s write_bytes=%s data_total_after=%s fsync_errno=%s\n' \
	"$accel" "$got_kernel" "$shrink_errno" "$size_before" "$size_after" \
	"$unallocated" "$data_total" "$data_used" "$data_free" "$chunk" \
	"$request" "$write_errno" "$write_bytes" "$data_total_after" "$fsync_errno"

# 28 is ENOSPC. 268435456 is the 256 MiB floor of the resize ioctl.
[[ $got_kernel == "$kernel_kind" ]] || die "RESULT kernel is $got_kernel"
[[ $shrink_errno -eq 28 ]] || die "shrink errno $shrink_errno, want 28 (ENOSPC)"
[[ $size_before -eq $size_after ]] ||
	die "device size $size_before became $size_after"
[[ $size_before -gt 268435456 ]] || die "device was not larger than 256 MiB"
[[ $data_total -gt 268435456 ]] || die "data chunks did not pass 256 MiB"
[[ $chunk -gt 0 && $unallocated -gt $chunk ]] ||
	die "unallocated $unallocated does not cover a chunk of $chunk"
[[ $fsync_errno -eq 0 ]] || die "fsync errno $fsync_errno"

[[ $request -gt $data_free ]] || die "write of $request fits in $data_free"
case $kernel_kind in
old)
	[[ $write_errno -eq 28 && $write_bytes -lt $request && $data_total_after -eq $data_total ]] ||
		die "old kernel write errno=$write_errno bytes=$write_bytes data_total $data_total to $data_total_after"
	;;
new)
	[[ $write_errno -eq 0 && $write_bytes -eq $request && $data_total_after -gt $data_total ]] ||
		die "new kernel write errno=$write_errno bytes=$write_bytes data_total $data_total to $data_total_after"
	;;
esac
echo 'btrfs-shrink guest: passed'
