#!/usr/bin/env bash
# Boot a kernel from TREE and count what direct compaction does for 64 KiB
# folios when only another migratetype has free blocks of their order.
#
#   ci/compaction-watermark/run.sh TREE WORKDIR
#   ci/compaction-watermark/run.sh --selftest
#
# TREE is a Linux tree. KERNEL=new is the tree with 0157. KERNEL=old is
# the same tree without it. Neither is patched further. The configuration
# is defconfig, kvm_guest.config and guest.config. WORKDIR keeps the build
# and serial.log. From the environment:
#
#   ACCEL   kvm when /dev/kvm is readable and writable, otherwise tcg.
#           tcg uses thread=multi. ACCEL=kvm fails when /dev/kvm is not
#           readable and writable, including when it is set explicitly.
#   CPU     host with kvm, qemu64 with tcg
#   SMP     2
#   MEM     1G
#   TIMEOUT of the guest, seconds, default 900. A timeout fails the run
#   LOG     WORKDIR/serial.log
#   IMAGE   boot this bzImage and do not build
#   BUILD_ONLY  1 does not start the guest
#   BOOT_ONLY   1 takes the kernel in WORKDIR, or IMAGE
#   CHECK_ONLY  1 reads LOG and does not build or boot. KERNEL selects
#               the verdict. TREE and WORKDIR are not used.
#
# An existing WORKDIR/build/.config is kept, so a second build of the
# same tree only recompiles what changed. Delete .config to configure
# again. wmark-load.c says how the guest gets to that state. It runs with
# vm.defrag_mode 0 and then 1. At 1 the old kernel ends every direct
# compaction of that process before it scans a page, because the watermark
# check counts the free blocks the request may not take. The new kernel
# compacts, and __compact_finished() goes on past a pageblock while only
# those blocks are free. At 0 neither kernel sets ALLOC_NOFRAGMENT for
# these faults and both serve all of them. The folio counts at 1 move from
# boot to boot, so they are printed and not judged. Neither kernel may
# report KASAN, lockdep, or a panic.
set -euo pipefail

export KBUILD_BUILD_USER=linux-rg
export KBUILD_BUILD_HOST=archlinux
export SOURCE_DATE_EPOCH=1766880000
export KBUILD_BUILD_TIMESTAMP
KBUILD_BUILD_TIMESTAMP=$(date -Ru -d "@${SOURCE_DATE_EPOCH}")

here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
kernel_kind=${KERNEL:-new}
fault='KASAN:|UBSAN:|Oops:|BUG:|INFO: (task|rcu|possible|trying to register non-static key|lockdep is turned off)|(^WARNING:|\] WARNING:)|possible circular locking|suspicious RCU|Kernel panic'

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

number() {
	local key=$1 line=$2 value

	value=$(field "$key" "$line") || return
	[[ $value =~ ^[0-9]+$ ]] || {
		printf 'FAIL: %s is not a count: %s\n' "$key" "$value" >&2
		return 1
	}
	printf '%s' "$value"
}

