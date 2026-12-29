#!/usr/bin/env bash
# Build a kernel from TREE and wrap a CHOKe packet ring under QEMU.
#
#   ci/choke-ring-wrap/run.sh TREE WORKDIR
#   ci/choke-ring-wrap/run.sh --selftest
#
# TREE is a Linux tree. KERNEL=new is the tree with 0131. KERNEL=old is
# the same tree without it. The configuration is defconfig,
# kvm_guest.config and guest.config. WORKDIR keeps the build and
# serial.log. From the environment:
#
#   ACCEL   kvm when /dev/kvm exists, otherwise tcg. tcg uses thread=multi
#   CPU     host with kvm, qemu64 with tcg
#   SMP     2
#   MEM     2G
#   TIMEOUT of the guest, seconds, default 900. A timeout fails the run
#   LOG     WORKDIR/serial.log
#   IMAGE   boot this bzImage and do not build
#   BUILD_ONLY  1 does not start the guest
#   BOOT_ONLY   1 takes the kernel in WORKDIR, or IMAGE
#   CHECK_ONLY  1 reads LOG and does not build or boot. KERNEL selects
#               the verdict. TREE and WORKDIR are not used.
#
# An existing WORKDIR/build/.config is kept, so a second build of the
# same tree only recompiles what changed. Delete .config to configure
# again. The old kernel must wrap the ring (mask 7, head == tail, qlen
# above 0) and then deliver nothing. The new kernel must pack the ring
# (mask 15) and deliver every queued packet, including the anchor, with
# no KASAN or lockdep report.
set -euo pipefail

export KBUILD_BUILD_USER=linux-rg
export KBUILD_BUILD_HOST=archlinux
export SOURCE_DATE_EPOCH=1766880000
export KBUILD_BUILD_TIMESTAMP
KBUILD_BUILD_TIMESTAMP=$(date -Ru -d "@${SOURCE_DATE_EPOCH}")
export KBUILD_BUILD_TIMESTAMP

here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
kernel_kind=${KERNEL:-new}
fault='KASAN:|UBSAN:|Oops:|BUG:|INFO: (task|rcu|possible|trying to register non-static key|lockdep is turned off)|\] WARNING:|possible circular locking|suspicious RCU'

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

field() {
	local key=$1 line=$2 value

	value=$(sed -n "s/.* ${key}=\\([0-9][0-9]*\\).*/\\1/p" <<<"$line")
	if [[ -z $value ]]; then
		printf 'FAIL: missing %s in: %s\n' "$key" "$line" >&2
		return 1
	fi
	printf '%s' "$value"
}

