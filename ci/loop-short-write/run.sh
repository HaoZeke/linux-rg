#!/usr/bin/env bash
# Build a kernel from TREE and boot the loop short-write guest.
#
#   ci/loop-short-write/run.sh TREE WORKDIR
#   ci/loop-short-write/run.sh --selftest
#
# TREE is a Linux tree. KERNEL=new is the tree with 0132. KERNEL=old is
# the same tree without it. The configuration is defconfig,
# kvm_guest.config and guest.config. WORKDIR keeps the build and
# serial.log. From the environment:
#
#   ACCEL   kvm when /dev/kvm is readable and writable, otherwise tcg. tcg uses thread=multi
#   CPU     host with kvm, qemu64 with tcg
#   SMP     2
#   MEM     2G
#   TIMEOUT of the guest, seconds, default 900. A timeout fails the run
#   LOG     WORKDIR/serial.log
#   IMAGE   boot this bzImage and do not build
#   BUILD_ONLY  1 does not start the guest
#   BOOT_ONLY   1 takes the kernel in WORKDIR, or IMAGE
#   CHECK_ONLY  1 reads LOG and does not build or boot. KERNEL selects
#               the verdict. TREE and WORKDIR are not used.
#
# An existing WORKDIR/build/.config is kept, so a second build of the
# same tree only recompiles what changed. The old kernel completes the
# 8192-byte request after one 4096-byte backing write, and the tail of
# the read is zeros. The new kernel retries the remainder, and the read
# matches the bytes that were written. Neither kernel may report KASAN
# or lockdep.
set -euo pipefail

export KBUILD_BUILD_USER=linux-rg
export KBUILD_BUILD_HOST=archlinux
export SOURCE_DATE_EPOCH=1766880000
export KBUILD_BUILD_TIMESTAMP
KBUILD_BUILD_TIMESTAMP=$(date -Ru -d "@${SOURCE_DATE_EPOCH}")
export KBUILD_BUILD_TIMESTAMP

here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
kernel_kind=${KERNEL:-new}
fault='KASAN:|UBSAN:|Oops:|BUG:|INFO: (task|rcu|possible|trying to register non-static key|lockdep is turned off)|\] WARNING:|possible circular locking|suspicious RCU|Kernel panic'

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

field() {
	local key=$1 line=$2 value

	value=$(sed -n "s/.* ${key}=\\([0-9][0-9]*\\).*/\\1/p" <<<"$line" | head -n 1)
	if [[ -z $value ]]; then
		printf 'FAIL: missing %s in: %s\n' "$key" "$line" >&2
		return 1
	fi
	printf '%s' "$value"
}

