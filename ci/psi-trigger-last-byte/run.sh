#!/usr/bin/env bash
# Build a kernel from TREE and write a PSI trigger under QEMU.
#
#   ci/psi-trigger-last-byte/run.sh TREE WORKDIR
#   ci/psi-trigger-last-byte/run.sh --selftest
#
# TREE is a Linux tree. KERNEL=new is the tree with 0140. KERNEL=old is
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
# again. The bare trigger is the 21 bytes "some 5000000 10000000" with
# no newline. The old kernel returns -1 and errno EINVAL (22). The new
# kernel returns 21. A second open writes those bytes plus a newline
# and returns 22 on both. Neither kernel may report KASAN, lockdep, or
# a kernel panic.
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
		printf 'FAIL: missing %s in: %s\n' "$key" "$line" >&2
		return 1
	fi
	printf '%s' "$value"
}

check_log() {
	local log=$1 kind=$2 status=$3
	local result tag reason=''
	local bare_len bare bare_errno nl_len nl nl_errno
	local result_at dump_at count

	if [[ $status -eq 124 ]]; then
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
	if grep -q '^FAIL' "$log"; then
		printf 'FAIL: a check failed, see %s\n' "$log" >&2
		return 1
	fi
	if ! grep -q '^psi-trigger: kasan on$' "$log"; then
		reason='kasan was off'
	elif ! grep -q '^psi-trigger: lockdep on$' "$log"; then
		reason='lockdep was off'
	elif ! grep -q '^psi-trigger: debug_locks=1$' "$log"; then
		reason='debug_locks is not 1'
	elif ! grep -q '^psi-trigger: hung_task_timeout_secs=600$' "$log"; then
		reason='hung_task_timeout_secs is not 600'
	elif ! grep -qx 'psi-trigger: init 0 checks failed' "$log"; then
		reason='the guest did not pass'
	fi
	if [[ -n $reason ]]; then
		printf 'FAIL: %s, see %s\n' "$reason" "$log" >&2
		return 1
	fi
	count=$(grep -c '^psi-trigger: result ' "$log" || true)
	[[ $count -eq 1 ]] || {
		printf 'FAIL: the guest did not print one result line, see %s\n' "$log" >&2
		return 1
	}
	result=$(grep -m 1 '^psi-trigger: result ' "$log")
	result_at=$(grep -n '^psi-trigger: result ' "$log" | head -n 1 | cut -d: -f1)
	dump_at=$(grep -n '^=== dmesg$' "$log" | head -n 1 | cut -d: -f1 || true)
	[[ -n $dump_at && $result_at -lt $dump_at ]] || {
		printf 'FAIL: the result is not ahead of the dmesg dump, see %s\n' "$log" >&2
		return 1
	}
	tag=$(sed -n 's/^psi-trigger: result kernel=\([a-z]*\).*/\1/p' <<<"$result")
	[[ $tag == "$kind" ]] || {
		printf 'FAIL: result kernel=%s, want %s: %s\n' "$tag" "$kind" "$result" >&2
		return 1
	}
	bare_len=$(field bare_len "$result") || return
	bare=$(field bare "$result") || return
	bare_errno=$(field bare_errno "$result") || return
	nl_len=$(field nl_len "$result") || return
	nl=$(field nl "$result") || return
	nl_errno=$(field nl_errno "$result") || return
	[[ $bare_len -eq 21 && $nl_len -eq 22 && $nl -eq 22 && $nl_errno -eq 0 ]] || {
		printf 'FAIL: the newline trigger was not accepted: %s\n' "$result" >&2
		return 1
	}
	if [[ $kind == old ]]; then
		[[ $bare -eq -1 && $bare_errno -eq 22 ]] || {
			printf 'FAIL: unpatched write did not return EINVAL: %s\n' "$result" >&2
			return 1
		}
	else
		[[ $bare -eq 21 && $bare_errno -eq 0 ]] || {
			printf 'FAIL: patched write did not return 21: %s\n' "$result" >&2
			return 1
		}
	fi
	echo "psi-trigger guest: passed ($result)"
}

