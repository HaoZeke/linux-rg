#!/usr/bin/env bash
# Build a kernel from TREE and dequeue one HTB class that drops its last
# packet while a sibling is still queued.
#
#   ci/htb-dequeue-spin/run.sh TREE WORKDIR
#   ci/htb-dequeue-spin/run.sh --selftest
#
# TREE is a Linux tree. KERNEL=new is the tree with 0125. KERNEL=old is
# the same tree without it. The configuration is defconfig,
# kvm_guest.config when that target exists, and guest.config. WORKDIR
# keeps the build and serial.log. From the environment:
#
#   ACCEL   kvm when /dev/kvm exists, otherwise tcg. tcg uses thread=multi
#   CPU     host with kvm, qemu64 with tcg
#   SMP     2
#   MEM     2G
#   TIMEOUT of the guest, seconds, default 900. Status 124 fails the
#           patched kernel. The unpatched kernel may exit 124 when the
#           result line is already in the log, because the stuck CPU can
#           keep poweroff from returning.
#   LOG     WORKDIR/serial.log
#   IMAGE   boot this bzImage and do not build
#   BUILD_ONLY  1 does not start the guest
#   BOOT_ONLY   1 takes the kernel in WORKDIR, or IMAGE
#
# An existing WORKDIR/build/.config is kept, so a second build of the
# same tree only recompiles what changed. The patched kernel must deliver
# the sibling packet and keep the sender moving, with no KASAN or lockdep
# report. The unpatched kernel must deliver nothing and stop the sender.
set -euo pipefail

export KBUILD_BUILD_USER=linux-rg
export KBUILD_BUILD_HOST=archlinux
export SOURCE_DATE_EPOCH=1766880000
export KBUILD_BUILD_TIMESTAMP
KBUILD_BUILD_TIMESTAMP=$(date -Ru -d "@${SOURCE_DATE_EPOCH}")
export KBUILD_BUILD_TIMESTAMP

usage='usage: ci/htb-dequeue-spin/run.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
fault='KASAN:|UBSAN:|Oops:|BUG:|INFO: (task|rcu|possible|trying to register non-static key|lockdep is turned off)|\] WARNING:|possible .*deadlock|suspicious RCU usage'
allowed_old='soft lockup|INFO: rcu'

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

field() {
	local key=$1 line=$2
	sed -n "s/.* ${key}=\\([0-9][0-9]*\\).*/\\1/p" <<<"$line"
}

verdict() {
	local log=$1 kind=$2 status=$3 result reason=''
	local magic peer drop_seen other early late stack magic_ms faults

	if [[ $status != 0 ]]; then
		if [[ $kind == old && $status == 124 ]] &&
			grep -q '^htb-dequeue-spin: result ' "$log"; then
			:
		else
			printf 'FAIL: qemu exited %s (timeout is 124), see %s\n' \
				"$status" "$log" >&2
			return 1
		fi
	fi
	faults=$(grep -E "$fault" "$log" || true)
	if [[ $kind == old && -n $faults ]]; then
		faults=$(grep -v -E "$allowed_old" <<<"$faults" || true)
	fi
	if [[ -n $faults ]]; then
		printf '%s\n' "$faults" | head -n 40 >&2
		printf 'FAIL: the kernel reported a fault, see %s\n' "$log" >&2
		return 1
	fi
	if grep -q '^FAIL' "$log"; then
		printf 'FAIL: a check failed, see %s\n' "$log" >&2
		return 1
	fi
	grep -q '^htb-dequeue-spin: lockdep on$' "$log" || reason='lockdep was off'
	grep -q '^htb-dequeue-spin: kasan on$' "$log" || reason='kasan was off'
	grep -q '^htb-dequeue-spin: debug_locks=1$' "$log" ||
		reason='lockdep turned off during the run'
	grep -qx 'htb-dequeue-spin: init 0 checks failed' "$log" ||
		reason='the guest did not pass'
	if [[ -n $reason ]]; then
		printf 'FAIL: %s, see %s\n' "$reason" "$log" >&2
		return 1
	fi
	if [[ $(grep -c '^htb-dequeue-spin: result ' "$log" || true) -ne 1 ]]; then
		printf 'FAIL: the guest did not print one result line, see %s\n' "$log" >&2
		return 1
	fi
	result=$(grep -m 1 '^htb-dequeue-spin: result ' "$log")
	magic=$(field magic "$result")
	peer=$(field peer "$result")
	drop_seen=$(field drop_seen "$result")
	other=$(field other "$result")
	early=$(field early "$result")
	late=$(field late "$result")
	stack=$(field stack "$result")
	magic_ms=$(sed -n 's/.* magic_ms=\([^ ]*\).*/\1/p' <<<"$result")
	[[ -n $magic && -n $peer && -n $drop_seen && -n $other && -n $early &&
		-n $late && -n $stack && -n $magic_ms ]] || {
		printf 'FAIL: the result line is incomplete: %s\n' "$result" >&2
		return 1
	}
	[[ $drop_seen == 0 && $other == 0 && $early -ge 100 ]] || {
		printf 'FAIL: the send did not stay on the two classes: %s\n' "$result" >&2
		return 1
	}
	case $kind in
	new)
		[[ $magic == 1 && $peer == 1 && $late -ge 100 && $stack == 0 &&
			$magic_ms =~ ^[0-9]+$ && $magic_ms -ge 1000 && $magic_ms -le 7000 ]] || {
			printf 'FAIL: the patched kernel did not deliver the sibling: %s\n' \
				"$result" >&2
			return 1
		}
		;;
	old)
		[[ $magic == 0 && $peer == 0 && $late == 0 && $magic_ms == none &&
			$stack =~ ^[01]$ ]] || {
			printf 'FAIL: the unpatched kernel did not wedge: %s\n' "$result" >&2
			return 1
		}
		;;
	*)
		printf 'FAIL: KERNEL is new or old\n' >&2
		return 1
		;;
	esac
	echo "htb-dequeue-spin guest: passed ($result)"
}

