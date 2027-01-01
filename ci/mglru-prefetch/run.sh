#!/usr/bin/env bash
# Build a kernel from TREE and run multi-threaded MGLRU reclaim in it.
#
#   ci/mglru-prefetch/run.sh TREE WORKDIR
#   ci/mglru-prefetch/run.sh --selftest
#
# TREE is a Linux tree. KERNEL=new is the tree with 0158. KERNEL=old is
# the same tree without it. The configuration is defconfig, kvm_guest.config
# and guest.config. WORKDIR keeps the build and serial.log. From the
# environment:
#
#   ACCEL   kvm when /dev/kvm is readable and writable, otherwise tcg.
#           tcg uses thread=multi. ACCEL=kvm fails when /dev/kvm is not
#           readable and writable, including when it is set explicitly.
#   CPU     host,-hypervisor with kvm. qemu64,+3dnowprefetch,-hypervisor
#           with tcg, so the kernel's alternative selects prefetchw.
#   SMP     4
#   MEM     2G
#   THREADS threads that fault at once, default 4
#   PASSES  passes over each thread's buffer, default 2
#   EACH_MB megabytes each thread touches, default 16
#   MAX_MB  memory.max of the cgroup, in megabytes, default 48
#   TIMEOUT of the guest, seconds, default 1800. A timeout fails the run
#   LOG     WORKDIR/serial.log. LOG.boot-N is a boot that ended in the
#           oops at boot_int3 below
#   IMAGE   boot this bzImage and do not build
#   BUILD_ONLY  1 does not start the guest
#   BOOT_ONLY   1 takes the kernel in WORKDIR, or IMAGE
#   CHECK_ONLY  1 reads LOG and does not build or boot. KERNEL selects
#               the label. TREE and WORKDIR are not used.
#
# An existing WORKDIR/build/.config is kept. Delete .config to configure
# again. The pass condition is that scan_folios ran, pages were scanned,
# and the guest reported no KASAN fault, no lockdep warning, and no
# hung task. hold_us=absent and prefetch_ns=absent fail the run.
# reclaim_ms and the lru_lock hold time are recorded. They are not a pass gate.
# Under TCG, prefetchw is a hint and may not change the time.
set -euo pipefail

export KBUILD_BUILD_USER=linux-rg
export KBUILD_BUILD_HOST=archlinux
export SOURCE_DATE_EPOCH=1766880000
export KBUILD_BUILD_TIMESTAMP
KBUILD_BUILD_TIMESTAMP=$(date -Ru -d "@${SOURCE_DATE_EPOCH}")
export KBUILD_BUILD_TIMESTAMP

here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
kernel_kind=${KERNEL:-new}
fault='KASAN:|UBSAN:|Oops:|BUG:|INFO: (rcu|possible|trying to register non-static key|lockdep is turned off)|(^WARNING:|\] WARNING:)|possible circular locking|suspicious RCU|Kernel panic'

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

field() {
	local key=$1 line=$2 value

	value=$(sed -n "s/.* ${key}=\\([^ ]*\\).*/\\1/p" <<<"$line" | head -n 1)
	if [[ -z $value ]]; then
		printf 'FAIL: missing %s in: %s\n' "$key" "$line" >&2
		return 1
	fi
	printf '%s' "$value"
}