selftest() {
	local tmp bad st

	tmp=$(mktemp -d)
	gcc -O2 -Wall -Wextra -Werror -static -o "$tmp/console-drain" \
		"$here/console-drain.c"
	"$tmp/console-drain"
	gcc -O2 -Wall -Wextra -Werror -static -o "$tmp/psi-trigger" \
		"$here/psi-trigger.c"

	sample() {
		local kind=$1 bare=$2 berr=$3 nl=$4 nerr=$5 dest=$6
		cat >"$dest" <<EOF
=== the guest
Linux 7.4.0
psi-trigger: hung_task_timeout_secs=600
psi-trigger: kasan on
psi-trigger: lockdep on
psi-trigger: pressure readable
psi-trigger: result kernel=${kind} bare_len=21 bare=${bare} bare_errno=${berr} nl_len=22 nl=${nl} nl_errno=${nerr}
=== dmesg
psi-trigger: debug_locks=1
psi-trigger: init 0 checks failed
reboot: Power down
EOF
	}
	sample old -1 22 22 0 "$tmp/old.log"
	sample new 21 0 22 0 "$tmp/new.log"
	check_log "$tmp/old.log" old 0 >/dev/null
	check_log "$tmp/new.log" new 0 >/dev/null
	if check_log "$tmp/old.log" new 0 >/dev/null 2>&1; then
		die 'an unpatched log was accepted as patched'
	fi
	if check_log "$tmp/new.log" old 0 >/dev/null 2>&1; then
		die 'a patched log was accepted as unpatched'
	fi
	bad=$tmp/tag.log
	sed 's/kernel=old/kernel=new/' "$tmp/old.log" >"$bad"
	if check_log "$bad" new 0 >/dev/null 2>&1; then
		die 'an unpatched result with a patched tag was accepted'
	fi
	bad=$tmp/tag2.log
	sed 's/kernel=new/kernel=old/' "$tmp/new.log" >"$bad"
	if check_log "$bad" old 0 >/dev/null 2>&1; then
		die 'a patched result with an unpatched tag was accepted'
	fi
	st=0
	timeout --kill-after=1 1 sleep 30 || st=$?
	[[ $st == 124 ]] || die "timeout returned $st, want 124"
	if check_log "$tmp/old.log" old "$st" >/dev/null 2>&1; then
		die 'a qemu timeout was accepted'
	fi
	if check_log "$tmp/old.log" old 2 >/dev/null 2>&1; then
		die 'a qemu exit was accepted'
	fi
	bad=$tmp/kasan.log
	cp -- "$tmp/new.log" "$bad"
	printf 'KASAN: slab-out-of-bounds in psi_write\n' >>"$bad"
	if check_log "$bad" new 0 >/dev/null 2>&1; then
		die 'a KASAN report was accepted'
	fi
	bad=$tmp/lockdep.log
	cp -- "$tmp/new.log" "$bad"
	printf 'possible circular locking dependency detected\n' >>"$bad"
	if check_log "$bad" new 0 >/dev/null 2>&1; then
		die 'a lockdep report was accepted'
	fi
	bad=$tmp/panic.log
	cp -- "$tmp/new.log" "$bad"
	printf 'Kernel panic - not syncing: Fatal exception\n' >>"$bad"
	if check_log "$bad" new 0 >/dev/null 2>&1; then
		die 'a Kernel panic was accepted'
	fi
	bad=$tmp/short.log
	sed 's/bare=21/bare=20/' "$tmp/new.log" >"$bad"
	if check_log "$bad" new 0 >/dev/null 2>&1; then
		die 'a short write was accepted as the fix'
	fi
	bad=$tmp/guestfail.log
	cp -- "$tmp/old.log" "$bad"
	printf 'FAIL hung task\n' >>"$bad"
	if check_log "$bad" old 0 >/dev/null 2>&1; then
		die 'a FAIL line was accepted'
	fi
	rm -rf -- "$tmp"
	echo 'psi-trigger harness selftest: passed'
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

usage='usage: ci/psi-trigger-last-byte/run.sh TREE WORKDIR'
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
	grep -qx 'CONFIG_PSI=y' "$config" || die 'CONFIG_PSI is off'
	grep -qx 'CONFIG_KASAN=y' "$config" || die 'CONFIG_KASAN is off'
	grep -qx 'CONFIG_KASAN_GENERIC=y' "$config" || die 'generic KASAN is off'
	grep -qx 'CONFIG_KASAN_STACK=y' "$config" || die 'KASAN stack instrumentation is off'
	grep -qx 'CONFIG_PROVE_LOCKING=y' "$config" || die 'lockdep is off'
	grep -qx 'CONFIG_DETECT_HUNG_TASK=y' "$config" || die 'hung task detection is off'
	if grep -qx 'CONFIG_PSI_DEFAULT_DISABLED=y' "$config"; then
		die 'PSI is disabled unless psi=1'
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
	gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/psi-trigger" \
		"$here/psi-trigger.c"
	gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/console-drain" \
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
	append+=" psi.kernel=${kernel_kind}"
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
