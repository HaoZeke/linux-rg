#!/usr/bin/env bash
# Build the Linux 7.4 tree of TREE, boot it, and read /proc and run ps as root
# while the threads of an unprivileged program call landlock_restrict_self()
# with LANDLOCK_RESTRICT_SELF_TSYNC.
#
#   ci/landlock-tsync/run.sh TREE WORKDIR SRCDEST
#
# TREE is a checkout of this repository. One without patch 0074 fails: a
# reader of /proc/PID/stat waits there for as long as the call does.
#
# ACCEL=kvm (the default) uses /dev/kvm. ACCEL=tcg boots without it.
# BOOT_ONLY=1 boots the kernel that an earlier run left in WORKDIR.
# EXTRA_CONFIG=FILE adds a configuration, for example ci/kasan.config.
set -euo pipefail
export LC_ALL=C

usage='usage: ci/landlock-tsync/run.sh TREE WORKDIR SRCDEST'
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}"
work=$(cd -- "$2" && pwd)
mkdir -p -- "${3:?$usage}"
srcdest=$(cd -- "$3" && pwd)
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

for tool in busybox qemu-system-x86_64 cpio ps ldd; do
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

build_kernel() {
	local src config dropped
	local -a objects=( security/landlock/setup.o security/landlock/tsync.o )

	bash "$tree/scripts/linux-rg-ci-replay" "$srcdest" "$work/replay"
	src=$(printf '%s\n' "$work/replay"/linux-*)
	[[ -d $src ]] || die "no kernel tree in $work/replay"
	kmake() {
		make -C "$src" O="$work/build" ARCH=x86 -s -j"$(nproc)" "$@"
	}

	mkdir -p -- "$work/build"
	kmake defconfig kvm_guest.config
	for config in "$here/guest.config" ${EXTRA_CONFIG:+"$EXTRA_CONFIG"}; do
		cat -- "$config" >>"$work/build/.config"
	done
	kmake olddefconfig
	dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$work/build/.config" || true)
	[[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"

	# The files of the patch compile without a warning at W=1.
	kmake prepare
	rm -f -- "${objects[@]/#/$work/build/}"
	kmake W=1 "${objects[@]}" 2>&1 | tee "$work/w1.log"
	[[ ! -s $work/w1.log ]] || die "make W=1 ${objects[*]} printed something"
	echo "ok: make W=1 ${objects[*]} printed nothing"
	kmake bzImage

	# The kernel's own tests of the call, from the same tree.
	make -C "$src" O="$work/headers" ARCH=x86 -s headers
	gcc -O2 -static -I"$work/headers/usr/include" \
		-I"$src/tools/testing/selftests" -I"$src/tools/include" \
		-o "$work/tsync_test" \
		"$src/tools/testing/selftests/landlock/tsync_test.c" -lcap -lpthread
}

[[ -n ${BOOT_ONLY:-} ]] || build_kernel

stage=$work/stage
rm -rf -- "$stage"
mkdir -p -- "$stage"/{bin,dev,etc,proc,sys,tmp}
install -- "$(command -v busybox)" "$stage/bin/busybox"
for applet in sh mount cat chmod uname sleep poweroff; do
	ln -s busybox "$stage/bin/$applet"
done
# ps of procps with its libraries, because that is the program people run.
install -- "$(command -v ps)" "$stage/bin/ps"
ldd "$(command -v ps)" | grep -o '/[^ ]*' | while IFS= read -r lib; do
	install -D -- "$lib" "$stage$lib"
done
gcc -O2 -Wall -Wextra -Werror -static -pthread \
	-o "$stage/bin/tsync-probe" "$here/tsync-probe.c"
install -- "$work/tsync_test" "$stage/bin/tsync_test"
install -m755 -- "$here/init" "$stage/init"
(cd -- "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"

raw=$work/serial.raw
log=$work/serial.log
: >"$raw"
status=0
timeout --kill-after=10 "${TIMEOUT:-300}" qemu-system-x86_64 \
	"${qemu_cpu[@]}" -smp 4 -m 2G \
	-display none -monitor none -no-reboot -nic none \
	-serial "file:$raw" \
	-kernel "$work/build/arch/x86/boot/bzImage" -initrd "$work/initramfs.gz" \
	-append "console=ttyS0,115200 panic=1 oops=panic loglevel=5" || status=$?
tr -d '\r' <"$raw" >"$log"
sed -n '/^=== the guest/,$p' "$log"

grep -qx '=== done' "$log" || die "the guest did not finish (QEMU status $status), see $log"
grep -q '^Linux 7\.4\.' "$log" || die "the guest is not Linux 7.4, see $log"
if grep -q '^FAIL' "$log"; then
	die "a check failed, see $log"
fi
fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|Call Trace:'
if grep -qE "$fault" "$log"; then
	grep -nE -m 1 -A 40 "$fault" "$log" >&2
	die "the kernel reported a fault, see $log"
fi
echo "ok: no reader of /proc waits for landlock_restrict_self() with TSYNC"
