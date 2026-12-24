#!/usr/bin/env bash
# Compare transparent huge pages modes (always, madvise, and madvise with
# GLIBC_TUNABLES=glibc.malloc.hugetlb=1) on EESSI programs in KVM guests.
#
#   run.sh kernel TREE OUT  compile generic profile bzImage to OUT/linux-rg.bzImage
#   run.sh cache OUT        collect EESSI files into OUT/cvmfs.img
#   run.sh boots COUNT OUT  boot all three modes by turns, write OUT/records.jsonl
#
# TREE is what scripts/linux-rg-ci-replay leaves. The guest needs KVM,
# virtme-ng, and the CernVM-FS client with EESSI settings.
set -euo pipefail

here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd -- "$here/../.." && pwd)
mounted=/mnt/cvmfs-cache
# Pin a microarchitecture supported by every runner CPU.
export EESSI_ARCHDETECT_OPTIONS_OVERRIDE=x86_64/intel/haswell:x86_64/generic

kernel() {
	local tree=$1 out=$2 line
	cd -- "$tree"
	"$repo/scripts/linux-rg-configure" "$PWD" generic
	cat "$here/guest.config" >>.config
	echo 'CONFIG_LOCALVERSION="-thp"' >>.config
	make -s olddefconfig
	while IFS= read -r line; do
		grep -qxF -- "$line" .config || {
			echo "the configuration dropped: $line" >&2
			return 1
		}
	done < <(grep '^CONFIG_' "$here/guest.config")
	make -s -j"$(nproc)" bzImage
	mkdir -p "$out"
	cp arch/x86/boot/bzImage "$out/linux-rg.bzImage"
}

cache() {
	local out=$1 image=$1/cvmfs.img
	mkdir -p "$out/home"
	truncate -s 8G "$image"
	mkfs.ext4 -q "$image"
	sudo mkdir -p "$mounted"
	sudo mount -o loop "$image" "$mounted"
	sudo chown cvmfs: "$mounted"
	printf '%s\n' CVMFS_CLIENT_PROFILE=single CVMFS_HTTP_PROXY=DIRECT \
		CVMFS_CACHE_BASE="$mounted" CVMFS_QUOTA_LIMIT=7000 |
		sudo tee /etc/cvmfs/default.local >/dev/null
	sudo mkdir -p /cvmfs/software.eessi.io
	sudo mount -t cvmfs software.eessi.io /cvmfs/software.eessi.io
	export XDG_CACHE_HOME=$out/home
	"$here/load.sh" glibc
	"$here/load.sh" gromacs 200
	"$here/load.sh" scipy warm
	"$here/load.sh" scipy import
	sudo umount /cvmfs/software.eessi.io
	for _ in {1..20}; do
		if sudo umount "$mounted"; then break; fi
		sleep 1
	done
	if mountpoint -q "$mounted"; then return 1; fi
	# Exit status 1 means e2fsck fixed minor filesystem metadata.
	e2fsck -fy "$image" || [[ $? == 1 ]]
	resize2fs -M "$image"
	du -h "$image"
}

boots() {
	local count=$1 out=$2 round mode thp
	local -a order
	gcc -O2 -pthread -o "$out/frame" "$repo/bench/linux-rg-frame.c"
	gcc -O2 -Wall -Wextra -Werror -o "$out/frag" "$here/frag.c"
	: >"$out/records.jsonl"
	for ((round = 0; round < count; round++)); do
		case $((round % 3)) in
		0) order=(always madvise madvise-glibc) ;;
		1) order=(madvise madvise-glibc always) ;;
		2) order=(madvise-glibc always madvise) ;;
		esac
		for mode in "${order[@]}"; do
			if [[ $mode == always ]]; then
				thp=always
			else
				thp=madvise
			fi
			echo "round $round, $mode (transparent_hugepage=$thp)" >&2
			sudo chmod 666 /dev/kvm
			# Warm the cache image in host RAM so runner disk variance stays out.
			cat "$out/cvmfs.img" >/dev/null
			timeout 25m vng --run "$out/linux-rg.bzImage" --name thp \
				--cpus 4 --memory 8G --disable-microvm --rwdir "$out" \
				--append "transparent_hugepage=$thp" \
				--exec "$here/guest $mode $out" \
				--qemu-opts="-enable-kvm -cpu host" \
				--qemu-opts="-drive if=none,id=cvmfs,file=$out/cvmfs.img,format=raw,snapshot=on" \
				--qemu-opts="-device virtio-blk-pci,drive=cvmfs"
		done
	done
}

case ${1:-} in
kernel) kernel "$2" "$3" ;;
cache) cache "$2" ;;
boots) boots "$2" "$3" ;;
*)
	sed -n '5,7s/^# *//p' "${BASH_SOURCE[0]}" >&2
	exit 2
	;;
esac
