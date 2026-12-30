#!/usr/bin/env bash
# Build a kernel from TREE and call cpuidle_resume_and_unlock while paused.
#
#   ci/cpuidle-keep-paused/run.sh TREE WORKDIR
#   ci/cpuidle-keep-paused/run.sh --selftest
#
# TREE is a Linux tree. KERNEL=new is the tree with 0148. KERNEL=old is
# the same tree without it. The configuration is defconfig,
# kvm_guest.config and guest.config. WORKDIR keeps the build and
# serial.log. From the environment:
#
#   ACCEL   kvm when /dev/kvm is readable and writable, otherwise tcg.
#           tcg uses thread=multi. ACCEL=kvm fails when /dev/kvm is not
#           readable and writable, including when it is set explicitly.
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
# again. The probe calls cpuidle_pause(), then cpuidle_pause_and_lock()
# and cpuidle_resume_and_unlock(), then cpuidle_pause() again. The guest
# offlines and onlines CPU 1 while the handler is down, then calls
# cpuidle_resume(). The old kernel reinstalls the handler at the nested
# unlock. The new kernel leaves it uninstalled until cpuidle_resume().
# Neither kernel may report KASAN, lockdep, or a panic.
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
	local driver fallback enabled after_pause after_nested after_repause
	local after_hotplug after_resume hotplug_down hotplug_up cpus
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
	grep -q '^cpuidle-keep-paused: kasan on$' "$log" || reason='kasan was off'
	grep -q '^cpuidle-keep-paused: lockdep on$' "$log" || reason='lockdep was off'
	grep -q '^cpuidle-keep-paused: debug_locks=1$' "$log" || reason='lockdep turned off during the run'
	grep -qx 'cpuidle-keep-paused: init 0 checks failed' "$log" || reason='the guest did not pass'
	if [[ -n $reason ]]; then
		printf 'FAIL: %s, see %s\n' "$reason" "$log" >&2
		return 1
	fi
	count=$(grep -c '^cpuidle-keep-paused: result ' "$log" || true)
	[[ $count -eq 1 ]] || {
		printf 'FAIL: the guest did not print one result line, see %s\n' "$log" >&2
		return 1
	}
	result=$(grep -m 1 '^cpuidle-keep-paused: result ' "$log")
	result_at=$(grep -n '^cpuidle-keep-paused: result ' "$log" | head -n 1 | cut -d: -f1)
	dump_at=$(grep -n '^=== dmesg$' "$log" | head -n 1 | cut -d: -f1 || true)
	[[ -n $dump_at && $result_at -lt $dump_at ]] || {
		printf 'FAIL: the result is not ahead of the dmesg dump, see %s\n' "$log" >&2
		return 1
	}
	tag=$(sed -n 's/^cpuidle-keep-paused: result kernel=\([a-z]*\).*/\1/p' <<<"$result")
	[[ $tag == "$kind" ]] || {
		printf 'FAIL: result kernel=%s, want %s: %s\n' "$tag" "$kind" "$result" >&2
		return 1
	}
	driver=$(sed -n 's/.* driver=\([^ ]*\).*/\1/p' <<<"$result" | head -n 1)
	[[ -n $driver && $driver != none ]] || {
		printf 'FAIL: no cpuidle driver: %s\n' "$result" >&2
		return 1
	}
	fallback=$(field fallback "$result") || return
	enabled=$(field enabled "$result") || return
	after_pause=$(field after_pause "$result") || return
	after_nested=$(field after_nested "$result") || return
	after_repause=$(field after_repause "$result") || return
	after_hotplug=$(field after_hotplug "$result") || return
	after_resume=$(field after_resume "$result") || return
	hotplug_down=$(field hotplug_down "$result") || return
	hotplug_up=$(field hotplug_up "$result") || return
	cpus=$(field cpus "$result") || return
	[[ $fallback -eq 0 || $fallback -eq 1 ]] || {
		printf 'FAIL: fallback is not 0 or 1: %s\n' "$result" >&2
		return 1
	}
	[[ $enabled -ge 1 && $cpus -ge 2 && $after_pause -eq 0 &&
		$after_repause -eq 0 && $after_resume -eq 1 &&
		$hotplug_down -eq 0 && $hotplug_up -eq 0 ]] || {
		printf 'FAIL: the pause setup did not hold: %s\n' "$result" >&2
		return 1
	}
	if [[ $kind == old ]]; then
		[[ $after_nested -eq 1 && ( $after_hotplug -eq 0 || $after_hotplug -eq 1 ) ]] || {
			printf 'FAIL: unpatched cpuidle reinstalled nothing: %s\n' "$result" >&2
			return 1
		}
	else
		[[ $after_nested -eq 0 && $after_hotplug -eq 0 ]] || {
			printf 'FAIL: patched cpuidle reinstalled the handler: %s\n' "$result" >&2
			return 1
		}
	fi
	echo "cpuidle-keep-paused guest: passed ($result)"
}

