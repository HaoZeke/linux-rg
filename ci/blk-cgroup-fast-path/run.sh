#!/usr/bin/env bash
# Build a kernel from TREE and read a virtio disk from a non-root cgroup.
#
#   ci/blk-cgroup-fast-path/run.sh TREE WORKDIR
#   ci/blk-cgroup-fast-path/run.sh --selftest
#
# TREE is a Linux tree. KERNEL=new is the tree with 0154. KERNEL=old is
# the same tree without it. The build copies TREE and applies
# probe-new.hook.patch or probe-old.hook.patch. Those hooks add the proc
# file and are not part of the series. TREE itself is left unchanged.
# The configuration is defconfig, kvm_guest.config and guest.config.
# WORKDIR keeps the build and serial.log. From the environment:
#
#   ACCEL   kvm when /dev/kvm is readable and writable, otherwise tcg.
#           tcg uses thread=multi. ACCEL=kvm fails when that device is
#           not readable and writable.
#   CPU     host with kvm, qemu64 with tcg
#   SMP     2
#   MEM     2G
#   TIMEOUT of the guest, seconds, default 900. A timeout fails the run
#   LOG     WORKDIR/serial.log
#   IMAGE   boot this bzImage and do not build
#   BUILD_ONLY  1 does not start the guest
#   BOOT_ONLY   1 takes the kernel in WORKDIR, or IMAGE
#
# An existing WORKDIR/build/.config is kept. The guest reads /dev/vda
# before any non-root blkcg exists, then again from a child cgroup.
# The new kernel stores the blkg hint from that I/O. The old kernel
# leaves the hint clear. Neither kernel may report KASAN, lockdep, or
# a panic. The IOPS change is not what this guest measures.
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

field() {
	local key=$1 line=$2 value

	value=$(printf ' %s\n' "$line" | sed -n "s/.* ${key}=\\([^ ]*\\).*/\\1/p" | head -n 1)
	if [[ -z $value ]]; then
		printf 'FAIL: missing %s in: %s\n' "$key" "$line" >&2
		return 1
	fi
	printf '%s' "$value"
}

positive() {
	[[ $1 =~ ^[1-9][0-9]*$ ]]
}

