#!/usr/bin/env bash
# Build a kernel from TREE and call BTRFS_IOC_GET_SUPPORTED_FEATURES under QEMU.
#
#   ci/btrfs-features-ioctl/run.sh TREE WORKDIR
#
# TREE is a Linux tree. KERNEL=new is the tree with 0145. KERNEL=old is
# the same tree without it. The configuration is defconfig, kvm_guest.config
# and guest.config. WORKDIR keeps the build and serial.log. From the
# environment:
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
#               the verdict. QEMU_STATUS is the exit status to treat as
#               QEMU's. 124 is a timeout. TREE and WORKDIR are not used.
#
# An existing WORKDIR/build/.config is kept. Delete it to configure again.
# The guest opens /dev/btrfs-control. One buffer is 72 bytes at the end of
# a page whose next page is PROT_NONE. The other is page-aligned in the
# middle of a writable page. The old kernel returns EFAULT for the first
# and 0 for the second. The new kernel returns 0 for both and fills both
# buffers with the same feature flags. Neither kernel may report KASAN,
# lockdep, a BUG, an Oops, or a kernel panic.
set -euo pipefail

export KBUILD_BUILD_USER=linux-rg
export KBUILD_BUILD_HOST=archlinux
export SOURCE_DATE_EPOCH=1766880000
export KBUILD_BUILD_TIMESTAMP
KBUILD_BUILD_TIMESTAMP=$(date -Ru -d "@${SOURCE_DATE_EPOCH}")
export KBUILD_BUILD_TIMESTAMP

usage='usage: ci/btrfs-features-ioctl/run.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
kernel_kind=${KERNEL:-new}
fault='KASAN:|UBSAN:|Oops:|BUG:|Kernel panic|INFO: (task|rcu|possible|trying to register non-static key|lockdep is turned off)|\] WARNING:|possible circular locking|suspicious RCU'
words=(
	supp_compat supp_ro supp_incompat
	set_compat set_ro set_incompat
	clear_compat clear_ro clear_incompat
)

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

safe_want() {
	local key=$1

	case $key in
	supp_ro) printf '15' ;;
	supp_incompat) printf '73727' ;;
	set_incompat) printf '64' ;;
	*) printf '0' ;;
	esac
}

check_log() {
	local log=$1 kind=$2 status=$3
	local result tag feat_bytes edge_off safe_off
	local edge_ret edge_errno edge_nz safe_ret safe_errno safe_nz same
	local key edge_got safe_got want
	local result_at dump_at count

	if [[ ! -f $log ]]; then
		die "no serial log $log"
	fi
	if grep -q -E "$fault" "$log"; then
		grep -n -E -m 1 -A 20 "$fault" "$log" >&2 || true
		die "the kernel reported a fault, see $log"
	fi
	if [[ $status -eq 124 ]]; then
		die "QEMU timed out after ${TIMEOUT:-900}s, see $log"
	fi
	if [[ $status -ne 0 ]]; then
		die "qemu exited $status, see $log"
	fi
	if grep -q '^FAIL' "$log"; then
		die "a check failed, see $log"
	fi
	grep -qx 'btrfs-features-ioctl: kasan on' "$log" || die 'kasan was off'
	grep -qx 'btrfs-features-ioctl: lockdep on' "$log" || die 'lockdep was off'
	grep -qx 'btrfs-features-ioctl: debug_locks=1' "$log" ||
		die 'lockdep turned off during the run'
	grep -qx 'btrfs-features-ioctl: init 0 checks failed' "$log" ||
		die "the guest did not pass, see $log"
	count=$(grep -c '^btrfs-features-ioctl: result ' "$log" || true)
	[[ $count -eq 1 ]] || die "the guest did not print one result line, see $log"
	result=$(grep -m 1 '^btrfs-features-ioctl: result ' "$log")
	result_at=$(grep -n '^btrfs-features-ioctl: result ' "$log" | head -n 1 | cut -d: -f1)
	dump_at=$(grep -n '^=== dmesg$' "$log" | head -n 1 | cut -d: -f1 || true)
	[[ -n $dump_at && $result_at -lt $dump_at ]] ||
		die "the result is not ahead of the dmesg dump, see $log"
	tag=$(sed -n 's/^btrfs-features-ioctl: result kernel=\([a-z]*\).*/\1/p' <<<"$result")
	[[ $tag == "$kind" ]] || die "result kernel=$tag, want $kind: $result"
	feat_bytes=$(field feat_bytes "$result") || exit 1
	edge_off=$(field edge_off "$result") || exit 1
	safe_off=$(field safe_off "$result") || exit 1
	edge_ret=$(field edge_ret "$result") || exit 1
	edge_errno=$(field edge_errno "$result") || exit 1
	edge_nz=$(field edge_nz "$result") || exit 1
	safe_ret=$(field safe_ret "$result") || exit 1
	safe_errno=$(field safe_errno "$result") || exit 1
	safe_nz=$(field safe_nz "$result") || exit 1
	same=$(field match "$result") || exit 1
	[[ $feat_bytes -eq 72 && $edge_off -eq 4024 && $safe_off -eq 4096 ]] ||
		die "the buffer geometry is wrong: $result"
	[[ $safe_ret -eq 0 && $safe_errno -eq 0 && $safe_nz -eq 1 ]] ||
		die "the page-aligned ioctl did not fill the features buffer: $result"
	for key in "${words[@]}"; do
		edge_got=$(field "edge_${key}" "$result") || exit 1
		safe_got=$(field "safe_${key}" "$result") || exit 1
		want=$(safe_want "$key")
		[[ $safe_got -eq $want ]] ||
			die "safe ${key} is ${safe_got}, want ${want}: $result"
		if [[ $kind == old ]]; then
			[[ $edge_got -eq 0 ]] ||
				die "unpatched edge ${key} is ${edge_got}, want 0: $result"
		else
			[[ $edge_got -eq $safe_got ]] ||
				die "patched edge ${key} is ${edge_got}, want ${safe_got}: $result"
		fi
	done
	case $kind in
	old)
		[[ $edge_ret -eq -1 && $edge_errno -eq 14 && $edge_nz -eq 0 && $same -eq 0 ]] ||
			die "unpatched ioctl did not return EFAULT: $result"
		;;
	new)
		[[ $edge_ret -eq 0 && $edge_errno -eq 0 && $edge_nz -eq 1 && $same -eq 1 ]] ||
			die "patched ioctl did not fill the features buffer: $result"
		;;
	esac
	echo "btrfs-features-ioctl guest: passed ($result)"
}

