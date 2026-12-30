#!/usr/bin/env bash
# Build a kernel from TREE and bind a third TCP socket to port 0.
#
#   ci/tcp-bind-odd-port/run.sh TREE WORKDIR
#   ci/tcp-bind-odd-port/run.sh --selftest
#
# TREE is a Linux tree. KERNEL=new is the tree with 0139. KERNEL=old is
# the same tree without it. The configuration is defconfig,
# kvm_guest.config and guest.config. WORKDIR keeps the build and
# serial.log. From the environment:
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
#   CHECK_ONLY  1 reads LOG and does not build or boot. KERNEL selects
#               the verdict. TREE and WORKDIR are not used.
#   ACCEL_CHECK_ONLY  1 prints ACCEL= after the KVM check and exits
#
# An existing WORKDIR/build/.config is kept, so a second build of the
# same tree only recompiles what changed. Delete .config to configure
# again. The guest sets ip_local_port_range to 40000 40002, holds 40000
# and 40001, and checks that an explicit bind to 40002 succeeds. The old
# kernel then returns EADDRINUSE for bind() to port 0. The new kernel
# returns 0 and the local port is 40002. The same sequence runs for
# IPv4 and IPv6. Neither kernel may report KASAN, lockdep, or a panic.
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

check_family() {
	local line=$1 kind=$2 family=$3
	local tag got_family lo hi hold0 hold1 explicit explicit_errno
	local bind0 bind0_errno port

	tag=$(sed -n 's/^tcp-bind-odd-port: result kernel=\([a-z]*\).*/\1/p' <<<"$line")
	[[ $tag == "$kind" ]] || {
		printf 'FAIL: result kernel=%s, want %s: %s\n' "$tag" "$kind" "$line" >&2
		return 1
	}
	got_family=$(field family "$line") || return
	lo=$(field range_lo "$line") || return
	hi=$(field range_hi "$line") || return
	hold0=$(field hold0 "$line") || return
	hold1=$(field hold1 "$line") || return
	explicit=$(field explicit "$line") || return
	explicit_errno=$(field explicit_errno "$line") || return
	bind0=$(field bind0 "$line") || return
	bind0_errno=$(field bind0_errno "$line") || return
	port=$(field port "$line") || return
	[[ $got_family -eq $family && $lo -eq 40000 && $hi -eq 40002 &&
		$hold0 -eq 0 && $hold1 -eq 0 && $explicit -eq 0 &&
		$explicit_errno -eq 0 ]] || {
		printf 'FAIL: the two low ports were not held, or 40002 rejected an explicit bind: %s\n' "$line" >&2
		return 1
	}
	if [[ $kind == old ]]; then
		[[ $bind0 -eq -1 && $bind0_errno -eq 98 && $port -eq 0 ]] || {
			printf 'FAIL: unpatched bind to port 0 did not return EADDRINUSE: %s\n' "$line" >&2
			return 1
		}
	else
		[[ $bind0 -eq 0 && $bind0_errno -eq 0 && $port -eq 40002 ]] || {
			printf 'FAIL: patched bind to port 0 did not take port 40002: %s\n' "$line" >&2
			return 1
		}
	fi
}

check_log() {
	local log=$1 kind=$2 status=$3
	local reason='' count result_at dump_at
	local seen4=0 seen6=0 line family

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
	grep -q '^tcp-bind-odd-port: kasan on$' "$log" || reason='kasan was off'
	grep -q '^tcp-bind-odd-port: lockdep on$' "$log" || reason='lockdep was off'
	grep -q '^tcp-bind-odd-port: debug_locks=1$' "$log" || reason='lockdep turned off during the run'
	grep -q '^tcp-bind-odd-port: port-range lo=40000 hi=40002$' "$log" || reason='port range was not 40000 40002'
	grep -q '^tcp-bind-odd-port: autobind=0$' "$log" || reason='ip_autobind_reuse was not 0'
	grep -qx 'tcp-bind-odd-port: init 0 checks failed' "$log" || reason='the guest did not pass'
	if [[ -n $reason ]]; then
		printf 'FAIL: %s, see %s\n' "$reason" "$log" >&2
		return 1
	fi
	count=$(grep -c '^tcp-bind-odd-port: result ' "$log" || true)
	[[ $count -eq 2 ]] || {
		printf 'FAIL: the guest did not print two result lines, see %s\n' "$log" >&2
		return 1
	}
	result_at=$(grep -n '^tcp-bind-odd-port: result ' "$log" | tail -n 1 | cut -d: -f1)
	dump_at=$(grep -n '^=== dmesg$' "$log" | head -n 1 | cut -d: -f1 || true)
	[[ -n $dump_at && $result_at -lt $dump_at ]] || {
		printf 'FAIL: a result is not ahead of the dmesg dump, see %s\n' "$log" >&2
		return 1
	}
	while IFS= read -r line; do
		family=$(field family "$line") || return
		if [[ $family -eq 4 ]]; then
			seen4=$((seen4 + 1))
			check_family "$line" "$kind" 4 || return
		elif [[ $family -eq 6 ]]; then
			seen6=$((seen6 + 1))
			check_family "$line" "$kind" 6 || return
		else
			printf 'FAIL: result family is not 4 or 6: %s\n' "$line" >&2
			return 1
		fi
	done < <(grep '^tcp-bind-odd-port: result ' "$log")
	[[ $seen4 -eq 1 && $seen6 -eq 1 ]] || {
		printf 'FAIL: want one IPv4 result and one IPv6 result, see %s\n' "$log" >&2
		return 1
	}
	echo "tcp-bind-odd-port guest: passed ($kind)"
}