check_result() {
	local line=$1 kind=$2 mode=$3
	local key
	local -A n=()

	for key in faults alloc fallback stall fail success scanned tries \
		begins finished no_suitable foreign bad; do
		n[$key]=$(number "$key" "$line") || return
	done
	[[ ${n[faults]} -gt 0 && ${n[bad]} == 0 &&
		$((n[alloc] + n[fallback])) == "${n[faults]}" ]] || {
		printf 'FAIL: the faults do not add up: %s\n' "$line" >&2
		return 1
	}
	if [[ $mode == 0 ]]; then
		[[ ${n[alloc]} == "${n[faults]}" && ${n[no_suitable]} == 0 ]] || {
			printf 'FAIL: folios were refused with defrag_mode off: %s\n' "$line" >&2
			return 1
		}
		return 0
	fi
	# Without these the guest never got to the case under test.
	[[ ${n[foreign]} -gt 0 && ${n[tries]} -gt 0 && ${n[stall]} -gt 0 ]] || {
		printf 'FAIL: direct compaction was not reached: %s\n' "$line" >&2
		return 1
	}
	if [[ $kind == old ]]; then
		[[ ${n[begins]} == 0 && ${n[scanned]} == 0 && ${n[no_suitable]} == 0 &&
			${n[success]} == 0 && ${n[fail]} == "${n[stall]}" ]] || {
			printf 'FAIL: the unpatched kernel compacted: %s\n' "$line" >&2
			return 1
		}
	else
		[[ ${n[begins]} -gt 0 ]] || {
			printf 'FAIL: the watermark check did not honour ALLOC_NOFRAGMENT: %s\n' "$line" >&2
			return 1
		}
		# With the watermark half alone each compaction begins and then
		# ends at the first pageblock, on a free page it may not take.
		[[ ${n[no_suitable]} -gt 0 ]] || {
			printf 'FAIL: __compact_finished did not honour ALLOC_NOFRAGMENT: %s\n' "$line" >&2
			return 1
		}
		[[ ${n[scanned]} -gt 0 && ${n[success]} -gt 0 ]] || {
			printf 'FAIL: compaction made no folio: %s\n' "$line" >&2
			return 1
		}
	fi
}