check_log() {
	local log=$1 kind=$2 status=$3
	local result reason='' tag
	local fast root_active nr_root hint_set hint_match blkg online active
	local hint_jiffies dev rios rbytes removed after_active after_root tries
	local result_at dump_at statline stat_rios

	if [[ $status -eq 124 || $status -eq 137 ]]; then
		printf 'FAIL: qemu timed out, see %s\n' "$log" >&2
		return 1
	fi
	if [[ $status -ne 0 ]]; then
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
	grep -q '^blkcg-fast-path: kasan on$' "$log" || reason='kasan was off'
	grep -q '^blkcg-fast-path: lockdep on$' "$log" || reason='lockdep was off'
	grep -q '^blkcg-fast-path: debug_locks=1$' "$log" || reason='debug_locks is not 1'
	grep -q '^blkcg-fast-path: hung_task_timeout_secs=600$' "$log" ||
		reason='hung task timeout was not 600'
	grep -qx 'blkcg-fast-path: init 0 checks failed' "$log" ||
		reason='the guest did not pass'
	if [[ -n $reason ]]; then
		printf 'FAIL: %s, see %s\n' "$reason" "$log" >&2
		return 1
	fi
	result=$(grep -m 1 '^blkcg-fast-path: result ' "$log" || true)
	[[ -n $result ]] || {
		printf 'FAIL: the guest did not print a result line, see %s\n' "$log" >&2
		return 1
	}
	[[ $(grep -c '^blkcg-fast-path: result ' "$log") -eq 1 ]] || {
		printf 'FAIL: the guest did not print one result line, see %s\n' "$log" >&2
		return 1
	}
	result_at=$(grep -n '^blkcg-fast-path: result ' "$log" | head -n 1 | cut -d: -f1)
	dump_at=$(grep -n '^=== dmesg$' "$log" | head -n 1 | cut -d: -f1 || true)
	[[ -n $dump_at && $result_at -lt $dump_at ]] || {
		printf 'FAIL: the result is not ahead of the dmesg dump, see %s\n' "$log" >&2
		return 1
	}
	tag=$(field kernel "$result") || return
	[[ $tag == "$kind" ]] || {
		printf 'FAIL: result kernel=%s, want %s: %s\n' "$tag" "$kind" "$result" >&2
		return 1
	}
	fast=$(field fast "$result") || return
	root_active=$(field root_active "$result") || return
	nr_root=$(field nonroot_root "$result") || return
	hint_set=$(field hint_set "$result") || return
	hint_match=$(field hint_match "$result") || return
	blkg=$(field blkg "$result") || return
	online=$(field online "$result") || return
	active=$(field active "$result") || return
	hint_jiffies=$(field hint_jiffies "$result") || return
	dev=$(field dev "$result") || return
	rios=$(field rios "$result") || return
	rbytes=$(field rbytes "$result") || return
	removed=$(field removed "$result") || return
	after_active=$(field after_active "$result") || return
	after_root=$(field after_root "$result") || return
	tries=$(field tries "$result") || return
	statline=$(grep -m 1 '^blkcg-fast-path: io.stat ' "$log" || true)
	[[ -n $statline ]] || {
		printf 'FAIL: io.stat was not printed, see %s\n' "$log" >&2
		return 1
	}
	stat_rios=$(field rios "$statline") || return
	[[ $stat_rios == "$rios" ]] || {
		printf 'FAIL: result rios=%s but io.stat has %s\n' "$rios" "$stat_rios" >&2
		return 1
	}
	[[ $nr_root == 0 && $blkg == 1 && $online == 1 && $removed == 1 &&
		$after_root == 1 ]] || {
		printf 'FAIL: non-root I/O or cgroup removal did not complete: %s\n' "$result" >&2
		return 1
	}
	positive "$rios" && positive "$rbytes" && positive "$tries" || {
		printf 'FAIL: rios, rbytes, or tries is not a positive count: %s\n' "$result" >&2
		return 1
	}
	[[ $dev =~ ^[1-9][0-9]*:[0-9]+$ ]] || {
		printf 'FAIL: device number is missing: %s\n' "$result" >&2
		return 1
	}
	grep -q 'blkcg-fast-path: cgroup=.*\/job' "$log" || {
		printf 'FAIL: the shell did not enter the job cgroup, see %s\n' "$log" >&2
		return 1
	}
	case $kind in
	old)
		[[ $fast == 0 && $root_active == absent && $hint_set == 0 &&
			$hint_match == 0 && $active == absent &&
			$hint_jiffies == absent && $after_active == absent ]] || {
			printf 'FAIL: the unpatched kernel took the fast path: %s\n' "$result" >&2
			return 1
		}
		grep -qx 'ok non-root I/O left the hint clear' "$log" || {
			printf 'FAIL: the old guest did not confirm a clear hint, see %s\n' "$log" >&2
			return 1
		}
		;;
	new)
		[[ $fast == 1 && $root_active == 0 && $hint_set == 1 &&
			$hint_match == 1 && $active == 1 && $after_active == 1 ]] || {
			printf 'FAIL: non-root I/O did not take the fast path: %s\n' "$result" >&2
			return 1
		}
		positive "$hint_jiffies" || {
			printf 'FAIL: hint_jiffies did not move: %s\n' "$result" >&2
			return 1
		}
		grep -qx 'ok non-root I/O took the fast path' "$log" || {
			printf 'FAIL: the new guest did not confirm the fast path, see %s\n' "$log" >&2
			return 1
		}
		;;
	*)
		die "KERNEL is new or old"
		;;
	esac
	printf 'ok: KERNEL=%s fast=%s hint_match=%s active=%s rios=%s\n' \
		"$kind" "$fast" "$hint_match" "$active" "$rios"
}

