#!/usr/bin/env bash
# Boot a Linux 7.4 guest with the seat transparent-hugepage policy and
# apply 50-linux-rg-mthp.conf with systemd-tmpfiles --create.
#
#   ci/mthp-madvise/run.sh TREE WORKDIR SRCDEST
#
# ACCEL=kvm (the default) uses /dev/kvm. ACCEL=tcg boots without it.
set -euo pipefail
export LC_ALL=C

usage='usage: ci/mthp-madvise/run.sh TREE WORKDIR SRCDEST'
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}"
work=$(cd -- "$2" && pwd)
mkdir -p -- "${3:?$usage}"
srcdest=$(cd -- "$3" && pwd)
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
stage=

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

[[ -f $tree/50-linux-rg-mthp.conf ]] || die "missing 50-linux-rg-mthp.conf"
command -v systemd-tmpfiles >/dev/null || die "systemd-tmpfiles is missing"
command -v busybox >/dev/null || die "busybox is missing"
command -v qemu-system-x86_64 >/dev/null || die "qemu-system-x86_64 is missing"

accel=${ACCEL:-kvm}
case $accel in
kvm)
	[[ -e /dev/kvm ]] || die "this run needs /dev/kvm"
	qemu_cpu=( -accel kvm -cpu max )
	;;
tcg)
	qemu_cpu=( -accel tcg -cpu qemu64 )
	;;
*)
	die "ACCEL must be kvm or tcg"
	;;
esac

bash "$tree/scripts/linux-rg-ci-replay" "$srcdest" "$work/replay"
src=$(printf '%s\n' "$work/replay"/linux-* )
[[ -d $src ]] || die "no kernel tree in $work/replay"

kmake() {
	make -C "$src" O="$work/build" ARCH=x86 -s -j"$(nproc)" "$@"
}

mkdir -p -- "$work/build"
kmake defconfig kvm_guest.config
cat -- "$here/guest.config" >>"$work/build/.config"
kmake olddefconfig
dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$work/build/.config" || true)
[[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
grep -qx 'CONFIG_TRANSPARENT_HUGEPAGE_MADVISE=y' "$work/build/.config" \
	|| die "seat THP default is not madvise"
if grep -qx 'CONFIG_TRANSPARENT_HUGEPAGE_ALWAYS=y' "$work/build/.config"; then
	die "ALWAYS is still selected"
fi
if grep -qx 'CONFIG_DEBUG_INFO_BTF=y' "$work/build/.config"; then
	die "BTF was enabled"
fi
kmake bzImage
[[ -f $work/build/arch/x86/boot/bzImage ]] || die "the kernel did not build"
cp -- "$work/build/arch/x86/boot/bzImage" "$work/bzImage"

add_bin() {
	local from=$1 dest=$2 lib
	install -D -- "$from" "$dest"
	{ ldd "$from" || true; } | grep -o '/[^ ]*' | while read -r lib; do
		install -D -- "$lib" "$stage$lib"
	done
}

stage=$work/stage
rm -rf -- "$stage"
mkdir -p -- "$stage"/{bin,dev,proc,sys,tmp,run,usr/bin,usr/lib/tmpfiles.d,etc}
bb=$(command -v busybox)
for applet in $($bb --list); do
	ln -sf busybox "$stage/bin/$applet"
done
install -- "$bb" "$stage/bin/busybox"
add_bin "$(command -v systemd-tmpfiles)" "$stage/usr/bin/systemd-tmpfiles"
if [[ -e /lib/x86_64-linux-gnu/libnss_files.so.2 ]]; then
	install -D -- /lib/x86_64-linux-gnu/libnss_files.so.2 \
		"$stage/lib/x86_64-linux-gnu/libnss_files.so.2"
fi
printf '%s\n' 'passwd: files' 'group: files' >"$stage/etc/nsswitch.conf"
printf '%s\n' 'root:x:0:0:root:/root:/bin/sh' >"$stage/etc/passwd"
printf '%s\n' 'root:x:0:' >"$stage/etc/group"
install -m644 -- "$tree/50-linux-rg-mthp.conf" \
	"$stage/usr/lib/tmpfiles.d/50-linux-rg-mthp.conf"
install -m755 -- "$here/init" "$stage/init"
(cd -- "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"

raw=$work/serial.raw
log=$work/serial.log
: >"$raw"
status=0
# hugepage_init() drops the configured policy when RAM is under 512 MiB.
# One gigabyte keeps the seat madvise default.
timeout --kill-after=10 "${TIMEOUT:-180}" qemu-system-x86_64 \
	"${qemu_cpu[@]}" -smp 2 -m "${MEMORY:-1G}" \
	-display none -monitor none -no-reboot -nic none \
	-serial "file:$raw" \
	-kernel "$work/bzImage" -initrd "$work/initramfs.gz" \
	-append "console=ttyS0,115200 panic=1 oops=panic loglevel=5" || status=$?
tr -d '\r' <"$raw" >"$log"
grep '^mthp:' "$log" || true

fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|Call Trace:'
if grep -qE "$fault" "$log"; then
	grep -nE -m 1 -A 40 "$fault" "$log" >&2
	die "the kernel reported a fault, see $log"
fi

grep -q 'mthp: version Linux version 7\.4\.' "$log" \
	|| die "the guest is not Linux 7.4 (QEMU status $status)"
grep -qx 'mthp: tmpfiles_status 0' "$log" \
	|| die "systemd-tmpfiles did not exit 0 (QEMU status $status)"
grep -qx 'mthp: ok' "$log" || die "the guest did not finish (QEMU status $status)"

order_line() {
	local phase=$1 size=$2
	sed -n "s/^mthp: ${phase} hugepages-${size}kB\\/enabled //p" "$log"
}

top_line() {
	sed -n "s/^mthp: ${1} enabled //p" "$log"
}

expect_order() {
	local phase=$1 size=$2 want=$3 got
	got=$(order_line "$phase" "$size")
	[[ $got == "$want" ]] || die "hugepages-${size}kB ${phase} is ${got:-missing}, want ${want}"
}

never='always inherit madvise [never]'
small='always inherit [madvise] never'
# Linux 7.4 leaves the PMD order at inherit. With MADVISE that is the
# top-level madvise policy. The conf does not write this node.
pmd='always [inherit] madvise never'
global='always [madvise] never'

for size in 16 32 64 128 256 512 1024; do
	expect_order before "$size" "$never"
done
expect_order before 2048 "$pmd"
[[ $(top_line before) == "$global" ]] || die "top-level enabled before is $(top_line before)"

for size in 16 32 64; do
	expect_order after "$size" "$small"
done
for size in 128 256 512 1024; do
	expect_order after "$size" "$never"
done
expect_order after 2048 "$pmd"
[[ $(top_line after) == "$global" ]] || die "top-level enabled after is $(top_line after)"

echo "ok: 16K 32K 64K madvise, 2048K still inherit of madvise, larger orders never"
