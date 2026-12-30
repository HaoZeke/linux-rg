#!/usr/bin/env bash
# Build a kernel from TREE and count FUSE_IOCTL requests under QEMU.
#
#   ci/fuse-ioctl-enotsys/run.sh TREE WORKDIR
#   ci/fuse-ioctl-enotsys/run.sh --selftest
#
# TREE is a Linux tree. KERNEL=new is the tree with 0146. KERNEL=old is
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
# again. The daemon returns -ENOSYS for every FUSE_IOCTL. The old kernel
# forwards both ioctls. The new kernel forwards the first and the second
# fails with ENOTTY without a request. Neither kernel may report KASAN,
# lockdep, or a kernel panic.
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
cmd_a=62721
cmd_b=62722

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
	local result reason='' count summary
	local tag first_cmd first_ret first_errno second_cmd second_ret second_errno
	local line1 line2 ioctl_at result_at dump_at last_at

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
	if grep -q '^FAIL' "$log"; then
		printf 'FAIL: a check failed, see %s\n' "$log" >&2
		return 1
	fi
	grep -q '^fuse-ioctl-enotsys: kasan on$' "$log" || reason='kasan was off'
	grep -q '^fuse-ioctl-enotsys: lockdep on$' "$log" || reason='lockdep was off'
	grep -q '^fuse-ioctl-enotsys: debug_locks=1$' "$log" || reason='debug_locks is not 1'
	grep -qx 'fuse-ioctl-enotsys: init 0 checks failed' "$log" || reason='the guest did not pass'
	grep -q '^fuse-ioctl-enotsys: hung_task_timeout_secs=600$' "$log" ||
		reason='hung task timeout was not 600'
	if [[ -n $reason ]]; then
		printf 'FAIL: %s, see %s\n' "$reason" "$log" >&2
		return 1
	fi
	count=$(grep -c '^fuse-ioctl-enotsys: IOCTL ' "$log" || true)
	summary=$(sed -n 's/^fuse-ioctl-enotsys: ioctls=\([0-9][0-9]*\)$/\1/p' "$log" | head -n 1)
	[[ -n $summary && $summary == "$count" ]] || {
		printf 'FAIL: the ioctl summary does not match the requests, ioctls=%s summary=%s\n' \
			"$count" "${summary:-missing}" >&2
		return 1
	}
	result=$(grep -m 1 '^fuse-ioctl-enotsys: result ' "$log" || true)
	[[ -n $result ]] || {
		printf 'FAIL: the guest did not print a result line, see %s\n' "$log" >&2
		return 1
	}
	[[ $(grep -c '^fuse-ioctl-enotsys: result ' "$log") -eq 1 ]] || {
		printf 'FAIL: the guest did not print one result line, see %s\n' "$log" >&2
		return 1
	}
	ioctl_at=$(grep -n '^fuse-ioctl-enotsys: IOCTL ' "$log" | head -n 1 | cut -d: -f1)
	last_at=$(grep -n '^fuse-ioctl-enotsys: IOCTL ' "$log" | tail -n 1 | cut -d: -f1)
	result_at=$(grep -n '^fuse-ioctl-enotsys: result ' "$log" | head -n 1 | cut -d: -f1)
	dump_at=$(grep -n '^=== dmesg$' "$log" | head -n 1 | cut -d: -f1 || true)
	[[ -n $ioctl_at && -n $last_at && -n $dump_at &&
		$ioctl_at -lt $result_at && $last_at -lt $result_at && $result_at -lt $dump_at ]] || {
		printf 'FAIL: the result is not ahead of the dmesg dump, see %s\n' "$log" >&2
		return 1
	}
	tag=$(sed -n 's/^fuse-ioctl-enotsys: result kernel=\([a-z]*\).*/\1/p' <<<"$result")
	[[ $tag == "$kind" ]] || {
		printf 'FAIL: result kernel=%s, want %s: %s\n' "$tag" "$kind" "$result" >&2
		return 1
	}
	first_cmd=$(field first_cmd "$result") || return
	first_ret=$(field first_ret "$result") || return
	first_errno=$(field first_errno "$result") || return
	second_cmd=$(field second_cmd "$result") || return
	second_ret=$(field second_ret "$result") || return
	second_errno=$(field second_errno "$result") || return
	line1=$(grep '^fuse-ioctl-enotsys: IOCTL ' "$log" | sed -n '1p')
	line2=$(grep '^fuse-ioctl-enotsys: IOCTL ' "$log" | sed -n '2p')
	[[ $first_cmd -eq $cmd_a && $second_cmd -eq $cmd_b && $line1 == "fuse-ioctl-enotsys: IOCTL n=1 cmd=${cmd_a}" ]] || {
		printf 'FAIL: the two ioctls were not distinct: %s\n' "$result" >&2
		return 1
	}
	case $kind in
	old)
		[[ $count -eq 2 && $line2 == "fuse-ioctl-enotsys: IOCTL n=2 cmd=${cmd_b}" &&
			$first_ret -eq -1 && $first_errno -eq 25 &&
			$second_ret -eq -1 && $second_errno -eq 25 ]] || {
			printf 'FAIL: want two FUSE_IOCTL requests, ioctls=%s second_errno=%s\n' \
				"$count" "$second_errno" >&2
			return 1
		}
		;;
	new)
		[[ $count -eq 1 && -z $line2 &&
			$first_ret -eq -1 && $first_errno -eq 25 &&
			$second_ret -eq -1 && $second_errno -eq 25 ]] || {
			printf 'FAIL: want one FUSE_IOCTL and ENOTTY, ioctls=%s second_errno=%s\n' \
				"$count" "$second_errno" >&2
			return 1
		}
		;;
	*)
		die "KERNEL is new or old"
		;;
	esac
	printf 'ok: KERNEL=%s ioctls=%s second_errno=%s\n' "$kind" "$count" "$second_errno"
}

