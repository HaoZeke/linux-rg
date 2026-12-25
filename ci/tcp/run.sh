#!/usr/bin/env bash
# Measure congestion control on an emulated line, inside a virtual machine.
#
#   run.sh build TREE OUT      compile the guest's kernel and modules
#   run.sh guest LINE DIST OUT boot them and measure one line of lines.json
#
# RUNS is the number of runs for each congestion control, 7 by default. bbrrg
# runs once for each loss_bundles of 0, 1, and 2, and repeat in lines.json
# multiplies its runs. The guest needs KVM, busybox (static), iproute2,
# ethtool, iperf3, and jq.
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)

build() {
	local tree=$1 out=$2 line
	mkdir -p "$out/dist"
	kmake() { make -C "$tree" O="$out" -s -j"$(nproc)" "$@"; }
	kmake defconfig kvm_guest.config
	cat "$here/guest.config" >>"$out/.config"
	kmake olddefconfig
	while IFS= read -r line; do
		grep -qxF -- "$line" "$out/.config" || {
			echo "the configuration dropped: $line" >&2
			return 1
		}
	done < <(grep '^CONFIG_' "$here/guest.config")
	kmake bzImage net/ipv4/tcp_bbr.ko net/ipv4/tcp_bbr3.ko net/ipv4/tcp_bbrrg.ko
	cp "$out"/arch/x86/boot/bzImage "$out"/net/ipv4/tcp_bbr{,3,rg}.ko "$out/dist/"
}

guest() {
	local id=$1 dist=$2 out=$3 runs=${RUNS:-7} words name lib flows
	words=$(jq -r --arg id "$id" '.[] | select(.id == $id) | del(.id, .name, .gate)
		| to_entries[] | "tcp.\(.key)=\(.value)"' "$here/lines.json" | tr '\n' ' ')
	[[ -n $words ]] || {
		echo "lines.json has no line $id" >&2
		return 1
	}
	mkdir -p "$out"
	stage=$(mktemp -d)
	trap 'rm -rf -- "$stage"' EXIT
	mkdir -p "$stage"/{bin,dev,proc,run,sys,tmp,var}
	ln -s ../run "$stage/var/run"
	install "$(command -v busybox)" "$stage/bin/busybox"
	for name in $(busybox --list | grep -vx busybox); do
		ln -s busybox "$stage/bin/$name"
	done
	for name in ip tc ethtool iperf3; do
		install "$(command -v "$name")" "$stage/bin/$name"
		while read -r lib; do
			install -D "$lib" "$stage$lib"
		done < <(ldd "$stage/bin/$name" | grep -o '/[^ ]*')
	done
	# glibc opens this one by name when iperf3 cancels a thread.
	lib=$(ldconfig -p | awk '$1 == "libgcc_s.so.1" && /x86-64/ { path = $NF } END { print path }')
	install -D "$lib" "$stage$lib"
	install "$here/init.sh" "$stage/init"
	cp "$dist"/*.ko "$stage/"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip) >"$out/initramfs.gz"

	flows=$(jq --arg id "$id" --argjson runs "$runs" \
		'.[] | select(.id == $id) | $runs * (3 + 3 * (.repeat // 1))' "$here/lines.json")
	timeout --kill-after=10 $((120 + flows * 28)) qemu-system-x86_64 \
		-accel kvm -cpu host -smp 4 -m 3G -nic none -display none -monitor none \
		-no-reboot -serial "file:$out/console.log" -serial "file:$out/records.jsonl" \
		-kernel "$dist/bzImage" -initrd "$out/initramfs.gz" \
		-append "console=ttyS0 panic=-1 loglevel=4 mitigations=off tcp.runs=$runs $words" ||
		echo "qemu ended with $?" >&2
	grep -q '"kind":"end"' "$out/records.jsonl" || {
		tail -n 40 "$out/console.log" >&2
		echo "the guest did not finish" >&2
		return 1
	}
}

case ${1:-} in
build) build "$2" "$3" ;;
guest) guest "$2" "$3" "$4" ;;
*)
	echo "usage: run.sh build TREE OUT | run.sh guest LINE DIST OUT" >&2
	exit 2
	;;
esac