check_log() {
	local log=$1 kind=$2 status=$3
	local result tag head tail qlen span mask limit matched live
	local delivered wrapped compress anchor steps count
	local result_at dump_at reason=''

	if [[ $status != 0 ]]; then
		printf 'FAIL: qemu exited %s (timeout is 124), see %s\n' "$status" "$log" >&2
		return 1
	fi
	if grep -q -E "$fault" "$log"; then
		grep -n -E -m 1 -A 20 "$fault" "$log" >&2 || true
		printf 'FAIL: the kernel reported a fault, see %s\n' "$log" >&2
		return 1
	fi
	if grep -q '^FAIL' "$log"; then
		printf 'FAIL: a check failed, see %s\n' "$log" >&2
		return 1
	fi
	grep -q '^choke-ring-wrap: kasan on$' "$log" || reason='kasan was off'
	grep -q '^choke-ring-wrap: lockdep on$' "$log" || reason='lockdep was off'
	grep -q '^choke-ring-wrap: debug_locks=1$' "$log" || reason='lockdep turned off during the run'
	grep -qx 'choke-ring-wrap: init 0 checks failed' "$log" || reason='the guest did not pass'
	if [[ -n $reason ]]; then
		printf 'FAIL: %s, see %s\n' "$reason" "$log" >&2
		return 1
	fi
	count=$(grep -c '^choke-ring-wrap: result ' "$log" || true)
	[[ $count -eq 1 ]] || {
		printf 'FAIL: the guest did not print one result line, see %s\n' "$log" >&2
		return 1
	}
	result=$(grep -m 1 '^choke-ring-wrap: result ' "$log")
	result_at=$(grep -n '^choke-ring-wrap: result ' "$log" | head -n 1 | cut -d: -f1)
	dump_at=$(grep -n '^=== dmesg$' "$log" | head -n 1 | cut -d: -f1 || true)
	[[ -n $dump_at && $result_at -lt $dump_at ]] || {
		printf 'FAIL: the result is not ahead of the dmesg dump, see %s\n' "$log" >&2
		return 1
	}
	tag=$(sed -n 's/^choke-ring-wrap: result kernel=\([a-z]*\).*/\1/p' <<<"$result")
	[[ $tag == "$kind" ]] || {
		printf 'FAIL: result kernel=%s, want %s: %s\n' "$tag" "$kind" "$result" >&2
		return 1
	}
	head=$(field head "$result") || return
	tail=$(field tail "$result") || return
	qlen=$(field qlen "$result") || return
	span=$(field span "$result") || return
	mask=$(field mask "$result") || return
	limit=$(field limit "$result") || return
	matched=$(field matched "$result") || return
	live=$(field live "$result") || return
	delivered=$(field delivered "$result") || return
	wrapped=$(field wrapped "$result") || return
	compress=$(field compress "$result") || return
	anchor=$(field anchor "$result") || return
	steps=$(field steps "$result") || return
	[[ $limit -eq 4 && $live -eq $qlen && $qlen -gt 0 && $qlen -le 4 ]] || {
		printf 'FAIL: queue shape is wrong: %s\n' "$result" >&2
		return 1
	}
	[[ $matched -ge 4 && $steps -ge 1 && $steps -le 1999 ]] || {
		printf 'FAIL: the run did not exercise interior matches: %s\n' "$result" >&2
		return 1
	}
	if [[ $kind == old ]]; then
		[[ $mask -eq 7 && $wrapped -eq 1 && $compress -eq 0 &&
			$head -eq "$tail" && $span -eq 0 &&
			$delivered -eq 0 && $anchor -eq 0 ]] || {
			printf 'FAIL: unpatched ring did not stall: %s\n' "$result" >&2
			return 1
		}
	else
		[[ $mask -eq 15 && $wrapped -eq 0 && $compress -eq 1 &&
			$head -ne "$tail" && $span -gt 0 &&
			$delivered -eq "$qlen" && $anchor -eq 1 ]] || {
			printf 'FAIL: patched ring did not deliver: %s\n' "$result" >&2
			return 1
		}
	fi
	echo "choke-ring-wrap guest: passed ($result)"
}

