#!/usr/bin/env bash
# Boot a kernel from TREE and read the intel_idle prefer_cst parameter.
#
#   ci/intel-idle-cst-guard/run.sh TREE WORKDIR
#   ci/intel-idle-cst-guard/run.sh --selftest
#
# TREE is a Linux tree. KERNEL=new is the tree with 0153. KERNEL=old is
# the same tree without it. The configuration is defconfig,
# kvm_guest.config and guest.config. WORKDIR keeps the build and
# serial.log. From the environment:
#
#   ACCEL   kvm when /dev/kvm is readable and writable, otherwise tcg.
#           An explicit ACCEL=kvm still requires that device. tcg uses
#           thread=multi
#   CPU     host with kvm. Skylake-Client,monitor=on with tcg
#   QEMU    qemu-system-x86_64, or the binary from qemu.sh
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
# again.
#
# Stock QEMU 8.2 TCG reports CPUID leaf 5 EDX as 0. intel_idle returns
# -ENODEV on that leaf, so the cpuidle driver never becomes intel_idle.
# qemu.sh builds QEMU 8.2.2 with EDX set to 0x10 when it was left at 0.
# That is one substate in the C1 nibble, which is what the Skylake C1
# hint checks. The same build lets MWAIT run with ECX bit 0 set, because
# this QEMU advertises the break flag and otherwise raises #GP. Point
# QEMU at that binary for a TCG boot.
# The CPU model is Skylake-Client with monitor=on, which matches the
# native Skylake idle table. The parameter defaults off, so the file
# reads N. The kernel without 0153 has no prefer_cst file. Neither
# kernel may report KASAN, lockdep, or a panic. An empty ACPI _CST
# table is not what this guest produces: Skylake uses the native table.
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

token() {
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
	local result tag reason='' count
	local driver model present pref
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
	grep -q '^intel-idle-cst: kasan on$' "$log" || reason='kasan was off'
	grep -q '^intel-idle-cst: lockdep on$' "$log" || reason='lockdep was off'
	grep -q '^intel-idle-cst: debug_locks=1$' "$log" || reason='lockdep turned off during the run'
	grep -qx 'intel-idle-cst: init 0 checks failed' "$log" || reason='the guest did not pass'
	grep -q '^intel-idle-cst: driver intel_idle$' "$log" || reason='intel_idle did not bind'
	if [[ -n $reason ]]; then
		printf 'FAIL: %s, see %s\n' "$reason" "$log" >&2
		return 1
	fi
	count=$(grep -c '^intel-idle-cst: result ' "$log" || true)
	[[ $count -eq 1 ]] || {
		printf 'FAIL: the guest did not print one result line, see %s\n' "$log" >&2
		return 1
	}
	result=$(grep -m 1 '^intel-idle-cst: result ' "$log")
	result_at=$(grep -n '^intel-idle-cst: result ' "$log" | head -n 1 | cut -d: -f1)
	dump_at=$(grep -n '^=== dmesg$' "$log" | head -n 1 | cut -d: -f1 || true)
	[[ -n $dump_at && $result_at -lt $dump_at ]] || {
		printf 'FAIL: the result is not ahead of the dmesg dump, see %s\n' "$log" >&2
		return 1
	}
	tag=$(sed -n 's/^intel-idle-cst: result kernel=\([a-z]*\).*/\1/p' <<<"$result")
	[[ $tag == "$kind" ]] || {
		printf 'FAIL: result kernel=%s, want %s: %s\n' "$tag" "$kind" "$result" >&2
		return 1
	}
	driver=$(token driver "$result") || return
	model=$(token model "$result") || return
	present=$(token prefer_present "$result") || return
	pref=$(token prefer_cst "$result") || return
	[[ $driver == intel_idle && $model == 94 ]] || {
		printf 'FAIL: intel_idle did not bind on Skylake model 94: %s\n' "$result" >&2
		return 1
	}
	grep -q '^intel-idle-cst: states .*C1' "$log" || {
		printf 'FAIL: the guest did not register a C1 state, see %s\n' "$log" >&2
		return 1
	}
	if [[ $kind == old ]]; then
		[[ $present == 0 && $pref == missing ]] || {
			printf 'FAIL: the unpatched kernel exposed prefer_cst: %s\n' "$result" >&2
			return 1
		}
		grep -qx 'intel-idle-cst: prefer_cst file missing' "$log" || {
			printf 'FAIL: the unpatched prefer_cst file was present, see %s\n' "$log" >&2
			return 1
		}
	else
		[[ $present == 1 && $pref == N ]] || {
			printf 'FAIL: prefer_cst did not default to N: %s\n' "$result" >&2
			return 1
		}
		grep -qx 'intel-idle-cst: prefer_cst file N' "$log" || {
			printf 'FAIL: the prefer_cst file did not read N, see %s\n' "$log" >&2
			return 1
		}
	fi
	echo "intel-idle-cst guest: passed ($result)"
}

