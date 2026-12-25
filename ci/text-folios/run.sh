#!/usr/bin/env bash
# Compare this kernel with and without 0037, which reads program text in 16K
# folios on Zen: folios behind mapped text, instruction TLB misses, and time.
#
#   run.sh kernel base|patched TREE OUT  compile OUT/SIDE.bzImage in a copy of TREE
#   run.sh disks OUT                     collect the programs in OUT/{ext4,btrfs}.img
#   run.sh boots COUNT OUT               boot both by turns, write OUT/records.jsonl
#   run.sh fill FOLDER                   collect the programs in FOLDER
#   run.sh host base|patched FOLDER OUT  measure the running kernel, add to OUT/records.jsonl
#
# TREE is what scripts/linux-rg-ci-replay leaves. 0037 is not in PKGBUILD, and
# patched adds it. The guest needs KVM, virtme-ng and virtiofsd. The programs are
# clang and libraries made from pages.S; CLANG names another clang.
#
# On a real machine, FOLDER is on the file system to measure, host needs root,
# and SIDE is the kernel that is booted. Boot both by turns, call host once for
# each boot, and read the result with report.py. It empties the page cache. The
# package with 0037 is LINUX_RG_TEST_PATCHES=patches/0037-x86-exec-folio-16k.patch makepkg.
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd -- "$here/../.." && pwd)
patch=$repo/patches/0037-x86-exec-folio-16k.patch

usage() {
	sed -n '5,9s/^# *//p' "${BASH_SOURCE[0]}" >&2
	exit 2
}

kernel() {
	local side=$1 tree=$2 out=$3 line
	[[ $side == base || $side == patched ]] || usage
	if grep -q exec_folio_order "$tree/arch/x86/include/asm/pgtable.h"; then
		echo "$tree has 0037 already" >&2
		return 1
	fi
	mkdir -p "$out"
	out=$(cd -- "$out" && pwd)
	rm -rf -- "$out/tree-$side"
	cp -a --reflink=auto -- "$tree" "$out/tree-$side"
	cd -- "$out/tree-$side"
	[[ $side == base ]] || patch -Np1 -F0 --batch --forward <"$patch"
	"$repo/scripts/linux-rg-configure" "$PWD" generic
	cat "$here/guest.config" >>.config
	echo "CONFIG_LOCALVERSION=\"-text-$side\"" >>.config
	make -s olddefconfig
	while IFS= read -r line; do
		grep -qxF -- "$line" .config || {
			echo "the configuration dropped: $line" >&2
			return 1
		}
	done < <(grep '^CONFIG_' "$here/guest.config")
	make -s -j"$(nproc)" bzImage
	cp arch/x86/boot/bzImage "$out/$side.bzImage"
}

# clang with the libraries it needs, a source file for it without includes, and
# libraries with 1, 8 and 32 MiB of text.
fill() {
	local folder=$1 clang pages
	# A machine that compiles through ccache has a link of that name before clang.
	clang=$(type -aP "${CLANG:-clang}" | xargs -r readlink -f | grep -vm1 '/ccache$') || {
		echo "there is no ${CLANG:-clang}" >&2
		return 1
	}
	mkdir -p "$folder"/{bin,lib}
	cp -L -- "$clang" "$folder/bin/clang"
	ldd "$clang" | awk '$2 == "=>" { print $3 }' | xargs cp -L -t "$folder/lib"
	"$clang" -E -o "$folder/input.i" "$here/text.c"
	for pages in 256 2048 8192; do
		gcc -shared -nostdlib -DPAGES="$pages" -o "$folder/lib/pages-$pages.so" "$here/pages.S"
	done
	gcc -O2 -Wall -Wextra -Werror -o "$folder/bin/text" "$here/text.c"
}

disks() {
	local out=$1
	mkdir -p "$out"
	fill "$out/files"
	rm -f "$out/ext4.img" "$out/btrfs.img"
	truncate -s 2G "$out/ext4.img" "$out/btrfs.img"
	mkfs.ext4 -q -d "$out/files" "$out/ext4.img"
	mkfs.btrfs -q --rootdir "$out/files" "$out/btrfs.img"
}

# QEMU gets one argument from each --qemu-opts.
boots() {
	local count=$1 out=$2 pair side fs order
	local -a options
	if [[ -z ${EMULATE:-} && ! (-r /dev/kvm && -w /dev/kvm) ]]; then
		echo "this user cannot open /dev/kvm" >&2
		return 1
	fi
	out=$(cd -- "$out" && pwd)
	options=(--qemu-opts="-enable-kvm -cpu host")
	# For a check of the harness without KVM, not for a measurement.
	[[ -z ${EMULATE:-} ]] || options=(--disable-kvm --qemu-opts="-cpu $EMULATE")
	for fs in ext4 btrfs; do
		options+=(
			--qemu-opts="-drive if=none,id=$fs,file=$out/$fs.img,format=raw,snapshot=on"
			--qemu-opts="-device virtio-blk-pci,drive=$fs,serial=$fs"
		)
	done
	: >"$out/records.jsonl"
	for ((pair = 0; pair < count; pair++)); do
		if ((pair % 2)); then order=(patched base); else order=(base patched); fi
		for side in "${order[@]}"; do
			echo "pair $pair, $side" >&2
			# The disks of the guest answer from the memory of the host.
			cat "$out/ext4.img" "$out/btrfs.img" >/dev/null
			timeout "${LIMIT:-20m}" vng --run "$out/$side.bzImage" --name text-folios \
				--cpus 4 --memory 6G --disable-microvm --rwdir "$out" \
				--exec "$here/measure guest $side $out" "${options[@]}"
		done
	done
}

case "${1:-} $#" in
"kernel 4") kernel "$2" "$3" "$4" ;;
"disks 2") disks "$2" ;;
"boots 3") boots "$2" "$3" ;;
"fill 2") fill "$2" ;;
"host 4") exec "$here/measure" host "$2" "$3" "$4" ;;
*) usage ;;
esac
