#!/usr/bin/env bash
# Build a kernel from TREE and read FIONREAD on a passive MPTCP Fast Open
# socket under QEMU.
#
#   ci/mptcp-tfo-siocinq/run.sh TREE WORKDIR
#   ci/mptcp-tfo-siocinq/run.sh --selftest
#
# TREE is a Linux tree. KERNEL=new is the tree with 0136. KERNEL=old is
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
# same tree only recompiles what changed. Delete .config to configure
# again. The old kernel must report fionread=2147483647. The new kernel
# must report fionread=500. Both queued 500 SYN bytes, and neither may
# report a KASAN fault or a lockdep warning.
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

	value=$(sed -n "s/.* ${key}=\\([0-9][0-9]*\\).*/\\1/p" <<<"$line")
	if [[ -z $value ]]; then
		printf 'FAIL: missing %s in: %s\n' "$key" "$line" >&2
		return 1
	fi
	printf '%s' "$value"
}

check_log() {
	local log=$1 kind=$2 status=$3
	local result tag fionread readn sent mptcp proto passive flags
	local fastopen bytes info_errno token count
	local result_at dump_at reason=''

	if [[ $status != 0 ]]; then
		printf 'FAIL: qemu exited %s (timeout is 124), see %s\n' "$status" "$log" >&2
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
	grep -q '^mptcp-tfo-siocinq: kasan on$' "$log" || reason='kasan was off'
	grep -q '^mptcp-tfo-siocinq: lockdep on$' "$log" || reason='lockdep was off'
	grep -q '^mptcp-tfo-siocinq: debug_locks=1$' "$log" || reason='lockdep turned off during the run'
	grep -q '^mptcp-tfo-siocinq: tcp_fastopen=3$' "$log" || reason='tcp_fastopen was not 3'
	grep -qx 'mptcp-tfo-siocinq: init 0 checks failed' "$log" || reason='the guest did not pass'
	if [[ -n $reason ]]; then
		printf 'FAIL: %s, see %s\n' "$reason" "$log" >&2
		return 1
	fi
	count=$(grep -c '^mptcp-tfo-siocinq: result ' "$log" || true)
	[[ $count -eq 1 ]] || {
		printf 'FAIL: the guest did not print one result line, see %s\n' "$log" >&2
		return 1
	}
	result=$(grep -m 1 '^mptcp-tfo-siocinq: result ' "$log")
	result_at=$(grep -n '^mptcp-tfo-siocinq: result ' "$log" | head -n 1 | cut -d: -f1)
	dump_at=$(grep -n '^=== dmesg$' "$log" | head -n 1 | cut -d: -f1 || true)
	[[ -n $dump_at && $result_at -lt $dump_at ]] || {
		printf 'FAIL: the result is not ahead of the dmesg dump, see %s\n' "$log" >&2
		return 1
	}
	tag=$(sed -n 's/^mptcp-tfo-siocinq: result kernel=\([a-z]*\).*/\1/p' <<<"$result")
	[[ $tag == "$kind" ]] || {
		printf 'FAIL: result kernel=%s, want %s: %s\n' "$tag" "$kind" "$result" >&2
		return 1
	}
	fionread=$(field fionread "$result") || return
	readn=$(field read "$result") || return
	sent=$(field sent "$result") || return
	mptcp=$(field mptcp "$result") || return
	proto=$(field proto "$result") || return
	passive=$(field passive "$result") || return
	flags=$(field flags "$result") || return
	fastopen=$(field fastopen "$result") || return
	bytes=$(field bytes "$result") || return
	info_errno=$(field info_errno "$result") || return
	token=$(field token "$result") || return
	[[ $readn -eq 500 && $sent -eq 500 && $mptcp -eq 1 && $proto -eq 262 &&
		$passive -eq 1 && $fastopen -eq 3 && $bytes -eq 500 &&
		$info_errno -eq 0 && $token -gt 0 ]] || {
		printf 'FAIL: the accept was not a 500-byte MPTCP Fast Open: %s\n' "$result" >&2
		return 1
	}
	if (( (flags & 1) != 0 || (flags & 2) == 0 )); then
		printf 'FAIL: MPTCP fell back or the remote key is missing: %s\n' "$result" >&2
		return 1
	fi
	if [[ $kind == old ]]; then
		[[ $fionread -eq 2147483647 ]] || {
			printf 'FAIL: unpatched FIONREAD was not INT_MAX: %s\n' "$result" >&2
			return 1
		}
	else
		[[ $fionread -eq 500 ]] || {
			printf 'FAIL: patched FIONREAD was not 500: %s\n' "$result" >&2
			return 1
		}
	fi
	echo "mptcp-tfo-siocinq guest: passed ($result)"
}

