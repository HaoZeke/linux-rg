#!/usr/bin/env bash
# Boot a kernel from TREE with vm.defrag_mode and read the bulk and capture probe.
#
#   ci/defrag-mode/run.sh TREE WORKDIR
#   ci/defrag-mode/run.sh --selftest
#
# TREE is a Linux tree. KERNEL=new is the tree with 0156. KERNEL=old is
# the same tree without it. Both builds also get probe.hook.patch, which
# adds /proc/defrag-mode-probe and is not part of the series. The
# configuration is defconfig, kvm_guest.config and guest.config. WORKDIR
# keeps the build and serial.log. From the environment:
#
#   ACCEL   kvm when /dev/kvm is readable and writable, otherwise tcg.
#           tcg uses thread=multi. ACCEL=kvm fails when /dev/kvm is not
#           readable and writable, including when it is set explicitly.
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
# again. The probe enables defrag_mode, asks the bulk allocator for
# DMA32 pages, and calls compaction_capture(). The old kernel does not
# set ALLOC_NOFRAGMENT on that bulk path and capture takes a partial
# foreign page and a HIGHATOMIC page. The new kernel sets the flag on
# that DMA32 request when the sysctl is 1. It refuses a partial foreign
# page and a HIGHATOMIC page, and it converts a whole block it captures.
# The HIGHATOMIC refusal and the whole-block conversion do not read the
# sysctl. The sysctl still defaults to 0. Above 4 GiB a GFP_KERNEL bulk
# allocation on the patched kernel gets ALLOC_NOFRAGMENT at that
# default, so bulk_off may be 1. The unpatched bulk path never sets
# that flag, so bulk_off stays 0 above 4 GiB as well. This probe asks
# for DMA32 pages, so a 2 GiB guest keeps bulk_off at 0. Neither kernel
# may report KASAN, lockdep, or a panic.
set -euo pipefail

export KBUILD_BUILD_USER=linux-rg
export KBUILD_BUILD_HOST=archlinux
export SOURCE_DATE_EPOCH=1766880000
export KBUILD_BUILD_TIMESTAMP
KBUILD_BUILD_TIMESTAMP=$(date -Ru -d "@${SOURCE_DATE_EPOCH}")
export KBUILD_BUILD_TIMESTAMP

here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
kernel_kind=${KERNEL:-new}
fault='KASAN:|UBSAN:|Oops:|BUG:|INFO: (task|rcu|possible|trying to register non-static key|lockdep is turned off)|(^WARNING:|\] WARNING:)|possible circular locking|suspicious RCU|Kernel panic'

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

