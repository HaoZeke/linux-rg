#!/usr/bin/env bash
# Build the patched Linux 7.4 tree, boot it with two NUMA nodes, and use and
# misuse slab objects there.
#
#   ci/slab-canary/run.sh TREE WORKDIR SRCDEST
#
# CANARY=y (the default) builds with CONFIG_SLAB_CANARY and expects a BUG for
# each misuse. CANARY=n builds without it and expects what Linux 7.4 does. That
# also works for a TREE that does not have the patch. CANARY=kasan builds with
# the option and with KASAN, and only uses the objects.
# ACCEL=kvm (the default) uses /dev/kvm. ACCEL=tcg boots without it.
set -euo pipefail
export LC_ALL=C

usage='usage: ci/slab-canary/run.sh TREE WORKDIR SRCDEST'
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}"
work=$(cd -- "$2" && pwd)
mkdir -p -- "${3:?$usage}"
srcdest=$(cd -- "$3" && pwd)
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
canary=${CANARY:-y}

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

[[ $canary == @(y|n|kasan) ]] || die "CANARY must be y, n or kasan"
for tool in busybox qemu-system-x86_64 cpio; do
	command -v "$tool" >/dev/null || die "$tool is missing"
done
case ${ACCEL:-kvm} in
kvm)
	[[ -e /dev/kvm ]] || die "this run needs /dev/kvm"
	qemu_cpu=( -accel kvm -cpu host )
	;;
tcg)
	qemu_cpu=( -accel tcg -cpu max )
	;;
*)
	die "ACCEL must be kvm or tcg"
	;;
esac

bash "$tree/scripts/linux-rg-ci-replay" "$srcdest" "$work/replay"
src=$(printf '%s\n' "$work/replay"/linux-*)
[[ -d $src ]] || die "no kernel tree in $work/replay"

kmake() {
	make -C "$src" O="$work/build" ARCH=x86 -s -j"$(nproc)" "$@"
}

mkdir -p -- "$work/build" "$work/module"
cp -- "$here/guest.config" "$work/wanted.config"
[[ $canary == n ]] || echo CONFIG_SLAB_CANARY=y >>"$work/wanted.config"
[[ $canary != kasan ]] || printf '%s\n' CONFIG_KASAN=y CONFIG_KASAN_GENERIC=y \
	CONFIG_SLUB_RCU_DEBUG=y >>"$work/wanted.config"
kmake defconfig kvm_guest.config
cat -- "$work/wanted.config" >>"$work/build/.config"
kmake olddefconfig
dropped=$(grep '^CONFIG_' "$work/wanted.config" | grep -vxFf "$work/build/.config" || true)
[[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"

# The files of the patch compile without a warning at W=1.
kmake prepare
objects=( mm/slab_common.o mm/slub.o )
[[ $canary != kasan ]] || objects+=( mm/kasan/generic.o )
rm -f -- "${objects[@]/#/$work/build/}"
kmake W=1 "${objects[@]}" 2>&1 | tee "$work/w1.log"
[[ ! -s $work/w1.log ]] || die "make W=1 ${objects[*]} printed something"
echo "ok: make W=1 ${objects[*]} printed nothing"
kmake bzImage modules
cp -- "$here"/module/{Kbuild,slab-canary-test.c} "$work/module/"
kmake M="$work/module" W=1 modules

stage=$work/stage
rm -rf -- "$stage"
mkdir -p -- "$stage"/{bin,dev,proc,sys}
install -- "$(command -v busybox)" "$stage/bin/busybox"
for applet in sh mount cat echo grep tr insmod poweroff taskset; do
	ln -s busybox "$stage/bin/$applet"
done
install -m644 -- "$work/module/slab-canary-test.ko" "$stage/"
install -m755 -- "$here/init" "$stage/init"
(cd -- "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"

# boot NAME CASES [PARAMETER...]: the serial console goes to NAME.log, and
# check.sh knows what NAME has to print.
boot() {
	local name=$1 cases=$2 status=0 log=$work/$1.log
	shift 2
	: >"$work/$name.raw"
	timeout --kill-after=10 "${TIMEOUT:-600}" qemu-system-x86_64 \
		"${qemu_cpu[@]}" -smp 4,sockets=2,cores=2 -m 2G \
		-object memory-backend-ram,id=m0,size=1G \
		-object memory-backend-ram,id=m1,size=1G \
		-numa node,nodeid=0,cpus=0-1,memdev=m0 \
		-numa node,nodeid=1,cpus=2-3,memdev=m1 \
		-display none -monitor none -no-reboot -nic none \
		-serial "file:$work/$name.raw" \
		-kernel "$work/build/arch/x86/boot/bzImage" -initrd "$work/initramfs.gz" \
		-append "console=ttyS0,115200 panic=1 loglevel=7 printk.devkmsg=on cases=$cases $*" || status=$?
	tr -d '\r' <"$work/$name.raw" >"$log"
	grep -E 'guest: |slab-canary: |SLUB: |kernel BUG at|slub_test' "$log" || true
	echo "QEMU ended with status $status"
	bash "$here/check.sh" "$name" "$log"
}

use=rcu,bulk-failure,stress
misuse=overflow,late-overflow,usercopy,double-free,free-page,wrong-cache

case $canary in
n)
	boot stock "words,ksize,$use,zero-byte,$misuse"
	exit
	;;
kasan)
	# SLUB clears an object and what is behind it when it frees the object.
	boot kasan "$use" init_on_free=1
	exit
	;;
esac
boot canary "words,ksize,$use,zero-byte,$misuse"
# The debugging of SLUB puts its own data behind the canary. slab_merge would
# move the canaries of a cache that is in use.
boot debug "ksize,$use" slab_debug=FZPU slab_merge
