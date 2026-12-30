#!/usr/bin/env bash
# Build a kernel from TREE and read got_idle_tick across two dynticks periods.
#
#   ci/nohz-reset-got-idle-tick/run.sh TREE WORKDIR
#   ci/nohz-reset-got-idle-tick/run.sh --selftest
#
# TREE is a Linux tree. KERNEL=new is the tree with 0147. KERNEL=old is
# the same tree without it. Both builds also get probe.hook.patch, which
# adds the proc file and is not part of the series. The configuration is
# defconfig, kvm_guest.config and guest.config. WORKDIR keeps the build
# and serial.log. From the environment:
#
#   ACCEL   kvm when /dev/kvm is readable and writable, otherwise tcg.
#           tcg uses thread=multi. ACCEL=kvm fails when /dev/kvm is not
#           readable and writable.
#   CPU     host with kvm, qemu64 with tcg
#   SMP     2
#   MEM     2G
#   TIMEOUT of the guest, seconds, default 900. A timeout fails the run
#   LOG     WORKDIR/serial.log
#   IMAGE   boot this bzImage and do not build
#   BUILD_ONLY  1 does not start the guest
#   BOOT_ONLY   1 takes the kernel in WORKDIR, or IMAGE
#
# An existing WORKDIR/build/.config is kept, so a second build of the
# same tree only recompiles what changed. The probe enters dynticks idle,
# runs tick_sched_do_timer() so the idle tick sets got_idle_tick, leaves
# idle without reading the flag, and enters again. The old kernel still
# reports that tick. The new kernel clears it on the second entry.
# Neither kernel may report KASAN, lockdep, or a kernel panic.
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

	value=$(sed -n "s/.* ${key}=\\(-*[0-9][0-9]*\\).*/\\1/p" <<<"$line" | head -n 1)
	if [[ -z $value ]]; then
		value=$(sed -n "s/.*${key}=\\(-*[0-9][0-9]*\\).*/\\1/p" <<<"$line" | head -n 1)
	fi
	if [[ -z $value ]]; then
		printf 'FAIL: missing %s in: %s\n' "$key" "$line" >&2
		return 1
	fi
	printf '%s' "$value"
}

check_log() {
	local log=$1 kind=$2 status=$3
	local result reason='' tag
	local tick_fired stale before after reported cleared skipped stopped
	local cpu timer_cpu why result_at dump_at

	if [[ $status -eq 124 || $status -eq 137 ]]; then
		printf 'FAIL: QEMU timed out, see %s\n' "$log" >&2
		return 1
	fi
	if [[ $status -ne 0 ]]; then
		printf 'FAIL: qemu exited %s, see %s\n' "$status" "$log" >&2
		return 1
	fi
	if grep -q -E "$fault" "$log"; then
		grep -n -E -m 1 -A 20 "$fault" "$log" >&2 || true
		printf 'FAIL: the kernel reported a fault, see %s\n' "$log" >&2
		return 1
	fi
	grep -q '^nohz-reset-got-idle-tick: kasan on$' "$log" || reason='kasan was off'
	grep -q '^nohz-reset-got-idle-tick: lockdep on$' "$log" || reason='lockdep was off'
	grep -q '^nohz-reset-got-idle-tick: debug_locks=1$' "$log" || reason='debug_locks is not 1'
	grep -q '^nohz-reset-got-idle-tick: hung_task_timeout_secs=600$' "$log" ||
		reason='hung task timeout was not 600'
	if [[ -n $reason ]]; then
		printf 'FAIL: %s, see %s\n' "$reason" "$log" >&2
		return 1
	fi
	result=$(grep -m 1 '^nohz-reset-got-idle-tick: result ' "$log" || true)
	[[ -n $result ]] || {
		printf 'FAIL: the guest did not print a result line, see %s\n' "$log" >&2
		return 1
	}
	[[ $(grep -c '^nohz-reset-got-idle-tick: result ' "$log") -eq 1 ]] || {
		printf 'FAIL: the guest did not print one result line, see %s\n' "$log" >&2
		return 1
	}
	result_at=$(grep -n '^nohz-reset-got-idle-tick: result ' "$log" | head -n 1 | cut -d: -f1)
	dump_at=$(grep -n '^=== dmesg$' "$log" | head -n 1 | cut -d: -f1 || true)
	[[ -n $dump_at && $result_at -lt $dump_at ]] || {
		printf 'FAIL: the result is not ahead of the dmesg dump, see %s\n' "$log" >&2
		return 1
	}
	tag=$(sed -n 's/^nohz-reset-got-idle-tick: result kernel=\([a-z]*\).*/\1/p' <<<"$result")
	[[ $tag == "$kind" ]] || {
		printf 'FAIL: result kernel=%s, want %s: %s\n' "$tag" "$kind" "$result" >&2
		return 1
	}
	tick_fired=$(field tick_fired "$result") || return
	stale=$(field stale "$result") || return
	before=$(field before "$result") || return
	after=$(field after "$result") || return
	reported=$(field reported "$result") || return
	cleared=$(field cleared "$result") || return
	skipped=$(field skipped "$result") || return
	stopped=$(field stopped "$result") || return
	cpu=$(field cpu "$result") || return
	timer_cpu=$(field timer_cpu "$result") || return
	why=$(field why "$result") || return
	[[ $tick_fired -eq 1 && $stale -eq 1 && $before -eq 1 && $skipped -eq 0 &&
		$stopped -eq 0 && $why -eq 0 && $cpu -ne $timer_cpu ]] || {
		printf 'FAIL: the idle tick did not leave a stale flag: %s\n' "$result" >&2
		return 1
	}
	case $kind in
	old)
		[[ $after -eq 1 && $reported -eq 1 && $cleared -eq 0 ]] || {
			printf 'FAIL: want the stale flag kept, after=%s cleared=%s\n' \
				"$after" "$cleared" >&2
			return 1
		}
		grep -qx 'FAIL stale got_idle_tick remains set' "$log" || {
			printf 'FAIL: the stale got_idle_tick check did not fail, see %s\n' "$log" >&2
			return 1
		}
		[[ $(grep -c '^FAIL' "$log") -eq 1 ]] || {
			printf 'FAIL: an unexpected FAIL line, see %s\n' "$log" >&2
			return 1
		}
		grep -qx 'nohz-reset-got-idle-tick test: 1 checks failed' "$log" || {
			printf 'FAIL: the old guest check count was not 1, see %s\n' "$log" >&2
			return 1
		}
		;;
	new)
		[[ $after -eq 0 && $reported -eq 0 && $cleared -eq 1 ]] || {
			printf 'FAIL: want the flag cleared, after=%s cleared=%s\n' \
				"$after" "$cleared" >&2
			return 1
		}
		grep -qx 'ok stale got_idle_tick cleared' "$log" || {
			printf 'FAIL: the cleared check did not pass, see %s\n' "$log" >&2
			return 1
		}
		if grep -q '^FAIL' "$log"; then
			printf 'FAIL: a check failed, see %s\n' "$log" >&2
			return 1
		fi
		grep -qx 'nohz-reset-got-idle-tick test: 0 checks failed' "$log" || {
			printf 'FAIL: the new guest check count was not 0, see %s\n' "$log" >&2
			return 1
		}
		;;
	*)
		die "KERNEL is new or old"
		;;
	esac
	printf 'ok: KERNEL=%s cleared=%s reported=%s\n' "$kind" "$cleared" "$reported"
}

