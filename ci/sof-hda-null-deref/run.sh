#!/usr/bin/env bash
# Build a kernel from TREE and call the SOF HDA DAI helpers with a NULL widget.
#
#   ci/sof-hda-null-deref/run.sh TREE WORKDIR
#   ci/sof-hda-null-deref/run.sh --selftest
#
# TREE is a Linux tree. KERNEL=new is the tree with 0159. KERNEL=old is
# the same tree without it. The build copies TREE, reverses 0159 in that
# copy when KERNEL=old, and applies probe.hook.patch. The probe is not
# part of the series. TREE itself is left unchanged.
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
# An existing WORKDIR/build/.config is kept. The guest calls
# hda_dai_hw_params_data() and hda_dai_hw_free() with a NULL DAI widget,
# so hda_dai_get_ops() returns NULL. Without 0159 each call is a NULL
# dereference and the child is killed. With 0159 each call returns
# -EINVAL, and debug_locks stays 1. panic_on_oops stays off so the
# first fault does not kill pid 1. A live HDA link on a laptop is not
# what this guest measures.
set -euo pipefail

export KBUILD_BUILD_USER=linux-rg
export KBUILD_BUILD_HOST=archlinux
export SOURCE_DATE_EPOCH=1766880000
export KBUILD_BUILD_TIMESTAMP
KBUILD_BUILD_TIMESTAMP=$(date -Ru -d "@${SOURCE_DATE_EPOCH}")
export KBUILD_BUILD_TIMESTAMP

here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd -- "$here/../.." && pwd)
kernel_kind=${KERNEL:-new}
series=$repo/0159-sof-hda-dai-null-ops-guard.patch
# Faults that fail the patched guest. The unpatched guest is expected to
# oops on the NULL widget, so its check uses a narrower set.
fault='KASAN:|UBSAN:|Oops:|BUG:|INFO: (task|rcu|possible|trying to register non-static key|lockdep is turned off)|(^WARNING:|\] WARNING:)|possible circular locking|suspicious RCU|Kernel panic'
bad_other='UBSAN:|INFO: (task|rcu|possible|trying to register non-static key)|(^WARNING:|\] WARNING:)|possible circular locking|suspicious RCU|Kernel panic|slab-out-of-bounds|stack-out-of-bounds|use-after-free|global-out-of-bounds'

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

params_section() {
	awk '
		/sof-hda-null-ops: call params / {on = 1}
		/sof-hda-null-ops: call free / {exit}
		on {print}
	' "$1"
}

free_section() {
	awk '
		/sof-hda-null-ops: call free / {on = 1}
		/^sof-hda-null-ops: result / {exit}
		on {print}
	' "$1"
}

has_null_deref() {
	grep -q -E 'NULL pointer dereference|null-ptr-deref' <<<"$1"
}

