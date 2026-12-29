#!/usr/bin/env bash
# Build a kernel from TREE and read SCM_CREDENTIALS_THREAD under QEMU.
#
#   ci/so-passcred-thread/run.sh TREE WORKDIR
#   ci/so-passcred-thread/run.sh --selftest
#
# TREE is a Linux tree. KERNEL=new is the tree with 0138. KERNEL=old is
# the same tree without it. The configuration is defconfig,
# kvm_guest.config and guest.config. WORKDIR keeps the build and
# serial.log. From the environment:
#
#   ACCEL   kvm when /dev/kvm exists, otherwise tcg. tcg uses thread=multi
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
# again. The old kernel must reject SO_PASSCRED_THREAD with ENOPROTOOPT.
# The new kernel must accept it and deliver SCM_CREDENTIALS_THREAD whose
# ucred.pid is the sending thread's tid, not the group leader, with no
# KASAN or lockdep report.
set -euo pipefail

export KBUILD_BUILD_USER=linux-rg
export KBUILD_BUILD_HOST=archlinux
export SOURCE_DATE_EPOCH=1766880000
export KBUILD_BUILD_TIMESTAMP
KBUILD_BUILD_TIMESTAMP=$(date -Ru -d "@${SOURCE_DATE_EPOCH}")
export KBUILD_BUILD_TIMESTAMP

here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
kernel_kind=${KERNEL:-new}
fault='KASAN:|UBSAN:|Oops:|BUG:|INFO: (task|rcu|possible|trying to register non-static key|lockdep is turned off)|\] WARNING:|possible circular locking|suspicious RCU'

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

field() {
	local key=$1 line=$2 value

	value=$(sed -n "s/.* ${key}=\\(-*[0-9][0-9]*\\).*/\\1/p" <<<"$line")
	if [[ -z $value ]]; then
		printf 'FAIL: missing %s in: %s\n' "$key" "$line" >&2
		return 1
	fi
	printf '%s' "$value"
}

check_log() {
	local log=$1 kind=$2 status=$3
	local result tag opt setsockopt errno getsockopt tid pid
	local leader_type leader_ucred thread_type thread_ucred trunc
	local result_at dump_at reason='' count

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
	grep -q '^so-passcred-thread: kasan on$' "$log" || reason='kasan was off'
	grep -q '^so-passcred-thread: lockdep on$' "$log" || reason='lockdep was off'
	grep -q '^so-passcred-thread: debug_locks=1$' "$log" || reason='lockdep turned off during the run'
	grep -qx 'so-passcred-thread: init 0 checks failed' "$log" || reason='the guest did not pass'
	if [[ -n $reason ]]; then
		printf 'FAIL: %s, see %s\n' "$reason" "$log" >&2
		return 1
	fi
	count=$(grep -c '^so-passcred-thread: result ' "$log" || true)
	[[ $count -eq 1 ]] || {
		printf 'FAIL: the guest did not print one result line, see %s\n' "$log" >&2
		return 1
	}
	result=$(grep -m 1 '^so-passcred-thread: result ' "$log")
	result_at=$(grep -n '^so-passcred-thread: result ' "$log" | head -n 1 | cut -d: -f1)
	dump_at=$(grep -n '^=== dmesg$' "$log" | head -n 1 | cut -d: -f1 || true)
	[[ -n $dump_at && $result_at -lt $dump_at ]] || {
		printf 'FAIL: the result is not ahead of the dmesg dump, see %s\n' "$log" >&2
		return 1
	}
	tag=$(sed -n 's/^so-passcred-thread: result kernel=\([a-z]*\).*/\1/p' <<<"$result")
	[[ $tag == "$kind" ]] || {
		printf 'FAIL: result kernel=%s, want %s: %s\n' "$tag" "$kind" "$result" >&2
		return 1
	}
	opt=$(field opt "$result") || return
	setsockopt=$(field setsockopt "$result") || return
	errno=$(field errno "$result") || return
	getsockopt=$(field getsockopt "$result") || return
	tid=$(field tid "$result") || return
	pid=$(field pid "$result") || return
	leader_type=$(field leader_type "$result") || return
	leader_ucred=$(field leader_ucred "$result") || return
	thread_type=$(field thread_type "$result") || return
	thread_ucred=$(field thread_ucred "$result") || return
	trunc=$(field trunc "$result") || return
	[[ $opt -eq 88 && $trunc -eq 0 && $tid -gt 0 && $pid -gt 0 && $tid -ne $pid ]] || {
		printf 'FAIL: the sender was not a non-leader thread: %s\n' "$result" >&2
		return 1
	}
	if [[ $kind == old ]]; then
		[[ $setsockopt -eq -1 && $errno -eq 92 && $getsockopt -eq -1 &&
			$leader_type -eq 0 && $leader_ucred -eq 0 &&
			$thread_type -eq 0 && $thread_ucred -eq 0 ]] || {
			printf 'FAIL: unpatched setsockopt did not return ENOPROTOOPT: %s\n' "$result" >&2
			return 1
		}
	else
		[[ $setsockopt -eq 0 && $errno -eq 0 && $getsockopt -eq 1 &&
			$leader_type -eq 2 && $leader_ucred -eq $pid &&
			$thread_type -eq 6 && $thread_ucred -eq $tid ]] || {
			printf 'FAIL: patched recvmsg did not deliver the sender tid: %s\n' "$result" >&2
			return 1
		}
	fi
	echo "so-passcred-thread guest: passed ($result)"
}