sample_log() {
	local kind=$1 v4=$2 v6=$3 dest=$4
	cat >"$dest" <<EOF
=== the guest
Linux 7.4.0
tcp-bind-odd-port: kasan on
tcp-bind-odd-port: lockdep on
tcp-bind-odd-port: port-range lo=40000 hi=40002
tcp-bind-odd-port: autobind=0
tcp-bind-odd-port: result kernel=${kind} family=4 ${v4}
tcp-bind-odd-port: result kernel=${kind} family=6 ${v6}
=== dmesg
tcp-bind-odd-port: debug_locks=1
tcp-bind-odd-port: init 0 checks failed
reboot: Power down
EOF
}

selftest() {
	local tmp bad st out
	local old_rest new_rest

	tmp=$(mktemp -d)
	gcc -O2 -Wall -Wextra -Werror -static -o "$tmp/console-drain" \
		"$here/console-drain.c"
	"$tmp/console-drain"
	gcc -O2 -Wall -Wextra -Werror -static -o "$tmp/probe" \
		"$here/probe.c"

	old_rest='range_lo=40000 range_hi=40002 hold0=0 hold1=0 explicit=0 explicit_errno=0 bind0=-1 bind0_errno=98 port=0'
	new_rest='range_lo=40000 range_hi=40002 hold0=0 hold1=0 explicit=0 explicit_errno=0 bind0=0 bind0_errno=0 port=40002'
	sample_log old "$old_rest" "$old_rest" "$tmp/old.log"
	sample_log new "$new_rest" "$new_rest" "$tmp/new.log"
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
	grep -q 'QEMU timed out' <<<"$out" || die "a qemu timeout was not reported: $out"
	out=$(check_log "$tmp/old.log" old 7 2>&1 || true)
	grep -q 'qemu exited 7' <<<"$out" || die "a qemu error was not reported: $out"
	bad=$tmp/kasan.log
	cp -- "$tmp/new.log" "$bad"
	printf 'KASAN: slab-out-of-bounds in inet_csk_find_open_port\n' >>"$bad"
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
	bad=$tmp/taken.log
	sed 's/bind0=-1 bind0_errno=98 port=0/bind0=0 bind0_errno=0 port=40002/' \
		"$tmp/old.log" >"$bad"
	if check_log "$bad" old 0 >/dev/null 2>&1; then
		die 'a successful port 0 bind on the unpatched kernel was accepted'
	fi
	bad=$tmp/missed.log
	sed 's/bind0=0 bind0_errno=0 port=40002/bind0=-1 bind0_errno=98 port=0/' \
		"$tmp/new.log" >"$bad"
	if check_log "$bad" new 0 >/dev/null 2>&1; then
		die 'EADDRINUSE on the patched kernel was accepted'
	fi
	bad=$tmp/guestfail.log
	cp -- "$tmp/old.log" "$bad"
	printf 'FAIL  hold\n' >>"$bad"
	if check_log "$bad" old 0 >/dev/null 2>&1; then
		die 'a FAIL line was accepted'
	fi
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
	echo 'tcp-bind-odd-port harness selftest: passed'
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

usage='usage: ci/tcp-bind-odd-port/run.sh TREE WORKDIR'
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
	grep -qx 'CONFIG_IPV6=y' "$config" || die 'CONFIG_IPV6 is off'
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
	append+=" sysctl.kernel.hung_task_timeout_secs=600"
	append+=" bindodd.kernel=${kernel_kind}"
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