check_log() {
	local log=$1 kind=$2 status=$3
	local result reason='' count result_at dump_at
	local threads passes hits ms pgscan hold probe prefetch

	if [[ $status == 124 ]]; then
		printf 'FAIL: qemu timed out, see %s\n' "$log" >&2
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
	if grep -q 'blocked for more than' "$log"; then
		printf 'FAIL: a hung task was reported, see %s\n' "$log" >&2
		return 1
	fi
	if grep -q '^FAIL' "$log"; then
		printf 'FAIL: a check failed, see %s\n' "$log" >&2
		return 1
	fi
	grep -q '^mglru-prefetch: kasan on$' "$log" || reason='kasan was off'
	grep -q '^mglru-prefetch: lockdep on$' "$log" || reason='lockdep was off'
	grep -q '^mglru-prefetch: multi-gen LRU on$' "$log" || reason='the multi-gen LRU was off'
	grep -q '^mglru-prefetch: lock_stat on$' "$log" || reason='lock_stat was off'
	grep -q '^mglru-prefetch: debug_locks=1$' "$log" || reason='lockdep turned off during the run'
	grep -qx 'mglru-prefetch: init 0 checks failed' "$log" || reason='the guest did not pass'
	grep -q '^mglru-prefetch: probe ' "$log" || reason='the prefetchw probe did not run'
	if [[ -n $reason ]]; then
		printf 'FAIL: %s, see %s\n' "$reason" "$log" >&2
		return 1
	fi
	count=$(grep -c '^mglru-prefetch: result ' "$log" || true)
	[[ $count -eq 1 ]] || {
		printf 'FAIL: the guest did not print one result line, see %s\n' "$log" >&2
		return 1
	}
	result=$(grep -m 1 '^mglru-prefetch: result ' "$log")
	result_at=$(grep -n '^mglru-prefetch: result ' "$log" | head -n 1 | cut -d: -f1)
	dump_at=$(grep -n '^=== dmesg$' "$log" | head -n 1 | cut -d: -f1 || true)
	[[ -n $dump_at && $result_at -lt $dump_at ]] || {
		printf 'FAIL: the result is not ahead of the dmesg dump, see %s\n' "$log" >&2
		return 1
	}
	[[ $(field kernel "$result") == "$kind" ]] || {
		printf 'FAIL: kernel label is not %s: %s\n' "$kind" "$result" >&2
		return 1
	}
	threads=$(field threads "$result") || return
	passes=$(field passes "$result") || return
	hits=$(field scan_hits "$result") || return
	ms=$(field reclaim_ms "$result") || return
	pgscan=$(field pgscan "$result") || return
	hold=$(field hold_us "$result") || return
	[[ $hold != absent ]] || {
		printf 'FAIL: hold_us=absent: %s\n' "$result" >&2
		return 1
	}
	field wait_us "$result" >/dev/null || return
	field contentions "$result" >/dev/null || return
	probe=$(grep -m 1 '^mglru-prefetch: probe ' "$log")
	prefetch=$(field prefetch_ns "$probe") || return
	[[ $prefetch != absent ]] || {
		printf 'FAIL: prefetch_ns=absent: %s\n' "$probe" >&2
		return 1
	}
	[[ $threads -ge 2 && $passes -ge 1 && $hits -ge 1 && $ms -ge 1 && $pgscan -ge 1 ]] || {
		printf 'FAIL: scan_folios was not exercised: %s\n' "$result" >&2
		return 1
	}
	echo "mglru-prefetch guest: passed (kernel=$kind ${result#mglru-prefetch: result })"
}

# The switch to high resolution timers patches set_next_task_fair() while
# every CPU runs it. With tcg,thread=multi a CPU sometimes takes the
# breakpoint after the kernel has let go of it, and the boot ends in
# "Oops: int3". That happens with 0158 and without it, before /init.
boot_int3() {
	local log=$1
	! grep -q '^=== the guest' "$log" &&
		[[ $(grep -c -E "$fault" "$log") -ge 1 ]] &&
		grep -m 1 -E "$fault" "$log" | grep -q 'Oops: int3' &&
		grep -m 1 'RIP: ' "$log" | grep -q ':set_next_task_fair+'
}

selftest() {
	local tmp out

	tmp=$(mktemp -d)
	gcc -O2 -Wall -Wextra -Werror -Wunused -static -o "$tmp/console-drain" \
		"$here/console-drain.c"
	gcc -O2 -Wall -Wextra -Werror -Wunused -static -pthread -o "$tmp/reclaim-load" \
		"$here/reclaim-load.c"
	"$tmp/console-drain"

	sample() {
		local kind=$1 rest=$2 dest=$3
		cat >"$dest" <<EOF
=== the guest
Linux 7.4.0
mglru-prefetch: kasan on
mglru-prefetch: lockdep on
mglru-prefetch: multi-gen LRU on
mglru-prefetch: lock_stat on
mglru-prefetch: probe chase_ns=10 prefetch_ns=10 sink=1
mglru-prefetch: reclaim ${rest}
mglru-prefetch: scan_hits=8
mglru-prefetch: result kernel=${kind} ${rest} scan_hits=8
=== dmesg
mglru-prefetch: debug_locks=1
mglru-prefetch: init 0 checks failed
reboot: Power down
EOF
	}
	rejects() {
		out=$(check_log "$1" "$2" "$3" 2>&1 || true)
		grep -q -- "$4" <<<"$out" || die "want '$4' for $1, got: $out"
	}
	rest='threads=4 passes=2 reclaim_ms=20 pgscan=30 hold_us=1.00 wait_us=2.00 contentions=3'
	sample old "$rest" "$tmp/old.log"
	sample new "$rest" "$tmp/new.log"
	check_log "$tmp/old.log" old 0 >/dev/null || die 'a clean old log was rejected'
	check_log "$tmp/new.log" new 0 >/dev/null || die 'a clean new log was rejected'
	# A slower patched run is still a pass. TCG may not speed up prefetchw.
	sample new 'threads=4 passes=2 reclaim_ms=40 pgscan=30 hold_us=9.00 wait_us=9.00 contentions=3' \
		"$tmp/slower.log"
	check_log "$tmp/slower.log" new 0 >/dev/null || die 'a slower patched log was rejected'
	sed 's/scan_hits=8/scan_hits=0/' "$tmp/new.log" >"$tmp/zero.log"
	rejects "$tmp/zero.log" new 0 'scan_folios was not exercised'
	sed 's/pgscan=30/pgscan=0/' "$tmp/new.log" >"$tmp/noscan.log"
	rejects "$tmp/noscan.log" new 0 'scan_folios was not exercised'
	printf 'KASAN: use-after-free\n' >>"$tmp/new.log"
	rejects "$tmp/new.log" new 0 'reported a fault'
	sample new "$rest" "$tmp/hold.log"
	sed -i 's/hold_us=1.00/hold_us=absent/' "$tmp/hold.log"
	# The pass line reprints the result, so hold_us=absent alone also
	# matches a log the check accepted. Require the failure prefix.
	rejects "$tmp/hold.log" new 0 'FAIL: hold_us=absent'
	sample new "$rest" "$tmp/prefetch.log"
	sed -i 's/prefetch_ns=10/prefetch_ns=absent/' "$tmp/prefetch.log"
	rejects "$tmp/prefetch.log" new 0 'prefetch_ns=absent'
	sample new "$rest" "$tmp/hung.log"
	printf 'INFO: task reclaim-load:12 blocked for more than 120 seconds.\n' >>"$tmp/hung.log"
	rejects "$tmp/hung.log" new 0 'hung task'
	sample new "$rest" "$tmp/locks.log"
	sed -i 's/debug_locks=1/debug_locks=0/' "$tmp/locks.log"
	rejects "$tmp/locks.log" new 0 'lockdep turned off'
	rejects "$tmp/old.log" old 124 'timed out'
	rm -rf -- "$tmp"
	echo 'mglru-prefetch selftest: passed'
}

