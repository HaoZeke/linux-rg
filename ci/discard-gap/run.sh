#!/usr/bin/env bash
# Build a kernel from the patched tree and run ci/discard-gap/init under
# QEMU, with KASAN and lockdep when DEBUG=1.
#
#   ci/discard-gap/run.sh TREE WORKDIR
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves. WORKDIR
# keeps the build and serial.log. BUILD=0 boots IMAGE, or the bzImage an
# earlier run left in WORKDIR. EXPECT=kept requires the byte pattern in the
# gap to stay, the clone to be rejected for its segment count, and both
# discards to return errno 5. EXPECT=wiped requires that gap to be zero
# and the second range to keep the pattern. ACCEL is kvm or tcg. A QEMU
# timeout fails the run.
#
# build() copies submit.c into the tree. BLKDISCARD holds the inode lock
# until the ioctl returns, so the guest cannot merge two discards itself.
set -euo pipefail

usage='usage: ci/discard-gap/run.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}"
work=$(cd -- "$2" && pwd)
log=$work/serial.log
expect=${EXPECT:-kept}
debug=${DEBUG:-0}
fragments=("$here/guest.config")
[[ $debug == 0 ]] || fragments+=("$here/debug.config")

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

case $expect in
kept | wiped) ;;
*) die "EXPECT must be kept or wiped" ;;
esac

for tool in busybox qemu-system-x86_64 cpio gcc timeout; do
	command -v "$tool" >/dev/null || die "$tool is missing"
done

case ${ACCEL:-kvm} in
kvm)
	[[ -e /dev/kvm ]] || die "this run needs /dev/kvm"
	qemu_cpu=(-accel kvm -cpu host)
	;;
tcg)
	qemu_cpu=(-accel tcg -cpu qemu64)
	;;
*)
	die "ACCEL must be kvm or tcg"
	;;
esac

kmake() {
	make -C "$tree" O="$work/build" ARCH=x86 -s -j"$(nproc)" "$@"
}

install_submit() {
	cp -- "$here/submit.c" "$tree/block/discard-gap-submit.c"
	if ! grep -q 'discard-gap-submit.o' "$tree/block/Makefile"; then
		printf '\nobj-y += discard-gap-submit.o\n' >>"$tree/block/Makefile"
	fi
}