check_log() {
	local log=$1 kind=$2 status=$3
	local result reason='' tag params free
	local params_child free_child params_ret free_ret
	local result_at dump_at

	if [[ $status -eq 124 || $status -eq 137 ]]; then
		printf 'FAIL: qemu timed out, see %s\n' "$log" >&2
		return 1
	fi
	if [[ $status -ne 0 ]]; then
		printf 'FAIL: qemu exited %s, see %s\n' "$status" "$log" >&2
		return 1
	fi
	if grep -q '^FAIL' "$log"; then
		printf 'FAIL: a check failed, see %s\n' "$log" >&2
		return 1
	fi
	grep -q '^sof-hda-null-ops: kasan on$' "$log" || reason='kasan was off'
	grep -q '^sof-hda-null-ops: lockdep on$' "$log" || reason='lockdep was off'
	grep -q '^sof-hda-null-ops: debug_locks=1$' "$log" || reason='debug_locks was not 1 before the calls'
	grep -q '^sof-hda-null-ops: hung_task_timeout_secs=600$' "$log" ||
		reason='hung task timeout was not 600'
	grep -qx 'sof-hda-null-ops: init 0 checks failed' "$log" ||
		reason='the guest did not pass'
	grep -qx "sof-hda-null-ops: mode=${kind}" "$log" ||
		reason="mode was not ${kind}"
	if [[ -n $reason ]]; then
		printf 'FAIL: %s, see %s\n' "$reason" "$log" >&2
		return 1
	fi
	result=$(grep -m 1 '^sof-hda-null-ops: result ' "$log" || true)
	[[ -n $result ]] || {
		printf 'FAIL: the guest did not print a result line, see %s\n' "$log" >&2
		return 1
	}
	[[ $(grep -c '^sof-hda-null-ops: result ' "$log") -eq 1 ]] || {
		printf 'FAIL: the guest did not print one result line, see %s\n' "$log" >&2
		return 1
	}
	result_at=$(grep -n '^sof-hda-null-ops: result ' "$log" | head -n 1 | cut -d: -f1)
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
	params_child=$(field params_child "$result") || return
	free_child=$(field free_child "$result") || return
	params_ret=$(field params_ret "$result") || return
	free_ret=$(field free_ret "$result") || return
	params=$(params_section "$log")
	free=$(free_section "$log")
	[[ -n $params && -n $free ]] || {
		printf 'FAIL: the guest did not call both helpers, see %s\n' "$log" >&2
		return 1
	}
	grep -q 'widget is NULL' <<<"$params" || {
		printf 'FAIL: params did not see a NULL widget, see %s\n' "$log" >&2
		return 1
	}
	grep -q 'widget is NULL' <<<"$free" || {
		printf 'FAIL: free did not see a NULL widget, see %s\n' "$log" >&2
		return 1
	}
	case $kind in
	old)
		if grep -q -E "$bad_other" "$log"; then
			grep -n -E -m 1 -A 8 "$bad_other" "$log" >&2 || true
			printf 'FAIL: the unpatched kernel reported a fault other than the NULL dereference, see %s\n' "$log" >&2
			return 1
		fi
		has_null_deref "$params" || {
			printf 'FAIL: params did not NULL-dereference, see %s\n' "$log" >&2
			return 1
		}
		has_null_deref "$free" || {
			printf 'FAIL: free did not NULL-dereference, see %s\n' "$log" >&2
			return 1
		}
		grep -q -E 'hda_dai_hw_params_data|widget_to_sdev' <<<"$params" || {
			printf 'FAIL: the params fault is not in hda_dai_hw_params_data, see %s\n' "$log" >&2
			return 1
		}
		grep -q -E 'hda_dai_hw_free|dai_to_sdev|widget_to_sdev' <<<"$free" || {
			printf 'FAIL: the free fault is not in hda_dai_hw_free, see %s\n' "$log" >&2
			return 1
		}
		if grep -q 'params ret=-22' <<<"$params" || grep -q 'free ret=-22' <<<"$free"; then
			printf 'FAIL: the unpatched kernel returned -EINVAL: %s\n' "$result" >&2
			return 1
		fi
		[[ $params_child != 0 && $free_child != 0 && $params_ret == 1 && $free_ret == 1 ]] || {
			printf 'FAIL: the unpatched calls were not killed: %s\n' "$result" >&2
			return 1
		}
		grep -qx 'sof-hda-null-ops: debug_locks_after=0' "$log" || {
			printf 'FAIL: debug_locks stayed on after the oops, see %s\n' "$log" >&2
			return 1
		}
		;;
	new)
		if grep -q -E "$fault" "$log"; then
			grep -n -E -m 1 -A 20 "$fault" "$log" >&2 || true
			printf 'FAIL: the kernel reported a fault, see %s\n' "$log" >&2
			return 1
		fi
		if has_null_deref "$params" || has_null_deref "$free"; then
			printf 'FAIL: the patched kernel NULL-dereferenced, see %s\n' "$log" >&2
			return 1
		fi
		grep -q 'DAI widget ops not set' <<<"$params" || {
			printf 'FAIL: params did not reject a NULL ops pointer, see %s\n' "$log" >&2
			return 1
		}
		grep -q 'DAI widget ops not set' <<<"$free" || {
			printf 'FAIL: free did not reject a NULL ops pointer, see %s\n' "$log" >&2
			return 1
		}
		grep -q 'params ret=-22' <<<"$params" || {
			printf 'FAIL: params did not return -22, see %s\n' "$log" >&2
			return 1
		}
		grep -q 'free ret=-22' <<<"$free" || {
			printf 'FAIL: free did not return -22, see %s\n' "$log" >&2
			return 1
		}
		[[ $params_child == 0 && $free_child == 0 && $params_ret == -22 && $free_ret == -22 ]] || {
			printf 'FAIL: the patched calls did not return -EINVAL: %s\n' "$result" >&2
			return 1
		}
		grep -qx 'sof-hda-null-ops: debug_locks_after=1' "$log" || {
			printf 'FAIL: debug_locks is not 1, see %s\n' "$log" >&2
			return 1
		}
		;;
	*)
		die "KERNEL is new or old"
		;;
	esac
	printf 'ok: KERNEL=%s params_ret=%s free_ret=%s\n' "$kind" "$params_ret" "$free_ret"
}

