#!/usr/bin/env bash
# Build a kernel from TREE and boot the fixed-file epoll guest.
#
#   ci/io-uring-epoll-fixed/run.sh TREE WORKDIR
#
# TREE is a Linux tree, with 0118 or without it. The configuration is
# defconfig, kvm_guest.config and guest.config. WORKDIR keeps the build
# and serial.log. From the environment:
#
#   KERNEL   new with 0118, old without it. new wants cqe 0. old wants -EBADF.
#   IMAGE    boot this bzImage and do not build
#   ACCEL    kvm when /dev/kvm exists, otherwise tcg
#   CPU      max with kvm, qemu64 with tcg
#   SMP      2
#   MEM      2G
#   TIMEOUT  of the guest, 900 seconds
#   LOG      WORKDIR/serial.log
#   BUILD_ONLY  1 does not start the guest
#   BOOT_ONLY   1 takes the kernel that is in WORKDIR
set -euo pipefail

export KBUILD_BUILD_USER=linux-rg
export KBUILD_BUILD_HOST=archlinux
export SOURCE_DATE_EPOCH=1766880000
export KBUILD_BUILD_TIMESTAMP
KBUILD_BUILD_TIMESTAMP=$(date -Ru -d "@${SOURCE_DATE_EPOCH}")
export KBUILD_BUILD_TIMESTAMP

usage='usage: ci/io-uring-epoll-fixed/run.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
log=${LOG:-$work/serial.log}
fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|Call Trace:|possible .*deadlock|suspicious RCU|WARNING: possible'

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

if [[ -z ${ACCEL:-} ]]; then
	if [[ -c /dev/kvm ]]; then
		ACCEL=kvm
	else
		ACCEL=tcg
	fi
fi
if [[ -z ${CPU:-} ]]; then
	if [[ $ACCEL == kvm ]]; then
		CPU=max
	else
		CPU=qemu64
	fi
fi

kmake() {
	make -C "$tree" O="$work/build" ARCH=x86 -s -j"$(nproc)" "$@"
}

build() {
	local config=$work/build/.config dropped
	kmake defconfig kvm_guest.config
	cat -- "$here/guest.config" >>"$config"
	kmake olddefconfig
	dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$config" || true)
	[[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
	grep -qx 'CONFIG_IO_URING=y' "$config" || die 'io_uring is not built in'
	grep -qx 'CONFIG_EPOLL=y' "$config" || die 'epoll is not built in'
	grep -qx 'CONFIG_KASAN=y' "$config" || die 'CONFIG_KASAN is off'
	grep -qx 'CONFIG_KASAN_GENERIC=y' "$config" || die 'generic KASAN is off'
	grep -qx 'CONFIG_PROVE_LOCKING=y' "$config" || die 'lockdep is off'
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
	gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/epoll-fixed" \
		"$here/epoll-fixed.c"
	install "$here/init" "$stage/init"
	chmod 755 "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
	local append="earlyprintk=serial,ttyS0,115200,keep console=ttyS0,115200" kernel
	append+=" panic=1 oops=panic loglevel=7 tsc=reliable mitigations=off"
	append+=" rcupdate.rcu_cpu_stall_timeout=300 hung_task_timeout_secs=600"
	append+=" epoll.kernel=${KERNEL:-new}"
	if [[ -n ${IMAGE:-} ]]; then
		kernel=$IMAGE
	else
		kernel=$work/build/arch/x86/boot/bzImage
	fi
	[[ -f $kernel ]] || die "no kernel $kernel"
	: >"$log.raw"
	timeout --kill-after=20 "${TIMEOUT:-900}" qemu-system-x86_64 \
		-accel "$ACCEL" -cpu "$CPU" -smp "${SMP:-2}" -m "${MEM:-2G}" \
		-display none -monitor none -no-reboot -nic none \
		-serial "file:$log.raw" \
		-kernel "$kernel" -initrd "$work/initramfs.gz" \
		-append "$append"
}

expect() {
	local result cqe waits event pipe epfd
	result=$(grep -m 1 '^RESULT ' "$log" || true)
	[[ -n $result ]] || die "the guest printed no RESULT line"
	cqe=$(sed -n 's/.* cqe=\(-\{0,1\}[0-9][0-9]*\).*/\1/p' <<<"$result")
	waits=$(sed -n 's/.* epoll_wait=\([0-9][0-9]*\).*/\1/p' <<<"$result")
	event=$(sed -n 's/.* event_fd=\(-\{0,1\}[0-9][0-9]*\).*/\1/p' <<<"$result")
	pipe=$(sed -n 's/.* pipe=\([0-9][0-9]*\).*/\1/p' <<<"$result")
	epfd=$(sed -n 's/.* epfd=\([0-9][0-9]*\).*/\1/p' <<<"$result")
	[[ -n $cqe && -n $waits && -n $event && -n $pipe && -n $epfd ]] ||
		die "the RESULT line is incomplete: $result"
	grep -q 'slot=0' <<<"$result" || die "fixed slot is not 0: $result"
	grep -q 'fd0=closed' <<<"$result" || die "fd 0 was open: $result"
	[[ $epfd != 0 && $pipe != 0 ]] || die "epoll or pipe used fd 0: $result"
	case ${KERNEL:-new} in
	new)
		[[ $cqe == 0 && $waits == 1 && $event == "$pipe" ]] ||
			die "fixed-file epoll_ctl did not deliver the pipe: $result"
		;;
	old)
		[[ $cqe == -9 && $waits == 0 && $event == -1 ]] ||
			die "unpatched epoll_ctl was not -EBADF: $result"
		;;
	*)
		die "KERNEL must be new or old"
		;;
	esac
	echo "epoll-fixed guest: $result"
}

if [[ -z ${IMAGE:-} && -z ${BOOT_ONLY:-} ]]; then
	build
fi
[[ -z ${BUILD_ONLY:-} ]] || exit 0
pack
status=0
boot || status=$?
tr -d '\r' <"$log.raw" >"$log"
rm -- "$log.raw"
sed -n '/^=== the guest/,$p' "$log"
if grep -qE "$fault" "$log"; then
	grep -nE -m 1 -A 40 "$fault" "$log"
	die "the kernel reported a fault, see $log"
fi
if grep -q '^FAIL' "$log"; then
	die "a check failed, see $log"
fi
grep -qx 'epoll-fixed test: 0 checks failed' "$log" ||
	die "the guest did not pass (QEMU exit status $status), see $log"
expect
