#!/usr/bin/env bash
# Measure five I/O schedulers on one null_blk disk.
#   run.sh build TREE OUT
#   run.sh guest DISK SITUATION DIST OUT
# RUNS is the runs per scheduler, 7 by default. The guest needs KVM and a
# static busybox. fio is built here and copied in.
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)

fio_static() {
	local dest=$1 src=${1}.src
	[[ -x $dest ]] && return 0
	curl -fsSL --retry 3 -o "$dest.tgz" \
		https://github.com/axboe/fio/archive/refs/tags/fio-3.36.tar.gz
	tar -xzf "$dest.tgz" -C "$(dirname -- "$dest")"
	mv "$(dirname -- "$dest")/fio-fio-3.36" "$src"
	(
		cd "$src"
		./configure --build-static --disable-native --disable-numa \
			--disable-rdma --disable-rados --disable-rbd --disable-http \
			--disable-gfapi --disable-libnfs --disable-pmem --disable-lex >/dev/null
		make -s -j"$(nproc)"
	)
	strip -o "$dest" "$src/fio"
}

build() {
	local tree=$1 out=$2 dropped
	mkdir -p "$out/dist"
	fio_static "$out/dist/fio"
	kmake() { make -C "$tree" O="$out" -s -j"$(nproc)" "$@"; }
	kmake defconfig kvm_guest.config
	cat "$here/guest.config" >>"$out/.config"
	kmake olddefconfig
	dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$out/.config" || true)
	[[ -z $dropped ]] || { echo "the configuration dropped: $dropped" >&2; return 1; }
	kmake bzImage
	cp "$out/arch/x86/boot/bzImage" "$out/dist/"
}

guest() {
	local id=$1 situation=$2 dist=$3 out=$4 runs=${RUNS:-7} words name
	words=$(python3 "$here/report.py" words "$id")
	mkdir -p "$out"
	stage=$(mktemp -d)
	trap 'rm -rf -- "$stage"' EXIT
	mkdir -p "$stage"/{bin,dev,proc,sys,tmp}
	for name in $(busybox --list); do ln -s busybox "$stage/bin/$name"; done
	install "$(command -v busybox)" "$stage/bin/busybox"
	install "$dist/fio" "$stage/bin/fio"
	install "$here/init.sh" "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip) >"$out/initramfs.gz"
	# 32 s is the 20 s run, the 3 s warm-up, and fio starting.
	timeout --kill-after=10 $((240 + runs * 5 * 32)) qemu-system-x86_64 \
		-accel kvm -cpu host -smp 4 -m 2G -display none -monitor none \
		-no-reboot -serial "file:$out/console.log" -serial "file:$out/records.jsonl" \
		-kernel "$dist/bzImage" -initrd "$out/initramfs.gz" \
		-append "console=ttyS0 panic=-1 loglevel=4 mitigations=off \
null_blk.nr_devices=0 8250.nr_uarts=2 disk.situation=$situation disk.runs=$runs $words" ||
		echo "qemu ended with $?" >&2
	grep -q '"kind":"end"' "$out/records.jsonl" || {
		tail -n 40 "$out/console.log" >&2
		echo "the guest did not finish" >&2
		return 1
	}
}

case ${1:-} in
build) build "$2" "$3" ;;
guest) guest "$2" "$3" "$4" "$5" ;;
*) echo "usage: run.sh build TREE OUT | run.sh guest DISK SITUATION DIST OUT" >&2; exit 2 ;;
esac