check_log() {
	local log=$1 kind=$2 status=$3
	local result writes init_line reason=''
	local tag pwrite pread match tail0 dio lbs
	local nwrites off0 len0 reply0 cache0
	local off1 len1 reply1 cache1
	local result_at dump_at max_write

	if [[ $status == 124 ]]; then
		printf 'FAIL: QEMU timed out, see %s\n' "$log" >&2
		return 1
	fi
	if [[ $status != 0 ]]; then
		printf 'FAIL: qemu exited %s, see %s\n' "$status" "$log" >&2
		return 1
	fi
	if grep -q -E "$fault" "$log"; then
		grep -n -E -m 1 -A 20 "$fault" "$log" >&2 || true
		printf 'FAIL: the kernel reported a fault, see %s\n' "$log" >&2
		return 1
	fi
	if grep -q '^FAIL' "$log"; then
		printf 'FAIL: a check failed, see %s\n' "$log" >&2
		return 1
	fi
	grep -q '^loop-short-write: kasan on$' "$log" || reason='kasan was off'
	grep -q '^loop-short-write: lockdep on$' "$log" || reason='lockdep was off'
	grep -q '^loop-short-write: debug_locks=1$' "$log" || reason='debug_locks is not 1'
	grep -qx 'loop-short-write: init 0 checks failed' "$log" || reason='the guest did not pass'
	grep -q '^loop-short-write: OPEN direct=1$' "$log" || reason='the backing open is not direct'
	grep -q '^loop-short-write: INIT writeback=0 ' "$log" || reason='writeback cache is on'
	if [[ -n $reason ]]; then
		printf 'FAIL: %s, see %s\n' "$reason" "$log" >&2
		return 1
	fi
	max_write=$(sed -n 's/^loop-short-write: INIT writeback=0 max_write=\([0-9]*\).*/\1/p' "$log" | head -n 1)
	[[ -n $max_write && $max_write -ge 8192 ]] || {
		printf 'FAIL: max_write is below 8192, see %s\n' "$log" >&2
		return 1
	}
	init_line=$(grep -c '^loop-short-write: result ' "$log" || true)
	[[ $init_line == 1 ]] || {
		printf 'FAIL: the guest did not print one result line, see %s\n' "$log" >&2
		return 1
	}
	result=$(grep -m 1 '^loop-short-write: result ' "$log")
	result_at=$(grep -n '^loop-short-write: result ' "$log" | head -n 1 | cut -d: -f1)
	dump_at=$(grep -n '^=== dmesg$' "$log" | head -n 1 | cut -d: -f1 || true)
	[[ -n $dump_at && $result_at -lt $dump_at ]] || {
		printf 'FAIL: the result is not ahead of the dmesg dump, see %s\n' "$log" >&2
		return 1
	}
	tag=$(sed -n 's/.* kernel=\([a-z]*\).*/\1/p' <<<"$result")
	[[ $tag == "$kind" ]] || {
		printf 'FAIL: result kernel=%s, want %s: %s\n' "$tag" "$kind" "$result" >&2
		return 1
	}
	pwrite=$(field pwrite "$result")
	pread=$(field pread "$result")
	match=$(field match "$result")
	tail0=$(field tail0 "$result")
	dio=$(field dio "$result")
	lbs=$(field lbs "$result")
	[[ $pwrite == 8192 && $pread == 8192 && $dio == 0 && $lbs == 512 ]] || {
		printf 'FAIL: pwrite=%s pread=%s dio=%s lbs=%s, want 8192 8192 0 512\n' \
			"$pwrite" "$pread" "$dio" "$lbs" >&2
		return 1
	}
	nwrites=$(grep -c '^loop-short-write: WRITE ' "$log" || true)
	writes=$(grep -m 1 '^loop-short-write: WRITE ' "$log")
	off0=$(field offset "$writes")
	len0=$(field length "$writes")
	reply0=$(field reply "$writes")
	cache0=$(field cache "$writes")
	[[ $off0 == 0 && $len0 == 8192 && $reply0 == 4096 && $cache0 == 0 ]] || {
		printf 'FAIL: first write was %s\n' "$writes" >&2
		return 1
	}
	case $kind in
	old)
		[[ $nwrites == 1 && $match == 4096 && $tail0 == 4096 ]] || {
			printf 'FAIL: want one short write and a zero tail, writes=%s match=%s tail0=%s\n' \
				"$nwrites" "$match" "$tail0" >&2
			return 1
		}
		;;
	new)
		[[ $nwrites == 2 && $match == 8192 && $tail0 == 0 ]] || {
			printf 'FAIL: want the retry and a full read, writes=%s match=%s tail0=%s\n' \
				"$nwrites" "$match" "$tail0" >&2
			return 1
		}
		writes=$(grep '^loop-short-write: WRITE ' "$log" | sed -n '2p')
		off1=$(field offset "$writes")
		len1=$(field length "$writes")
		reply1=$(field reply "$writes")
		cache1=$(field cache "$writes")
		[[ $off1 == 4096 && $len1 == 4096 && $reply1 == 4096 && $cache1 == 0 ]] || {
			printf 'FAIL: retry write was %s\n' "$writes" >&2
			return 1
		}
		;;
	*)
		die "KERNEL is new or old"
		;;
	esac
	printf 'ok: KERNEL=%s match=%s tail0=%s writes=%s\n' "$kind" "$match" "$tail0" "$nwrites"
}