selftest() {
	local tmp bad st out

	tmp=$(mktemp -d)
	gcc -O2 -Wall -Wextra -Werror -Wunused -static -o "$tmp/console-drain" \
		"$here/console-drain.c"
	"$tmp/console-drain"

	sample() {
		local kind=$1 rest=$2 fileline=$3 dest=$4
		cat >"$dest" <<EOF
=== the guest
Linux 7.4.0
intel-idle-cst: kasan on
intel-idle-cst: lockdep on
intel-idle-cst: cpu vendor=GenuineIntel model=94
intel-idle-cst: driver intel_idle
intel-idle-cst: prefer_cst file ${fileline}
intel-idle-cst: states POLL C1 C1E
intel-idle-cst: result kernel=${kind} ${rest}
=== dmesg
intel-idle-cst: debug_locks=1
intel-idle-cst: init 0 checks failed
reboot: Power down
EOF
	}
	sample old 'driver=intel_idle model=94 prefer_present=0 prefer_cst=missing' missing \
		"$tmp/old.log"
	sample new 'driver=intel_idle model=94 prefer_present=1 prefer_cst=N' N \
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
	printf 'BUG: KASAN: slab-out-of-bounds in intel_idle_init\n' >>"$bad"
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
	printf 'WARNING: CPU: 0 PID: 1 at drivers/idle/intel_idle.c:1\n' >>"$bad"
	out=$(check_log "$bad" new 0 2>&1 || true)
	grep -q 'reported a fault' <<<"$out" || die "a warning was not reported: $out"
	bad=$tmp/warn-stamp.log
	cp -- "$tmp/new.log" "$bad"
	printf '[    1.000000] WARNING: CPU: 0 PID: 1 at drivers/idle/intel_idle.c:1\n' >>"$bad"
	out=$(check_log "$bad" new 0 2>&1 || true)
	grep -q 'reported a fault' <<<"$out" || die "a timestamped warning was not reported: $out"
	bad=$tmp/yes.log
	sed 's/prefer_cst=N/prefer_cst=Y/' "$tmp/new.log" >"$bad"
	sed -i 's/prefer_cst file N/prefer_cst file Y/' "$bad"
	out=$(check_log "$bad" new 0 2>&1 || true)
	grep -q 'did not default to N' <<<"$out" || die "prefer_cst=Y was accepted: $out"
	bad=$tmp/guestfail.log
	cp -- "$tmp/old.log" "$bad"
	printf 'FAIL  current_driver is not intel_idle\n' >>"$bad"
	out=$(check_log "$bad" old 0 2>&1 || true)
	grep -q 'a check failed' <<<"$out" || die "a FAIL line was accepted: $out"
	rm -rf -- "$tmp"
	echo 'intel-idle-cst log selftest: passed'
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
		CPU='Skylake-Client,monitor=on'
	fi
fi

usage='usage: ci/intel-idle-cst-guard/run.sh TREE WORKDIR'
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
	grep -qx 'CONFIG_INTEL_IDLE=y' "$config" || die 'intel_idle is off'
	grep -qx 'CONFIG_ACPI_PROCESSOR=y' "$config" || die 'ACPI processor is off'
	grep -qx 'CONFIG_ACPI_PROCESSOR_CSTATE=y' "$config" || die 'ACPI C-states are off'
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
	install "$here/init" "$stage/init"
	chmod 755 "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
	local append image accel cpu
	append="earlyprintk=serial,ttyS0,115200 console=ttyS0,115200"
	append+=" panic=1 oops=panic loglevel=7 tsc=reliable mitigations=off"
	append+=" sysctl.kernel.hung_task_timeout_secs=600"
	append+=" cstguard.kernel=${kernel_kind}"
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