selftest() {
	local tmp bad st out

	tmp=$(mktemp -d)
	cat >"$tmp/old.log" <<'EOF'
=== the guest
Linux version 7.4.0
sof-hda-null-ops: kasan on
sof-hda-null-ops: lockdep on
sof-hda-null-ops: hung_task_timeout_secs=600
sof-hda-null-ops: debug_locks=1
sof-hda-null-ops: mode=old
[    2.000000] sof-hda-null-ops: proc ready
[    3.000000] sof-hda-null-ops: call params widget=NULL ops=NULL
[    3.000001] sof-hda-null-ops sof-hda-null-ops: hda_dai_get_ops: widget is NULL
[    3.000002] BUG: KASAN: null-ptr-deref in hda_dai_hw_params_data+0x20/0x400
[    3.000003] BUG: kernel NULL pointer dereference, address: 0000000000000008
sof-hda-null-ops: params_child=137
[    3.100000] sof-hda-null-ops: call free widget=NULL ops=NULL
[    3.100001] sof-hda-null-ops sof-hda-null-ops: hda_dai_get_ops: widget is NULL
[    3.100002] BUG: KASAN: null-ptr-deref in hda_dai_hw_free+0x18/0x300
[    3.100003] BUG: kernel NULL pointer dereference, address: 0000000000000008
sof-hda-null-ops: free_child=137
sof-hda-null-ops: proc params_ret=1 free_ret=1
sof-hda-null-ops: result kernel=old params_child=137 free_child=137 params_ret=1 free_ret=1
sof-hda-null-ops: debug_locks_after=0
sof-hda-null-ops: init 0 checks failed
=== dmesg
[    3.000002] BUG: KASAN: null-ptr-deref in hda_dai_hw_params_data+0x20/0x400
reboot: Power down
EOF
	cat >"$tmp/new.log" <<'EOF'
=== the guest
Linux version 7.4.0
sof-hda-null-ops: kasan on
sof-hda-null-ops: lockdep on
sof-hda-null-ops: hung_task_timeout_secs=600
sof-hda-null-ops: debug_locks=1
sof-hda-null-ops: mode=new
[    2.000000] sof-hda-null-ops: proc ready
[    3.000000] sof-hda-null-ops: call params widget=NULL ops=NULL
[    3.000001] sof-hda-null-ops sof-hda-null-ops: hda_dai_get_ops: widget is NULL
[    3.000002] sof-hda-null-ops sof-hda-null-ops: DAI widget ops not set
[    3.000003] sof-hda-null-ops: params ret=-22
sof-hda-null-ops: params_child=0
[    3.100000] sof-hda-null-ops: call free widget=NULL ops=NULL
[    3.100001] sof-hda-null-ops sof-hda-null-ops: hda_dai_get_ops: widget is NULL
[    3.100002] sof-hda-null-ops sof-hda-null-ops: DAI widget ops not set
[    3.100003] sof-hda-null-ops: free ret=-22
sof-hda-null-ops: free_child=0
sof-hda-null-ops: proc params_ret=-22 free_ret=-22
sof-hda-null-ops: result kernel=new params_child=0 free_child=0 params_ret=-22 free_ret=-22
sof-hda-null-ops: debug_locks_after=1
sof-hda-null-ops: init 0 checks failed
=== dmesg
reboot: Power down
EOF
	out=$(check_log "$tmp/old.log" old 0)
	grep -q 'ok: KERNEL=old params_ret=1 free_ret=1' <<<"$out" ||
		die "an unpatched crash was rejected: $out"
	out=$(check_log "$tmp/new.log" new 0)
	grep -q 'ok: KERNEL=new params_ret=-22 free_ret=-22' <<<"$out" ||
		die "a patched return was rejected: $out"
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
	sed '1a KASAN: slab-out-of-bounds in hda_dai_hw_params_data' "$tmp/new.log" >"$bad"
	if check_log "$bad" new 0 >/dev/null 2>&1; then
		die 'a KASAN report was accepted'
	fi
	bad=$tmp/locks.log
	sed 's/debug_locks_after=1/debug_locks_after=0/' "$tmp/new.log" >"$bad"
	if check_log "$bad" new 0 >/dev/null 2>&1; then
		die 'debug_locks_after=0 was accepted'
	fi
	bad=$tmp/one.log
	sed '/call free /,$d' "$tmp/old.log" >"$bad"
	printf '%s\n' \
		'sof-hda-null-ops: result kernel=old params_child=137 free_child=137 params_ret=1 free_ret=1' \
		'sof-hda-null-ops: debug_locks_after=0' \
		'sof-hda-null-ops: init 0 checks failed' \
		'=== dmesg' >>"$bad"
	if check_log "$bad" old 0 >/dev/null 2>&1; then
		die 'a log that never called hw_free was accepted'
	fi
	rm -rf -- "$tmp"
	echo 'sof-hda-null-deref harness log selftest: passed'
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
if [[ $ACCEL == kvm && ! (-r /dev/kvm && -w /dev/kvm) ]]; then
	die "this run needs /dev/kvm"
fi

if [[ -z ${CPU:-} ]]; then
	if [[ $ACCEL == kvm ]]; then
		CPU=host
	else
		CPU=qemu64
	fi
fi

usage='usage: ci/sof-hda-null-deref/run.sh TREE WORKDIR'
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
log=${LOG:-$work/serial.log}

prepare_src() {
	local src=$work/src dai

	rm -rf -- "$src"
	mkdir -p -- "$src"
	cp -al "$tree"/. "$src"/
	dai=$src/sound/soc/sof/intel/hda-dai.c
	# Other functions already assign sdev after they have a widget.
	# The bug is the declaration-time lookup, which is unique.
	case $kernel_kind in
	new)
		if grep -q 'struct snd_sof_dev \*sdev = widget_to_sdev(w);' "$dai"; then
			die 'the new tree still assigns sdev before the ops check'
		fi
		if grep -q 'struct snd_sof_dev \*sdev = dai_to_sdev(substream, cpu_dai);' "$dai"; then
			die 'the new tree still assigns sdev before the hw_free check'
		fi
		;;
	old)
		if ! grep -q 'struct snd_sof_dev \*sdev = widget_to_sdev(w);' "$dai"; then
			patch -Rp1 -F0 --batch --forward -d "$src" <"$series" ||
				die 'could not reverse 0159'
		fi
		grep -q 'struct snd_sof_dev \*sdev = widget_to_sdev(w);' "$dai" ||
			die 'the old tree does not assign sdev before the ops check'
		grep -q 'struct snd_sof_dev \*sdev = dai_to_sdev(substream, cpu_dai);' "$dai" ||
			die 'the old tree does not assign sdev before the hw_free check'
		;;
	esac
	if grep -q 'sof_hda_null_call' "$dai"; then
		die 'the probe is already in the tree copy'
	fi
	patch -Np1 -F0 --batch --forward -d "$src" <"$here/probe.hook.patch" ||
		die 'the probe hook did not apply'
	grep -q 'sof_hda_null_call' "$dai" || die 'the probe hook did not land'
	if grep -q 'sof_hda_null_call' "$tree/sound/soc/sof/intel/hda-dai.c"; then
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
	grep -qx 'CONFIG_SND_SOC_SOF_HDA_LINK=y' "$config" || die 'CONFIG_SND_SOC_SOF_HDA_LINK is off'
	grep -qx 'CONFIG_SND_SOC_SOF_HDA_COMMON=y' "$config" || die 'CONFIG_SND_SOC_SOF_HDA_COMMON is off'
	grep -qx 'CONFIG_SND_SOC_SOF_ALDERLAKE=y' "$config" || die 'CONFIG_SND_SOC_SOF_ALDERLAKE is off'
	grep -qx 'CONFIG_KASAN=y' "$config" || die 'CONFIG_KASAN is off'
	grep -qx 'CONFIG_KASAN_GENERIC=y' "$config" || die 'generic KASAN is off'
	grep -qx 'CONFIG_KASAN_STACK=y' "$config" || die 'KASAN stack instrumentation is off'
	grep -qx 'CONFIG_PROVE_LOCKING=y' "$config" || die 'lockdep is off'
	grep -qx 'CONFIG_PROC_FS=y' "$config" || die 'procfs is off'
	if grep -qx 'CONFIG_WERROR=y' "$config"; then
		die 'CONFIG_WERROR is on'
	fi
	if grep -qx 'CONFIG_PANIC_ON_OOPS=y' "$config"; then
		die 'CONFIG_PANIC_ON_OOPS is on'
	fi
	kmake bzImage
}