guest_log() {
	local kind=$1 match=$2 tail0=$3 second=$4
	cat << EOF
=== the guest
7.4.0
loop-short-write: kasan on
loop-short-write: lockdep on
loop-short-write: INIT writeback=0 max_write=65536 max_pages=32
loop-short-write: OPEN direct=1
loop-short-write: queue max_sectors=2560
loop-short-write: WRITE offset=0 length=8192 reply=4096 cache=0
EOF
	if [[ -n $second ]]; then
		printf '%s\n' "$second"
	fi
	cat << EOF
loop-short-write: result kernel=${kind} pwrite=8192 pread=8192 match=${match} tail0=${tail0} dio=0 lbs=512
loop-short-write: writes=${kind:+1}
=== dmesg
loop-short-write: debug_locks=1
loop-short-write: init 0 checks failed
EOF
}

selftest() {
	local tmp out
	tmp=$(mktemp -d)
	guest_log old 4096 4096 '' >"$tmp/old.log"
	# The helper writes writes=1 for both. The new log needs two WRITE
	# lines and writes=2, so replace that summary after the second line.
	guest_log new 8192 0 'loop-short-write: WRITE offset=4096 length=4096 reply=4096 cache=0' >"$tmp/new.log"
	sed -i 's/^loop-short-write: writes=1$/loop-short-write: writes=2/' "$tmp/new.log"
	out=$(check_log "$tmp/old.log" old 0)
	grep -q 'ok: KERNEL=old match=4096 tail0=4096 writes=1' <<<"$out" ||
		die "a zero tail was rejected: $out"
	out=$(check_log "$tmp/new.log" new 0)
	grep -q 'ok: KERNEL=new match=8192 tail0=0 writes=2' <<<"$out" ||
		die "a full read was rejected: $out"

	out=$(check_log "$tmp/old.log" old 124 2>&1 || true)
	grep -q 'QEMU timed out' <<<"$out" || die "timeout was not reported: $out"
	cp "$tmp/new.log" "$tmp/kasan.log"
	printf 'BUG: KASAN: slab-out-of-bounds in lo_complete_rq\n' >>"$tmp/kasan.log"
	out=$(check_log "$tmp/kasan.log" new 0 2>&1 || true)
	grep -q 'reported a fault' <<<"$out" || die "KASAN was not reported: $out"
	cp "$tmp/new.log" "$tmp/lock.log"
	printf '] WARNING: possible circular locking dependency detected\n' >>"$tmp/lock.log"
	out=$(check_log "$tmp/lock.log" new 0 2>&1 || true)
	grep -q 'reported a fault' <<<"$out" || die "lockdep was not reported: $out"
	cp "$tmp/new.log" "$tmp/panic.log"
	printf 'Kernel panic - not syncing: Fatal exception\n' >>"$tmp/panic.log"
	out=$(check_log "$tmp/panic.log" new 0 2>&1 || true)
	grep -q 'reported a fault' <<<"$out" || die "Kernel panic was not reported: $out"
	sed 's/debug_locks=1/debug_locks=0/' "$tmp/new.log" >"$tmp/locks.log"
	out=$(check_log "$tmp/locks.log" new 0 2>&1 || true)
	grep -q 'debug_locks is not 1' <<<"$out" || die "debug_locks=0 was accepted: $out"
	out=$(check_log "$tmp/new.log" old 0 2>&1 || true)
	grep -q 'result kernel=' <<<"$out" || die "a swapped kernel tag was accepted: $out"
	sed 's/kernel=old/kernel=new/' "$tmp/old.log" >"$tmp/fake.log"
	out=$(check_log "$tmp/fake.log" new 0 2>&1 || true)
	grep -q 'want the retry' <<<"$out" || die "a zero tail was accepted as the fix: $out"
	sed 's/match=4096 tail0=4096/match=8192 tail0=0/' "$tmp/old.log" >"$tmp/full.log"
	out=$(check_log "$tmp/full.log" old 0 2>&1 || true)
	grep -q 'want one short write' <<<"$out" || die "a full read was accepted as the bug: $out"
	sed 's/dio=0/dio=1/' "$tmp/new.log" >"$tmp/dio.log"
	out=$(check_log "$tmp/dio.log" new 0 2>&1 || true)
	grep -q 'dio=1' <<<"$out" || die "direct-io on was accepted: $out"
	sed 's/writeback=0/writeback=1/' "$tmp/new.log" >"$tmp/wb.log"
	out=$(check_log "$tmp/wb.log" new 0 2>&1 || true)
	grep -q 'writeback cache is on' <<<"$out" || die "writeback was accepted: $out"
	sed 's/length=8192/length=4096/' "$tmp/old.log" >"$tmp/split.log"
	out=$(check_log "$tmp/split.log" old 0 2>&1 || true)
	grep -q 'first write' <<<"$out" || die "a split write was accepted: $out"
	printf 'FAIL  setup\n' >>"$tmp/new.log"
	out=$(check_log "$tmp/new.log" new 0 2>&1 || true)
	grep -q 'a check failed' <<<"$out" || die "a FAIL line was accepted: $out"
	rm -rf -- "$tmp"
	echo 'loop-short-write harness log selftest: passed'
}