selftest() {
	local tmp bad st
	tmp=$(mktemp -d)
	gcc -O2 -Wall -Wextra -Werror -static -o "$tmp/console-drain" \
		"$here/console-drain.c"
	"$tmp/console-drain"
	gcc -O2 -Wall -Wextra -Werror -static -o "$tmp/htb-spin" "$here/spin.c"

	sample() {
		local magic=$1 peer=$2 late=$3 magic_ms=$4 dest=$5
		local drop_seen=${6:-0} other=${7:-0} early=${8:-100000} stack=${9:-0}
		cat >"$dest" <<EOF
=== the guest
htb-dequeue-spin: lockdep on
htb-dequeue-spin: kasan on
htb-dequeue-spin: result magic=${magic} peer=${peer} drop_seen=${drop_seen} other=${other} early=${early} late=${late} magic_ms=${magic_ms} stack=${stack}
=== dmesg
htb-dequeue-spin: debug_locks=1
htb-dequeue-spin: init 0 checks failed
reboot: Power down
EOF
	}
	sample 0 0 0 none "$tmp/old.log"
	sample 1 1 500000 3012 "$tmp/new.log"
	verdict "$tmp/old.log" old 0 >/dev/null
	verdict "$tmp/new.log" new 0 >/dev/null
	if verdict "$tmp/old.log" new 0 >/dev/null; then
		die 'a wedge was accepted on the patched kernel'
	fi
	if verdict "$tmp/new.log" old 0 >/dev/null; then
		die 'a delivery was accepted on the unpatched kernel'
	fi
	st=0
	timeout --kill-after=1 1 sleep 30 || st=$?
	[[ $st == 124 ]] || die "timeout returned $st, want 124"
	verdict "$tmp/old.log" old "$st" >/dev/null
	if verdict "$tmp/new.log" new "$st" >/dev/null; then
		die 'a qemu timeout was accepted on the patched kernel'
	fi
	if verdict "$tmp/old.log" new "$st" >/dev/null; then
		die 'a timeout was accepted as a patched delivery'
	fi
	bad=$tmp/kasan.log
	cp -- "$tmp/new.log" "$bad"
	printf 'KASAN: slab-out-of-bounds in htb_dequeue_tree\n' >>"$bad"
	if verdict "$bad" new 0 >/dev/null; then
		die 'a KASAN report was accepted on the patched kernel'
	fi
	cp -- "$tmp/old.log" "$bad"
	printf 'KASAN: slab-out-of-bounds in htb_dequeue_tree\n' >>"$bad"
	if verdict "$bad" old 0 >/dev/null; then
		die 'a KASAN report was accepted on the unpatched kernel'
	fi
	bad=$tmp/warn.log
	cp -- "$tmp/new.log" "$bad"
	printf '[    1.000000] WARNING: CPU: 0 PID: 1 at net/sched/sch_htb.c:1\n' >>"$bad"
	if verdict "$bad" new 0 >/dev/null; then
		die 'a WARNING was accepted on the patched kernel'
	fi
	bad=$tmp/lockup.log
	cp -- "$tmp/old.log" "$bad"
	printf 'watchdog: BUG: soft lockup - CPU#1 stuck for 22s! [htb-spin:12]\n' >>"$bad"
	verdict "$bad" old 0 >/dev/null
	if verdict "$bad" new 0 >/dev/null; then
		die 'a soft lockup was accepted on the patched kernel'
	fi
	bad=$tmp/split.log
	cat >"$bad" <<EOF
=== the guest
htb-dequeue-spin: lockdep on
htb-dequeue-spin: kasan on
htb-dequeue-spin: result magic=0
peer=0 drop_seen=0 other=0 early=100000 late=0 magic_ms=none stack=0
=== dmesg
htb-dequeue-spin: debug_locks=1
htb-dequeue-spin: init 0 checks failed
EOF
	if verdict "$bad" old 0 >/dev/null; then
		die 'a split result line was accepted'
	fi
	sample 0 0 0 none "$bad" 1 0 100000 0
	if verdict "$bad" old 0 >/dev/null; then
		die 'a delivered drop payload was accepted'
	fi
	sample 0 0 0 none "$bad" 0 0 0 0
	if verdict "$bad" old 0 >/dev/null; then
		die 'a sender that never ran was accepted'
	fi
	sample 1 1 500000 3012 "$bad" 0 0 100000 0
	printf 'htb-dequeue-spin: debug_locks=0\n' >>"$bad"
	# sample already wrote debug_locks=1. Replace it.
	sed -i 's/debug_locks=1/debug_locks=0/' "$bad"
	if verdict "$bad" new 0 >/dev/null; then
		die 'debug_locks=0 was accepted'
	fi
	sample 1 1 0 3012 "$bad"
	if verdict "$bad" new 0 >/dev/null; then
		die 'a stopped sender was accepted on the patched kernel'
	fi
	sample 1 1 500000 100 "$bad"
	if verdict "$bad" new 0 >/dev/null; then
		die 'an early sibling delivery was accepted'
	fi
	rm -rf -- "$tmp"
	echo 'htb-dequeue-spin harness selftest: passed'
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

for tool in busybox qemu-system-x86_64 cpio gcc timeout ip tc; do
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
	make -C "$tree" O="$work/build" ARCH=x86 -s -j"${JOBS:-$(nproc)}" "$@"
}

