#!/usr/bin/env bash
# Build a kernel from TREE and time direct reads during buffered writeback.
#
#   ci/wbt-close-io/run.sh TREE WORKDIR
#   ci/wbt-close-io/run.sh --selftest
#
# TREE is a Linux tree. KERNEL=new is the tree with 0161. KERNEL=old is
# the same tree without it. TREE is not changed. The configuration is
# defconfig, kvm_guest.config and guest.config. WORKDIR keeps the build
# and serial.log. From the environment:
#
#   ACCEL   kvm when /dev/kvm is readable and writable, otherwise tcg.
#           tcg uses thread=multi. ACCEL=kvm fails when that device is
#           not readable and writable.
#   CPU     host with kvm, qemu64 with tcg
#   SMP     2
#   MEM     3G
#   TIMEOUT of the guest, seconds, default 900. A timeout fails the run
#   SECS    seconds of overlapped reads, default 8
#   INTERVAL_MS  gap between read starts, default 40
#   READ_MB size of the direct-read file, default 32
#   NR_REQUESTS queue nr_requests, default 64. With no scheduler this
#           cannot exceed HW_DEPTH.
#   WBT_LAT writeback latency target in microseconds, default 200000.
#           It stays above the queued read wait so WBT remains scaled up,
#           where wb_normal is half of max_depth.
#   DIRTY_BG dirty_background_bytes, default 8388608
#   DIRTY   dirty_bytes, default 33554432
#   COMPLETION_NSEC null_blk timer delay, default 0. irqmode is 0, so
#           completion is inline and this delay is unused.
#   HW_DEPTH null_blk hardware queue depth, default 64
#   MBPS    null_blk bandwidth cap in MiB/s, default 4. A direct read
#           waits behind the writeback requests the cap lets in.
#   MAX_SECTORS_KB queue max request size, default 4
#   LOG     WORKDIR/serial.log
#   IMAGE   boot this bzImage and do not build
#   BUILD_ONLY  1 does not start the guest
#   BOOT_ONLY   1 takes the kernel in WORKDIR, or IMAGE
#
# An existing WORKDIR/build/.config is kept. The run passes when WBT is
# on, the timed reads finish, and the kernel reports no fault. The latency
# and the count of inflight samples above wb_normal are recorded. They
# are not a pass gate: one boot is not a comparison.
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

number() {
	[[ $1 =~ ^[0-9]+$ ]]
}

positive() {
	[[ $1 =~ ^[1-9][0-9]*$ ]]
}

check_log() {
	local log=$1 kind=$2 status=$3 result key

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
	for want in 'wbt-close-io: wb_normal' \
		'wbt-close-io: init 0 checks failed' '=== dmesg'; do
		grep -q "$want" "$log" || bad "the log has no line '$want'" || return
	done
	grep -E -q 'wbt_lat_usec=[1-9][0-9]*' "$log" ||
		bad 'the log has no positive wbt_lat_usec' || return
	grep -E -q 'wbt-close-io: max_sectors_kb [1-9][0-9]*' "$log" ||
		bad 'the log has no positive max_sectors_kb' || return
	grep -E -q 'wbt-close-io: mbps [1-9][0-9]*' "$log" ||
		bad 'the log has no positive mbps' || return
	[[ $(grep -c '^wbt-close-io: result ' "$log") -eq 1 ]] ||
		bad 'the guest did not print one result line' || return
	result=$(grep '^wbt-close-io: result ' "$log")
	[[ $(field kernel "$result") == "$kind" ]] ||
		bad "the result is not from KERNEL=$kind: $result" || return
	positive "$(field reads "$result")" ||
		bad "reads is not a positive count: $result" || return
	for key in read_min_us read_mean_us read_p95_us wb_normal_min \
		wb_normal_max inflight_max over_normal samples; do
		number "$(field "$key" "$result")" ||
			bad "$key is not a number: $result" || return
	done
	positive "$(field samples "$result")" ||
		bad "samples is not a positive count: $result" || return
	positive "$(field wb_normal_max "$result")" ||
		bad "wb_normal stayed 0: $result" || return
	printf 'ok: KERNEL=%s %s\n' "$kind" "${result#wbt-close-io: result }"
}