check_log() {
	local log=$1 kind=$2 status=$3
	local reason='' mode count result result_at dump_at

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
	if grep -q '^FAIL' "$log"; then
		grep '^FAIL' "$log" >&2
		printf 'FAIL: a check failed, see %s\n' "$log" >&2
		return 1
	fi
	grep -q '^compaction-watermark: kasan on$' "$log" || reason='kasan was off'
	grep -q '^compaction-watermark: lockdep on$' "$log" || reason='lockdep was off'
	grep -q '^compaction-watermark: defrag_mode default 0$' "$log" || reason='defrag_mode did not come up 0'
	grep -q '^compaction-watermark: debug_locks=1$' "$log" || reason='lockdep turned off during the run'
	grep -qx 'compaction-watermark: init 0 checks failed' "$log" || reason='the guest did not pass'
	if [[ -n $reason ]]; then
		printf 'FAIL: %s, see %s\n' "$reason" "$log" >&2
		return 1
	fi
	dump_at=$(grep -n '^=== dmesg$' "$log" | head -n 1 | cut -d: -f1 || true)
	for mode in 0 1; do
		count=$(grep -c "^compaction-watermark: result kernel=$kind mode=$mode " "$log" || true)
		[[ $count -eq 1 ]] || {
			printf 'FAIL: no single %s result for defrag_mode %s, see %s\n' "$kind" "$mode" "$log" >&2
			return 1
		}
		result=$(grep -n "^compaction-watermark: result kernel=$kind mode=$mode " "$log")
		result_at=${result%%:*}
		[[ -n $dump_at && $result_at -lt $dump_at ]] || {
			printf 'FAIL: the result is not ahead of the dmesg dump, see %s\n' "$log" >&2
			return 1
		}
		result=${result#*:}
		check_result "$result" "$kind" "$mode" || return
	done
	echo "compaction-watermark guest: passed ($result)"
}

selftest() {
	local tmp old new half off out st

	tmp=$(mktemp -d)
	gcc -O2 -Wall -Wextra -Werror -Wunused -static -o "$tmp/console-drain" \
		"$here/console-drain.c"
	"$tmp/console-drain"
	gcc -O2 -Wall -Wextra -Werror -Wunused -static -o "$tmp/wmark-load" \
		"$here/wmark-load.c"

	sample() {
		local kind=$1 mode1=$2 dest=$3
		cat >"$dest" <<EOF
=== the guest
Linux 7.4.0
compaction-watermark: kasan on
compaction-watermark: lockdep on
compaction-watermark: defrag_mode default 0
compaction-watermark: pinned 2
compaction-watermark: result kernel=${kind} mode=0 ${off}
compaction-watermark: result kernel=${kind} mode=1 ${mode1}
=== dmesg
compaction-watermark: debug_locks=1
compaction-watermark: init 0 checks failed
reboot: Power down
EOF
	}
	rejects() {
		local log=$1 kind=$2 want=$3
		out=$(check_log "$log" "$kind" 0 2>&1) && die "accepted, want '$want': $out"
		grep -q -- "$want" <<<"$out" || die "want '$want', got: $out"
	}
	off='faults=256 alloc=256 fallback=0 stall=0 fail=0 success=0 scanned=0 tries=0 begins=0 finished=0 no_suitable=0 fin_success=0 foreign=30000 whole=0 bad=0'
	old='faults=256 alloc=10 fallback=246 stall=492 fail=492 success=0 scanned=0 tries=492 begins=0 finished=0 no_suitable=0 fin_success=0 foreign=45000 whole=0 bad=0'
	new='faults=256 alloc=150 fallback=106 stall=80 fail=10 success=70 scanned=90000 tries=300 begins=80 finished=400 no_suitable=300 fin_success=0 foreign=45000 whole=0 bad=0'
	sample old "$old" "$tmp/old.log"
	sample new "$new" "$tmp/new.log"
	check_log "$tmp/old.log" old 0 >/dev/null
	check_log "$tmp/new.log" new 0 >/dev/null

	# A log of one kernel under the name of the other.
	sed 's/kernel=old/kernel=new/' "$tmp/old.log" >"$tmp/bad.log"
	rejects "$tmp/bad.log" new 'the watermark check did not honour'
	sed 's/kernel=new/kernel=old/' "$tmp/new.log" >"$tmp/bad.log"
	rejects "$tmp/bad.log" old 'the unpatched kernel compacted'
	rejects "$tmp/new.log" old 'no single old result'
	# The watermark half alone.
	half='faults=256 alloc=13 fallback=243 stall=487 fail=487 success=0 scanned=0 tries=487 begins=487 finished=487 no_suitable=0 fin_success=487 foreign=45808 whole=0 bad=0'
	sample new "$half" "$tmp/bad.log"
	rejects "$tmp/bad.log" new '__compact_finished did not honour'
	sed 's/success=70/success=0/' "$tmp/new.log" >"$tmp/bad.log"
	rejects "$tmp/bad.log" new 'compaction made no folio'
	sed 's/tries=492/tries=0/' "$tmp/old.log" >"$tmp/bad.log"
	rejects "$tmp/bad.log" old 'direct compaction was not reached'
	sed 's/alloc=256 fallback=0/alloc=255 fallback=1/' "$tmp/new.log" >"$tmp/bad.log"
	rejects "$tmp/bad.log" new 'refused with defrag_mode off'
	sed '/mode=1/s/bad=0/bad=3/' "$tmp/new.log" >"$tmp/bad.log"
	rejects "$tmp/bad.log" new 'do not add up'
	sed '/mode=1/s/scanned=90000/scanned=-4/' "$tmp/new.log" >"$tmp/bad.log"
	rejects "$tmp/bad.log" new 'is not a count'
	sed 's/debug_locks=1/debug_locks=0/' "$tmp/new.log" >"$tmp/bad.log"
	rejects "$tmp/bad.log" new 'lockdep turned off'

	st=0
	timeout --kill-after=1 1 sleep 30 || st=$?
	[[ $st == 124 ]] || die "timeout returned $st, want 124"
	out=$(check_log "$tmp/old.log" old "$st" 2>&1 || true)
	grep -q 'qemu timed out' <<<"$out" || die "timeout was not reported: $out"
	out=$(check_log "$tmp/old.log" old 2 2>&1 || true)
	grep -q 'qemu exited 2' <<<"$out" || die "a qemu failure was not reported: $out"
	while IFS= read -r line; do
		cp -- "$tmp/new.log" "$tmp/bad.log"
		printf '%s\n' "$line" >>"$tmp/bad.log"
		rejects "$tmp/bad.log" new 'reported a fault'
	done <<'EOF'
BUG: KASAN: slab-out-of-bounds in __zone_watermark_ok_mt
possible circular locking dependency detected
Kernel panic - not syncing: Fatal exception
WARNING: CPU: 0 PID: 1 at mm/page_alloc.c:1
[    1.000000] WARNING: CPU: 0 PID: 1 at mm/page_alloc.c:1
EOF
	cp -- "$tmp/old.log" "$tmp/bad.log"
	printf 'FAIL  wmark-load 1 exited 137\n' >>"$tmp/bad.log"
	rejects "$tmp/bad.log" old 'a check failed'
	rm -rf -- "$tmp"
	echo 'compaction-watermark log selftest: passed'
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
elif [[ $ACCEL == kvm && ! ( -r /dev/kvm && -w /dev/kvm ) ]]; then
	die "this run needs /dev/kvm"
fi
case $ACCEL in
tcg | kvm) ;;
*) die "ACCEL is tcg or kvm" ;;
esac

