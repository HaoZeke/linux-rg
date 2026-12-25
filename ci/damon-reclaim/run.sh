#!/usr/bin/env bash
# Build a guest with DAMON reclaim and run the cold-memory A/B in KVM.
#
#   run.sh build TREE OUT
#   run.sh guest OUT WORKDIR
#   run.sh ab TREE WORKDIR
#
# The guest records measured counters and latency in WORKDIR/results.
# stdout of ab is that file. KVM is required.
# The cold buffer is anonymous. There is no file-backed page cache.
# Latency samples cover the hold from min_age onward on both arms.
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|Call Trace:'
stage_dir=

cleanup() {
	if [[ -n ${stage_dir} && -d ${stage_dir} ]]; then
		rm -rf -- "$stage_dir"
	fi
	stage_dir=
}
trap cleanup EXIT

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

build() {
	local tree out line
	tree=$(cd -- "$1" && pwd)
	mkdir -p "$2"
	out=$(cd -- "$2" && pwd)
	kmake() { make -C "$tree" O="$out" ARCH=x86 -s -j"$(nproc)" "$@" >&2; }
	kmake defconfig kvm_guest.config
	cat "$here/guest.config" >>"$out/.config"
	kmake olddefconfig
	while IFS= read -r line; do
		grep -qxF -- "$line" "$out/.config" || die "the configuration dropped: $line"
	done < <(grep '^CONFIG_' "$here/guest.config")
	if grep -qx 'CONFIG_DAMON_STAT_ENABLED_DEFAULT=y' "$out/.config"; then
		die "DAMON_STAT starts at boot"
	fi
	kmake bzImage
	gcc -O2 -Wall -Wextra -Werror -static -std=c11 -o "$out/pressure" "$here/pressure.c"
}

require_metric() {
	local arm=$1 key=$2 file=$3 n
	n=$(grep -c -E "^${arm}\\.${key}=-?[0-9]+$" "$file" || true)
	[[ $n == 1 ]] || die "results lack one ${arm}.${key}"
}

metric() {
	local arm=$1 key=$2 file=$3
	sed -n "s/^${arm}\\.${key}=//p" "$file"
}