selftest() {
	local tmp out

	tmp=$(mktemp -d)
	gcc -O2 -Wall -Wextra -Werror -Wunused -static -pthread -o "$tmp/wbt-load" \
		"$here/wbt-load.c"
	"$tmp/wbt-load" --selftest >/dev/null

	sample() {
		cat <<EOF
=== the guest
Linux 7.4.0
wbt-close-io: mode=$1
wbt-close-io: scheduler [none] nr_requests=32 wbt_lat_usec=100000
wbt-close-io: max_sectors_kb 4
wbt-close-io: completion_nsec 0
wbt-close-io: mbps 4
wbt-close-io: wb_normal 8 before the run
wbt-close-io: result kernel=$1 reads=$2 read_min_us=400 read_mean_us=$3 read_p95_us=$4 wb_normal_min=8 wb_normal_max=12 inflight_max=$5 over_normal=$6 samples=40
=== dmesg
wbt-close-io: init 0 checks failed
EOF
	}
	reject() {
		out=$(check_log "$1" "$2" "$3" 2>&1 || true)
		grep -q -- "$5" <<<"$out" || die "want '$5' for $4, got: $out"
	}
	sample old 80 9000 20000 20 30 >"$tmp/old.log"
	sample new 80 5000 10000 12 0 >"$tmp/new.log"
	check_log "$tmp/old.log" old 0 >/dev/null || die 'a clean old log was rejected'
	check_log "$tmp/new.log" new 0 >/dev/null || die 'a clean new log was rejected'
	# A slower patched run is still a pass. One boot is not the comparison.
	sample new 80 12000 30000 24 10 >"$tmp/slower.log"
	check_log "$tmp/slower.log" new 0 >/dev/null || die 'a slower patched log was rejected'
	sed 's/reads=80/reads=0/' "$tmp/new.log" >"$tmp/zero.log"
	reject "$tmp/zero.log" new 0 'no reads' 'reads is not a positive count'
	sed 's/samples=40/samples=0/' "$tmp/new.log" >"$tmp/nosamp.log"
	reject "$tmp/nosamp.log" new 0 'no samples' 'samples is not a positive count'
	sed 's/wb_normal_max=12/wb_normal_max=0/' "$tmp/new.log" >"$tmp/flat.log"
	reject "$tmp/flat.log" new 0 'wb_normal 0' 'wb_normal stayed 0'
	sed 's/kernel=new/kernel=old/' "$tmp/new.log" >"$tmp/label.log"
	reject "$tmp/label.log" new 0 'the wrong label' 'not from KERNEL=new'
	printf 'WARNING: possible circular locking dependency detected\n' |
		cat - "$tmp/new.log" >"$tmp/lock.log"
	reject "$tmp/lock.log" new 0 'a lockdep report' 'reported a fault'
	rm -rf -- "$tmp"
	echo 'wbt-close-io harness log selftest: passed'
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

usage='usage: ci/wbt-close-io/run.sh TREE WORKDIR'
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
log=${LOG:-$work/serial.log}

check_tree() {
	if grep -q 'close_io(rwb) ? rwb->wb_normal : rwb->rq_depth.max_depth' \
		"$tree/block/blk-wbt.c"; then
		[[ $kernel_kind == new ]] || die 'TREE has 0161, so it is not the old kernel'
	else
		[[ $kernel_kind == old ]] || die 'TREE does not have 0161'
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
	grep -qx 'CONFIG_BLK_WBT=y' "$config" || die 'WBT is off'
	grep -qx 'CONFIG_BLK_WBT_MQ=y' "$config" || die 'WBT MQ is off'
	grep -qx 'CONFIG_BLK_DEV_NULL_BLK=y' "$config" || die 'null_blk is off'
	grep -qx 'CONFIG_BLK_DEBUG_FS=y' "$config" || die 'block debugfs is off'
	if grep -qx 'CONFIG_KASAN=y' "$config"; then
		die 'KASAN is on, and it changes the latency this guest records'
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
	rm -f -- "$stage/bin/busybox"
	install "$(command -v busybox)" "$stage/bin/busybox"
	gcc -O2 -Wall -Wextra -Werror -Wunused -static -pthread -o "$stage/bin/wbt-load" \
		"$here/wbt-load.c"
	install -m 755 "$here/init" "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
	local append accel=$ACCEL status=0
	local image=${IMAGE:-$work/build/arch/x86/boot/bzImage}
	append='earlyprintk=serial,ttyS0,115200 console=ttyS0,115200'
	append+=' panic=1 oops=panic loglevel=7 tsc=reliable mitigations=off'
	append+=" null_blk.nr_devices=1 null_blk.gb=1 null_blk.bs=4096"
	append+=" null_blk.completion_nsec=${COMPLETION_NSEC:-0}"
	append+=" null_blk.irqmode=0 null_blk.hw_queue_depth=${HW_DEPTH:-64}"
	append+=" null_blk.submit_queues=1 null_blk.memory_backed=1"
	append+=" null_blk.mbps=${MBPS:-4}"
	append+=" wbtclose.kernel=${kernel_kind}"
	append+=" wbtclose.secs=${SECS:-8} wbtclose.interval_ms=${INTERVAL_MS:-40}"
	append+=" wbtclose.read_mb=${READ_MB:-32} wbtclose.nr_requests=${NR_REQUESTS:-64}"
	append+=" wbtclose.max_sectors_kb=${MAX_SECTORS_KB:-4}"
	append+=" wbtclose.mbps=${MBPS:-4}"
	append+=" wbtclose.wbt_lat_usec=${WBT_LAT:-200000}"
	append+=" wbtclose.dirty_bg=${DIRTY_BG:-8388608} wbtclose.dirty=${DIRTY:-33554432}"
	if [[ $accel == tcg ]]; then
		accel='tcg,thread=multi'
		append+=' no_timer_check'
	fi
	[[ -f $image ]] || die "no kernel $image"
	printf 'booting %s with %s\n' "$image" "$accel"
	: >"$work/serial.raw"
	timeout --kill-after=20 "${TIMEOUT:-900}" qemu-system-x86_64 \
		-accel "$accel" -cpu "$CPU" -smp "${SMP:-2}" -m "${MEM:-3G}" \
		-display none -monitor none -no-reboot -nic none \
		-serial "file:$work/serial.raw" \
		-kernel "$image" -initrd "$work/initramfs.gz" \
		-append "$append" || status=$?
	tr -d '\r' <"$work/serial.raw" >"$log"
	rm -f -- "$work/serial.raw"
	sed -n '/^=== the guest/,$p' "$log"
	check_log "$log" "$kernel_kind" "$status"
}

if [[ -z ${IMAGE:-} && -z ${BOOT_ONLY:-} ]]; then
	check_tree
	build
fi
[[ -z ${BUILD_ONLY:-} ]] || exit 0
for tool in busybox qemu-system-x86_64 cpio timeout gcc; do
	command -v "$tool" >/dev/null || die "$tool is missing"
done
pack
boot