build() {
	local config=$work/build/.config dropped
	mkdir -p -- "$work/build"
	if [[ ! -f $config ]]; then
		if [[ -f $tree/kernel/configs/kvm_guest.config || -f $tree/arch/x86/configs/kvm_guest.config ]]; then
			kmake defconfig kvm_guest.config
		else
			kmake defconfig
		fi
		cat -- "$here/guest.config" >>"$config"
		kmake olddefconfig
	fi
	dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$config" || true)
	[[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
	grep -qx 'CONFIG_NET_SCH_HTB=y' "$config" || die 'CONFIG_NET_SCH_HTB is off'
	grep -qx 'CONFIG_NET_SCH_NETEM=y' "$config" || die 'CONFIG_NET_SCH_NETEM is off'
	grep -qx 'CONFIG_NET_SCH_PLUG=y' "$config" || die 'CONFIG_NET_SCH_PLUG is off'
	grep -qx 'CONFIG_NET_CLS_FW=y' "$config" || die 'CONFIG_NET_CLS_FW is off'
	grep -qx 'CONFIG_VETH=y' "$config" || die 'CONFIG_VETH is off'
	grep -qx 'CONFIG_KASAN=y' "$config" || die 'CONFIG_KASAN is off'
	grep -qx 'CONFIG_KASAN_GENERIC=y' "$config" || die 'generic KASAN is off'
	grep -qx 'CONFIG_PROVE_LOCKING=y' "$config" || die 'lockdep is off'
	kmake bzImage
}

copy_deps() {
	local bin=$1 stage=$2 lib out
	out=$(ldd "$bin" 2>/dev/null || true)
	[[ $out == *'/'* ]] || return 0
	while read -r lib; do
		[[ -e $lib ]] || die "missing library $lib for $bin"
		install -D "$lib" "$stage$lib"
	done < <(printf '%s\n' "$out" | grep -o '/[^ ]*' || true)
}

pack() {
	local name stage=$work/stage
	rm -rf -- "$stage"
	mkdir -p "$stage"/{bin,dev,proc,sys,tmp,etc}
	for name in $(busybox --list); do
		ln -s busybox "$stage/bin/$name"
	done
	install "$(command -v busybox)" "$stage/bin/busybox"
	copy_deps "$stage/bin/busybox" "$stage"
	for name in ip tc; do
		install "$(command -v "$name")" "$stage/bin/$name"
		copy_deps "$stage/bin/$name" "$stage"
	done
	if [[ -d /etc/iproute2 ]]; then
		cp -a /etc/iproute2 "$stage/etc/iproute2"
	fi
	gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/htb-spin" "$here/spin.c"
	gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/console-drain" \
		"$here/console-drain.c"
	install "$here/init" "$stage/init"
	chmod 755 "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
	local append image accel cpu status=0
	append="earlyprintk=serial,ttyS0,115200 console=ttyS0,115200"
	append+=" panic=0 loglevel=7 tsc=reliable mitigations=off"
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
