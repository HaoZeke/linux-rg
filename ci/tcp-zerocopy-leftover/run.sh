#!/usr/bin/env bash
# Build a kernel from TREE and run two TCP_ZEROCOPY_RECEIVE calls on lo.
#
#   ci/tcp-zerocopy-leftover/run.sh TREE WORKDIR
#   ci/tcp-zerocopy-leftover/run.sh --selftest
#
# TREE is a Linux tree. KERNEL=new is the tree with 0143. KERNEL=old is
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
# same tree only recompiles what changed. The sender transmits 8192
# bytes, 0x11 then 0x22. The old kernel copies 0x22 into the 64-byte
# copy buffer and the second call maps nothing. The new kernel leaves
# that buffer at 0 and the second call maps 4096 bytes of 0x22. Neither
# kernel may report KASAN, lockdep, or a kernel panic.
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
	local result tag reason='' count
	local sent inq mss rc1 len1 b1 n11 c1 clen1 h1
	local rc2 len2 b2 n22 c2 clen2 h2
	local result_at dump_at

	if [[ $status == 124 ]]; then
		printf 'FAIL: QEMU timed out, see %s\n' "$log" >&2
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
	grep -q '^tcp-zerocopy-leftover: kasan on$' "$log" || reason='kasan was off'
	grep -q '^tcp-zerocopy-leftover: lockdep on$' "$log" || reason='lockdep was off'
	grep -q '^tcp-zerocopy-leftover: hung_task_timeout_secs=600$' "$log" ||
		reason='hung_task_timeout_secs was not 600'
	grep -q '^tcp-zerocopy-leftover: debug_locks=1$' "$log" ||
		reason='lockdep turned off during the run'
	grep -qx 'tcp-zerocopy-leftover: init 0 checks failed' "$log" ||
		reason='the guest did not pass'
	if [[ -n $reason ]]; then
		printf 'FAIL: %s, see %s\n' "$reason" "$log" >&2
		return 1
	fi
	count=$(grep -c '^tcp-zerocopy-leftover: result ' "$log" || true)
	[[ $count -eq 1 ]] || {
		printf 'FAIL: the guest did not print one result line, see %s\n' "$log" >&2
		return 1
	}
	result=$(grep -m 1 '^tcp-zerocopy-leftover: result ' "$log")
	result_at=$(grep -n '^tcp-zerocopy-leftover: result ' "$log" | head -n 1 | cut -d: -f1)
	dump_at=$(grep -n '^=== dmesg$' "$log" | head -n 1 | cut -d: -f1 || true)
	[[ -n $dump_at && $result_at -lt $dump_at ]] || {
		printf 'FAIL: the result is not ahead of the dmesg dump, see %s\n' "$log" >&2
		return 1
	}
	tag=$(sed -n 's/^tcp-zerocopy-leftover: result kernel=\([a-z]*\).*/\1/p' <<<"$result")
	[[ $tag == "$kind" ]] || {
		printf 'FAIL: result kernel=%s, want %s: %s\n' "$tag" "$kind" "$result" >&2
		return 1
	}
	sent=$(field sent "$result") || return
	inq=$(field inq "$result") || return
	mss=$(field mss "$result") || return
	rc1=$(field rc1 "$result") || return
	len1=$(field len1 "$result") || return
	b1=$(field b1 "$result") || return
	n11=$(field n11 "$result") || return
	c1=$(field c1 "$result") || return
	clen1=$(field clen1 "$result") || return
	h1=$(field h1 "$result") || return
	rc2=$(field rc2 "$result") || return
	len2=$(field len2 "$result") || return
	b2=$(field b2 "$result") || return
	n22=$(field n22 "$result") || return
	c2=$(field c2 "$result") || return
	clen2=$(field clen2 "$result") || return
	h2=$(field h2 "$result") || return
	[[ $sent -eq 8192 && $inq -eq 8192 && $mss -ge 8192 &&
		$rc1 -eq 0 && $len1 -eq 4096 && $b1 -eq 17 && $n11 -eq 4096 &&
		$rc2 -eq 0 && $h1 -ge 0 && $h2 -ge 0 && $b2 -ge 0 && $c2 -ge 0 ]] || {
		printf 'FAIL: the transfer was not one 8192-byte skb: %s\n' "$result" >&2
		return 1
	}
	if [[ $kind == old ]]; then
		[[ $c1 -eq 34 && $clen1 -eq 64 && $len2 -eq 0 && $n22 -eq 0 &&
			$clen2 -eq 0 ]] || {
			printf 'FAIL: unpatched call copied nothing or still mapped the second page: %s\n' "$result" >&2
			return 1
		}
	else
		[[ $c1 -eq 0 && $clen1 -eq 0 && $len2 -eq 4096 && $b2 -eq 34 &&
			$n22 -eq 4096 && $c2 -eq 0 && $clen2 -eq 0 ]] || {
			printf 'FAIL: patched call did not map the second page with the copy buffer left at 0: %s\n' "$result" >&2
			return 1
		}
	fi
	echo "tcp-zerocopy-leftover guest: passed ($result)"
}

