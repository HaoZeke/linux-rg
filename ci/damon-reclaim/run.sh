#!/usr/bin/env bash
# Build a guest with DAMON reclaim and run the cold-memory A/B in KVM.
#
#   run.sh build TREE OUT
#   run.sh guest OUT WORKDIR
#   run.sh ab TREE WORKDIR
#
# The guest records measured counters and latency in WORKDIR/results.
# stdout of ab is that file. KVM is required.
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|Call Trace:'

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
	local file=$1 arm key value
	local -a keys=(
		nr_reclaim_tried_regions
		bytes_reclaim_tried_regions
		nr_reclaimed_regions
		bytes_reclaimed_regions
		major_faults
		active_p95_ns
		active_p99_ns
		rss_reclaimed_bytes
	)
	[[ $(grep -cve '^$' "$file") == 16 ]] || die "results are not 16 lines"
	for arm in off on; do
		for key in "${keys[@]}"; do
			require_metric "$arm" "$key" "$file"
		done
		[[ $(metric "$arm" active_p95_ns "$file") -gt 0 ]] || die "$arm p95 is 0"
		[[ $(metric "$arm" active_p95_ns "$file") -le $(metric "$arm" active_p99_ns "$file") ]] ||
			die "$arm p95 is above p99"
	done
	for key in nr_reclaim_tried_regions bytes_reclaim_tried_regions \
		nr_reclaimed_regions bytes_reclaimed_regions; do
		[[ $(metric off "$key" "$file") == 0 ]] || die "off arm changed $key"
		value=$(metric on "$key" "$file")
		[[ $value =~ ^[0-9]+$ && $value -gt 0 ]] || die "on arm $key is $value"
	done
	value=$(metric on major_faults "$file")
	[[ $value =~ ^[0-9]+$ && $value -gt 0 ]] || die "on arm major_faults is $value"
	value=$(metric on rss_reclaimed_bytes "$file")
	[[ $value =~ ^[0-9]+$ && $value -gt 0 ]] || die "on arm rss_reclaimed_bytes is $value"
}

guest() {
	local out work swap stage status=0 cold hot hold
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
	stage=$(mktemp -d)
	mkdir -p "$stage"/{bin,dev,proc,sys,tmp}
	install "$(command -v busybox)" "$stage/bin/busybox"
	local name
	for name in $(busybox --list); do
		ln -sf busybox "$stage/bin/$name"
	done
	install "$here/init.sh" "$stage/init"
	install "$here/apply.sh" "$stage/apply.sh"
	install "$here/pressure.profile" "$stage/pressure.profile"
	install "$out/pressure" "$stage/pressure"
	chmod 755 "$stage/init" "$stage/apply.sh" "$stage/pressure"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip) >"$work/initramfs"
	rm -rf -- "$stage"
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

case ${1:-} in
build) build "$2" "$3" ;;
guest) guest "$2" "$3" ;;
ab) ab "$2" "$3" ;;
*)
	printf 'usage: run.sh build TREE OUT | run.sh guest OUT WORKDIR | run.sh ab TREE WORKDIR\n' >&2
	exit 2
	;;
esac
