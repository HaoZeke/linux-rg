#!/usr/bin/env bash
# Boot Linux 7.4 with and without 0075 and charge memory to cgroups over their
# memory.high from kernel threads and from other cgroups.
#
#   ci/memcg-high/run.sh TREE WORKDIR SRCDEST [KERNEL]...
#
# KERNEL is one or more of these; the default is without, with and unguarded:
#
#   stock      Linux 7.4 from kernel.org
#   without    the series of TREE, less 0075 when TREE has it
#   with       the series of TREE
#   unguarded  the same, less the part that keeps high_work from queueing
#              itself. It shows that the probe sees such a loop.
#
# report.py wants each check to fail on stock and without, and to pass on with.
# ACCEL=kvm (the default) uses /dev/kvm. ACCEL=tcg boots without it.
# WORKDIR/KERNEL.log is the serial console of the guest.
set -euo pipefail
export LC_ALL=C

usage='usage: ci/memcg-high/run.sh TREE WORKDIR SRCDEST [stock|without|with|unguarded]...'
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}"
work=$(cd -- "$2" && pwd)
mkdir -p -- "${3:?$usage}"
srcdest=$(cd -- "$3" && pwd)
shift 3
[[ $# -gt 0 ]] || set -- without with unguarded
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
patch=0075-mm-memcontrol-memory-high-kthread-zswap-fix.patch

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

for tool in busybox qemu-system-x86_64 cpio python3; do
	command -v "$tool" >/dev/null || die "$tool is missing"
done
case ${ACCEL:-kvm} in
kvm)
	[[ -e /dev/kvm ]] || die "this run needs /dev/kvm"
	qemu_cpu=( -accel kvm -cpu host )
	;;
tcg)
	qemu_cpu=( -accel tcg -cpu max )
	;;
*)
	die "ACCEL must be kvm or tcg"
	;;
esac

# The version line of the guest names these.
export KBUILD_BUILD_USER=linux-rg KBUILD_BUILD_HOST=guest

bash "$tree/scripts/linux-rg-ci-replay" "$srcdest" "$work/replay"
src=$(printf '%s\n' "$work/replay"/linux-*)
[[ -d $src ]] || die "no kernel tree in $work/replay"
cp -- "$src/mm/memcontrol.c" "$work/memcontrol.c"

apply() {
	patch -d "$src" -Np1 -F0 -s --batch "$@" || die "patch $* failed"
}

# build SOURCE OUT [CHECK]: CHECK compiles mm/memcontrol.o with W=1 first.
build() {
	local source=$1 out=$2 dropped
	kmake() { make -C "$source" O="$out" ARCH=x86 -s -j"$(nproc)" "$@"; }
	mkdir -p -- "$out"
	if [[ ! -f $out/.config ]]; then
		kmake defconfig kvm_guest.config
		cat -- "$here/guest.config" >>"$out/.config"
		kmake olddefconfig
		dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$out/.config" || true)
		[[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
	fi
	if [[ -n ${3:-} ]]; then
		kmake prepare
		rm -f -- "$out/mm/memcontrol.o"
		kmake W=1 mm/memcontrol.o 2>&1 | tee "$work/w1.log"
		[[ ! -s $work/w1.log ]] || die "make W=1 mm/memcontrol.o printed something"
		echo "ok: make W=1 mm/memcontrol.o printed nothing"
	fi
	kmake bzImage
}

stage=$work/stage
rm -rf -- "$stage"
mkdir -p -- "$stage"/{bin,dev,proc,sys,tmp}
install -- "$(command -v busybox)" "$stage/bin/busybox"
for applet in sh mount cat mkswap swapon sleep poweroff; do
	ln -s busybox "$stage/bin/$applet"
done
gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/probe" "$here/probe.c"
install -m755 -- "$here/init" "$stage/init"
(cd -- "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"

fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|Call Trace:'

boot() {
	local kernel=$1 image=$2 status=0
	local log=$work/$kernel.log raw=$work/$kernel.raw
	rm -f -- "$work/swap.img"
	truncate -s 1G "$work/swap.img"
	: >"$raw"
	timeout --kill-after=10 "${TIMEOUT:-900}" qemu-system-x86_64 \
		"${qemu_cpu[@]}" -smp 2 -m 1G \
		-display none -monitor none -no-reboot -nic none \
		-serial "file:$raw" \
		-drive "file=$work/swap.img,if=virtio,format=raw" \
		-kernel "$image" -initrd "$work/initramfs.gz" \
		-append "console=ttyS0,115200 panic=1 oops=panic loglevel=5" || status=$?
	rm -f -- "$work/swap.img"
	tr -d '\r' <"$raw" >"$log"
	rm -f -- "$raw"
	echo "== $kernel"
	grep '^memcg-high:' "$log" || true
	if grep -qE "$fault" "$log"; then
		grep -nE -m 1 -A 40 "$fault" "$log" >&2
		die "the kernel reported a fault, see $log"
	fi
	grep -q '^memcg-high: version Linux version 7\.4\.' "$log" ||
		die "the guest is not Linux 7.4 (QEMU status $status)"
	if ! grep -qx 'memcg-high: ok' "$log" || ! grep -qx 'memcg-high: probe_status 0' "$log"; then
		die "the probe did not finish (QEMU status $status), see $log"
	fi
	python3 "$here/report.py" "$kernel" "$log"
}

for kernel in "$@"; do
	cp -- "$work/memcontrol.c" "$src/mm/memcontrol.c"
	source=$src out=$work/build check=
	case $kernel in
	stock)
		source=$work/stock out=$work/build-stock
		rm -rf -- "$source"
		mkdir -p -- "$source"
		tar -C "$source" --strip-components=1 -xf "$srcdest/${src##*/}.tar.xz"
		;;
	without)
		# Later patches insert code around 0075, so reversing that
		# patch rejects. without.patch drops its behavior and leaves
		# those insertions in place.
		[[ ! -f $tree/$patch ]] || apply <"$here/without.patch"
		;;
	with)
		[[ -f $tree/$patch ]] || die "$tree has no $patch"
		check=1
		;;
	unguarded)
		apply <"$here/unguarded.patch"
		;;
	*)
		die "$usage"
		;;
	esac
	build "$source" "$out" "$check"
	boot "$kernel" "$out/arch/x86/boot/bzImage"
done
