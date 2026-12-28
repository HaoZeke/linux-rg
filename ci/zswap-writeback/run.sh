#!/usr/bin/env bash
# Build a kernel from the patched tree and run ci/zswap-writeback/init under
# QEMU, with KASAN and lockdep when DEBUG=1.
#
#   ci/zswap-writeback/run.sh TREE WORKDIR
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves. WORKDIR
# keeps the build and serial.log. BUILD=0 boots IMAGE, or the bzImage an
# earlier run left in WORKDIR. EXPECT=stop requires the cgroup's oom_kill
# count to stay 0 while writeback is attempted. EXPECT=oom requires that
# count to rise. ACCEL is kvm or tcg. MB, HIGH and CAP are the hog and the
# two memory limits, in MiB. DROP is 1 to also write back through drop_caches,
# which walks the whole pool. Leave it at 0. The workflow does not set it,
# and the measured trigger is the shrinker scan.
set -euo pipefail

usage='usage: ci/zswap-writeback/run.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}"
work=$(cd -- "$2" && pwd)
log=$work/serial.log
expect=${EXPECT:-stop}
debug=${DEBUG:-0}
fragments=("$here/guest.config")
[[ $debug == 0 ]] || fragments+=("$here/debug.config")

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

case $expect in
stop | oom) ;;
*) die "EXPECT must be stop or oom" ;;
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

build() {
	local config=$work/build/.config dropped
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
	gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/hog" "$here/hog.c"
	install "$here/init" "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
	local image=$1 status=0
	rm -f -- "$work/swap.img"
	truncate -s 2G "$work/swap.img"
	: >"$work/serial.raw"
	timeout --kill-after=20 "${TIMEOUT:-1500}" qemu-system-x86_64 \
		"${qemu_cpu[@]}" -smp 2 -m 2G \
		-display none -monitor none -no-reboot -nic none \
		-serial "file:$work/serial.raw" \
		-drive "file=$work/swap.img,format=raw,if=virtio,cache=unsafe" \
		-kernel "$image" -initrd "$work/initramfs.gz" \
		-append "console=ttyS0 panic=1 oops=panic loglevel=5 hung_task_timeout_secs=600 rcupdate.rcu_cpu_stall_suppress=1 zswap.enabled=1 zswap.compressor=zstd zswap.max_pool_percent=50 zswap_wb.mb=${MB:-32} zswap_wb.high=${HIGH:-48} zswap_wb.cap=${CAP:-8} zswap_wb.drop=${DROP:-0}" || status=$?
	rm -f -- "$work/swap.img"
	tr -d '\r' <"$work/serial.raw" >"$log"
	rm -f -- "$work/serial.raw"
	return "$status"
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
hard='KASAN:|UBSAN:|Oops:|BUG:|INFO: (task|rcu|possible)|\] WARNING:'
if grep -qE "$hard" "$log"; then
	grep -nE -m 1 -A 40 "$hard" "$log" >&2
	die "the kernel reported a fault, see $log"
fi
if [[ $expect == stop ]] && grep -q 'Call Trace:' "$log"; then
	grep -n -m 1 -A 20 'Call Trace:' "$log" >&2
	die "the kernel printed a call trace, see $log"
fi
grep -q '^zswap-wb: lockdep on$' "$log" || die "lockdep was off"
grep -q '^zswap-wb: kasan on$' "$log" || die "kasan was off"
grep -qx 'zswap-wb: 0 checks failed' "$log" ||
	die "the guest setup failed (QEMU exit status $boot_status), see $log"
result=$(grep -m 1 '^zswap-wb: result ' "$log" || true)
[[ -n $result ]] || die "the guest printed no result"
before=$(sed -n 's/.*oom_kill_before=\([0-9][0-9]*\).*/\1/p' <<<"$result")
after=$(sed -n 's/.*oom_kill_after=\([0-9][0-9]*\).*/\1/p' <<<"$result")
alive=$(sed -n 's/.*child_alive=\([0-9][0-9]*\).*/\1/p' <<<"$result")
reject_before=$(sed -n 's/.*reject_before=\([0-9][0-9]*\).*/\1/p' <<<"$result")
reject_after=$(sed -n 's/.*reject_after=\([0-9][0-9]*\).*/\1/p' <<<"$result")
[[ -n $before && -n $after && -n $alive && -n $reject_before && -n $reject_after ]] ||
	die "the result line is incomplete: $result"
case $expect in
stop)
	[[ $before == 0 && $after == 0 && $alive == 1 ]] ||
		die "writeback killed or was not attempted: $result"
	[[ $reject_after -gt $reject_before ]] ||
		die "writeback did not fail an allocation: $result"
	;;
oom)
	[[ $after -gt $before ]] ||
		die "oom_kill did not rise: $result"
	;;
esac
echo "ok: zswap writeback EXPECT=$expect ($result)"