check_results() {
	local file=$1 arm key value lines
	local -a keys=(
		nr_reclaim_tried_regions
		bytes_reclaim_tried_regions
		nr_reclaimed_regions
		bytes_reclaimed_regions
		nr_quota_exceeds
		major_faults
		active_major_faults
		cold_refaults
		active_p95_ns
		active_p99_ns
		rss_reclaimed_bytes
	)
	lines=$(grep -cve '^$' "$file")
	[[ $lines == $((${#keys[@]} * 2)) ]] || die "results are not $((${#keys[@]} * 2)) lines"
	for arm in off on; do
		for key in "${keys[@]}"; do
			require_metric "$arm" "$key" "$file"
		done
		[[ $(metric "$arm" active_p95_ns "$file") -gt 0 ]] || die "$arm p95 is 0"
		[[ $(metric "$arm" active_p95_ns "$file") -le $(metric "$arm" active_p99_ns "$file") ]] ||
			die "$arm p95 is above p99"
	done
	for key in nr_reclaim_tried_regions bytes_reclaim_tried_regions \
		nr_reclaimed_regions bytes_reclaimed_regions nr_quota_exceeds \
		major_faults active_major_faults cold_refaults; do
		[[ $(metric off "$key" "$file") == 0 ]] || die "off arm changed $key"
	done
	# VmRSS moves by a few pages with no reclaim. The on arm moves by
	# hundreds of MiB.
	value=$(metric off rss_reclaimed_bytes "$file")
	[[ $value =~ ^-?[0-9]+$ && $value -le 16384 && $value -ge -16384 ]] ||
		die "off arm rss_reclaimed_bytes is $value"
	for key in nr_reclaim_tried_regions bytes_reclaim_tried_regions \
		nr_reclaimed_regions bytes_reclaimed_regions; do
		value=$(metric on "$key" "$file")
		[[ $value =~ ^[0-9]+$ && $value -gt 0 ]] || die "on arm $key is $value"
	done
	value=$(metric on major_faults "$file")
	[[ $value =~ ^[0-9]+$ && $value -gt 0 ]] || die "on arm major_faults is $value"
	value=$(metric on cold_refaults "$file")
	[[ $value =~ ^[0-9]+$ && $value -gt 0 ]] || die "on arm cold_refaults is $value"
	# A few hot pages can sit on a region boundary. Hundreds means the
	# active set was treated as cold.
	value=$(metric on active_major_faults "$file")
	[[ $value =~ ^[0-9]+$ && $value -lt 256 ]] ||
		die "on arm active_major_faults is $value"
	value=$(metric on rss_reclaimed_bytes "$file")
	[[ $value =~ ^[0-9]+$ && $value -gt 0 ]] || die "on arm rss_reclaimed_bytes is $value"
}

guest() {
	local out work swap status=0 cold hot hold
	out=$(cd -- "$1" && pwd)
	mkdir -p "$2"
	work=$(cd -- "$2" && pwd)
	cold=${COLD_MIB:-768}
	hot=${HOT_MIB:-8}
	hold=${HOLD_SEC:-20}
	[[ -c /dev/kvm && -r /dev/kvm && -w /dev/kvm ]] || die "KVM is not available"
	swap=$work/swap.img
	truncate -s 1536M "$swap"
	mkswap "$swap" >/dev/null
	local bb ldd_out
	bb=$(command -v busybox)
	[[ -n $bb && -x $bb ]] || die "busybox is missing"
	ldd_out=$(ldd "$bb" 2>&1 || true)
	[[ $ldd_out == *'not a dynamic executable'* ]] ||
		die "busybox is not statically linked"
	stage_dir=$(mktemp -d)
	mkdir -p "$stage_dir"/{bin,dev,proc,sys,tmp}
	install "$bb" "$stage_dir/bin/busybox"
	local name
	# --list includes busybox itself. Linking that name would replace the
	# real binary with a symlink to itself, and exec of /init returns ELOOP.
	for name in $("$bb" --list); do
		[[ $name == busybox ]] && continue
		ln -sf busybox "$stage_dir/bin/$name"
	done
	install "$here/init.sh" "$stage_dir/init"
	install "$here/apply.sh" "$stage_dir/apply.sh"
	install "$here/pressure.profile" "$stage_dir/pressure.profile"
	install "$out/pressure" "$stage_dir/pressure"
	chmod 755 "$stage_dir/init" "$stage_dir/apply.sh" "$stage_dir/pressure"
	(cd "$stage_dir" && find . | cpio -o -H newc -R 0:0 --quiet | gzip) >"$work/initramfs"
	cleanup
	printf 'host: qemu -accel kvm\n' >&2
	timeout --kill-after=10 "${TIMEOUT:-240}" qemu-system-x86_64 \
		-accel kvm -cpu host -smp 2 -m 2048 -display none -monitor none \
		-no-reboot -serial "file:$work/console.raw" -serial "file:$work/results.raw" \
		-drive "if=none,id=swap0,format=raw,file=$swap" \
		-device virtio-blk-pci,drive=swap0 \
		-kernel "$out/arch/x86/boot/bzImage" -initrd "$work/initramfs" \
		-append "console=ttyS0 panic=-1 oops=panic loglevel=4 mitigations=off 8250.nr_uarts=2 pressure.cold_mib=${cold} pressure.hot_mib=${hot} pressure.hold_sec=${hold}" >&2 ||
		status=$?
	rm -f -- "$work/initramfs" "$swap"
	if [[ -f $work/console.raw ]]; then
		tr -d '\r' <"$work/console.raw" >"$work/console"
	else
		: >"$work/console"
	fi
	if [[ -f $work/results.raw ]]; then
		tr -d '\r' <"$work/results.raw" >"$work/results"
	else
		: >"$work/results"
	fi
	rm -f -- "$work/console.raw" "$work/results.raw"
	if grep -qE "$fault" "$work/console"; then
		grep -nE -m 1 -A 60 "$fault" "$work/console" >&2
		die "the kernel reported a fault, see $work/console"
	fi
	grep -q '^guest: end$' "$work/console" || {
		tail -n 50 "$work/console" >&2
		die "the guest did not finish (QEMU exit status $status), see $work/console"
	}
	check_results "$work/results"
}

ab() {
	local work
	mkdir -p "$2"
	work=$(cd -- "$2" && pwd)
	build "$1" "$work/build"
	guest "$work/build" "$work"
	cat "$work/results"
}

usage() {
	printf 'usage: run.sh build TREE OUT | run.sh guest OUT WORKDIR | run.sh ab TREE WORKDIR\n' >&2
}

if [[ $# -lt 1 ]]; then
	usage
	exit 2
fi
cmd=$1
shift
case $cmd in
build | guest | ab)
	if [[ $# -ne 2 ]]; then
		usage
		exit 2
	fi
	;;
*)
	usage
	exit 2
	;;
esac
case $cmd in
build) build "$1" "$2" ;;
guest) guest "$1" "$2" ;;
ab) ab "$1" "$2" ;;
esac
