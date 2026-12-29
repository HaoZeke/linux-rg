#!/usr/bin/env bash
# Build a kernel from TREE and write one zram page back twice.
#
#   ci/zram-writeback/run.sh TREE WORKDIR
#   ci/zram-writeback/run.sh --selftest
#
# TREE is a Linux tree, with 0123 or without it. The configuration is
# defconfig, kvm_guest.config when that target exists, and guest.config.
# WORKDIR keeps the build and serial.log. From the environment:
#
#   KERNEL   new with 0123, old without it. new wants one backing block.
#            old wants two. The store returns success on both.
#   IMAGE    boot this bzImage and do not build
#   ACCEL    kvm when /dev/kvm exists, otherwise tcg
#   CPU      host with kvm, qemu64 with tcg
#   SMP      2
#   MEM      2G
#   TIMEOUT  of the guest, seconds, default 900. A timeout fails the run.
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

usage='usage: ci/zram-writeback/run.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
fault='KASAN:|UBSAN:|Oops:|BUG:|INFO: (task|rcu|possible|trying to register non-static key|lockdep is turned off)|\] WARNING:'

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

field() {
	local key=$1 line=$2
	sed -n "s/.* ${key}=\\([0-9][0-9]*\\).*/\\1/p" <<<"$line"
}

verdict() {
	local log=$1 kind=$2 status=$3 result copies nonzero store readback
	local index sectors bd_count want reason=''

	if [[ $status != 0 ]]; then
		printf 'FAIL: qemu exited %s (timeout is 124), see %s\n' "$status" "$log" >&2
		return 1
	fi
	if grep -q -E "$fault" "$log"; then
		grep -n -E -m 1 -A 40 "$fault" "$log" >&2 || true
		printf 'FAIL: the kernel reported a fault, see %s\n' "$log" >&2
		return 1
	fi
	if grep -q '^FAIL' "$log"; then
		printf 'FAIL: a check failed, see %s\n' "$log" >&2
		return 1
	fi
	grep -q '^zram-writeback: lockdep on$' "$log" || reason='lockdep was off'
	grep -q '^zram-writeback: kasan on$' "$log" || reason='kasan was off'
	grep -q '^zram-writeback: debug_locks=1$' "$log" || reason='lockdep turned off during the run'
	grep -qx 'zram-writeback: init 0 checks failed' "$log" || reason='the guest did not pass'
	if [[ -n $reason ]]; then
		printf 'FAIL: %s, see %s\n' "$reason" "$log" >&2
		return 1
	fi
	result=$(grep -m 1 '^zram-writeback: result ' "$log" || true)
	[[ -n $result ]] || {
		printf 'FAIL: the guest printed no result, see %s\n' "$log" >&2
		return 1
	}
	index=$(field index "$result")
	copies=$(field copies "$result")
	nonzero=$(field nonzero "$result")
	store=$(field store "$result")
	readback=$(field readback "$result")
	sectors=$(field sectors "$result")
	bd_count=$(field bd_count "$result")
	[[ -n $index && -n $copies && -n $nonzero && -n $store && -n $readback &&
		-n $sectors && -n $bd_count ]] || {
		printf 'FAIL: the result line is incomplete: %s\n' "$result" >&2
		return 1
	}
	[[ $index == 7 && $store == 0 && $readback == 0 ]] || {
		printf 'FAIL: the write did not stick: %s\n' "$result" >&2
		return 1
	}
	case $kind in
	new) want=1 ;;
	old) want=2 ;;
	*)
		printf 'FAIL: KERNEL is new or old\n' >&2
		return 1
		;;
	esac
	[[ $copies == "$want" && $nonzero == "$want" && $sectors == $((want * 8)) ]] || {
		printf 'FAIL: backing file blocks: %s (want %s copies and %s sectors)\n' \
			"$result" "$want" $((want * 8)) >&2
		return 1
	}
	echo "zram-writeback guest: passed ($result)"
}