pack() {
	local name stage=$work/stage

	rm -rf -- "$stage"
	mkdir -p -- "$stage"/{bin,dev,proc,sys,tmp}
	for name in $(busybox --list); do
		ln -s busybox "$stage/bin/$name"
	done
	install "$(command -v busybox)" "$stage/bin/busybox"
	install "$here/init" "$stage/init"
	chmod 755 "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot_once() {
	local append image accel cpu status=0 timer_arg=

	append="earlyprintk=serial,ttyS0,115200 console=ttyS0,115200"
	append+=" panic=0 loglevel=7 tsc=reliable mitigations=off"
	append+=" sysctl.kernel.hung_task_timeout_secs=600"
	append+=" sofhda.kernel=${kernel_kind}"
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
	: >"$work/serial.raw"
	timeout --kill-after=20 "${TIMEOUT:-900}" qemu-system-x86_64 \
		-accel "$accel" -cpu "$cpu" -smp "${SMP:-2}" -m "${MEM:-2G}" \
		-display none -monitor none -no-reboot -nic none \
		-serial "file:$work/serial.raw" \
		-kernel "$image" -initrd "$work/initramfs.gz" \
		-append "$append" >/dev/null || status=$?
	tr -d '\r' <"$work/serial.raw" >"$log"
	rm -f -- "$work/serial.raw"
	printf '%s\n' "$status"
}

boot() {
	local status attempt=0

	while true; do
		attempt=$((attempt + 1))
		status=$(boot_once)
		if grep -q '^=== the guest' "$log"; then
			break
		fi
		if [[ $attempt -lt 3 ]] && grep -q 'Oops: int3' "$log" &&
			grep -q 'set_next_task_fair' "$log"; then
			echo "retry ${attempt} after an early int3 oops"
			continue
		fi
		break
	done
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
