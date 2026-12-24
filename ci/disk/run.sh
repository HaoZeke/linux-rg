#!/usr/bin/env bash
# Measure five I/O schedulers on one null_blk disk, or dm-crypt arms when
# SITUATION is crypt. The disk workflow is started by hand.
#   run.sh build TREE OUT
#   run.sh guest DISK SITUATION DIST OUT
# RUNS is the runs per arm, 7 by default. The guest needs KVM and a
# static busybox. fio is built here and copied in. crypt also needs dmsetup,
# mkfs.btrfs and mkfs.ext4 on the host; their libraries are copied in.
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

# Copy the file bytes to the path the loader opens. A symlink at that path
# would point outside the initramfs.
stage_file() {
	local src=$1 dest=$2
	[[ -e $src ]] || { echo "missing $src" >&2; return 1; }
	mkdir -p "$(dirname -- "$dest")"
	cp -a "$(readlink -f "$src")" "$dest"
}

stage_program() {
	local src=$1 name=$2 bin lib
	bin=$(readlink -f "$src")
	stage_file "$bin" "$stage/bin/$name"
	while read -r lib; do
		case $lib in
		"" | linux-vdso.so*) continue ;;
		esac
		stage_file "$lib" "$stage$lib"
	done < <(ldd "$bin" | awk '/\// { for (i = 1; i <= NF; i++) if ($i ~ /^\//) { print $i; break } }')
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
	export PATH="$PATH:/usr/sbin:/sbin"
	words=$(python3 "$here/report.py" words "$id")
	mkdir -p "$out"
	stage=$(mktemp -d)
	trap 'rm -rf -- "$stage"' EXIT
	mkdir -p "$stage"/{bin,dev,proc,sys,tmp}
	for name in $(busybox --list); do ln -s busybox "$stage/bin/$name"; done
	install "$(command -v busybox)" "$stage/bin/busybox"
	install "$dist/fio" "$stage/bin/fio"
	install "$here/init.sh" "$stage/init"
	if [[ $situation == crypt ]]; then
		command -v dmsetup >/dev/null || { echo "dmsetup is not installed" >&2; return 1; }
		command -v mkfs.btrfs >/dev/null || { echo "mkfs.btrfs is not installed" >&2; return 1; }
		command -v mkfs.ext4 >/dev/null || { echo "mkfs.ext4 is not installed" >&2; return 1; }
		stage_program "$(command -v dmsetup)" dmsetup
		stage_program "$(command -v mkfs.btrfs)" mkfs.btrfs
		stage_program "$(command -v mkfs.ext4)" mkfs.ext4
		if [[ -f /etc/ld.so.cache ]]; then
			mkdir -p "$stage/etc"
			cp -a /etc/ld.so.cache "$stage/etc/"
		fi
	fi
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip) >"$out/initramfs.gz"
	# 32 s is the 20 s run, the 3 s warm-up, and fio starting. Five scheduler
	# arms bound the crypt campaign too: two filesystems and two arms.
	# Crypt stores the disk in guest RAM, so it needs more than 2 GB.
	mem=2G
	[[ $situation == crypt ]] && mem=4G
	timeout --kill-after=10 $((240 + runs * 5 * 32)) qemu-system-x86_64 \
		-accel kvm -cpu host -smp 4 -m "$mem" -display none -monitor none \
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
