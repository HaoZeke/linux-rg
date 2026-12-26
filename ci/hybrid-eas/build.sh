#!/usr/bin/env bash
# Build the kernel of the series plus mock-hybrid-cpu.patch, and the initramfs
# of the guest.
#
#   ci/hybrid-eas/build.sh TREE WORKDIR SRCDEST
#
# TREE is a checkout of this repository, and SRCDEST keeps the Linux tarball.
# WORKDIR gets build/ and initramfs.gz.
set -euo pipefail
export LC_ALL=C

usage='usage: ci/hybrid-eas/build.sh TREE WORKDIR SRCDEST'
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build" "${3:?$usage}"
work=$(cd -- "$2" && pwd)
srcdest=$(cd -- "$3" && pwd)
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

for tool in busybox cpio gcc patch; do
	command -v "$tool" >/dev/null || die "$tool is missing"
done

bash "$tree/scripts/linux-rg-ci-replay" "$srcdest" "$work/replay"
src=$(printf '%s\n' "$work/replay"/linux-*)
[[ -d $src ]] || die "no kernel tree in $work/replay"
patch -d "$src" -Np1 -F0 <"$here/mock-hybrid-cpu.patch"

kmake() {
	make -C "$src" O="$work/build" ARCH=x86 -s -j"$(nproc)" "$@"
}

kmake defconfig kvm_guest.config
cat -- "$here/guest.config" >>"$work/build/.config"
kmake olddefconfig
dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$work/build/.config" || true)
[[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
kmake bzImage

stage=$work/stage
rm -rf -- "$stage"
mkdir -p -- "$stage"/{bin,dev,proc,sys}
for applet in $(busybox --list); do
	ln -s busybox "$stage/bin/$applet"
done
install -- "$(command -v busybox)" "$stage/bin/busybox"
gcc -O2 -Wall -Wextra -Werror -pthread -static -o "$stage/bin/wakeup-bench" "$here/wakeup-bench.c"
install -m755 -- "$here/init" "$stage/init"
(cd -- "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
