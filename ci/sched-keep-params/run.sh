#!/usr/bin/env bash
# Build a kernel from TREE and call sched_setattr under QEMU.
#
#   ci/sched-keep-params/run.sh TREE WORKDIR
#   ci/sched-keep-params/run.sh --selftest
#
# TREE is a Linux tree. KERNEL=new is the tree with 0144. KERNEL=old is
# the same tree without it. The configuration is defconfig,
# kvm_guest.config and guest.config. WORKDIR keeps the build and
# serial.log. From the environment:
#
#   ACCEL   kvm when /dev/kvm is readable and writable, otherwise tcg.
#           tcg uses thread=multi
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
# same tree only recompiles what changed. Delete .config to configure
# again. The caller is SCHED_OTHER and is pinned to every online CPU.
# Both calls set SCHED_FLAG_KEEP_PARAMS. The first asks for SCHED_BATCH.
# The second asks for SCHED_DEADLINE with a 10 ms runtime and a 100 ms
# period. The old kernel returns 0 and leaves the policy SCHED_OTHER.
# The new kernel returns -1 with errno EINVAL and leaves the policy
# SCHED_OTHER. Neither kernel may report KASAN, lockdep, or a panic.
set -euo pipefail

export KBUILD_BUILD_USER=linux-rg
export KBUILD_BUILD_HOST=archlinux
export SOURCE_DATE_EPOCH=1766880000
export KBUILD_BUILD_TIMESTAMP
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
	local key=$1 line=$2 value

	value=$(sed -n "s/.* ${key}=\\(-*[0-9][0-9]*\\).*/\\1/p" <<<"$line" | head -n 1)
	if [[ -z $value ]]; then
		printf 'FAIL: missing %s in: %s\n' "$key" "$line" >&2
		return 1
	fi
	printf '%s' "$value"
}

check_log() {
	local log=$1 kind=$2 status=$3
	local result tag reason='' count
	local policy cpus batch batch_errno batch_policy
	local dl dl_errno dl_policy runtime_ns deadline_ns period_ns
	local result_at dump_at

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
		printf 'FAIL: a check failed, see %s\n' "$log" >&2
		return 1
	fi
	grep -q '^sched-keep-params: kasan on$' "$log" || reason='kasan was off'
	grep -q '^sched-keep-params: lockdep on$' "$log" || reason='lockdep was off'
	grep -q '^sched-keep-params: debug_locks=1$' "$log" || reason='lockdep turned off during the run'
	grep -qx 'sched-keep-params: init 0 checks failed' "$log" || reason='the guest did not pass'
	if [[ -n $reason ]]; then
		printf 'FAIL: %s, see %s\n' "$reason" "$log" >&2
		return 1
	fi
	count=$(grep -c '^sched-keep-params: result ' "$log" || true)
	[[ $count -eq 1 ]] || {
		printf 'FAIL: the guest did not print one result line, see %s\n' "$log" >&2
		return 1
	}
	result=$(grep -m 1 '^sched-keep-params: result ' "$log")
	result_at=$(grep -n '^sched-keep-params: result ' "$log" | head -n 1 | cut -d: -f1)
	dump_at=$(grep -n '^=== dmesg$' "$log" | head -n 1 | cut -d: -f1 || true)
	[[ -n $dump_at && $result_at -lt $dump_at ]] || {
		printf 'FAIL: the result is not ahead of the dmesg dump, see %s\n' "$log" >&2
		return 1
	}
	tag=$(sed -n 's/^sched-keep-params: result kernel=\([a-z]*\).*/\1/p' <<<"$result")
	[[ $tag == "$kind" ]] || {
		printf 'FAIL: result kernel=%s, want %s: %s\n' "$tag" "$kind" "$result" >&2
		return 1
	}
	cpus=$(field cpus "$result") || return
	policy=$(field policy "$result") || return
	batch=$(field batch "$result") || return
	batch_errno=$(field batch_errno "$result") || return
	batch_policy=$(field batch_policy "$result") || return
	dl=$(field dl "$result") || return
	dl_errno=$(field dl_errno "$result") || return
	dl_policy=$(field dl_policy "$result") || return
	runtime_ns=$(field runtime_ns "$result") || return
	deadline_ns=$(field deadline_ns "$result") || return
	period_ns=$(field period_ns "$result") || return
	[[ $cpus -ge 1 && $policy -eq 0 && $batch_policy -eq 0 && $dl_policy -eq 0 &&
		$runtime_ns -eq 10000000 && $deadline_ns -eq 100000000 &&
		$period_ns -eq 100000000 ]] || {
		printf 'FAIL: the caller was not a SCHED_OTHER thread with the 10 ms request: %s\n' "$result" >&2
		return 1
	}
	if [[ $kind == old ]]; then
		[[ $batch -eq 0 && $batch_errno -eq 0 && $dl -eq 0 && $dl_errno -eq 0 ]] || {
			printf 'FAIL: unpatched sched_setattr did not return 0: %s\n' "$result" >&2
			return 1
		}
	else
		[[ $batch -eq -1 && $batch_errno -eq 22 && $dl -eq -1 && $dl_errno -eq 22 ]] || {
			printf 'FAIL: patched sched_setattr did not return EINVAL: %s\n' "$result" >&2
			return 1
		}
	fi
	echo "sched-keep-params guest: passed ($result)"
}

