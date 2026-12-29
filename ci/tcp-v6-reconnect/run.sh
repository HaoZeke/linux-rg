#!/usr/bin/env bash
# Build a kernel from TREE and reconnect one IPv6 socket under QEMU.
#
#   ci/tcp-v6-reconnect/run.sh TREE WORKDIR
#
# TREE is a Linux tree. KERNEL=new is the tree with 0124. KERNEL=old is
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
# again. The old kernel must report the stack overflow in
# __ip_options_echo from tcp_v4_send_reset. The new kernel must finish
# 4 attempts, each with tcp_v4_do_rcv=0, tcp_v6_send_reset at least once,
# native state 1, final state 8, and sent=24, and no KASAN or lockdep
# report.
set -euo pipefail

export KBUILD_BUILD_USER=linux-rg
export KBUILD_BUILD_HOST=archlinux
export SOURCE_DATE_EPOCH=1766880000
export KBUILD_BUILD_TIMESTAMP
KBUILD_BUILD_TIMESTAMP=$(date -Ru -d "@${SOURCE_DATE_EPOCH}")
export KBUILD_BUILD_TIMESTAMP

here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
kernel_kind=${KERNEL:-new}

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

case $kernel_kind in
new | old) ;;
*) die "KERNEL is new or old" ;;
esac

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

kmake() {
	make -C "$tree" O="$work/build" ARCH=x86 -s -j"${JOBS:-$(nproc)}" "$@"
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
	grep -qx 'CONFIG_IPV6=y' "$config" || die 'CONFIG_IPV6 is off'
	grep -qx 'CONFIG_INET=y' "$config" || die 'CONFIG_INET is off'
	grep -qx 'CONFIG_TCP_MD5SIG=y' "$config" || die 'CONFIG_TCP_MD5SIG is off'
	grep -qx 'CONFIG_TCP_AO=y' "$config" || die 'CONFIG_TCP_AO is off'
	grep -qx 'CONFIG_KALLSYMS_ALL=y' "$config" || die 'CONFIG_KALLSYMS_ALL is off'
	grep -qx 'CONFIG_KPROBES=y' "$config" || die 'CONFIG_KPROBES is off'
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
	gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/reconnect" \
		"$here/reconnect.c"
	gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/console-drain" \
		"$here/console-drain.c"
	install "$here/init" "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
	local append image accel cpu
	append="earlyprintk=serial,ttyS0,115200,keep console=ttyS0,115200"
	append+=" panic=0 loglevel=7 tsc=reliable mitigations=off"
	append+=" reconnect.kernel=${kernel_kind}"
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

field() {
	local value

	value=$(sed -n "s/.*$2=\\([0-9][0-9]*\\).*/\\1/p" <<<"$1")
	[[ -n $value ]] || die "missing $2 in: $1"
	printf '%s' "$value"
}

check_log() {
	local result kasan other bugs line attempts
	local v4do v6rst sent native state
	local expect='KASAN: stack-out-of-bounds in __ip_options_echo'
	local -a lines
	if [[ $kernel_kind == old ]]; then
		grep -q "$expect" "$log" ||
			die "old kernel did not report the stack overflow, see $log"
		grep -q 'tcp_v4_send_reset' "$log" ||
			die "old kernel did not reach tcp_v4_send_reset, see $log"
		other=$(grep -F 'KASAN:' "$log" | grep -Fv "$expect" || true)
		[[ -z $other ]] || die "old kernel reported another KASAN fault, see $log"
		bugs=$(grep -E 'BUG:' "$log" | grep -Fv "BUG: $expect" || true)
		[[ -z $bugs ]] || die "old kernel reported another BUG, see $log"
		if grep -qE '\] WARNING:|UBSAN:|Oops|possible .*deadlock|suspicious RCU' "$log"; then
			die "old kernel reported a fault besides the stack overflow, see $log"
		fi
	elif grep -qE '\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|possible .*deadlock|suspicious RCU' "$log"; then
		grep -nE -m 1 -A 40 '\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|possible .*deadlock|suspicious RCU' "$log" >&2
		die "patched kernel reported a fault, see $log"
	fi
	if grep -q '^FAIL' "$log"; then
		die "a check failed, see $log"
	fi
	grep -qx 'tcp-v6-reconnect test: 0 checks failed' "$log" ||
		die "the guest did not pass, see $log"
	grep -q '^tcp-v6-reconnect: kasan on$' "$log" || die 'kasan was off'
	grep -q '^tcp-v6-reconnect: lockdep on$' "$log" || die 'lockdep was off'
	result=$(grep -m 1 '^tcp-v6-reconnect: result ' "$log" || true)
	[[ -n $result ]] || die 'the guest printed no result'
	kasan=$(field "$result" kasan)
	if [[ $kernel_kind == old ]]; then
		[[ $kasan -ge 1 ]] ||
			die "old kernel did not report the overflow on its result line: $result"
	else
		mapfile -t lines < <(grep -E '^tcp-v6-reconnect: attempt [0-9]+ kasan=' "$log" || true)
		[[ ${#lines[@]} -eq 4 ]] ||
			die "patched kernel printed ${#lines[@]} attempts, want 4"
		for line in "${lines[@]}"; do
			kasan=$(field "$line" kasan)
			v4do=$(field "$line" v4_do_rcv)
			v6rst=$(field "$line" v6_send_reset)
			sent=$(field "$line" sent)
			native=$(field "$line" native)
			state=$(field "$line" state)
			[[ $kasan -eq 0 && $v4do -eq 0 && $v6rst -ge 1 && $sent -eq 24 &&
				$native -eq 1 && $state -eq 8 ]] ||
				die "patched attempt is not clean: $line"
		done
		attempts=$(field "$result" attempts)
		[[ $attempts -eq 4 ]] ||
			die "patched result did not finish 4 attempts: $result"
		[[ $(grep -c '^tcp-v6-reconnect: native state 1 ' "$log" || true) -eq 4 ]] ||
			die "patched kernel native state was not ESTABLISHED on every attempt"
		grep -q 'tcp_v6_send_reset' "$log" ||
			die 'patched kernel log has no tcp_v6_send_reset'
	fi
	echo "tcp-v6-reconnect guest: passed ($result)"
}

if [[ ${CHECK_ONLY:-} == 1 ]]; then
	log=${LOG:?LOG is required with CHECK_ONLY}
	check_log
	exit 0
fi

usage='usage: ci/tcp-v6-reconnect/run.sh TREE WORKDIR'
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
log=${LOG:-$work/serial.log}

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
check_log
