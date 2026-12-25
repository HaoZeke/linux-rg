#!/usr/bin/env bash
# Boot a kernel in a guest that has a partitioned disk, loop devices and event
# devices, and check what 0079 changes about them.
#
#   run.sh build TREE OUT [FRAGMENT]...
#   run.sh w1 TREE OUT LOG
#   run.sh guest OUT RECORD base|scan|noscan
#
# TREE is a source tree, for example the one that scripts/linux-rg-ci-replay
# leaves. The kernel is defconfig, kvm_guest.config, guest.config and the
# fragments. OUT holds that build. RECORD gets what the guest printed, and
# RECORD.console all of its console. w1 compiles what 0079 touches once more, with
# W=1, and fails when the compiler says anything.
#
# base is a kernel without 0079, scan and noscan are one with it. base and
# noscan start with block.no_part_scan=1, scan starts without the parameter.
# ACCEL=tcg runs the guest without KVM. SECONDS_RACE is the length of the part
# that races close() with events, 10 without it.
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
# The same faults as in scripts/linux-rg-boot-test.
fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|Call Trace:'

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

build() {
	local tree out dropped
	tree=$(cd -- "$1" && pwd)
	mkdir -p "$2"
	out=$(cd -- "$2" && pwd)
	shift 2
	kmake() { make -C "$tree" O="$out" ARCH=x86 -j"$(nproc)" "$@"; }
	kmake -s defconfig kvm_guest.config
	cat "$here/guest.config" "$@" >"$out/guest.config"
	cat "$out/guest.config" >>"$out/.config"
	kmake -s olddefconfig
	dropped=$(grep '^CONFIG_' "$out/guest.config" | grep -vxFf "$out/.config" || true)
	[[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
	kmake -s bzImage modules
}

w1() {
	local tree out log=$3 object objects=(block/genhd.o block/partitions/core.o
		drivers/block/loop.o drivers/input/evdev.o)
	tree=$(cd -- "$1" && pwd)
	out=$(cd -- "$2" && pwd)
	rm -f -- "${objects[@]/#/$out/}"
	make -C "$tree" O="$out" ARCH=x86 -j"$(nproc)" W=1 "${objects[@]}" 2>&1 | tee "$log"
	for object in "${objects[@]}"; do
		grep -qE "CC .*$object" "$log" || die "$object was not compiled"
	done
	! grep -iE 'warning|error:' "$log" || die "the compiler complains, see $log"
}

# want NAME yes|no
want() {
	grep -qx "CHECK $1 $2" "$record" || wrong+=("$1 is not $2")
}

guest() {
	local out=$1 kind=$3 stage name status=0 append wrong=()
	record=$2
	mkdir -p "$(dirname -- "$record")"
	stage=$(mktemp -d)
	mkdir -p "$stage"/{bin,dev,proc,sys,tmp}
	for name in $(busybox --list); do
		ln -s busybox "$stage/bin/$name"
	done
	install "$(command -v busybox)" "$stage/bin/busybox"
	gcc -O2 -static -pthread -Wall -Wextra -Werror -o "$stage/bin/probe" "$here/probe.c"
	install "$here/init" "$stage/init"
	install -m644 "$out/drivers/input/evdev.ko" "$stage/evdev.ko"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$record.initramfs"
	"$stage/bin/probe" mkdisk "$record.disk"
	rm -rf -- "$stage"
	append="console=ttyS0 panic=-1 oops=panic printk.devkmsg=on probe_seconds=${SECONDS_RACE:-10}"
	[[ $kind == scan ]] || append+=" block.no_part_scan=1"
	timeout --kill-after=10 "${TIMEOUT:-600}" qemu-system-x86_64 \
		-accel "${ACCEL:-kvm}" -cpu max -smp 4 -m "${MEMORY:-1G}" -display none \
		-monitor none -no-reboot -nic none -serial "file:$record.raw" \
		-drive "file=$record.disk,format=raw,if=virtio" \
		-kernel "$out/arch/x86/boot/bzImage" -initrd "$record.initramfs" \
		-append "$append" || status=$?
	tr -d '\r' <"$record.raw" >"$record.console"
	rm -f -- "$record.initramfs" "$record.raw" "$record.disk"
	sed -n '/^=== begin$/,/^=== end$/{/^===/d;p}' "$record.console" >"$record"
	cat "$record"
	if grep -qE "$fault" "$record.console"; then
		grep -nE -m 1 -A 60 "$fault" "$record.console" >&2
		die "the kernel reported a fault, see $record.console"
	fi
	grep -qx '=== end' "$record.console" || {
		tail -n 40 "$record.console" >&2
		die "the guest did not finish (QEMU exit status $status), see $record.console"
	}

	want race yes
	want unload yes
	want off-loop-partition yes
	want off-again-partition yes
	if [[ $kind == base ]]; then
		want shared-close-waits-once yes
		want last-close-waits-twice yes
	else
		want on-addpart yes
		want shared-close-never-waits yes
		want last-close-waits-once yes
	fi
	local at_boot=yes at_runtime=no
	[[ $kind != noscan ]] || at_boot=no
	[[ $kind != base ]] || at_runtime=yes
	for name in boot-disk-partition loop-partition loop-parser-ran; do
		want $name $at_boot
	done
	for name in on-loop-partition on-loop-parser-ran on-reread-parser-ran; do
		want $name $at_runtime
	done
	((${#wrong[@]} == 0)) || die "$kind: $(printf '%s; ' "${wrong[@]}")"
	echo "ok: the kernel does what $kind has to do"
}

case "${1:-} $#" in
"build "[3-9]) shift && build "$@" ;;
"w1 4") shift && w1 "$@" ;;
"guest 4")
	case $4 in
	base | scan | noscan) guest "$2" "$3" "$4" ;;
	*) die "no such kind of kernel: $4" ;;
	esac
	;;
*)
	sed -n 's/^#   run.sh/usage: run.sh/p' "$0" >&2
	exit 2
	;;
esac