case $kernel_kind in
new | old) ;;
*) die "KERNEL is new or old" ;;
esac

if [[ ${CHECK_ONLY:-} == 1 ]]; then
	log=${LOG:?LOG is required with CHECK_ONLY}
	check_log "$log" "$kernel_kind" "${QEMU_STATUS:-0}"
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
kvm | tcg) ;;
*) die "ACCEL is kvm or tcg" ;;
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

tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
log=${LOG:-$work/serial.log}

for tool in busybox qemu-system-x86_64 cpio gcc timeout; do
	command -v "$tool" >/dev/null || die "$tool is missing"
done

kmake() {
	make -C "$tree" O="$work/build" ARCH=x86 -j"${JOBS:-$(nproc)}" "$@"
}

build() {
	local config=$work/build/.config dropped
	if [[ ! -f $config ]]; then
		if [[ -f $tree/kernel/configs/kvm_guest.config || -f $tree/arch/x86/configs/kvm_guest.config ]]; then
			kmake defconfig kvm_guest.config
		else
			kmake defconfig
		fi
		cat -- "$here/guest.config" >>"$config"
		kmake olddefconfig
	fi
	dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$config" || true)
	[[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
	grep -qx 'CONFIG_BTRFS_FS=y' "$config" || die 'CONFIG_BTRFS_FS is off'
	grep -qx 'CONFIG_KASAN=y' "$config" || die 'CONFIG_KASAN is off'
	grep -qx 'CONFIG_KASAN_GENERIC=y' "$config" || die 'generic KASAN is off'
	grep -qx 'CONFIG_KASAN_STACK=y' "$config" || die 'KASAN stack instrumentation is off'
	grep -qx 'CONFIG_PROVE_LOCKING=y' "$config" || die 'lockdep is off'
	if grep -qx 'CONFIG_BTRFS_EXPERIMENTAL=y' "$config"; then
		die 'experimental btrfs is on'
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
	gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/features" "$here/features.c"
	gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/console-drain" \
		"$here/console-drain.c"
	install -m 755 "$here/init" "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
	local append image accel cpu status=0
	append="earlyprintk=serial,ttyS0,115200 console=ttyS0,115200"
	append+=" panic=1 oops=panic loglevel=7 tsc=reliable mitigations=off"
	append+=" sysctl.kernel.hung_task_timeout_secs=600"
	append+=" features.kernel=${kernel_kind}"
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
	printf '+ qemu-system-x86_64 accel=%s cpu=%s smp=%s mem=%s kernel=%s\n' \
		"$ACCEL" "$cpu" "${SMP:-2}" "${MEM:-2G}" "$kernel_kind"
	timeout --kill-after=20 "${TIMEOUT:-900}" qemu-system-x86_64 \
		-accel "$accel" -cpu "$cpu" -smp "${SMP:-2}" -m "${MEM:-2G}" \
		-display none -monitor none -no-reboot -nic none \
		-serial "file:$work/serial.raw" \
		-kernel "$image" -initrd "$work/initramfs.gz" \
		-append "$append" || status=$?
	if [[ -s $work/serial.raw ]]; then
		tr -d '\r' <"$work/serial.raw" >"$log"
	fi
	rm -f -- "$work/serial.raw"
	return "$status"
}

if [[ -z ${IMAGE:-} && -z ${BOOT_ONLY:-} ]]; then
	build
fi
[[ -z ${BUILD_ONLY:-} ]] || exit 0
pack
boot_status=0
boot || boot_status=$?
if [[ -f $log ]]; then
	sed -n '/^=== the guest/,$p' "$log"
fi
check_log "$log" "$kernel_kind" "$boot_status"