# QEMU -m, in MiB. A bare number is MiB. Above 4 GiB, ZONE_NORMAL is populated.
mem_mib() {
	local raw=${MEM:-2G} num
	raw=${raw//[[:space:]]/}
	if [[ $raw =~ ^([0-9]+)[Gg]$ ]]; then
		num=${BASH_REMATCH[1]}
		printf '%s' $((num * 1024))
	elif [[ $raw =~ ^([0-9]+)[Mm]$ ]]; then
		printf '%s' "${BASH_REMATCH[1]}"
	elif [[ $raw =~ ^([0-9]+)$ ]]; then
		printf '%s' "${BASH_REMATCH[1]}"
	else
		printf '0'
	fi
}

field() {
	local key=$1 line=$2 value

	value=$(sed -n "s/.* ${key}=\\([^ ]*\\).*/\\1/p" <<<"$line" | head -n 1)
	if [[ -z $value ]]; then
		printf 'FAIL: missing %s in: %s\n' "$key" "$line" >&2
		return 1
	fi
	printf '%s' "$value"
}

bit01() {
	local name=$1 value=$2
	[[ $value == 0 || $value == 1 ]] || {
		printf 'FAIL: %s is not 0 or 1: %s\n' "$name" "$value" >&2
		return 1
	}
}

check_log() {
	local log=$1 kind=$2 status=$3
	local result tag reason='' count above=0
	local def0 on off rej restored
	local initial seen_off bulk_off seen_on bulk_on partial highatomic
	local block_alloc block_capture converted grouped enabled nof
	local result_at dump_at

	if [[ $status == 124 ]]; then
		printf 'FAIL: qemu timed out, see %s\n' "$log" >&2
		return 1
	fi
	if [[ $status != 0 ]]; then
		printf 'FAIL: qemu exited %s, see %s\n' "$status" "$log" >&2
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
	grep -q '^defrag-mode: kasan on$' "$log" || reason='kasan was off'
	grep -q '^defrag-mode: lockdep on$' "$log" || reason='lockdep was off'
	grep -q '^defrag-mode: debug_locks=1$' "$log" || reason='lockdep turned off during the run'
	grep -qx 'defrag-mode: init 0 checks failed' "$log" || reason='the guest did not pass'
	if [[ -n $reason ]]; then
		printf 'FAIL: %s, see %s\n' "$reason" "$log" >&2
		return 1
	fi
	count=$(grep -c '^defrag-mode: result ' "$log" || true)
	[[ $count -eq 1 ]] || {
		printf 'FAIL: the guest did not print one result line, see %s\n' "$log" >&2
		return 1
	}
	result=$(grep -m 1 '^defrag-mode: result ' "$log")
	result_at=$(grep -n '^defrag-mode: result ' "$log" | head -n 1 | cut -d: -f1)
	dump_at=$(grep -n '^=== dmesg$' "$log" | head -n 1 | cut -d: -f1 || true)
	[[ -n $dump_at && $result_at -lt $dump_at ]] || {
		printf 'FAIL: the result is not ahead of the dmesg dump, see %s\n' "$log" >&2
		return 1
	}
	tag=$(sed -n 's/^defrag-mode: result kernel=\([a-z]*\).*/\1/p' <<<"$result")
	[[ $tag == "$kind" ]] || {
		printf 'FAIL: result kernel=%s, want %s: %s\n' "$tag" "$kind" "$result" >&2
		return 1
	}
	def0=$(field sysctl_default "$result") || return
	on=$(field sysctl_on "$result") || return
	off=$(field sysctl_off "$result") || return
	rej=$(field sysctl_reject "$result") || return
	restored=$(field restored "$result") || return
	initial=$(field initial "$result") || return
	seen_off=$(field seen_off "$result") || return
	bulk_off=$(field bulk_off "$result") || return
	seen_on=$(field seen_on "$result") || return
	bulk_on=$(field bulk_on "$result") || return
	partial=$(field partial "$result") || return
	highatomic=$(field highatomic "$result") || return
	block_alloc=$(field block_alloc "$result") || return
	block_capture=$(field block_capture "$result") || return
	converted=$(field converted "$result") || return
	grouped=$(field grouped "$result") || return
	enabled=$(field enabled "$result") || return
	nof=$(field nof_mask "$result") || return
	[[ $def0 == 0 && $on == 1 && $off == 0 && $rej == 1 && $restored == 0 &&
		$initial == 0 && $enabled == 1 && $grouped == 1 && $nof != 0x0 ]] || {
		printf 'FAIL: the sysctl or the probe setup did not hold: %s\n' "$result" >&2
		return 1
	}
	bit01 seen_off "$seen_off" || return
	bit01 seen_on "$seen_on" || return
	# A 2 GiB DMA32 probe leaves bulk_off at 0. Above 4 GiB the patched
	# GFP_KERNEL path may set ALLOC_NOFRAGMENT while the sysctl is still
	# 0. The unpatched bulk path never sets that flag.
	if [[ $(mem_mib) -gt 4096 ]]; then
		above=1
	fi
	if [[ $above == 1 && $kind == new ]]; then
		bit01 bulk_off "$bulk_off" || return
		[[ $seen_off == 1 && $seen_on == 1 && $block_alloc == 1 &&
			$block_capture == 1 ]] || {
			printf 'FAIL: the bulk path was not observed: %s\n' "$result" >&2
			return 1
		}
	elif [[ $kind == old && $above == 1 && $bulk_off != 0 ]]; then
		printf 'FAIL: unpatched bulk_off is %s above 4 GiB: %s\n' \
			"$bulk_off" "$result" >&2
		return 1
	elif [[ $seen_off == 1 && $seen_on == 1 && $bulk_off == 0 &&
		$block_alloc == 1 && $block_capture == 1 ]]; then
		:
	else
		printf 'FAIL: the bulk path was not observed: %s\n' "$result" >&2
		return 1
	fi
	if [[ $kind == old ]]; then
		[[ $bulk_on == 0 && $partial == 1 && $highatomic == 1 && $converted == 0 ]] || {
			printf 'FAIL: unpatched capture or bulk honoured defrag_mode: %s\n' "$result" >&2
			return 1
		}
	else
		[[ $bulk_on == 1 && $partial == 0 && $highatomic == 0 && $converted == 1 ]] || {
			printf 'FAIL: patched paths did not honour defrag_mode: %s\n' "$result" >&2
			return 1
		}
	fi
	echo "defrag-mode guest: passed ($result)"
}

selftest() {
	local tmp bad st out

	tmp=$(mktemp -d)
	gcc -O2 -Wall -Wextra -Werror -Wunused -static -o "$tmp/console-drain" \
		"$here/console-drain.c"
	"$tmp/console-drain"

	sample() {
		local kind=$1 rest=$2 dest=$3
		cat >"$dest" <<EOF
=== the guest
Linux 7.4.0
defrag-mode: kasan on
defrag-mode: lockdep on
defrag-mode: sysctl default 0
defrag-mode: sysctl wrote 1 read 1
defrag-mode: sysctl wrote 0 read 0
defrag-mode: sysctl reject2=1 value=0
defrag-mode: probe ${rest}
defrag-mode: restored 0
defrag-mode: result kernel=${kind} sysctl_default=0 sysctl_on=1 sysctl_off=0 sysctl_reject=1 restored=0 ${rest}
=== dmesg
defrag-mode: debug_locks=1
defrag-mode: init 0 checks failed
reboot: Power down
EOF
	}
	old='initial=0 seen_off=1 flags_off=0x841 bulk_off=0 seen_on=1 flags_on=0x841 bulk_on=0 partial=1 highatomic=1 block_alloc=1 block_capture=1 converted=0 block_order=9 grouped=1 nof_mask=0x100 enabled=1'
	new='initial=0 seen_off=1 flags_off=0x841 bulk_off=0 seen_on=1 flags_on=0x941 bulk_on=1 partial=0 highatomic=0 block_alloc=1 block_capture=1 converted=1 block_order=9 grouped=1 nof_mask=0x100 enabled=1'
	sample old "$old" "$tmp/old.log"
	sample new "$new" "$tmp/new.log"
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
	out=$(check_log "$tmp/old.log" old "$st" 2>&1 || true)
	grep -q 'qemu timed out' <<<"$out" || die "timeout was not reported: $out"
	out=$(check_log "$tmp/old.log" old 2 2>&1 || true)
	grep -q 'qemu exited 2' <<<"$out" || die "a qemu failure was not reported: $out"
	bad=$tmp/kasan.log
	cp -- "$tmp/new.log" "$bad"
	printf 'BUG: KASAN: slab-out-of-bounds in compaction_capture\n' >>"$bad"
	out=$(check_log "$bad" new 0 2>&1 || true)
	grep -q 'reported a fault' <<<"$out" || die "KASAN was not reported: $out"
	bad=$tmp/lockdep.log
	cp -- "$tmp/new.log" "$bad"
	printf 'possible circular locking dependency detected\n' >>"$bad"
	out=$(check_log "$bad" new 0 2>&1 || true)
	grep -q 'reported a fault' <<<"$out" || die "lockdep was not reported: $out"
	bad=$tmp/panic.log
	cp -- "$tmp/new.log" "$bad"
	printf 'Kernel panic - not syncing: Fatal exception\n' >>"$bad"
	out=$(check_log "$bad" new 0 2>&1 || true)
	grep -q 'reported a fault' <<<"$out" || die "a kernel panic was not reported: $out"
	bad=$tmp/warn.log
	cp -- "$tmp/new.log" "$bad"
	printf 'WARNING: CPU: 0 PID: 1 at mm/page_alloc.c:1\n' >>"$bad"
	out=$(check_log "$bad" new 0 2>&1 || true)
	grep -q 'reported a fault' <<<"$out" || die "a warning was not reported: $out"
	bad=$tmp/warn-stamp.log
	cp -- "$tmp/new.log" "$bad"
	printf '[    1.000000] WARNING: CPU: 0 PID: 1 at mm/page_alloc.c:1\n' >>"$bad"
	out=$(check_log "$bad" new 0 2>&1 || true)
	grep -q 'reported a fault' <<<"$out" || die "a timestamped warning was not reported: $out"
	bad=$tmp/stole.log
	sed 's/bulk_on=1/bulk_on=0/; s/partial=0/partial=1/' "$tmp/new.log" >"$bad"
	out=$(check_log "$bad" new 0 2>&1 || true)
	grep -q 'did not honour defrag_mode' <<<"$out" || die "a quiet patched kernel was accepted: $out"
	bad=$tmp/above4.log
	sed 's/bulk_off=0/bulk_off=1/' "$tmp/new.log" >"$bad"
	out=$(MEM=2G check_log "$bad" new 0 2>&1 || true)
	grep -q 'the bulk path was not observed' <<<"$out" ||
		die "bulk_off=1 was accepted at 2 GiB: $out"
	out=$(MEM=4G check_log "$bad" new 0 2>&1 || true)
	grep -q 'the bulk path was not observed' <<<"$out" ||
		die "bulk_off=1 was accepted at 4 GiB: $out"
	out=$(MEM=6G check_log "$bad" new 0 2>&1 || true)
	grep -q 'defrag-mode guest: passed' <<<"$out" ||
		die "bulk_off=1 was rejected above 4 GiB: $out"
	out=$(MEM=6144M check_log "$bad" new 0 2>&1 || true)
	grep -q 'defrag-mode guest: passed' <<<"$out" ||
		die "bulk_off=1 was rejected at 6144M: $out"
	out=$(MEM=6G check_log "$tmp/new.log" new 0 2>&1 || true)
	grep -q 'defrag-mode guest: passed' <<<"$out" ||
		die "bulk_off=0 was rejected above 4 GiB: $out"
	sed 's/bulk_off=0/bulk_off=1/' "$tmp/old.log" >"$tmp/old-above4.log"
	out=$(MEM=6G check_log "$tmp/old-above4.log" old 0 2>&1 || true)
	grep -q 'unpatched bulk_off is 1 above 4 GiB' <<<"$out" ||
		die "bulk_off=1 was accepted for an unpatched guest above 4 GiB: $out"
	out=$(MEM=6G check_log "$tmp/old.log" old 0 2>&1 || true)
	grep -q 'defrag-mode guest: passed' <<<"$out" ||
		die "bulk_off=0 was rejected for an unpatched guest above 4 GiB: $out"
	bad=$tmp/badbulk.log
	sed 's/bulk_off=0/bulk_off=2/' "$tmp/new.log" >"$bad"
	out=$(MEM=6G check_log "$bad" new 0 2>&1 || true)
	grep -q 'bulk_off is not 0 or 1' <<<"$out" ||
		die "bulk_off=2 was accepted above 4 GiB: $out"
	bad=$tmp/guestfail.log
	cp -- "$tmp/old.log" "$bad"
	printf 'FAIL  defrag_mode sysctl is missing\n' >>"$bad"
	out=$(check_log "$bad" old 0 2>&1 || true)
	grep -q 'a check failed' <<<"$out" || die "a FAIL line was accepted: $out"
	rm -rf -- "$tmp"
	echo 'defrag-mode log selftest: passed'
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
	if [[ -r /dev/kvm && -w /dev/kvm ]]; then
		ACCEL=kvm
	else
		ACCEL=tcg
	fi
elif [[ $ACCEL == kvm && ! ( -r /dev/kvm && -w /dev/kvm ) ]]; then
	die "this run needs /dev/kvm"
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

usage='usage: ci/defrag-mode/run.sh TREE WORKDIR'
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
log=${LOG:-$work/serial.log}
qemu=${QEMU:-qemu-system-x86_64}

capc_flags() {
	python3 - "$tree/mm/internal.h" << 'PY'
import pathlib, re, sys
text = pathlib.Path(sys.argv[1]).read_text()
match = re.search(r"struct capture_control \{.*?\n\};", text, re.S)
if match and "alloc_flags" in match.group(0):
    print("1")
else:
    print("0")
PY
}

kmake() {
	local -a extra=()
	if [[ $(capc_flags) == 1 ]]; then
		extra+=(CFLAGS_page_alloc.o=-DDEFRAG_PROBE_HAS_CAPC_FLAGS)
	fi
	make -C "$tree" O="$work/build" ARCH=x86 "${extra[@]}" -j"${JOBS:-$(nproc)}" "$@"
}

ensure_probe() {
	if grep -q 'defrag_mode_probe_show' "$tree/mm/page_alloc.c"; then
		return 0
	fi
	patch -Np1 -F0 --batch --forward -d "$tree" <"$here/probe.hook.patch" ||
		die 'the probe hook did not apply'
	grep -q 'defrag_mode_probe_show' "$tree/mm/page_alloc.c" ||
		die 'the probe hook did not land'
}

build() {
	local config=$work/build/.config dropped
	ensure_probe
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
	grep -qx 'CONFIG_DETECT_HUNG_TASK=y' "$config" || die 'hung task detection is off'
	grep -qx 'CONFIG_COMPACTION=y' "$config" || die 'compaction is off'
	grep -qx 'CONFIG_ZONE_DMA32=y' "$config" || die 'ZONE_DMA32 is off'
	grep -qx 'CONFIG_PROC_FS=y' "$config" || die 'procfs is off'
	grep -qx 'CONFIG_SYSCTL=y' "$config" || die 'sysctl is off'
	if grep -q '^CONFIG_PAGE_OWNER=y' "$config"; then
		die 'PAGE_OWNER is on'
	fi
	kmake bzImage
	if [[ $(capc_flags) == 1 ]]; then
		grep -q 'DEFRAG_PROBE_HAS_CAPC_FLAGS' \
			"$work/build/mm/.page_alloc.o.cmd" ||
			die 'page_alloc.o was built without the capture flag define'
	fi
}

pack() {
	local name stage=$work/stage
	rm -rf -- "$stage"
	mkdir -p "$stage"/{bin,dev,proc,sys,tmp}
	for name in $(busybox --list); do
		ln -s busybox "$stage/bin/$name"
	done
	install "$(command -v busybox)" "$stage/bin/busybox"
	gcc -O2 -Wall -Wextra -Werror -Wunused -static -o "$stage/bin/console-drain" \
		"$here/console-drain.c"
	install "$here/init" "$stage/init"
	chmod 755 "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
	local append image accel cpu
	append="earlyprintk=serial,ttyS0,115200 console=ttyS0,115200"
	append+=" panic=1 oops=panic loglevel=7 tsc=reliable mitigations=off"
	append+=" sysctl.kernel.hung_task_timeout_secs=600"
	append+=" defragmode.kernel=${kernel_kind}"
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
	timeout --kill-after=20 "${TIMEOUT:-900}" "$qemu" \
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
for tool in busybox cpio gcc timeout; do
	command -v "$tool" >/dev/null || die "$tool is missing"
done
command -v "$qemu" >/dev/null || [[ -x $qemu ]] || die "$qemu is missing"
pack
status=0
boot || status=$?
tr -d '\r' <"$work/serial.raw" >"$log"
rm -f -- "$work/serial.raw"
sed -n '/^=== the guest/,$p' "$log"
check_log "$log" "$kernel_kind" "$status"