selftest() {
	local tmp bad st

	tmp=$(mktemp -d)
	gcc -O2 -Wall -Wextra -Werror -static -o "$tmp/console-drain" \
		"$here/console-drain.c"
	"$tmp/console-drain"
	gcc -O2 -Wall -Wextra -Werror -static -pthread -o "$tmp/passcred" \
		"$here/passcred.c"

	sample() {
		local kind=$1 rest=$2 dest=$3
		cat >"$dest" <<EOF
=== the guest
Linux 7.4.0
so-passcred-thread: kasan on
so-passcred-thread: lockdep on
so-passcred-thread: result kernel=${kind} ${rest}
=== dmesg
so-passcred-thread: debug_locks=1
so-passcred-thread: init 0 checks failed
reboot: Power down
EOF
	}
	sample old 'opt=88 setsockopt=-1 errno=92 getsockopt=-1 tid=48 pid=47 leader_type=0 leader_ucred=0 thread_type=0 thread_ucred=0 trunc=0' \
		"$tmp/old.log"
	sample new 'opt=88 setsockopt=0 errno=0 getsockopt=1 tid=48 pid=47 leader_type=2 leader_ucred=47 thread_type=6 thread_ucred=48 trunc=0' \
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
	if check_log "$tmp/old.log" old "$st" >/dev/null 2>&1; then
		die 'a qemu timeout was accepted'
	fi
	bad=$tmp/kasan.log
	cp -- "$tmp/new.log" "$bad"
	printf 'KASAN: slab-out-of-bounds in scm_creds_recv\n' >>"$bad"
	if check_log "$bad" new 0 >/dev/null 2>&1; then
		die 'a KASAN report was accepted'
	fi
	bad=$tmp/lockdep.log
	cp -- "$tmp/new.log" "$bad"
	printf 'possible circular locking dependency detected\n' >>"$bad"
	if check_log "$bad" new 0 >/dev/null 2>&1; then
		die 'a lockdep report was accepted'
	fi
	bad=$tmp/leader.log
	sed 's/thread_ucred=48/thread_ucred=47/' "$tmp/new.log" >"$bad"
	if check_log "$bad" new 0 >/dev/null 2>&1; then
		die 'a leader pid in SCM_CREDENTIALS_THREAD was accepted'
	fi
	bad=$tmp/accepted.log
	sed 's/setsockopt=-1/setsockopt=0/; s/errno=92/errno=0/' "$tmp/old.log" >"$bad"
	if check_log "$bad" old 0 >/dev/null 2>&1; then
		die 'a successful setsockopt on the unpatched kernel was accepted'
	fi
	bad=$tmp/proto.log
	sed 's/errno=92/errno=95/' "$tmp/old.log" >"$bad"
	if check_log "$bad" old 0 >/dev/null 2>&1; then
		die 'an errno other than ENOPROTOOPT was accepted'
	fi
	bad=$tmp/same.log
	sed 's/tid=48/tid=47/' "$tmp/old.log" >"$bad"
	if check_log "$bad" old 0 >/dev/null 2>&1; then
		die 'a group-leader sender was accepted'
	fi
	bad=$tmp/guestfail.log
	cp -- "$tmp/old.log" "$bad"
	printf 'FAIL setsockopt\n' >>"$bad"
	if check_log "$bad" old 0 >/dev/null 2>&1; then
		die 'a FAIL line was accepted'
	fi
	rm -rf -- "$tmp"
	echo 'so-passcred-thread harness selftest: passed'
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
	if [[ -e /dev/kvm ]]; then
		ACCEL=kvm
	else
		ACCEL=tcg
	fi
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

usage='usage: ci/so-passcred-thread/run.sh TREE WORKDIR'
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
	grep -qx 'CONFIG_UNIX=y' "$config" || die 'CONFIG_UNIX is off'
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
	gcc -O2 -Wall -Wextra -Werror -static -pthread -o "$stage/bin/passcred" \
		"$here/passcred.c"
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
	append+=" passcred.kernel=${kernel_kind}"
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