selftest() {
	local tmp bad st out

	tmp=$(mktemp -d)
	gcc -O2 -Wall -Wextra -Werror -Wunused -static -o "$tmp/console-drain" \
		"$here/console-drain.c"
	"$tmp/console-drain"

	sample() {
		local kind=$1 rest=$2 dest=$3
		cat >"$dest" <<EOF
=== the guest
Linux 7.4.0
cpuidle-keep-paused: kasan on
cpuidle-keep-paused: lockdep on
cpuidle-keep-paused: result kernel=${kind} ${rest}
=== dmesg
cpuidle-keep-paused: debug_locks=1
cpuidle-keep-paused: init 0 checks failed
reboot: Power down
EOF
	}
	rest='driver=acpi_idle fallback=0 enabled=2 after_pause=0 after_nested=1 after_repause=0 after_hotplug=0 after_resume=1 hotplug_down=0 hotplug_up=0 cpus=2'
	sample old "$rest" "$tmp/old.log"
	rest='driver=acpi_idle fallback=0 enabled=2 after_pause=0 after_nested=0 after_repause=0 after_hotplug=0 after_resume=1 hotplug_down=0 hotplug_up=0 cpus=2'
	sample new "$rest" "$tmp/new.log"
	check_log "$tmp/old.log" old 0 >/dev/null
	check_log "$tmp/new.log" new 0 >/dev/null
	rest='driver=acpi_idle fallback=0 enabled=2 after_pause=0 after_nested=1 after_repause=0 after_hotplug=1 after_resume=1 hotplug_down=0 hotplug_up=0 cpus=2'
	sample old "$rest" "$tmp/old-hotplug.log"
	check_log "$tmp/old-hotplug.log" old 0 >/dev/null
	if check_log "$tmp/old.log" new 0 >/dev/null 2>&1; then
		die 'an unpatched log was accepted as patched'
	fi
	if check_log "$tmp/new.log" old 0 >/dev/null 2>&1; then
		die 'a patched log was accepted as unpatched'
	fi
	rest='driver=acpi_idle fallback=0 enabled=2 after_pause=0 after_nested=0 after_repause=0 after_hotplug=1 after_resume=1 hotplug_down=0 hotplug_up=0 cpus=2'
	sample new "$rest" "$tmp/new-hotplug.log"
	if check_log "$tmp/new-hotplug.log" new 0 >/dev/null 2>&1; then
		die 'a patched kernel that reinstalled during hotplug was accepted'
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
	printf 'BUG: KASAN: slab-out-of-bounds in cpuidle_install_idle_handler\n' >>"$bad"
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
	printf 'WARNING: CPU: 0 PID: 1 at drivers/cpuidle/cpuidle.c:1\n' >>"$bad"
	out=$(check_log "$bad" new 0 2>&1 || true)
	grep -q 'reported a fault' <<<"$out" || die "a warning was not reported: $out"
	bad=$tmp/warn-stamp.log
	cp -- "$tmp/new.log" "$bad"
	printf '[    1.000000] WARNING: CPU: 0 PID: 1 at drivers/cpuidle/cpuidle.c:1\n' >>"$bad"
	out=$(check_log "$bad" new 0 2>&1 || true)
	grep -q 'reported a fault' <<<"$out" || die "a timestamped warning was not reported: $out"
	bad=$tmp/kept.log
	sed 's/after_nested=1/after_nested=0/' "$tmp/old.log" >"$bad"
	out=$(check_log "$bad" old 0 2>&1 || true)
	grep -q 'reinstalled nothing' <<<"$out" || die "a quiet unpatched kernel was accepted: $out"
	bad=$tmp/guestfail.log
	cp -- "$tmp/old.log" "$bad"
	printf 'FAIL  exercise returned an error\n' >>"$bad"
	out=$(check_log "$bad" old 0 2>&1 || true)
	grep -q 'a check failed' <<<"$out" || die "a FAIL line was accepted: $out"
	if [[ -r /dev/kvm && -w /dev/kvm ]]; then
		out=$(ACCEL_CHECK_ONLY=1 "$here/run.sh")
		[[ $out == 'ACCEL=kvm' ]] || die "auto-select ignored a usable kvm: $out"
		out=$(ACCEL=kvm ACCEL_CHECK_ONLY=1 "$here/run.sh")
		[[ $out == 'ACCEL=kvm' ]] || die "explicit kvm was rejected: $out"
	else
		out=$(ACCEL_CHECK_ONLY=1 "$here/run.sh")
		[[ $out == 'ACCEL=tcg' ]] || die "auto-select did not fall back to tcg: $out"
		out=$(ACCEL=kvm ACCEL_CHECK_ONLY=1 "$here/run.sh" 2>&1 || true)
		grep -q 'this run needs /dev/kvm' <<<"$out" ||
			die "explicit kvm was accepted without /dev/kvm: $out"
	fi
	out=$(ACCEL=bogus ACCEL_CHECK_ONLY=1 "$here/run.sh" 2>&1 || true)
	grep -q 'ACCEL is tcg or kvm' <<<"$out" || die "a bad ACCEL was accepted: $out"
	rm -rf -- "$tmp"
	echo 'cpuidle-keep-paused log selftest: passed'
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
if [[ ${ACCEL_CHECK_ONLY:-} == 1 ]]; then
	printf 'ACCEL=%s\n' "$ACCEL"
	exit 0
fi

usage='usage: ci/cpuidle-keep-paused/run.sh TREE WORKDIR'
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
log=${LOG:-$work/serial.log}

kmake() {
	make -C "$tree" O="$work/build" ARCH=x86 -j"${JOBS:-$(nproc)}" "$@"
}

install_probe() {
	local dest=$tree/drivers/cpuidle
	cp -f -- "$here/pause-probe.c" "$dest/pause-probe.c"
	if ! grep -q 'pause-probe.o' "$dest/Makefile"; then
		printf '\nobj-y += pause-probe.o\n' >>"$dest/Makefile"
	fi
}

build() {
	local config=$work/build/.config dropped
	install_probe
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
	grep -qx 'CONFIG_CPU_IDLE=y' "$config" || die 'CONFIG_CPU_IDLE is off'
	grep -qx 'CONFIG_HOTPLUG_CPU=y' "$config" || die 'CONFIG_HOTPLUG_CPU is off'
	grep -qx 'CONFIG_ACPI_PROCESSOR=y' "$config" || die 'CONFIG_ACPI_PROCESSOR is off'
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
	append+=" pause_probe.kernel=${kernel_kind}"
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
