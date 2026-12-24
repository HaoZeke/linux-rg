#!/usr/bin/env bash
# Arch's kernel against the generic profile of this package, in a virtual
# machine that works with programs from EESSI.
#
#   run.sh kernel arch|linux-rg TREE OUT  compile OUT/SIDE.bzImage
#   run.sh cache OUT                      collect in OUT/cvmfs.img what the guest reads
#   run.sh boots COUNT OUT                boot both by turns, write OUT/records.jsonl
#
# TREE is what scripts/linux-rg-ci-replay leaves. The guest needs KVM,
# virtme-ng, and the CernVM-FS client with EESSI's settings.
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd -- "$here/../.." && pwd)
mounted=/mnt/cvmfs-cache
# Every processor that GitHub has runs these binaries.
export EESSI_ARCHDETECT_OPTIONS_OVERRIDE=x86_64/intel/haswell:x86_64/generic

kernel() {
	local side=$1 out=$3 line i
	cd -- "$2"
	if [[ $side == arch ]]; then
		# shellcheck disable=SC1091
		source "$repo/PKGBUILD"
		for ((i = ${#_patches[@]} - 1; i >= 0; i--)); do
			patch -Rsp1 <"$repo/${_patches[i]}"
		done
		cp "$repo/config.x86_64" .config
	else
		"$repo/scripts/linux-rg-configure" "$PWD" generic
	fi
	cat "$here/guest.config" >>.config
	echo "CONFIG_LOCALVERSION=\"-$side\"" >>.config
	make -s olddefconfig
	while IFS= read -r line; do
		grep -qxF -- "$line" .config || {
			echo "the configuration dropped: $line" >&2
			return 1
		}
	done < <(grep '^CONFIG_' "$here/guest.config")
	make -s -j"$(nproc)" bzImage
	mkdir -p "$out"
	cp arch/x86/boot/bzImage "$out/$side.bzImage"
}

cache() {
	local image=$1/cvmfs.img
	mkdir -p "$1/home"
	truncate -s 8G "$image"
	mkfs.ext4 -q "$image"
	sudo mkdir -p "$mounted"
	sudo mount -o loop "$image" "$mounted"
	sudo chown cvmfs: "$mounted"
	# EESSI's settings take the servers of its content network for DIRECT only.
	printf '%s\n' CVMFS_CLIENT_PROFILE=single CVMFS_HTTP_PROXY=DIRECT \
		CVMFS_CACHE_BASE="$mounted" CVMFS_QUOTA_LIMIT=7000 |
		sudo tee /etc/cvmfs/default.local
	sudo mkdir -p /cvmfs/software.eessi.io
	sudo mount -t cvmfs software.eessi.io /cvmfs/software.eessi.io
	export XDG_CACHE_HOME=$1/home
	"$repo/scripts/linux-rg-eessi-load" gromacs 1000
	"$repo/scripts/linux-rg-eessi-load" import
	sudo umount /cvmfs/software.eessi.io
	# The client ends a moment after its mount.
	for _ in {1..20}; do
		if sudo umount "$mounted"; then break; fi
		sleep 1
	done
	if mountpoint -q "$mounted"; then return 1; fi
	# 1: it repaired something, for example the time of the last mount.
	e2fsck -fy "$image" || [[ $? == 1 ]]
	resize2fs -M "$image"
	du -h "$image"
}

boots() {
	local count=$1 out=$2 pair side order
	gcc -O2 -pthread -o "$out/frame" "$repo/bench/linux-rg-frame.c"
	: >"$out/records.jsonl"
	for ((pair = 0; pair < count; pair++)); do
		if ((pair % 2)); then order=(linux-rg arch); else order=(arch linux-rg); fi
		for side in "${order[@]}"; do
			echo "pair $pair, $side" >&2
			# udev takes this right back now and then.
			sudo chmod 666 /dev/kvm
			# The guest's disk answers from the memory of the host, so the disk
			# of a rented machine is no part of the result.
			cat "$out/cvmfs.img" >/dev/null
			timeout 30m vng --run "$out/$side.bzImage" --name compare \
				--cpus 4 --memory 8G --disable-microvm --rwdir "$out" \
				--exec "$here/guest $side $out" \
				--qemu-opts="-enable-kvm -cpu host" \
				--qemu-opts="-drive if=none,id=cvmfs,file=$out/cvmfs.img,format=raw,snapshot=on" \
				--qemu-opts="-device virtio-blk-pci,drive=cvmfs"
		done
	done
}

case ${1:-} in
kernel) kernel "$2" "$3" "$4" ;;
cache) cache "$2" ;;
boots) boots "$2" "$3" ;;
*)
	sed -n '5,7s/^# *//p' "${BASH_SOURCE[0]}" >&2
	exit 2
	;;
esac