selftest() {
	local tmp bad st out

	tmp=$(mktemp -d)
	sample() {
		local kind=$1 fast=$2 root_active=$3 active=$4 hint_set=$5
		local hint_match=$6 hint_jiffies=$7 after_active=$8 okline=$9 dest=${10}
		cat >"$dest" <<EOF
=== the guest
Linux version 7.4.0
blkcg-fast-path: kasan on
blkcg-fast-path: lockdep on
blkcg-fast-path: hung_task_timeout_secs=600
blkcg-fast-path: mode=${kind}
blkcg-fast-path: cgroup=0::/job
blkcg-fast-path: io.stat 254:0 rbytes=131072 wbytes=0 rios=32 wios=0 dbytes=0 dios=0
blkcg-fast-path: result kernel=${kind} fast=${fast} root_active=${root_active} nonroot_root=0 hint_set=${hint_set} hint_match=${hint_match} blkg=1 online=1 active=${active} hint_jiffies=${hint_jiffies} dev=254:0 rios=32 rbytes=131072 removed=1 after_active=${after_active} after_root=1 tries=1
${okline}
=== dmesg
blkcg-fast-path: debug_locks=1
blkcg-fast-path: init 0 checks failed
reboot: Power down
EOF
	}
	sample old 0 absent absent 0 0 absent absent \
		'ok non-root I/O left the hint clear' "$tmp/old.log"
	sample new 1 0 1 1 1 4294667296 1 \
		'ok non-root I/O took the fast path' "$tmp/new.log"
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
	sed '1a KASAN: slab-out-of-bounds in bio_associate_blkg' "$tmp/new.log" >"$bad"
	if check_log "$bad" new 0 >/dev/null 2>&1; then
		die 'a KASAN report was accepted'
	fi
	bad=$tmp/lock.log
	sed 's/debug_locks=1/debug_locks=0/' "$tmp/new.log" >"$bad"
	if check_log "$bad" new 0 >/dev/null 2>&1; then
		die 'debug_locks=0 was accepted'
	fi
	bad=$tmp/hint.log
	sed 's/hint_match=1/hint_match=0/; s/fast=1/fast=0/' "$tmp/new.log" >"$bad"
	if check_log "$bad" new 0 >/dev/null 2>&1; then
		die 'a clear hint was accepted as the fast path'
	fi
	rm -rf -- "$tmp"
	echo 'blkcg-fast-path harness log selftest: passed'
}

if [[ ${1:-} == --selftest ]]; then
	selftest
	exit 0
fi

case $kernel_kind in
new | old) ;;
*) die "KERNEL is new or old" ;;
esac

if [[ -z ${ACCEL:-} ]]; then
	if [[ -r /dev/kvm && -w /dev/kvm ]]; then
		ACCEL=kvm
	else
		ACCEL=tcg
	fi
fi
case $ACCEL in
tcg | kvm) ;;
*) die "ACCEL is tcg or kvm" ;;
esac
if [[ $ACCEL == kvm && ! ( -r /dev/kvm && -w /dev/kvm ) ]]; then
	die "this run needs /dev/kvm"
fi

if [[ -z ${CPU:-} ]]; then
	if [[ $ACCEL == kvm ]]; then
		CPU=host
	else
		CPU=qemu64
	fi
fi

usage='usage: ci/blk-cgroup-fast-path/run.sh TREE WORKDIR'
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
log=${LOG:-$work/serial.log}

prepare_src() {
	local src=$work/src hook
	rm -rf -- "$src"
	mkdir -p -- "$src"
	cp -al "$tree"/. "$src"/
	case $kernel_kind in
	new) hook=$here/probe-new.hook.patch ;;
	old) hook=$here/probe-old.hook.patch ;;
	esac
	if ! grep -q 'blkcg_fast_path_show' "$src/block/blk-cgroup.c"; then
		patch -Np1 -F0 --batch --forward -d "$src" <"$hook" ||
			die 'the probe hook did not apply'
	fi
	grep -q 'blkcg_fast_path_show' "$src/block/blk-cgroup.c" ||
		die 'the probe hook did not land'
	if [[ $kernel_kind == new ]]; then
		grep -q 'blkg_update_hint' "$src/block/blk-cgroup.c" ||
			die 'the new tree has no blkg_update_hint'
		grep -q 'static_key_enabled(&blkcg_active_key)' "$src/block/blk-cgroup.c" ||
			die 'the new probe cannot read the key'
	else
		if grep -q 'blkg_update_hint' "$src/block/blk-cgroup.c"; then
			die 'the old tree already has blkg_update_hint'
		fi
		grep -q 'active=absent' "$src/block/blk-cgroup.c" ||
			die 'the old probe does not report the hint fields as absent'
	fi
	if grep -q 'blkcg_fast_path_show' "$tree/block/blk-cgroup.c"; then
		die 'the probe landed in TREE'
	fi
}