if [[ -z ${CPU:-} ]]; then
	if [[ $ACCEL == kvm ]]; then
		CPU=host
	else
		CPU=qemu64
	fi
fi

usage='usage: ci/compaction-watermark/run.sh TREE WORKDIR'
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
log=${LOG:-$work/serial.log}
qemu=${QEMU:-qemu-system-x86_64}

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
	grep -qx 'CONFIG_DETECT_HUNG_TASK=y' "$config" || die 'hung task detection is off'
	grep -qx 'CONFIG_COMPACTION=y' "$config" || die 'compaction is off'
	grep -qx 'CONFIG_ZONE_DMA32=y' "$config" || die 'ZONE_DMA32 is off'
	grep -qx 'CONFIG_DEBUG_VM=y' "$config" || die 'DEBUG_VM is off'
	grep -qx 'CONFIG_EVENT_TRACING=y' "$config" || die 'trace events are off'
	grep -qx 'CONFIG_PROC_FS=y' "$config" || die 'procfs is off'
	grep -qx 'CONFIG_SYSCTL=y' "$config" || die 'sysctl is off'
	if grep -q '^CONFIG_PAGE_OWNER=y' "$config"; then
		die 'PAGE_OWNER is on'
	fi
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
	gcc -O2 -Wall -Wextra -Werror -Wunused -static -o "$stage/bin/wmark-load" \
		"$here/wmark-load.c"
	install "$here/init" "$stage/init"
	chmod 755 "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
	local append image accel cpu
	append="earlyprintk=serial,ttyS0,115200 console=ttyS0,115200"
	append+=" panic=1 oops=panic loglevel=7 tsc=reliable mitigations=off"
	append+=" sysctl.kernel.hung_task_timeout_secs=600"
	append+=" wmark.kernel=${kernel_kind}"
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
	timeout --kill-after=20 "${TIMEOUT:-900}" "$qemu" \
		-accel "$accel" -cpu "$cpu" -smp "${SMP:-2}" -m "${MEM:-1G}" \
		-display none -monitor none -no-reboot -nic none \
		-serial "file:$work/serial.raw" \
		-kernel "$image" -initrd "$work/initramfs.gz" \
		-append "$append"
}

if [[ -z ${IMAGE:-} && -z ${BOOT_ONLY:-} ]]; then
	build
fi
[[ -z ${BUILD_ONLY:-} ]] || exit 0
for tool in busybox cpio gcc timeout; do
	command -v "$tool" >/dev/null || die "$tool is missing"
done
command -v "$qemu" >/dev/null || [[ -x $qemu ]] || die "$qemu is missing"
pack
status=0
boot || status=$?
tr -d '\r' <"$work/serial.raw" >"$log"
rm -f -- "$work/serial.raw"
sed -n '/^=== the guest/,$p' "$log"
check_log "$log" "$kernel_kind" "$status"