selftest() {
	local tmp bad st
	tmp=$(mktemp -d)
	gcc -O2 -Wall -Wextra -Werror -static -o "$tmp/console-drain" \
		"$here/console-drain.c"
	"$tmp/console-drain"
	gcc -O2 -Wall -Wextra -Werror -static -o "$tmp/choke-wrap" \
		"$here/choke-wrap.c"

	sample() {
		local kind=$1 rest=$2 dest=$3
		cat >"$dest" <<EOF
=== the guest
choke-ring-wrap: kasan on
choke-ring-wrap: lockdep on
choke-ring-wrap: result kernel=${kind} ${rest}
=== dmesg
choke-ring-wrap: debug_locks=1
choke-ring-wrap: init 0 checks failed
reboot: Power down
EOF
	}
	sample old 'head=0 tail=0 qlen=4 span=0 mask=7 limit=4 matched=6 live=4 delivered=0 wrapped=1 compress=0 anchor=0 steps=20' \
		"$tmp/old.log"
	sample new 'head=0 tail=4 qlen=4 span=4 mask=15 limit=4 matched=12 live=4 delivered=4 wrapped=0 compress=1 anchor=1 steps=41' \
		"$tmp/new.log"
	check_log "$tmp/old.log" old 0 >/dev/null
	check_log "$tmp/new.log" new 0 >/dev/null
	if check_log "$tmp/old.log" new 0 >/dev/null 2>&1; then
		die 'an unpatched log was accepted as patched'
	fi
	if check_log "$tmp/new.log" old 0 >/dev/null 2>&1; then
		die 'a patched log was accepted as unpatched'
	fi
	st=0
	timeout --kill-after=1 1 sleep 30 || st=$?
	[[ $st == 124 ]] || die "timeout returned $st, want 124"
	if check_log "$tmp/old.log" old "$st" >/dev/null 2>&1; then
		die 'a qemu timeout was accepted'
	fi
	bad=$tmp/kasan.log
	cp -- "$tmp/new.log" "$bad"
	printf 'KASAN: slab-out-of-bounds in choke_dequeue\n' >>"$bad"
	if check_log "$bad" new 0 >/dev/null 2>&1; then
		die 'a KASAN report was accepted'
	fi
	bad=$tmp/lockdep.log
	cp -- "$tmp/new.log" "$bad"
	printf 'possible circular locking dependency detected\n' >>"$bad"
	if check_log "$bad" new 0 >/dev/null 2>&1; then
		die 'a lockdep report was accepted'
	fi
	bad=$tmp/delivered.log
	sed 's/delivered=0/delivered=4/; s/anchor=0/anchor=1/' "$tmp/old.log" >"$bad"
	if check_log "$bad" old 0 >/dev/null 2>&1; then
		die 'a delivery on the unpatched kernel was accepted'
	fi
	bad=$tmp/stall.log
	sed 's/delivered=4/delivered=0/; s/anchor=1/anchor=0/' "$tmp/new.log" >"$bad"
	if check_log "$bad" new 0 >/dev/null 2>&1; then
		die 'a stall on the patched kernel was accepted'
	fi
	bad=$tmp/nowrap.log
	sed 's/wrapped=1/wrapped=0/' "$tmp/old.log" >"$bad"
	if check_log "$bad" old 0 >/dev/null 2>&1; then
		die 'a cleared wrap was accepted'
	fi
	bad=$tmp/nocompress.log
	sed 's/compress=1/compress=0/' "$tmp/new.log" >"$bad"
	if check_log "$bad" new 0 >/dev/null 2>&1; then
		die 'a cleared compress was accepted'
	fi
	bad=$tmp/guestfail.log
	cp -- "$tmp/old.log" "$bad"
	printf 'FAIL ring did not wrap or compress\n' >>"$bad"
	if check_log "$bad" old 0 >/dev/null 2>&1; then
		die 'a FAIL line was accepted'
	fi
	rm -rf -- "$tmp"
	echo 'choke-ring-wrap harness selftest: passed'
}

if [[ ${1:-} == --selftest ]]; then
	selftest
	exit 0
fi

case $kernel_kind in
new | old) ;;
*) die "KERNEL is new or old" ;;
esac

if [[ ${CHECK_ONLY:-} == 1 ]]; then
	log=${LOG:?LOG is required with CHECK_ONLY}
	check_log "$log" "$kernel_kind" 0
	exit 0
fi

if [[ -z ${ACCEL:-} ]]; then
	if [[ -e /dev/kvm ]]; then
		ACCEL=kvm
	else
		ACCEL=tcg
	fi
fi
case $ACCEL in
tcg | kvm) ;;
*) die "ACCEL is tcg or kvm" ;;
esac

if [[ -z ${CPU:-} ]]; then
	if [[ $ACCEL == kvm ]]; then
		CPU=host
	else
		CPU=qemu64
	fi
fi

usage='usage: ci/choke-ring-wrap/run.sh TREE WORKDIR'
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
log=${LOG:-$work/serial.log}

kmake() {
	make -C "$tree" O="$work/build" ARCH=x86 -j"${JOBS:-$(nproc)}" "$@"
}