guest_log() {
	local kind=$1 cleared=$2 after=$3 reported=$4 verdict=$5 count=$6 dest=$7
	cat >"$dest" <<EOF
=== the guest
7.4.0 #1 SMP PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00 +0000
nohz-reset-got-idle-tick: kasan on
nohz-reset-got-idle-tick: lockdep on
nohz-reset-got-idle-tick: hung_task_timeout_secs=600
nohz-reset-got-idle-tick: mode=${kind}
nohz-reset-got-idle-tick: try cpu=1 holder=0 tick_fired=1 stale=1 before=1 after=${after} reported=${reported} cleared=${cleared} skipped=0 stopped=0 cpu=1 timer_cpu=0 why=0
nohz-reset-got-idle-tick: result kernel=${kind} tick_fired=1 stale=1 before=1 after=${after} reported=${reported} cleared=${cleared} skipped=0 stopped=0 cpu=1 timer_cpu=0 why=0
${verdict}
=== dmesg
nohz-reset-got-idle-tick: debug_locks=1
nohz-reset-got-idle-tick test: ${count} checks failed
EOF
}

selftest() {
	local tmp out
	tmp=$(mktemp -d)
	guest_log old 0 1 1 'FAIL stale got_idle_tick remains set' 1 "$tmp/old.log"
	guest_log new 1 0 0 'ok stale got_idle_tick cleared' 0 "$tmp/new.log"
	out=$(check_log "$tmp/old.log" old 0)
	grep -q 'ok: KERNEL=old cleared=0 reported=1' <<<"$out" ||
		die "an unpatched log was rejected: $out"
	out=$(check_log "$tmp/new.log" new 0)
	grep -q 'ok: KERNEL=new cleared=1 reported=0' <<<"$out" ||
		die "a patched log was rejected: $out"
	out=$(check_log "$tmp/old.log" new 0 2>&1 || true)
	grep -q 'result kernel=old, want new' <<<"$out" ||
		die "an unpatched log was accepted as patched: $out"
	out=$(check_log "$tmp/new.log" old 0 2>&1 || true)
	grep -q 'result kernel=new, want old' <<<"$out" ||
		die "a patched log was accepted as unpatched: $out"
	sed 's/cleared=0/cleared=1/; s/after=1/after=0/; s/reported=1/reported=0/' \
		"$tmp/old.log" >"$tmp/cleared-old.log"
	out=$(check_log "$tmp/cleared-old.log" old 0 2>&1 || true)
	grep -q 'want the stale flag kept' <<<"$out" ||
		die "a cleared flag was accepted as the old kernel: $out"
	sed 's/cleared=1/cleared=0/; s/after=0/after=1/; s/reported=0/reported=1/' \
		"$tmp/new.log" >"$tmp/stale-new.log"
	out=$(check_log "$tmp/stale-new.log" new 0 2>&1 || true)
	grep -q 'want the flag cleared' <<<"$out" ||
		die "a stale flag was accepted as the new kernel: $out"
	out=$(check_log "$tmp/new.log" new 124 2>&1 || true)
	grep -q 'QEMU timed out' <<<"$out" || die "timeout was not reported: $out"
	out=$(check_log "$tmp/new.log" new 2 2>&1 || true)
	grep -q 'qemu exited 2' <<<"$out" || die "a qemu failure was not reported: $out"
	cp "$tmp/new.log" "$tmp/kasan.log"
	printf 'KASAN: slab-out-of-bounds in tick_nohz_idle_enter\n' >>"$tmp/kasan.log"
	out=$(check_log "$tmp/kasan.log" new 0 2>&1 || true)
	grep -q 'reported a fault' <<<"$out" || die "KASAN was not reported: $out"
	cp "$tmp/new.log" "$tmp/lock.log"
	printf '] WARNING: possible circular locking dependency detected\n' >>"$tmp/lock.log"
	out=$(check_log "$tmp/lock.log" new 0 2>&1 || true)
	grep -q 'reported a fault' <<<"$out" || die "lockdep was not reported: $out"
	cp "$tmp/old.log" "$tmp/panic.log"
	printf 'Kernel panic - not syncing: Fatal exception\n' >>"$tmp/panic.log"
	out=$(check_log "$tmp/panic.log" old 0 2>&1 || true)
	grep -q 'reported a fault' <<<"$out" || die "Kernel panic was not reported: $out"
	cp "$tmp/new.log" "$tmp/panic-new.log"
	printf 'Kernel panic - not syncing: Fatal exception\n' >>"$tmp/panic-new.log"
	out=$(check_log "$tmp/panic-new.log" new 0 2>&1 || true)
	grep -q 'reported a fault' <<<"$out" || die "Kernel panic on the new kernel was accepted: $out"
	sed 's/debug_locks=1/debug_locks=0/' "$tmp/new.log" >"$tmp/locks.log"
	out=$(check_log "$tmp/locks.log" new 0 2>&1 || true)
	grep -q 'debug_locks is not 1' <<<"$out" || die "debug_locks=0 was accepted: $out"
	rm -rf -- "$tmp"
	echo 'nohz-reset-got-idle-tick harness log selftest: passed'
}