if [[ ${1:-} == --selftest ]]; then
	selftest
	exit 0
fi

case $kernel_kind in
new | old) ;;
*) die "KERNEL is new or old" ;;
esac

if [[ ${CHECK_ONLY:-} == 1 ]]; then
	log=${LOG:?LOG is required with CHECK_ONLY}
	check_log "$log" "$kernel_kind" 0
	exit 0
fi

if [[ -z ${ACCEL:-} ]]; then
	if [[ -r /dev/kvm && -w /dev/kvm ]]; then
		ACCEL=kvm
	else
		ACCEL=tcg
	fi
fi
case $ACCEL in
tcg | kvm) ;;
*) die "ACCEL is tcg or kvm" ;;
esac
if [[ $ACCEL == kvm && ( ! -r /dev/kvm || ! -w /dev/kvm ) ]]; then
	die "this run needs /dev/kvm"
fi

if [[ -z ${CPU:-} ]]; then
	if [[ $ACCEL == kvm ]]; then
		CPU=host
	else
		CPU=qemu64
	fi
fi

usage='usage: ci/loop-short-write/run.sh TREE WORKDIR'
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
log=${LOG:-$work/serial.log}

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
	grep -qx 'CONFIG_BLK_DEV_LOOP=y' "$config" || die 'CONFIG_BLK_DEV_LOOP is off'
	grep -qx 'CONFIG_FUSE_FS=y' "$config" || die 'CONFIG_FUSE_FS is off'
	grep -qx 'CONFIG_KASAN=y' "$config" || die 'CONFIG_KASAN is off'
	grep -qx 'CONFIG_KASAN_GENERIC=y' "$config" || die 'generic KASAN is off'
	grep -qx 'CONFIG_KASAN_STACK=y' "$config" || die 'KASAN stack instrumentation is off'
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
		-o "$stage/bin/loop-short" "$here/loop-short.c"
	install "$here/init" "$stage/init"
	chmod 755 "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
	local append image accel cpu
	append="earlyprintk=serial,ttyS0,115200 console=ttyS0,115200"
	append+=" panic=1 oops=panic loglevel=7 tsc=reliable mitigations=off"
	append+=" loopsw.kernel=${kernel_kind}"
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
		-append "$append"
}

if [[ -z ${IMAGE:-} && -z ${BOOT_ONLY:-} ]]; then
	build
fi
[[ -z ${BUILD_ONLY:-} ]] || exit 0
for tool in busybox qemu-system-x86_64 cpio gcc timeout; do
	command -v "$tool" >/dev/null || die "$tool is missing"
done
pack
status=0
boot || status=$?
tr -d '\r' <"$work/serial.raw" >"$log"
rm -f -- "$work/serial.raw"
sed -n '/^=== the guest/,$p' "$log"
check_log "$log" "$kernel_kind" "$status"
