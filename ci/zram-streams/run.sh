#!/usr/bin/env bash
# Boot Linux 7.4 with the patches of this tree and test zram: every
# compression backend, dictionaries, recompression, writeback until the
# backing device is full, and CPU hotplug under load. A second kernel with
# KASAN and lockdep runs the same checks. Then measure read latency beside
# writers and the time of writeback, with patch 0086 and without it.
#
#   ci/zram-streams/run.sh TREE WORKDIR SRCDEST
#
# ACCEL=kvm (the default) uses /dev/kvm. ACCEL=tcg boots without it.
# RUNS is the number of boots of each kernel for the measurement, 5 by
# default, in turns. 0 leaves the measurement out. DEBUG_KERNEL=0 leaves the
# second kernel out. GUEST_ARGS is added to the command line of the
# measurement, for example "zs.seconds=5". TIMEOUT is the limit for one boot
# in seconds, 900 with KVM and 3600 without by default.
set -euo pipefail
export LC_ALL=C

usage='usage: ci/zram-streams/run.sh TREE WORKDIR SRCDEST'
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}" "${3:?$usage}"
work=$(cd -- "$2" && pwd)
srcdest=$(cd -- "$3" && pwd)
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
patch=0086-zram-75-split-streams-writeback-cursor.patch
runs=${RUNS:-5}
cpus=$(nproc)
(( cpus <= 8 )) || cpus=8

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

for tool in busybox qemu-system-x86_64 cpio gcc python3; do
	command -v "$tool" >/dev/null || die "$tool is missing"
done
case ${ACCEL:-kvm} in
kvm)
	[[ -e /dev/kvm ]] || die "this run needs /dev/kvm"
	qemu_cpu=( -accel kvm -cpu host )
	limit=${TIMEOUT:-900}
	;;
tcg)
	qemu_cpu=( -accel "tcg,thread=multi" -cpu max )
	limit=${TIMEOUT:-3600}
	;;
*)
	die "ACCEL must be kvm or tcg"
	;;
esac

if [[ ! -e $work/replay/ready ]]; then
	bash "$tree/scripts/linux-rg-ci-replay" "$srcdest" "$work/replay"
	touch "$work/replay/ready"
fi
after=$(printf '%s\n' "$work/replay"/linux-*)
[[ -d $after ]] || die "no kernel tree in $work/replay"
before=$work/before-src
if (( runs > 0 )) && [[ ! -e $work/before-ready ]]; then
	rm -rf -- "$before"
	cp -a -- "$after" "$before"
	patch -d "$before" -Rp1 -F0 --batch --quiet <"$tree/$patch"
	touch "$work/before-ready"
fi

# build SOURCE NAME CONFIG...
build() {
	local src=$1 out=$work/build-$2 names dropped
	shift 2
	mkdir -p -- "$out"
	make -C "$src" O="$out" ARCH=x86 -s defconfig kvm_guest.config
	# A symbol that is set twice makes olddefconfig print a warning.
	names=$(sed -nE 's/^(# )?(CONFIG_[A-Z0-9_]+)[= ].*/\2/p' "$@")
	mv -- "$out/.config" "$out/.config.default"
	grep -vwF -- "$names" "$out/.config.default" >"$out/.config"
	cat -- "$@" >>"$out/.config"
	make -C "$src" O="$out" ARCH=x86 -s olddefconfig
	dropped=$(cat -- "$@" | grep '^CONFIG_' | grep -vxFf "$out/.config" || true)
	[[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
	make -C "$src" O="$out" ARCH=x86 -s -j"$(nproc)" bzImage
}

build "$after" after "$here/guest.config"
(( runs == 0 )) || build "$before" before "$here/guest.config"
[[ ${DEBUG_KERNEL:-1} == 0 ]] ||
	build "$after" debug "$here/guest.config" "$here/debug.config"

stage=$work/stage
rm -rf -- "$stage"
mkdir -p -- "$stage"/{bin,dev,proc,sys,tmp}
install -- "$(command -v busybox)" "$stage/bin/busybox"
for applet in awk cat echo grep kill losetup mount poweroff rm sh sleep truncate; do
	ln -s busybox "$stage/bin/$applet"
done
gcc -O2 -Wall -Wextra -Werror -pthread -static -o "$stage/bin/zram-io" "$here/zram-io.c"
install -m755 -- "$here/init" "$stage/init"
(cd -- "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"

fault='WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu|possible)|Call Trace:|zram: .*(fail|Can.t)'

# boot KERNEL TAG MEMORY ARGUMENTS
boot() {
	local kernel=$1 tag=$2 mem=$3 args=$4 raw=$work/$2.raw log=$work/$2.log status=0
	: >"$raw"
	timeout --kill-after=10 "$limit" qemu-system-x86_64 \
		"${qemu_cpu[@]}" -smp "$cpus" -m "$mem" \
		-display none -monitor none -no-reboot -nic none \
		-serial "file:$raw" \
		-kernel "$work/build-$kernel/arch/x86/boot/bzImage" \
		-initrd "$work/initramfs.gz" \
		-append "console=ttyS0,115200 panic=1 oops=panic loglevel=5 $args" || status=$?
	tr -d '\r' <"$raw" >"$log"
	printf '=== %s: kernel %s, %s ===\n' "$tag" "$kernel" "$args"
	grep '^zs: ' "$log" || true
	# The notice of a CPU mitigation has "WARNING: See" and a link in it.
	grep -v 'admin-guide/hw-vuln/' "$log" >"$work/$tag.faults"
	if grep -qE "$fault" "$work/$tag.faults"; then
		grep -nE -m 1 -A 40 "$fault" "$work/$tag.faults" >&2
		die "kernel fault in $tag, see $log"
	fi
	grep -q '^zs: version Linux version 7\.4' "$log" ||
		die "the guest of $tag is not Linux 7.4 (QEMU status $status)"
	! grep -q '^zs: FAIL' "$log" || die "a check failed in $tag, see $log"
	grep -qx 'zs: ok' "$log" || die "$tag did not finish (QEMU status $status)"
}

boot after check 2G zs.stage=check
[[ ${DEBUG_KERNEL:-1} == 0 ]] || boot debug check-debug 3G zs.stage=check
(( runs > 0 )) || exit 0
rm -f -- "$work"/before-*.log "$work"/after-*.log

for (( run = 1; run <= runs; run++ )); do
	order=(before after)
	(( run % 2 )) || order=(after before)
	for kernel in "${order[@]}"; do
		boot "$kernel" "$kernel-$run" 6G "zs.stage=measure ${GUEST_ARGS:-}"
	done
done
python3 "$here/report.py" "$work"/before-*.log "$work"/after-*.log | tee "$work/report.txt"