build() {
	local config=$work/build/.config dropped
	install_submit
	mkdir -p -- "$work/build"
	kmake defconfig kvm_guest.config
	cat -- "${fragments[@]}" >>"$config"
	kmake olddefconfig
	dropped=$(cat -- "${fragments[@]}" | grep '^CONFIG_' | grep -vxFf "$config" || true)
	[[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
	kmake bzImage
}

pack() {
	local name stage=$work/stage
	rm -rf -- "$stage"
	mkdir -p -- "$stage"/{bin,dev,proc,sys,tmp}
	for name in $(busybox --list); do
		ln -s busybox "$stage/bin/$name"
	done
	install "$(command -v busybox)" "$stage/bin/busybox"
	gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/gap" "$here/gap.c"
	install "$here/init" "$stage/init"
	chmod 755 "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
	local image=$1 status=0
	rm -f -- "$work/vda.img" "$work/nvme.img"
	truncate -s 8M "$work/vda.img" "$work/nvme.img"
	: >"$work/serial.raw"
	timeout --kill-after=20 "${TIMEOUT:-900}" qemu-system-x86_64 \
		"${qemu_cpu[@]}" -smp 2 -m 2G \
		-display none -monitor none -no-reboot -nic none \
		-serial "file:$work/serial.raw" \
		-drive "file=$work/vda.img,if=none,id=vda,format=raw,discard=unmap" \
		-device virtio-blk-pci,drive=vda \
		-drive "file=$work/nvme.img,if=none,id=nvme,format=raw,discard=unmap" \
		-device nvme,drive=nvme,serial=gapnvme \
		-kernel "$image" -initrd "$work/initramfs.gz" \
		-append "console=ttyS0 panic=1 oops=panic loglevel=5 sysctl.kernel.hung_task_timeout_secs=600" || status=$?
	rm -f -- "$work/vda.img" "$work/nvme.img"
	tr -d '\r' <"$work/serial.raw" >"$log"
	rm -f -- "$work/serial.raw"
	return "$status"
}

field() {
	sed -n "s/.*$1=\\([0-9][0-9]*\\).*/\\1/p" <<<"$2"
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
[[ $boot_status == 0 ]] || die "qemu exited $boot_status, see $log"
grep -q '^discard-gap: lockdep on$' "$log" || die "lockdep was off"
grep -q '^discard-gap: debug_locks=1$' "$log" || die "lockdep turned off during the run"
grep -q '^discard-gap: kasan on$' "$log" || die "kasan was off"
grep -qx 'discard-gap: 0 checks failed' "$log" ||
	die "the guest setup failed (QEMU exit status $boot_status), see $log"
grep -qx 'discard-gap: init 0 checks failed' "$log" ||
	die "the guest init failed, see $log"

merged=$(field merged "$(grep -m 1 '^discard-gap: merged=' "$log")")
inflight=$(field inflight "$(grep -m 1 '^discard-gap: merged=' "$log")")
pre=$(field pre_5a "$(grep -m 1 '^discard-gap: pre_5a=' "$log")")
range_a_5a=$(field range_a_5a "$(grep -m 1 '^discard-gap: range_a_5a=' "$log")")
range_a_00=$(field range_a_00 "$(grep -m 1 '^discard-gap: range_a_5a=' "$log")")
gap_5a=$(field gap_5a "$(grep -m 1 '^discard-gap: range_a_5a=' "$log")")
gap_00=$(field gap_00 "$(grep -m 1 '^discard-gap: range_a_5a=' "$log")")
range_b_5a=$(field range_b_5a "$(grep -m 1 '^discard-gap: range_a_5a=' "$log")")
range_b_00=$(field range_b_00 "$(grep -m 1 '^discard-gap: range_a_5a=' "$log")")
errno_a=$(field discard_errno_a "$(grep -m 1 '^discard-gap: discard_errno_a=' "$log")")
errno_b=$(field discard_errno_b "$(grep -m 1 '^discard-gap: discard_errno_a=' "$log")")
dm_after=$(field dm_segments_after "$(grep -m 1 '^discard-gap: dm_segments_after=' "$log")")
vda_seg=$(field vda_segments "$(grep -m 1 '^discard-gap: vda_segments=' "$log")")
nvme_seg=$(field nvme_segments "$(grep -m 1 '^discard-gap: vda_segments=' "$log")")
[[ -n $merged && -n $inflight && -n $pre && -n $gap_5a && -n $gap_00 &&
	-n $range_a_5a && -n $range_a_00 && -n $range_b_5a && -n $range_b_00 &&
	-n $errno_a && -n $errno_b && -n $dm_after && -n $vda_seg && -n $nvme_seg ]] ||
	die "the result lines are incomplete, see $log"
[[ $vda_seg == 1 && $nvme_seg -gt 1 ]] || die "discard segment limits are wrong, see $log"
[[ $pre == 196608 ]] || die "the pattern was not on the disk before the discard"
[[ $merged == 1 && $inflight == 1 ]] || die "the discards did not merge: merged=$merged inflight=$inflight"

case $expect in
kept)
	[[ $gap_5a == 65536 && $range_a_5a == 65536 && $range_b_5a == 65536 ]] ||
		die "the gap was not left intact"
	[[ $errno_a == 5 && $errno_b == 5 ]] ||
		die "the discard returned $errno_a and $errno_b, want 5 and 5"
	[[ $dm_after == 1 ]] ||
		die "dm reported $dm_after discard segments after the reload, want 1"
	grep -q 'over max segments limit' "$log" ||
		die "the clone was not rejected for its segment count"
	;;
wiped)
	[[ $gap_00 == 65536 && $range_a_00 == 65536 && $range_b_5a == 65536 && $range_b_00 == 0 ]] ||
		die "the gap was not zeroed across the two ranges"
	[[ $errno_a == 0 && $errno_b == 0 ]] ||
		die "the unpatched discard did not complete"
	;;
esac
echo "ok: discard gap EXPECT=$expect merged=$merged gap_5a=$gap_5a gap_00=$gap_00 errno_a=$errno_a errno_b=$errno_b"