guest_log() {
	local kind=$1 second=$2 dest=$3 count
	if [[ -n $second ]]; then
		count=2
	else
		count=1
	fi
	cat >"$dest" <<EOF
=== the guest
7.4.0
fuse-ioctl-enotsys: kasan on
fuse-ioctl-enotsys: lockdep on
fuse-ioctl-enotsys: hung_task_timeout_secs=600
fuse-ioctl-enotsys: IOCTL n=1 cmd=${cmd_a}
EOF
	if [[ -n $second ]]; then
		printf '%s\n' "$second" >>"$dest"
	fi
	cat >>"$dest" <<EOF
fuse-ioctl-enotsys: result kernel=${kind} first_cmd=${cmd_a} first_ret=-1 first_errno=25 second_cmd=${cmd_b} second_ret=-1 second_errno=25
fuse-ioctl-enotsys: ioctls=${count}
=== dmesg
fuse-ioctl-enotsys: debug_locks=1
fuse-ioctl-enotsys: init 0 checks failed
EOF
}

selftest() {
	local tmp out
	tmp=$(mktemp -d)
	guest_log old "fuse-ioctl-enotsys: IOCTL n=2 cmd=${cmd_b}" "$tmp/old.log"
	guest_log new '' "$tmp/new.log"
	out=$(check_log "$tmp/old.log" old 0)
	grep -q 'ok: KERNEL=old ioctls=2 second_errno=25' <<<"$out" ||
		die "an unpatched log was rejected: $out"
	out=$(check_log "$tmp/new.log" new 0)
	grep -q 'ok: KERNEL=new ioctls=1 second_errno=25' <<<"$out" ||
		die "a patched log was rejected: $out"
	out=$(check_log "$tmp/old.log" new 0 2>&1 || true)
	grep -q 'result kernel=old, want new' <<<"$out" ||
		die "an unpatched log was accepted as patched: $out"
	out=$(check_log "$tmp/new.log" old 0 2>&1 || true)
	grep -q 'result kernel=new, want old' <<<"$out" ||
		die "a patched log was accepted as unpatched: $out"
	sed 's/kernel=old/kernel=new/' "$tmp/old.log" >"$tmp/tagged-new.log"
	out=$(check_log "$tmp/tagged-new.log" new 0 2>&1 || true)
	grep -q 'want one FUSE_IOCTL and ENOTTY' <<<"$out" ||
		die "two requests were accepted as the cache: $out"
	sed 's/kernel=new/kernel=old/' "$tmp/new.log" >"$tmp/tagged-old.log"
	out=$(check_log "$tmp/tagged-old.log" old 0 2>&1 || true)
	grep -q 'want two FUSE_IOCTL requests' <<<"$out" ||
		die "one request was accepted as the unpatched kernel: $out"
	out=$(check_log "$tmp/new.log" new 124 2>&1 || true)
	grep -q 'QEMU timed out' <<<"$out" || die "timeout was not reported: $out"
	out=$(check_log "$tmp/new.log" new 2 2>&1 || true)
	grep -q 'qemu exited 2' <<<"$out" || die "a qemu failure was not reported: $out"
	cp "$tmp/new.log" "$tmp/kasan.log"
	printf 'KASAN: slab-out-of-bounds in fuse_do_ioctl\n' >>"$tmp/kasan.log"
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
	sed 's/debug_locks=1/debug_locks=0/' "$tmp/new.log" >"$tmp/locks.log"
	out=$(check_log "$tmp/locks.log" new 0 2>&1 || true)
	grep -q 'debug_locks is not 1' <<<"$out" || die "debug_locks=0 was accepted: $out"
	sed 's/second_errno=25/second_errno=38/' "$tmp/new.log" >"$tmp/enosys.log"
	out=$(check_log "$tmp/enosys.log" new 0 2>&1 || true)
	grep -q 'want one FUSE_IOCTL and ENOTTY' <<<"$out" ||
		die "ENOSYS on the second ioctl was accepted: $out"
	printf 'FAIL  setup\n' >>"$tmp/new.log"
	out=$(check_log "$tmp/new.log" new 0 2>&1 || true)
	grep -q 'a check failed' <<<"$out" || die "a FAIL line was accepted: $out"
	rm -rf -- "$tmp"
	echo 'fuse-ioctl-enotsys harness log selftest: passed'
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

usage='usage: ci/fuse-ioctl-enotsys/run.sh TREE WORKDIR'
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
	grep -qx 'CONFIG_FUSE_FS=y' "$config" || die 'CONFIG_FUSE_FS is off'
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
	mkdir -p -- "$stage"/{bin,dev,proc,sys,tmp,mnt}
	for name in $(busybox --list); do
		ln -s busybox "$stage/bin/$name"
	done
	install "$(command -v busybox)" "$stage/bin/busybox"
	gcc -O2 -Wall -Wextra -Werror -static -iquote "$tree/include/uapi" \
		-o "$stage/bin/fuse-ioctl" "$here/fuse-ioctl.c"
	install "$here/init" "$stage/init"
	chmod 755 "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
	local append image accel cpu
	append="earlyprintk=serial,ttyS0,115200 console=ttyS0,115200"
	append+=" panic=1 oops=panic loglevel=7 tsc=reliable mitigations=off"
	append+=" sysctl.kernel.hung_task_timeout_secs=600"
	append+=" fuse_ioctl.kernel=${kernel_kind}"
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