selftest() {
	local tmp bad st out

	tmp=$(mktemp -d)
	gcc -O2 -Wall -Wextra -Werror -Wunused -static -o "$tmp/console-drain" \
		"$here/console-drain.c"
	"$tmp/console-drain"
	gcc -O2 -Wall -Wextra -Werror -Wunused -static -o "$tmp/keep-params" \
		"$here/keep-params.c"

	sample() {
		local kind=$1 rest=$2 dest=$3
		cat >"$dest" <<EOF
=== the guest
Linux 7.4.0
sched-keep-params: kasan on
sched-keep-params: lockdep on
sched-keep-params: result kernel=${kind} ${rest}
=== dmesg
sched-keep-params: debug_locks=1
sched-keep-params: init 0 checks failed
reboot: Power down
EOF
	}
	sample old 'cpus=2 policy=0 batch=0 batch_errno=0 batch_policy=0 dl=0 dl_errno=0 dl_policy=0 runtime_ns=10000000 deadline_ns=100000000 period_ns=100000000' \
		"$tmp/old.log"
	sample new 'cpus=2 policy=0 batch=-1 batch_errno=22 batch_policy=0 dl=-1 dl_errno=22 dl_policy=0 runtime_ns=10000000 deadline_ns=100000000 period_ns=100000000' \
		"$tmp/new.log"
	check_log "$tmp/old.log" old 0 >/dev/null
	check_log "$tmp/new.log" new 0 >/dev/null
	if check_log "$tmp/old.log" new 0 >/dev/null 2>&1; then
		die 'an unpatched log was accepted as patched'
	fi
	if check_log "$tmp/new.log" old 0 >/dev/null 2>&1; then
		die 'a patched log was accepted as unpatched'
	fi
	st=0
	timeout --kill-after=1 1 sleep 30 || st=$?
	[[ $st == 124 ]] || die "timeout returned $st, want 124"
	out=$(check_log "$tmp/old.log" old "$st" 2>&1 || true)
	grep -q 'qemu timed out' <<<"$out" || die "timeout was not reported: $out"
	out=$(check_log "$tmp/old.log" old 2 2>&1 || true)
	grep -q 'qemu exited 2' <<<"$out" || die "a qemu failure was not reported: $out"
	bad=$tmp/kasan.log
	cp -- "$tmp/new.log" "$bad"
	printf 'BUG: KASAN: slab-out-of-bounds in __sched_setscheduler\n' >>"$bad"
	out=$(check_log "$bad" new 0 2>&1 || true)
	grep -q 'reported a fault' <<<"$out" || die "KASAN was not reported: $out"
	bad=$tmp/lockdep.log
	cp -- "$tmp/new.log" "$bad"
	printf 'possible circular locking dependency detected\n' >>"$bad"
	out=$(check_log "$bad" new 0 2>&1 || true)
	grep -q 'reported a fault' <<<"$out" || die "lockdep was not reported: $out"
	bad=$tmp/panic.log
	cp -- "$tmp/new.log" "$bad"
	printf 'Kernel panic - not syncing: Fatal exception\n' >>"$bad"
	out=$(check_log "$bad" new 0 2>&1 || true)
	grep -q 'reported a fault' <<<"$out" || die "a kernel panic was not reported: $out"
	bad=$tmp/warn.log
	cp -- "$tmp/new.log" "$bad"
	printf 'WARNING: CPU: 0 PID: 1 at kernel/sched/syscalls.c:1\n' >>"$bad"
	out=$(check_log "$bad" new 0 2>&1 || true)
	grep -q 'reported a fault' <<<"$out" || die "a warning was not reported: $out"
	bad=$tmp/warn-stamp.log
	cp -- "$tmp/new.log" "$bad"
	printf '[    1.000000] WARNING: CPU: 0 PID: 1 at kernel/sched/syscalls.c:1\n' >>"$bad"
	out=$(check_log "$bad" new 0 2>&1 || true)
	grep -q 'reported a fault' <<<"$out" || die "a timestamped warning was not reported: $out"
	bad=$tmp/switched.log
	sed 's/batch_policy=0/batch_policy=3/' "$tmp/old.log" >"$bad"
	out=$(check_log "$bad" old 0 2>&1 || true)
	grep -q 'SCHED_OTHER' <<<"$out" || die "a policy change was accepted: $out"
	bad=$tmp/busy.log
	sed 's/dl_errno=0/dl_errno=16/' "$tmp/old.log" >"$bad"
	out=$(check_log "$bad" old 0 2>&1 || true)
	grep -q 'did not return 0' <<<"$out" || die "an errno other than 0 was accepted: $out"
	bad=$tmp/guestfail.log
	cp -- "$tmp/old.log" "$bad"
	printf 'FAIL sched_setattr\n' >>"$bad"
	out=$(check_log "$bad" old 0 2>&1 || true)
	grep -q 'a check failed' <<<"$out" || die "a FAIL line was accepted: $out"
	rm -rf -- "$tmp"
	echo 'sched-keep-params log selftest: passed'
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

usage='usage: ci/sched-keep-params/run.sh TREE WORKDIR'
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
	grep -qx 'CONFIG_DETECT_HUNG_TASK=y' "$config" || die 'hung task detection is off'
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
	gcc -O2 -Wall -Wextra -Werror -Wunused -static -o "$stage/bin/keep-params" \
		"$here/keep-params.c"
	gcc -O2 -Wall -Wextra -Werror -Wunused -static -o "$stage/bin/console-drain" \
		"$here/console-drain.c"
	install "$here/init" "$stage/init"
	chmod 755 "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
	local append image accel cpu
	append="earlyprintk=serial,ttyS0,115200 console=ttyS0,115200"
	append+=" panic=1 oops=panic loglevel=7 tsc=reliable mitigations=off"
	append+=" sysctl.kernel.hung_task_timeout_secs=600"
	append+=" keepparams.kernel=${kernel_kind}"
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
