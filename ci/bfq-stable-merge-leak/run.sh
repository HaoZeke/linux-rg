#!/usr/bin/env bash
# Build a kernel from TREE and move readers between cgroups under BFQ.
#
#   ci/bfq-stable-merge-leak/run.sh TREE WORKDIR
#   ci/bfq-stable-merge-leak/run.sh --selftest
#
# TREE is a Linux tree. KERNEL=new is the tree with 0160. KERNEL=old is
# the same tree without it. TREE is not changed, and no hook is added. The
# configuration is defconfig, kvm_guest.config and guest.config. WORKDIR
# keeps the build and serial.log. From the environment:
#
#   ACCEL   kvm when /dev/kvm is readable and writable, otherwise tcg.
#           tcg uses thread=multi. ACCEL=kvm fails when that device is
#           not readable and writable.
#   CPU     host with kvm, qemu64 with tcg
#   SMP     4
#   MEM     2G
#   TIMEOUT of the guest, seconds, default 1800. A timeout fails the run
#   LOG     WORKDIR/serial.log
#   IMAGE   boot this bzImage and do not build
#   BUILD_ONLY  1 does not start the guest
#   BOOT_ONLY   1 takes the kernel in WORKDIR, or IMAGE
#
# An existing WORKDIR/build/.config is kept. The run passes when the old
# kernel keeps dying io css states after the wait and the new kernel has
# none. Neither kernel may report KASAN, lockdep, or a panic. How many
# states the old kernel keeps depends on timing and is not judged.
set -euo pipefail

export KBUILD_BUILD_USER=linux-rg
export KBUILD_BUILD_HOST=archlinux
export SOURCE_DATE_EPOCH=1766880000
KBUILD_BUILD_TIMESTAMP=$(date -Ru -d "@${SOURCE_DATE_EPOCH}")
export KBUILD_BUILD_TIMESTAMP

here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
kernel_kind=${KERNEL:-new}
fault='KASAN:|UBSAN:|Oops:|BUG:|INFO: (task|rcu|possible|trying to register non-static key|lockdep is turned off)|(^WARNING:|\] WARNING:)|possible circular locking|suspicious RCU|Kernel panic'

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

field() {
	local value
	value=$(printf ' %s\n' "$2" | sed -n "s/.* ${1}=\\([^ ]*\\).*/\\1/p" | head -n 1)
	printf '%s' "${value:-missing}"
}

positive() {
	[[ $1 =~ ^[1-9][0-9]*$ ]]
}

check_log() {
	local log=$1 kind=$2 status=$3 want result key dying after

	bad() {
		printf 'FAIL: %s, see %s\n' "$1" "$log" >&2
		return 1
	}
	if [[ $status -eq 124 || $status -eq 137 ]]; then
		bad 'qemu timed out' || return
	fi
	[[ $status -eq 0 ]] || bad "qemu exited $status" || return
	if grep -n -E -m 1 -A 20 "$fault" "$log" >&2; then
		bad 'the kernel reported a fault' || return
	fi
	if grep '^FAIL' "$log" >&2; then
		bad 'a check failed' || return
	fi
	for want in 'bfq-stable-merge: kasan on' 'bfq-stable-merge: lockdep on' \
		'bfq-stable-merge: debug_locks=1' \
		'bfq-stable-merge: init 0 checks failed' '=== dmesg'; do
		grep -qxF "$want" "$log" || bad "the log has no line '$want'" || return
	done
	[[ $(grep -c '^bfq-stable-merge: result ' "$log") -eq 1 ]] ||
		bad 'the guest did not print one result line' || return
	result=$(grep '^bfq-stable-merge: result ' "$log")
	[[ $(field kernel "$result") == "$kind" ]] ||
		bad "the result is not from KERNEL=$kind: $result" || return
	[[ $(field rotational "$result") == 1 && $(field start "$result") == 0 &&
		$(field removed "$result") == 20 ]] ||
		bad "the guest did not start clean and remove 20 cgroups: $result" || return
	for key in moves rios; do
		positive "$(field "$key" "$result")" ||
			bad "$key is not a positive count: $result" || return
	done
	dying=$(field nr_dying_subsys_io "$result")
	after=$(field after_none "$result")
	case $kind in
	old)
		positive "$dying" && positive "$after" ||
			bad "the kernel without 0160 did not leak: $result" || return
		;;
	new)
		[[ $dying == 0 && $after == 0 ]] ||
			bad "removed cgroups are still dying: $result" || return
		;;
	esac
	printf 'ok: KERNEL=%s nr_dying_subsys_io=%s after_none=%s\n' \
		"$kind" "$dying" "$after"
}

