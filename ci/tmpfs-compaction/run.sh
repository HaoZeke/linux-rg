#!/usr/bin/env bash
# Compare tmpfs huge=advise with huge=within_size, and compaction
# proactiveness 20 with 0, in KVM guests.
#
#   run.sh kernel TREE OUT  compile generic profile bzImage to OUT/linux-rg.bzImage
#   run.sh boots COUNT OUT  boot both arms by turns, write OUT/records.jsonl
#
# TREE is what scripts/linux-rg-ci-replay leaves. The guest needs KVM and
# virtme-ng. The fragmentation helper and the frame probe are the programs
# the transparent huge pages study already runs.
set -euo pipefail

here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd -- "$here/../.." && pwd)

kernel() {
	local tree=$1 out=$2 line
	cd -- "$tree"
	"$repo/scripts/linux-rg-configure" "$PWD" generic
	cat "$here/guest.config" >>.config
	echo 'CONFIG_LOCALVERSION="-scratch"' >>.config
	make -s olddefconfig
	while IFS= read -r line; do
		grep -qxF -- "$line" .config || {
			echo "the configuration dropped: $line" >&2
			return 1
		}
	done < <(grep '^CONFIG_' "$here/guest.config")
	for line in CONFIG_TMPFS=y CONFIG_TRANSPARENT_HUGEPAGE=y CONFIG_COMPACTION=y CONFIG_MEMCG=y; do
		grep -qxF -- "$line" .config || {
			echo "the generic profile is missing $line" >&2
			return 1
		}
	done
	make -s -j"$(nproc)" bzImage
	mkdir -p "$out"
	cp arch/x86/boot/bzImage "$out/linux-rg.bzImage"
}

boot_one() {
	local round=$1 mode=$2 out=$3 append=""
	case $mode in
	advise | within_size) append="" ;;
	compact-20 | compact-0) append="transparent_hugepage=madvise" ;;
	*)
		echo "unknown mode: $mode" >&2
		return 1
		;;
	esac
	echo "round $round, $mode $(date -u '+%H:%M:%S')" >&2
	# udev takes this right back now and then.
	sudo chmod 666 /dev/kvm
	local -a cmd=(
		timeout 12m vng --run "$out/linux-rg.bzImage" --name scratch
		--cpus 4 --memory 8G --disable-microvm --rwdir "$out"
	)
	if [[ -n $append ]]; then
		cmd+=(--append "$append")
	fi
	cmd+=(
		--exec "$here/guest $mode $out $round"
		--qemu-opts="-enable-kvm -cpu host"
	)
	"${cmd[@]}"
}

boots() {
	local count=$1 out=$2 round mode
	local -a tmpfs_modes compact_modes
	if [[ ! $count =~ ^[0-9]+$ ]] || ((count < 1)); then
		echo "count must be a positive number" >&2
		return 1
	fi
	mkdir -p "$out"
	gcc -O2 -pthread -o "$out/frame" "$repo/bench/linux-rg-frame.c"
	gcc -O2 -Wall -Wextra -Werror -o "$out/frag" "$repo/ci/thp/frag.c"
	: >"$out/records.jsonl"
	for ((round = 0; round < count; round++)); do
		if ((round % 2 == 0)); then
			tmpfs_modes=(advise within_size)
			compact_modes=(compact-20 compact-0)
		else
			tmpfs_modes=(within_size advise)
			compact_modes=(compact-0 compact-20)
		fi
		if ((round % 4 < 2)); then
			for mode in "${tmpfs_modes[@]}"; do
				boot_one "$round" "$mode" "$out"
			done
			for mode in "${compact_modes[@]}"; do
				boot_one "$round" "$mode" "$out"
			done
		else
			for mode in "${compact_modes[@]}"; do
				boot_one "$round" "$mode" "$out"
			done
			for mode in "${tmpfs_modes[@]}"; do
				boot_one "$round" "$mode" "$out"
			done
		fi
	done
}

case ${1:-} in
kernel) kernel "$2" "$3" ;;
boots) boots "$2" "$3" ;;
*)
	sed -n '5,6s/^# *//p' "${BASH_SOURCE[0]}" >&2
	exit 2
	;;
esac
