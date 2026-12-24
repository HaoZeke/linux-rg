#!/usr/bin/env bash
# Compare /dev/fuse with FUSE over io_uring in a KVM guest.
#
#   run.sh build TREE OUT
#   run.sh guest DIST OUT
#
# TREE is what scripts/linux-rg-ci-replay leaves. RUNS is the rounds, 7 by
# default. Each round runs both modes, and the first mode alternates. The
# guest needs KVM and a static busybox. libfuse 3.18.3 passthrough_hp is
# built here. Kernel backing passthrough, the attribute cache, and the page
# cache are off, so each timed call reaches the daemon. Splice stays on for
# the classic channel. The kernel parameter starts off; the guest writes it.
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
fuse_sum=bcd19582c5e30f7fe45dd86a5540e998590aa01903afc7ebcbeea6c8ac5421ee

libfuse_pack() {
	local out=$1
	local src=$out/src build=$out/build cache=$out/cache
	local so soname cfg
	mkdir -p "$cache"
	curl -fsSL --retry 3 -o "$cache/fuse-3.18.3.tar.gz" \
		https://github.com/libfuse/libfuse/releases/download/fuse-3.18.3/fuse-3.18.3.tar.gz
	echo "$fuse_sum  fuse-3.18.3.tar.gz" | (cd "$cache" && sha256sum -c -)
	rm -rf "$src" "$build"
	mkdir -p "$src"
	tar -xzf "$cache/fuse-3.18.3.tar.gz" -C "$src" --strip-components=1
	CC=gcc CXX=g++ meson setup "$build" "$src" \
		-Dutils=false -Dtests=false -Duseroot=false -Ddisable-mtab=true \
		-Denable-io-uring=true -Dexamples=true
	ninja -C "$build" example/passthrough_hp
	cfg=$(find "$build" -name fuse_config.h -print -quit)
	grep -q '^#define HAVE_URING$' "$cfg"
	# The object directory holds a .symbols file whose name also matches.
	so=$(find "$build/lib" -maxdepth 1 -type f -name 'libfuse3.so.*' -print -quit)
	readelf -d "$so" | grep -q 'liburing\.so'
	soname=$(readelf -d "$so" | awk -F'[][]' '/SONAME/ { print $2; exit }')
	[ -n "$soname" ]
	strip --strip-unneeded "$so" "$build/example/passthrough_hp"
	cp "$so" "$out/dist/$soname"
	cp "$build/example/passthrough_hp" "$out/dist/passthrough_hp"
}

kernel_pack() {
	local tree=$1 out=$2 line
	kmake() { make -C "$tree" O="$out/k" -s -j"$(nproc)" "$@"; }
	mkdir -p "$out/k"
	kmake defconfig kvm_guest.config
	cat "$here/guest.config" >>"$out/k/.config"
	echo 'CONFIG_LOCALVERSION="-fuse"' >>"$out/k/.config"
	kmake olddefconfig
	while IFS= read -r line; do
		grep -qxF -- "$line" "$out/k/.config" || {
			echo "the configuration dropped: $line" >&2
			return 1
		}
	done < <(grep '^CONFIG_' "$here/guest.config")
	grep -q 'CONFIG_LOCALVERSION="-fuse"' "$out/k/.config"
	grep -q '^# CONFIG_LOCALVERSION_AUTO is not set$' "$out/k/.config"
	grep -q '^CONFIG_FUSE_IO_URING=y$' "$out/k/.config"
	kmake bzImage
	cp "$out/k/arch/x86/boot/bzImage" "$out/dist/"
}

build() {
	local tree=$1 out=$2 ldd_out
	mkdir -p "$out/dist"
	gcc -std=c11 -O2 -Wall -Wextra -Werror -static -pthread \
		-o "$out/dist/work" "$here/work.c"
	ldd_out=$(ldd "$out/dist/work" 2>&1 || true)
	case $ldd_out in
	*"not a dynamic executable"*) ;;
	*)
		echo "work must be static" >&2
		echo "$ldd_out" >&2
		return 1
		;;
	esac
	libfuse_pack "$out"
	kernel_pack "$tree" "$out"
}

guest() {
	local dist=$1 out=$2 runs=${RUNS:-7} name lib fuse_lib
	mkdir -p "$out"
	stage=$(mktemp -d)
	trap 'rm -rf -- "$stage"' EXIT
	mkdir -p "$stage"/{bin,dev,proc,sys,tmp}
	install "$(command -v busybox)" "$stage/bin/busybox"
	for name in $(busybox --list | grep -vx busybox); do
		ln -s busybox "$stage/bin/$name"
	done
	install "$here/init.sh" "$stage/init"
	install "$dist/work" "$stage/bin/work"
	install "$dist/passthrough_hp" "$stage/bin/passthrough_hp"
	fuse_lib=$(echo "$dist"/libfuse3.so.*)
	[ -f "$fuse_lib" ]
	install -D "$fuse_lib" "$stage/lib/$(basename "$fuse_lib")"
	if ldd "$stage/bin/passthrough_hp" | grep -q 'not found'; then
		ldd "$stage/bin/passthrough_hp" >&2
		echo "passthrough_hp is missing a library" >&2
		return 1
	fi
	while read -r lib; do
		[ -n "$lib" ] || continue
		case $lib in
		"$stage"/*) continue ;;
		esac
		install -D "$lib" "$stage$lib"
	done < <(ldd "$stage/bin/passthrough_hp" | grep -o '/[^ ]*' || true)
	if ! find "$stage" -name 'libgcc_s.so.1' | grep -q .; then
		lib=$(ldconfig -p | awk '$1 == "libgcc_s.so.1" && /x86-64/ { path = $NF } END { print path }')
		[ -n "$lib" ]
		install -D "$lib" "$stage$lib"
	fi
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip) >"$out/initramfs.gz"
	# Each mode is at most five workloads of 8 seconds, plus the mount.
	timeout --kill-after=15 $((180 + runs * 140)) qemu-system-x86_64 \
		-accel kvm -cpu host -smp 4 -m 3G -display none -monitor none \
		-no-reboot -serial "file:$out/console.log" -serial "file:$out/records.jsonl" \
		-kernel "$dist/bzImage" -initrd "$out/initramfs.gz" \
		-append "console=ttyS0 panic=-1 loglevel=4 mitigations=off 8250.nr_uarts=2 possible_cpus=4 bench.runs=$runs" ||
		echo "qemu ended with $?" >&2
	grep -q '"kind":"end"' "$out/records.jsonl" || {
		[ -f "$out/console.log" ] && tail -n 40 "$out/console.log" >&2
		echo "the guest did not finish" >&2
		return 1
	}
}

case ${1:-} in
build) build "$2" "$3" ;;
guest) guest "$2" "$3" ;;
*)
	echo "usage: run.sh build TREE OUT | run.sh guest DIST OUT" >&2
	exit 2
	;;
esac
