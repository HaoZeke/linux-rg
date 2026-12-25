#!/usr/bin/env bash
# Replay TREE with patch -Np1 -F0, boot a 512 MiB KVM guest, and run the
# 176-cgroup file-cache workload. The guest applies TREE's
# 50-linux-rg-mglru.conf when that file exists.
#
#   ci/mglru-ttl/run.sh TREE WORKDIR SRCDEST DISK
set -euo pipefail

harness=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
tree=$(cd -- "${1:?usage: ci/mglru-ttl/run.sh TREE WORKDIR SRCDEST DISK}" && pwd)
work=$(mkdir -p -- "${2:?}" && cd -- "$2" && pwd)
srcdest=${3:?}
disk=${4:?}

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

# The download and the unique-context audit. The boot below applies again
# with -F0, which is what PKGBUILD prepare() uses.
"$tree/scripts/linux-rg-ci-replay" "$srcdest" "$work/replay"
rm -rf -- "$work/replay"

# shellcheck disable=SC1091
source "$tree/PKGBUILD"
kver=${pkgver%.arch*}
src=$work/linux-$kver
rm -rf -- "$src"
mkdir -p -- "$work"
tar -C "$work" -xf "$srcdest/linux-${kver}.tar.xz"
cd -- "$src"
for src_patch in "${_patches[@]}"; do
	echo "Applying patch $src_patch..."
	patch -Np1 -F0 --batch --forward <"$tree/$src_patch" \
		|| die "failed to apply $src_patch"
done

kmake() {
	make -C "$src" O="$work/build" ARCH=x86 -j"$(nproc)" "$@"
}

kmake defconfig kvm_guest.config
cat -- "$harness/ci/mglru-ttl/guest.config" >>"$work/build/.config"
kmake olddefconfig
dropped=$(grep '^CONFIG_' "$harness/ci/mglru-ttl/guest.config" | grep -vxFf "$work/build/.config" || true)
[[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
kmake bzImage
cd -- "$work"
cp -- "$work/build/arch/x86/boot/bzImage" "$work/bzImage"
rm -rf -- "$src" "$work/build"

if [[ ! -s $disk ]]; then
	truncate -s 900M "$disk"
	mkfs.ext4 -F -L mglru "$disk"
	mnt=$(mktemp -d)
	sudo mount -o loop "$disk" "$mnt"
	sudo dd if=/dev/zero of="$mnt/blob" bs=1M count=704 status=none
	sudo umount "$mnt"
	rmdir "$mnt"
fi

stage=$work/stage
rm -rf -- "$stage"
mkdir -p "$stage"/{bin,dev,proc,sys,tmp,mnt,usr/lib/tmpfiles.d}
for name in $(busybox --list); do
	ln -s busybox "$stage/bin/$name"
done
install "$(command -v busybox)" "$stage/bin/busybox"
install "$harness/ci/mglru-ttl/init" "$stage/init"
install "$harness/ci/mglru-ttl/apply-tmpfiles.sh" "$stage/apply-tmpfiles.sh"
if [[ -f $tree/50-linux-rg-mglru.conf ]]; then
	argument=$(awk '$1 == "w" { print $7 }' "$tree/50-linux-rg-mglru.conf")
	[[ $argument == 1000 ]] || die "tmpfiles argument is ${argument:-empty}"
	install -m644 "$tree/50-linux-rg-mglru.conf" \
		"$stage/usr/lib/tmpfiles.d/50-linux-rg-mglru.conf"
	want=1000
else
	want=0
fi
(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip) >"$work/initramfs.gz"

raw=$work/serial.raw
log=$work/serial.log
: >"$raw"
status=0
timeout --kill-after=10 "${TIMEOUT:-240}" qemu-system-x86_64 \
	-accel kvm -cpu host -smp 2 -m 512 \
	-display none -monitor none -no-reboot \
	-serial "file:$raw" \
	-kernel "$work/bzImage" \
	-initrd "$work/initramfs.gz" \
	-drive "file=${disk},format=raw,if=virtio,readonly=on" \
	-append "console=ttyS0 panic=1 oops=panic" || status=$?
tr -d '\r' <"$raw" >"$log"
grep '^mglru-ttl:' "$log" || true

fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|Call Trace:'
if grep -qE "$fault" "$log"; then
	grep -nE -m 1 -A 40 "$fault" "$log" >&2
	die "the kernel reported a fault, see $log"
fi

mapfile -t ttls < <(sed -n 's/^mglru-ttl: min_ttl_ms=//p' "$log")
groups=$(sed -n 's/^mglru-ttl: groups=//p' "$log")
oom=$(sed -n 's/^mglru-ttl: oom_kill=//p' "$log")
kswapd=$(sed -n 's/^mglru-ttl: pgsteal_kswapd=//p' "$log")
direct=$(sed -n 's/^mglru-ttl: pgsteal_direct=//p' "$log")
if [[ ${#ttls[@]} -ne 2 || ${ttls[0]} != "$want" || ${ttls[1]} != "$want" ]]; then
	tail -n 40 "$log" >&2
	die "min_ttl_ms is ${ttls[*]:-missing}, want $want twice (QEMU status $status)"
fi
if [[ $groups != 176 || $oom != 0 ]]; then
	tail -n 40 "$log" >&2
	die "workload groups=${groups:-missing} oom_kill=${oom:-missing}"
fi
if [[ -z $kswapd || -z $direct || $((kswapd + direct)) -le 0 ]]; then
	tail -n 40 "$log" >&2
	die "the workload reclaimed no pages"
fi
echo "ok: min_ttl_ms=$want groups=$groups oom_kill=$oom pgsteal_kswapd=$kswapd pgsteal_direct=$direct"