selftest() {
	local tmp good bad st
	tmp=$(mktemp -d)
	gcc -O2 -Wall -Wextra -Werror -static -o "$tmp/console-drain" \
		"$here/console-drain.c"
	"$tmp/console-drain"
	gcc -O2 -Wall -Wextra -Werror -static -o "$tmp/zram-wb" "$here/zram-wb.c"

	sample() {
		local copies=$1 sectors=$2 dest=$3
		cat >"$dest" <<EOF
=== the guest
zram-writeback: lockdep on
zram-writeback: kasan on
zram-writeback: result index=7 copies=${copies} nonzero=${copies} bd_count=1 bd_reads=0 bd_writes=1 store=0 readback=0 sectors=${sectors}
=== dmesg
zram-writeback: debug_locks=1
zram-writeback: init 0 checks failed
reboot: Power down
EOF
	}
	sample 2 16 "$tmp/old.log"
	sample 1 8 "$tmp/new.log"
	verdict "$tmp/old.log" old 0 >/dev/null
	verdict "$tmp/new.log" new 0 >/dev/null
	if verdict "$tmp/old.log" new 0 >/dev/null; then
		die 'two blocks were accepted on the patched kernel'
	fi
	if verdict "$tmp/new.log" old 0 >/dev/null; then
		die 'one block was accepted on the base kernel'
	fi
	st=0
	timeout --kill-after=1 1 sleep 30 || st=$?
	[[ $st == 124 ]] || die "timeout returned $st, want 124"
	if verdict "$tmp/old.log" old "$st" >/dev/null; then
		die 'a qemu timeout was accepted'
	fi
	bad=$tmp/kasan.log
	cp -- "$tmp/old.log" "$bad"
	printf 'KASAN: slab-out-of-bounds in scan_slots_for_writeback\n' >>"$bad"
	if verdict "$bad" old 0 >/dev/null; then
		die 'a KASAN report was accepted'
	fi
	bad=$tmp/split.log
	cat >"$bad" <<EOF
=== the guest
zram-writeback: lockdep on
zram-writeback: kasan on
zram-writeback: result index=7
copies=2 nonzero=2 bd_count=1 bd_reads=0 bd_writes=1 store=0 readback=0 sectors=16
=== dmesg
zram-writeback: debug_locks=1
zram-writeback: init 0 checks failed
EOF
	if verdict "$bad" old 0 >/dev/null; then
		die 'a split result line was accepted'
	fi
	rm -rf -- "$tmp"
	echo 'zram-writeback harness selftest: passed'
}

if [[ ${1:-} == --selftest ]]; then
	selftest
	exit 0
fi

tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
log=${LOG:-$work/serial.log}
kernel_kind=${KERNEL:-new}

case $kernel_kind in
new | old) ;;
*) die "KERNEL is new or old" ;;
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
kvm | tcg) ;;
*) die "ACCEL is kvm or tcg" ;;
esac
if [[ -z ${CPU:-} ]]; then
	if [[ $ACCEL == kvm ]]; then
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
	mkdir -p -- "$work/build"
	if [[ -f $tree/kernel/configs/kvm_guest.config || -f $tree/arch/x86/configs/kvm_guest.config ]]; then
		kmake defconfig kvm_guest.config
	else
		kmake defconfig
	fi
	cat -- "$here/guest.config" >>"$config"
	kmake olddefconfig
	dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$config" || true)
	[[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
	grep -qx 'CONFIG_ZRAM=y' "$config" || die 'CONFIG_ZRAM is not built in'
	grep -qx 'CONFIG_ZRAM_WRITEBACK=y' "$config" || die 'zram writeback is off'
	grep -qx 'CONFIG_BLK_DEV_LOOP=y' "$config" || die 'the loop device is off'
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
	gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/zram-wb" "$here/zram-wb.c"
	gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/console-drain" \
		"$here/console-drain.c"
	install "$here/init" "$stage/init"
	chmod 755 "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
	local append image accel cpu status=0
	append="earlyprintk=serial,ttyS0,115200 console=ttyS0,115200"
	append+=" panic=1 oops=panic loglevel=7 tsc=reliable mitigations=off"
	append+=" sysctl.kernel.hung_task_timeout_secs=600"
	accel=$ACCEL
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
	: >"$work/serial.raw"
	timeout --kill-after=20 "${TIMEOUT:-900}" qemu-system-x86_64 \
		-accel "$accel" -cpu "$cpu" -smp "${SMP:-2}" -m "${MEM:-2G}" \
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
verdict "$log" "$kernel_kind" "$boot_status"