build() {
	local config=$work/build/.config dropped
	if [[ ! -f $config ]]; then
		kmake defconfig kvm_guest.config
		cat -- "$here/guest.config" >>"$config"
		kmake olddefconfig
	fi
	dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$config" || true)
	[[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
	grep -qx 'CONFIG_KASAN=y' "$config" || die 'CONFIG_KASAN is off'
	grep -qx 'CONFIG_KASAN_GENERIC=y' "$config" || die 'generic KASAN is off'
	grep -qx 'CONFIG_KASAN_STACK=y' "$config" || die 'KASAN stack instrumentation is off'
	grep -qx 'CONFIG_PROVE_LOCKING=y' "$config" || die 'lockdep is off'
	grep -qx 'CONFIG_NET_SCH_CHOKE=y' "$config" || die 'CONFIG_NET_SCH_CHOKE is off'
	grep -qx 'CONFIG_NET_SCHED=y' "$config" || die 'CONFIG_NET_SCHED is off'
	grep -qx 'CONFIG_VETH=y' "$config" || die 'CONFIG_VETH is off'
	grep -qx 'CONFIG_INET=y' "$config" || die 'CONFIG_INET is off'
	grep -qx 'CONFIG_MODULES=y' "$config" || die 'CONFIG_MODULES is off'
	if grep -q '^CONFIG_MODULE_SIG=y' "$config"; then
		die 'module signatures are on'
	fi
	kmake bzImage
}

pack() {
	local name stage=$work/stage moddir=$work/kmod-build
	rm -rf -- "$stage" "$moddir"
	mkdir -p "$stage"/{bin,dev,proc,sys,tmp} "$moddir"
	for name in $(busybox --list); do
		ln -s busybox "$stage/bin/$name"
	done
	install "$(command -v busybox)" "$stage/bin/busybox"
	gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/choke-wrap" \
		"$here/choke-wrap.c"
	gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/console-drain" \
		"$here/console-drain.c"
	cp -- "$here/kmod/Kbuild" "$here/kmod/choke-ring.c" "$moddir/"
	# bzImage does not write Module.symvers. The out-of-tree module
	# needs the exported symbols from vmlinux.
	kmake modules
	kmake M="$moddir" modules
	install "$moddir/choke-ring.ko" "$stage/bin/choke-ring.ko"
	install "$here/init" "$stage/init"
	chmod 755 "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
	local append image accel cpu
	append="earlyprintk=serial,ttyS0,115200 console=ttyS0,115200"
	append+=" panic=1 oops=panic loglevel=7 tsc=reliable mitigations=off"
	append+=" choke.kernel=${kernel_kind}"
	accel=$ACCEL
	cpu=$CPU
	if [[ $accel == tcg ]]; then
		accel='tcg,thread=multi'
	fi
	if [[ -n ${IMAGE:-} ]]; then
		image=$IMAGE
	else
		image=$work/build/arch/x86/boot/bzImage
	fi
	[[ -f $image ]] || die "no kernel $image"
	: >"$work/serial.raw"
	timeout --kill-after=20 "${TIMEOUT:-900}" qemu-system-x86_64 \
		-accel "$accel" -cpu "$cpu" -smp "${SMP:-2}" -m "${MEM:-2G}" \
		-display none -monitor none -no-reboot -nic none \
		-serial "file:$work/serial.raw" \
		-kernel "$image" -initrd "$work/initramfs.gz" \
		-append "$append"
}

if [[ -z ${IMAGE:-} && -z ${BOOT_ONLY:-} ]]; then
	build
fi
[[ -z ${BUILD_ONLY:-} ]] || exit 0
pack
status=0
boot || status=$?
tr -d '\r' <"$work/serial.raw" >"$log"
rm -f -- "$work/serial.raw"
sed -n '/^=== the guest/,$p' "$log"
[[ $status -eq 0 ]] || die "qemu exited $status, see $log"
check_log "$log" "$kernel_kind" 0