selftest() {
	local tmp bad st
	tmp=$(mktemp -d)
	gcc -O2 -Wall -Wextra -Werror -static -o "$tmp/console-drain" \
		"$here/console-drain.c"
	"$tmp/console-drain"
	gcc -O2 -Wall -Wextra -Werror -static -o "$tmp/probe" \
		"$here/probe.c"

	sample() {
		local kind=$1 fionread=$2 dest=$3
		cat >"$dest" <<EOF
=== the guest
mptcp-tfo-siocinq: kasan on
mptcp-tfo-siocinq: lockdep on
mptcp-tfo-siocinq: tcp_fastopen=3
mptcp-tfo-siocinq: result kernel=${kind} fionread=${fionread} read=500 sent=500 mptcp=1 proto=262 passive=1 flags=2 fastopen=3 bytes=500 info_errno=0 token=9
=== dmesg
mptcp-tfo-siocinq: debug_locks=1
mptcp-tfo-siocinq: init 0 checks failed
reboot: Power down
EOF
	}
	sample old 2147483647 "$tmp/old.log"
	sample new 500 "$tmp/new.log"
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
	if check_log "$tmp/old.log" old "$st" >/dev/null 2>&1; then
		die 'a qemu timeout was accepted'
	fi
	bad=$tmp/kasan.log
	cp -- "$tmp/new.log" "$bad"
	printf 'KASAN: slab-out-of-bounds in mptcp_inq_hint\n' >>"$bad"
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
		die 'a kernel panic was accepted'
	fi
	bad=$tmp/overflow.log
	sed 's/fionread=500/fionread=2147483647/' "$tmp/new.log" >"$bad"
	if check_log "$bad" new 0 >/dev/null 2>&1; then
		die 'INT_MAX on the patched kernel was accepted'
	fi
	bad=$tmp/fixed.log
	sed 's/fionread=2147483647/fionread=500/' "$tmp/old.log" >"$bad"
	if check_log "$bad" old 0 >/dev/null 2>&1; then
		die '500 on the unpatched kernel was accepted'
	fi
	bad=$tmp/fallback.log
	sed 's/flags=2/flags=3/' "$tmp/new.log" >"$bad"
	if check_log "$bad" new 0 >/dev/null 2>&1; then
		die 'an MPTCP fallback was accepted'
	fi
	bad=$tmp/guestfail.log
	cp -- "$tmp/old.log" "$bad"
	printf 'FAIL payload was not queued\n' >>"$bad"
	if check_log "$bad" old 0 >/dev/null 2>&1; then
		die 'a FAIL line was accepted'
	fi
	rm -rf -- "$tmp"
	echo 'mptcp-tfo-siocinq harness selftest: passed'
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

usage='usage: ci/mptcp-tfo-siocinq/run.sh TREE WORKDIR'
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
	grep -qx 'CONFIG_MPTCP=y' "$config" || die 'CONFIG_MPTCP is off'
	grep -qx 'CONFIG_INET=y' "$config" || die 'CONFIG_INET is off'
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
	gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/probe" \
		"$here/probe.c"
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
	append+=" mptcp.kernel=${kernel_kind}"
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
pack
status=0
boot || status=$?
tr -d '\r' <"$work/serial.raw" >"$log"
rm -f -- "$work/serial.raw"
sed -n '/^=== the guest/,$p' "$log"
[[ $status -eq 0 ]] || die "qemu exited $status, see $log"
check_log "$log" "$kernel_kind" 0