if [[ ${1:-} == --selftest ]]; then
	selftest
	exit 0
fi

case $kernel_kind in
new | old) ;;
*) die "KERNEL is new or old" ;;
esac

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

usage='usage: ci/nohz-reset-got-idle-tick/run.sh TREE WORKDIR'
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
log=${LOG:-$work/serial.log}

ensure_hook() {
	if grep -q 'nohz_reset_got_idle_tick_show' "$tree/kernel/time/tick-sched.c"; then
		return 0
	fi
	patch -Np1 -F0 --batch --forward -d "$tree" <"$here/probe.hook.patch" ||
		die 'the probe hook did not apply'
	grep -q 'nohz_reset_got_idle_tick_show' "$tree/kernel/time/tick-sched.c" ||
		die 'the probe hook did not land'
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
	grep -qx 'CONFIG_NO_HZ=y' "$config" || die 'CONFIG_NO_HZ is off'
	grep -qx 'CONFIG_NO_HZ_IDLE=y' "$config" || die 'CONFIG_NO_HZ_IDLE is off'
	grep -qx 'CONFIG_KASAN=y' "$config" || die 'CONFIG_KASAN is off'
	grep -qx 'CONFIG_KASAN_GENERIC=y' "$config" || die 'generic KASAN is off'
	grep -qx 'CONFIG_KASAN_STACK=y' "$config" || die 'KASAN stack instrumentation is off'
	grep -qx 'CONFIG_PROVE_LOCKING=y' "$config" || die 'lockdep is off'
	grep -qx 'CONFIG_DETECT_HUNG_TASK=y' "$config" || die 'hung task detection is off'
	grep -qx 'CONFIG_PROC_FS=y' "$config" || die 'procfs is off'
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
	install "$here/init" "$stage/init"
	chmod 755 "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
	local append image accel cpu
	append="earlyprintk=serial,ttyS0,115200 console=ttyS0,115200"
	append+=" panic=1 oops=panic loglevel=7 tsc=reliable mitigations=off"
	append+=" sysctl.kernel.hung_task_timeout_secs=600"
	append+=" nohzreset.kernel=${kernel_kind}"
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
	ensure_hook
	build
fi
[[ -z ${BUILD_ONLY:-} ]] || exit 0
for tool in busybox qemu-system-x86_64 cpio timeout; do
	command -v "$tool" >/dev/null || die "$tool is missing"
done
pack
status=0
boot || status=$?
tr -d '\r' <"$work/serial.raw" >"$log"
rm -f -- "$work/serial.raw"
sed -n '/^=== the guest/,$p' "$log"
check_log "$log" "$kernel_kind" "$status"