selftest() {
	local tmp

	tmp=$(mktemp -d)
	sample() {
		cat <<EOF
=== the guest
bfq-stable-merge: kasan on
bfq-stable-merge: lockdep on
bfq-stable-merge: result kernel=$1 rotational=1 removed=20 moves=500 rios=45000 start=0 peak=$2 waited=60 nr_dying_subsys_io=$2 after_none=$2
=== dmesg
bfq-stable-merge: debug_locks=1
bfq-stable-merge: init 0 checks failed
EOF
	}
	reject() {
		if check_log "$tmp/$1" "$2" "$3" >"$tmp/out" 2>&1; then
			die "$4 was accepted"
		fi
		grep -q -- "$5" "$tmp/out" || die "$4 was not named: $(cat "$tmp/out")"
	}
	sample old 19 >"$tmp/old"
	sample new 0 >"$tmp/new"
	check_log "$tmp/old" old 0 >/dev/null
	check_log "$tmp/new" new 0 >/dev/null
	reject old new 0 'an old log as new' 'not from KERNEL=new'
	reject new old 0 'a new log as old' 'not from KERNEL=old'
	sample new 1 >"$tmp/leak"
	reject leak new 0 'a leak with 0160' 'still dying'
	sample old 0 >"$tmp/clean"
	reject clean old 0 'an old kernel with no leak' 'did not leak'
	reject new new 124 'a timeout' 'qemu timed out'
	reject new new 2 'a qemu failure' 'qemu exited 2'
	sed '/=== dmesg/a [    9.1] BUG: KASAN: slab-use-after-free in bfq_put_queue' \
		"$tmp/new" >"$tmp/kasan"
	reject kasan new 0 'a KASAN report' 'reported a fault'
	sed '/=== dmesg/a [    9.1] WARNING: possible circular locking dependency detected' \
		"$tmp/new" >"$tmp/lockdep"
	reject lockdep new 0 'a lockdep report' 'reported a fault'
	sed 's/debug_locks=1/debug_locks=0/' "$tmp/new" >"$tmp/locks"
	reject locks new 0 'debug_locks=0' 'debug_locks=1'
	sed 's/moves=500/moves=0/' "$tmp/new" >"$tmp/still"
	reject still new 0 'a run with no move' 'moves is not a positive count'
	sed 's/removed=20/removed=19/' "$tmp/new" >"$tmp/kept"
	reject kept new 0 'a cgroup that stayed' 'remove 20 cgroups'
	sed 's/ after_none=0//' "$tmp/new" >"$tmp/short"
	reject short new 0 'a short result line' 'still dying'
	grep -v ' result ' "$tmp/new" >"$tmp/none"
	reject none new 0 'a log with no result' 'one result line'
	rm -rf -- "$tmp"
	echo 'bfq-stable-merge harness log selftest: passed'
}

if [[ ${1:-} == --selftest ]]; then
	selftest
	exit 0
fi

case $kernel_kind in
new | old) ;;
*) die 'KERNEL is new or old' ;;
esac

if [[ -z ${ACCEL:-} ]]; then
	if [[ -r /dev/kvm && -w /dev/kvm ]]; then
		ACCEL=kvm
	else
		ACCEL=tcg
	fi
fi
case $ACCEL in
tcg) CPU=${CPU:-qemu64} ;;
kvm)
	[[ -r /dev/kvm && -w /dev/kvm ]] || die 'this run needs /dev/kvm'
	CPU=${CPU:-host}
	;;
*) die 'ACCEL is tcg or kvm' ;;
esac

usage='usage: ci/bfq-stable-merge-leak/run.sh TREE WORKDIR'
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
log=${LOG:-$work/serial.log}

check_tree() {
	if grep -q 'bfq_put_stable_ref(old)' "$tree/block/bfq-iosched.c"; then
		[[ $kernel_kind == new ]] || die 'TREE has 0160, so it is not the old kernel'
	else
		[[ $kernel_kind == old ]] || die 'TREE does not have 0160'
	fi
}

kmake() {
	make -C "$tree" O="$work/build" ARCH=x86 -j"${JOBS:-$(nproc)}" "$@"
}

build() {
	local config=$work/build/.config dropped
	if [[ ! -f $config ]]; then
		kmake defconfig kvm_guest.config
		cat -- "$here/guest.config" >>"$config"
		kmake olddefconfig
	fi
	dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$config" || true)
	[[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
	if grep -qx 'CONFIG_MEMCG=y' "$config"; then
		die 'the memory controller is on, and cgroup writeback can pin a css too'
	fi
	kmake bzImage
}

pack() {
	local name stage=$work/stage
	rm -rf -- "$stage"
	mkdir -p -- "$stage"/{bin,dev,proc,sys,tmp}
	for name in $(busybox --list); do
		ln -s busybox "$stage/bin/$name"
	done
	rm -f -- "$stage/bin/busybox"
	install "$(command -v busybox)" "$stage/bin/busybox"
	install -m 755 "$here/init" "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
	local append accel=$ACCEL status=0
	local image=${IMAGE:-$work/build/arch/x86/boot/bzImage}
	append='earlyprintk=serial,ttyS0,115200 console=ttyS0,115200'
	append+=' panic=1 oops=panic loglevel=7 tsc=reliable mitigations=off'
	append+=' sysctl.kernel.hung_task_timeout_secs=600'
	append+=" cgroup_no_v1=io bfqleak.kernel=${kernel_kind}"
	if [[ $accel == tcg ]]; then
		accel='tcg,thread=multi'
		append+=' no_timer_check'
	fi
	[[ -f $image ]] || die "no kernel $image"
	rm -f -- "$work/disk.img"
	truncate -s 64M "$work/disk.img"
	: >"$work/serial.raw"
	timeout --kill-after=20 "${TIMEOUT:-1800}" qemu-system-x86_64 \
		-accel "$accel" -cpu "$CPU" -smp "${SMP:-4}" -m "${MEM:-2G}" \
		-display none -monitor none -no-reboot -nic none \
		-serial "file:$work/serial.raw" \
		-drive "file=$work/disk.img,if=none,format=raw,id=disk0" \
		-device virtio-blk-pci,drive=disk0 \
		-kernel "$image" -initrd "$work/initramfs.gz" \
		-append "$append" || status=$?
	tr -d '\r' <"$work/serial.raw" >"$log"
	rm -f -- "$work/serial.raw" "$work/disk.img"
	sed -n '/^=== the guest/,$p' "$log"
	check_log "$log" "$kernel_kind" "$status"
}

if [[ -z ${IMAGE:-} && -z ${BOOT_ONLY:-} ]]; then
	check_tree
	build
fi
[[ -z ${BUILD_ONLY:-} ]] || exit 0
for tool in busybox qemu-system-x86_64 cpio timeout; do
	command -v "$tool" >/dev/null || die "$tool is missing"
done
pack
boot