if [[ ${1:-} == --selftest ]]; then
	selftest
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
		CPU=host,-hypervisor
	else
		CPU=qemu64,+3dnowprefetch,-hypervisor
	fi
fi
if [[ ${ACCEL_CHECK_ONLY:-} == 1 ]]; then
	printf 'ACCEL=%s\n' "$ACCEL"
	exit 0
fi

usage='usage: ci/mglru-prefetch/run.sh TREE WORKDIR'
if [[ ${CHECK_ONLY:-} == 1 ]]; then
	check_log "${LOG:?LOG}" "$kernel_kind" 0
	exit 0
fi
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
	grep -qx 'CONFIG_KASAN=y' "$config" || die 'CONFIG_KASAN is off'
	grep -qx 'CONFIG_KASAN_GENERIC=y' "$config" || die 'generic KASAN is off'
	grep -qx 'CONFIG_KASAN_STACK=y' "$config" || die 'KASAN stack instrumentation is off'
	grep -qx 'CONFIG_PROVE_LOCKING=y' "$config" || die 'lockdep is off'
	grep -qx 'CONFIG_LOCK_STAT=y' "$config" || die 'lock_stat is off'
	grep -qx 'CONFIG_LRU_GEN=y' "$config" || die 'the multi-gen LRU is off'
	grep -qx 'CONFIG_MEMCG=y' "$config" || die 'CONFIG_MEMCG is off'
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
	gcc -O2 -Wall -Wextra -Werror -Wunused -static -o "$stage/bin/console-drain" \
		"$here/console-drain.c"
	gcc -O2 -Wall -Wextra -Werror -Wunused -static -pthread -o "$stage/bin/reclaim-load" \
		"$here/reclaim-load.c"
	install "$here/init" "$stage/init"
	chmod 755 "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
	local append image accel cpu
	append="earlyprintk=serial,ttyS0,115200 console=ttyS0,115200"
	append+=" panic=1 oops=panic loglevel=7 tsc=reliable mitigations=off"
	append+=" sysctl.kernel.hung_task_timeout_secs=600"
	append+=" mglru_prefetch.kernel=${kernel_kind}"
	append+=" mglru_prefetch.threads=${THREADS:-4}"
	append+=" mglru_prefetch.passes=${PASSES:-2}"
	append+=" mglru_prefetch.each_mb=${EACH_MB:-16}"
	append+=" mglru_prefetch.max_mb=${MAX_MB:-48}"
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
	timeout --kill-after=20 "${TIMEOUT:-1800}" qemu-system-x86_64 \
		-accel "$accel" -cpu "$cpu" -smp "${SMP:-4}" -m "${MEM:-2G}" \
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
for try in 1 2 3; do
	status=0
	boot || status=$?
	tr -d '\r' <"$work/serial.raw" >"$log"
	rm -f -- "$work/serial.raw"
	if [[ $ACCEL != tcg || $try == 3 ]] || ! boot_int3 "$log"; then
		break
	fi
	cp -- "$log" "$log.boot-$try"
	echo "mglru-prefetch: boot $try ended in Oops: int3 before /init, see $log.boot-$try. Booting again."
done
sed -n '/^=== the guest/,$p' "$log"
check_log "$log" "$kernel_kind" "$status"