kmake() {
	make -C "$work/src" O="$work/build" ARCH=x86 -j"${JOBS:-$(nproc)}" "$@"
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
	grep -qx 'CONFIG_BLK_CGROUP=y' "$config" || die 'CONFIG_BLK_CGROUP is off'
	grep -qx 'CONFIG_VIRTIO_BLK=y' "$config" || die 'CONFIG_VIRTIO_BLK is off'
	grep -qx 'CONFIG_KASAN=y' "$config" || die 'CONFIG_KASAN is off'
	grep -qx 'CONFIG_KASAN_GENERIC=y' "$config" || die 'generic KASAN is off'
	grep -qx 'CONFIG_KASAN_STACK=y' "$config" || die 'KASAN stack instrumentation is off'
	grep -qx 'CONFIG_PROVE_LOCKING=y' "$config" || die 'lockdep is off'
	grep -qx 'CONFIG_PREEMPT_RCU=y' "$config" || die 'PREEMPT_RCU is off'
	grep -qx 'CONFIG_BLK_DEV_THROTTLING=y' "$config" || die 'blk-throttle is off'
	grep -qx 'CONFIG_BLK_CGROUP_IOPRIO=y' "$config" || die 'blk-ioprio is off'
	grep -qx 'CONFIG_BLK_CGROUP_FC_APPID=y' "$config" || die 'fc appid is off'
	grep -qx 'CONFIG_IOSCHED_BFQ=y' "$config" || die 'bfq is off'
	kmake bzImage
}

pack() {
	local name stage=$work/stage
	rm -rf -- "$stage"
	mkdir -p -- "$stage"/{bin,dev,proc,sys,sys/fs/cgroup,tmp}
	for name in $(busybox --list); do
		ln -s busybox "$stage/bin/$name"
	done
	install "$(command -v busybox)" "$stage/bin/busybox"
	install "$here/init" "$stage/init"
	chmod 755 "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
	local append image accel cpu status=0 timer_arg=
	append="earlyprintk=serial,ttyS0,115200 console=ttyS0,115200"
	append+=" panic=1 oops=panic loglevel=7 tsc=reliable mitigations=off"
	append+=" sysctl.kernel.hung_task_timeout_secs=600"
	append+=" cgroup_no_v1=io blkcgfast.kernel=${kernel_kind}"
	accel=$ACCEL
	cpu=$CPU
	if [[ $accel == tcg ]]; then
		accel='tcg,thread=multi'
		timer_arg=no_timer_check
		append+=" ${timer_arg}"
	fi
	if [[ -n ${IMAGE:-} ]]; then
		image=$IMAGE
	else
		image=$work/build/arch/x86/boot/bzImage
	fi
	[[ -f $image ]] || die "no kernel $image"
	rm -f -- "$work/disk.img"
	truncate -s 64M "$work/disk.img"
	: >"$work/serial.raw"
	timeout --kill-after=20 "${TIMEOUT:-900}" qemu-system-x86_64 \
		-accel "$accel" -cpu "$cpu" -smp "${SMP:-2}" -m "${MEM:-2G}" \
		-display none -monitor none -no-reboot -nic none \
		-serial "file:$work/serial.raw" \
		-drive "file=$work/disk.img,if=none,format=raw,id=disk0" \
		-device virtio-blk-pci,drive=disk0 \
		-kernel "$image" -initrd "$work/initramfs.gz" \
		-append "$append" || status=$?
	tr -d '\r' <"$work/serial.raw" >"$log"
	rm -f -- "$work/serial.raw" "$work/disk.img"
	sed -n '/^=== the guest/,$p' "$log"
	check_log "$log" "$kernel_kind" "$status"
}

if [[ -z ${IMAGE:-} && -z ${BOOT_ONLY:-} ]]; then
	prepare_src
	build
fi
[[ -z ${BUILD_ONLY:-} ]] || exit 0
for tool in busybox qemu-system-x86_64 cpio timeout; do
	command -v "$tool" >/dev/null || die "$tool is missing"
done
pack
boot