selftest() {
	local tmp bad st

	tmp=$(mktemp -d)
	gcc -O2 -Wall -Wextra -Werror -static -o "$tmp/console-drain" \
		"$here/console-drain.c"
	"$tmp/console-drain"
	gcc -O2 -Wall -Wextra -Werror -static -o "$tmp/zc" "$here/zc.c"

	sample() {
		local kind=$1 rest=$2 dest=$3
		cat >"$dest" <<EOF
=== the guest
Linux 7.4.0
tcp-zerocopy-leftover: kasan on
tcp-zerocopy-leftover: lockdep on
tcp-zerocopy-leftover: hung_task_timeout_secs=600
tcp-zerocopy-leftover: result kernel=${kind} ${rest}
=== dmesg
tcp-zerocopy-leftover: debug_locks=1
tcp-zerocopy-leftover: init 0 checks failed
reboot: Power down
EOF
	}
	sample old 'sent=8192 inq=8192 mss=65483 rc1=0 len1=4096 b1=17 n11=4096 c1=34 clen1=64 h1=0 rc2=0 len2=0 b2=0 n22=0 c2=0 clen2=0 h2=4032' \
		"$tmp/old.log"
	sample new 'sent=8192 inq=8192 mss=65483 rc1=0 len1=4096 b1=17 n11=4096 c1=0 clen1=0 h1=0 rc2=0 len2=4096 b2=34 n22=4096 c2=0 clen2=0 h2=0' \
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
	printf 'KASAN: slab-out-of-bounds in tcp_zerocopy_receive\n' >>"$bad"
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
	bad=$tmp/bug.log
	cp -- "$tmp/old.log" "$bad"
	printf 'BUG: unable to handle page fault\n' >>"$bad"
	if check_log "$bad" old 0 >/dev/null 2>&1; then
		die 'a BUG report was accepted'
	fi
	bad=$tmp/oops.log
	cp -- "$tmp/old.log" "$bad"
	printf 'Oops: 0000 [#1] SMP\n' >>"$bad"
	if check_log "$bad" old 0 >/dev/null 2>&1; then
		die 'an Oops was accepted'
	fi
	bad=$tmp/clean.log
	sed 's/c1=34/c1=0/; s/clen1=64/clen1=0/; s/len2=0/len2=4096/' \
		"$tmp/old.log" >"$bad"
	if check_log "$bad" old 0 >/dev/null 2>&1; then
		die 'a clean copy buffer on the unpatched kernel was accepted'
	fi
	bad=$tmp/short.log
	sed 's/len2=4096/len2=0/; s/n22=4096/n22=0/; s/b2=34/b2=0/' \
		"$tmp/new.log" >"$bad"
	if check_log "$bad" new 0 >/dev/null 2>&1; then
		die 'a second call that mapped nothing was accepted as patched'
	fi
	bad=$tmp/guestfail.log
	cp -- "$tmp/old.log" "$bad"
	printf 'FAIL zerocopy\n' >>"$bad"
	if check_log "$bad" old 0 >/dev/null 2>&1; then
		die 'a FAIL line was accepted'
	fi
	rm -rf -- "$tmp"
	echo 'tcp-zerocopy-leftover harness log selftest: passed'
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

usage='usage: ci/tcp-zerocopy-leftover/run.sh TREE WORKDIR'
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
	gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/zc" "$here/zc.c"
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
	append+=" zc.kernel=${kernel_kind}"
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
