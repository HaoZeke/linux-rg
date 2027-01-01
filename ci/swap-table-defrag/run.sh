#!/usr/bin/env bash
# Boot a kernel from TREE with vm.defrag_mode 0 and again with 1, page
# memory out in each guest, and count the swap-table allocations that fail.
#
#   ci/swap-table-defrag/run.sh TREE WORKDIR
#   ci/swap-table-defrag/run.sh --selftest
#
# TREE is a Linux tree. KERNEL=new is the tree with 0164. KERNEL=old is
# the same tree without it. Neither is patched further. The configuration
# is defconfig, kvm_guest.config and guest.config. WORKDIR keeps the build,
# serial-0.log and serial-1.log. From the environment:
#
#   ACCEL   kvm when /dev/kvm is readable and writable, otherwise tcg.
#           tcg uses thread=multi. ACCEL=kvm fails when /dev/kvm is not
#           readable and writable, including when it is set explicitly.
#   CPU     host with kvm, qemu64 with tcg
#   SMP     2
#   MEM     1G
#   TIMEOUT of each guest, seconds, default 1800. A timeout fails the run
#   IMAGE   boot this bzImage and do not build
#   BUILD_ONLY  1 does not start the guest
#   BOOT_ONLY   1 takes the kernel in WORKDIR, or IMAGE
#   CHECK_ONLY  1 reads the logs in WORKDIR and does not build or boot.
#               KERNEL selects the verdict. TREE is not used.
#
# An existing WORKDIR/build/.config is kept, so a second build of the
# same tree only recompiles what changed. Delete .config to configure
# again. WORKDIR/swap.img is a sparse 4 GiB swap disk.
#
# swap-load.c says how the guest gets there and what is counted. About 70
# MiB is free, nearly all of it in movable pageblocks that are partly in
# use. atomic is the first attempt of swap_cluster_populate(), retry the
# GFP_KERNEL one after it. With vm.defrag_mode=1 the old kernel fails nearly
# every first attempt, retries it under PF_MEMALLOC, and does not write most
# of the pages. The new kernel passes __GFP_KSWAPD_RECLAIM (wakes), which
# lets the attempt fall back to another migratetype. With vm.defrag_mode=0
# both kernels fall back, so a failure there would say that the memory was
# short and not that the migratetype was. The counts move from boot to boot,
# so the verdict asks for a failure rate above one half or below one tenth.
# A setup that does not get to that state measures nothing. The guest is
# then booted again, at most twice. Neither kernel may report KASAN,
# lockdep, or a panic.
set -euo pipefail

export KBUILD_BUILD_USER=linux-rg
export KBUILD_BUILD_HOST=archlinux
export SOURCE_DATE_EPOCH=1766880000
export KBUILD_BUILD_TIMESTAMP
KBUILD_BUILD_TIMESTAMP=$(date -Ru -d "@${SOURCE_DATE_EPOCH}")

here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
kernel_kind=${KERNEL:-new}
fault='KASAN:|UBSAN:|Oops:|BUG:|INFO: (task|rcu|possible|trying to register non-static key|lockdep is turned off)|(^WARNING:|\] WARNING:)|possible circular locking|suspicious RCU|Kernel panic|Out of memory'

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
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

number() {
	local key=$1 line=$2 value

	value=$(field "$key" "$line") || return
	[[ $value =~ ^[0-9]+$ ]] || {
		printf 'FAIL: %s is not a count: %s\n' "$key" "$value" >&2
		return 1
	}
	printf '%s' "$value"
}

check_result() {
	local line=$1 kind=$2 mode=$3
	local key
	local -A n=()

	for key in free unmovable whole asked pswpout atomic atomic_fail wakes retry \
		retry_fail memcg memcg_fail memcg_retry pswpin bad warnings; do
		n[$key]=$(number "$key" "$line") || return
	done
	[[ ${n[bad]} == 0 ]] || {
		printf 'FAIL: a page came back with other data: %s\n' "$line" >&2
		return 1
	}
	# Without these the guest never got to the case under test. 8192
	# pages are 32 MiB. swap-load sets the min watermark to 8 MiB. Each
	# free unmovable page is a swap table that cannot fail, and about 75
	# are needed. swap-load stops at the same 16.
	[[ ${n[free]} -ge 8192 && ${n[unmovable]} -le 16 && ${n[whole]} == 0 ]] || {
		printf 'FAIL: the memory was not in the state under test: %s\n' "$line" >&2
		return 1
	}
	[[ ${n[atomic]} -gt 0 && ${n[pswpout]} -gt 0 && ${n[pswpin]} -gt 0 ]] || {
		printf 'FAIL: nothing was swapped: %s\n' "$line" >&2
		return 1
	}
	if [[ $kind == old ]]; then
		[[ ${n[wakes]} == 0 ]] || {
			printf 'FAIL: the unpatched kernel passed __GFP_KSWAPD_RECLAIM: %s\n' "$line" >&2
			return 1
		}
	else
		[[ ${n[wakes]} == "${n[atomic]}" ]] || {
			printf 'FAIL: an atomic attempt did not pass __GFP_KSWAPD_RECLAIM: %s\n' "$line" >&2
			return 1
		}
		[[ ${n[retry]} == 0 && ${n[memcg_retry]} == 0 && ${n[warnings]} == 0 ]] || {
			printf 'FAIL: the patched kernel retried in reclaim: %s\n' "$line" >&2
			return 1
		}
	fi
	if [[ $kind == old && $mode == 1 ]]; then
		[[ $((n[atomic_fail] * 2)) -gt ${n[atomic]} && ${n[retry]} -gt 0 &&
			$((n[pswpout] * 10)) -lt $((n[asked] * 9)) ]] || {
			printf 'FAIL: the unpatched kernel did not fail most attempts: %s\n' "$line" >&2
			return 1
		}
	else
		[[ $((n[atomic_fail] * 10)) -lt ${n[atomic]} &&
			$((n[pswpout] * 10)) -gt $((n[asked] * 9)) ]] || {
			printf 'FAIL: the swap tables still fail: %s\n' "$line" >&2
			return 1
		}
	fi
}

check_log() {
	local log=$1 kind=$2 mode=$3 status=$4
	local reason='' count result result_at dump_at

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
		grep '^FAIL' "$log" >&2
		printf 'FAIL: a check failed, see %s\n' "$log" >&2
		return 1
	fi
	grep -q '^swap-table: kasan on$' "$log" || reason='kasan was off'
	grep -q '^swap-table: lockdep on$' "$log" || reason='lockdep was off'
	grep -q '^swap-table: defrag_mode default 0$' "$log" || reason='defrag_mode did not come up 0'
	grep -q '^swap-table: debug_locks=1$' "$log" || reason='lockdep turned off during the run'
	grep -qx 'swap-table: init 0 checks failed' "$log" || reason='the guest did not pass'
	if [[ -n $reason ]]; then
		printf 'FAIL: %s, see %s\n' "$reason" "$log" >&2
		return 1
	fi
	dump_at=$(grep -n '^=== dmesg$' "$log" | head -n 1 | cut -d: -f1 || true)
	count=$(grep -c "^swap-table: result kernel=$kind mode=$mode " "$log" || true)
	[[ $count -eq 1 ]] || {
		printf 'FAIL: no single %s result for defrag_mode %s, see %s\n' "$kind" "$mode" "$log" >&2
		return 1
	}
	result=$(grep -n "^swap-table: result kernel=$kind mode=$mode " "$log")
	result_at=${result%%:*}
	[[ -n $dump_at && $result_at -lt $dump_at ]] || {
		printf 'FAIL: the result is not ahead of the dmesg dump, see %s\n' "$log" >&2
		return 1
	}
	result=${result#*:}
	check_result "$result" "$kind" "$mode" || return
	echo "swap-table guest: passed ($result)"
}

# The setup gave up before the measurement, and nothing else went wrong.
no_state() {
	local log=$1 status=$2

	[[ $status == 0 ]] && grep -q '^swap-table: no state ' "$log" &&
		! grep -q '^swap-table: result ' "$log" &&
		! grep -q '^FAIL' "$log" && ! grep -q -E "$fault" "$log"
}

# The bits depend on the configuration, so they come from the tree.
gfp_masks() {
	local autoconf=$1 types=$2 out=$3 tmp name
	tmp=$(mktemp -d)
	mkdir -p "$tmp/linux"
	cp -- "$types" "$tmp/linux/gfp_types.h"
	printf '#define BIT(nr) (1UL << (nr))\n' >"$tmp/linux/bits.h"
	{
		printf '#include <stdio.h>\n#define __force\ntypedef unsigned int gfp_t;\n'
		printf '#include <linux/gfp_types.h>\nint main(void)\n{\n'
		for name in HIGH IO FS ZERO DIRECT_RECLAIM KSWAPD_RECLAIM NOWARN \
			COMP NOMEMALLOC HARDWALL; do
			printf '\tprintf("#define MASK_%s 0x%%xu\\n", (unsigned int)__GFP_%s);\n' \
				"$name" "$name"
		done
		printf '\treturn 0;\n}\n'
	} >"$tmp/masks.c"
	gcc -I "$tmp" -include "$autoconf" -o "$tmp/masks" "$tmp/masks.c"
	"$tmp/masks" >"$out"
	rm -rf -- "$tmp"
}

build_load() {
	local dir=$1 dest=$2
	gcc -O2 -Wall -Wextra -Werror -Wunused -static -I "$dir" -o "$dest" \
		"$here/swap-load.c"
}

selftest() {
	local tmp old new off_old off_new out st name bit=0

	tmp=$(mktemp -d)
	gcc -O2 -Wall -Wextra -Werror -Wunused -static -o "$tmp/console-drain" \
		"$here/console-drain.c"
	"$tmp/console-drain"
	{
		printf '#include <linux/bits.h>\nenum {\n'
		for name in HIGH IO FS ZERO DIRECT_RECLAIM KSWAPD_RECLAIM NOWARN \
			COMP NOMEMALLOC HARDWALL; do
			printf '\t%s_BIT,\n' "$name"
		done
		printf '};\n'
		for name in HIGH IO FS ZERO DIRECT_RECLAIM KSWAPD_RECLAIM NOWARN \
			COMP NOMEMALLOC HARDWALL; do
			printf '#define __GFP_%s ((__force gfp_t)BIT(%s_BIT))\n' "$name" "$name"
		done
	} >"$tmp/types.h"
	: >"$tmp/autoconf.h"
	gfp_masks "$tmp/autoconf.h" "$tmp/types.h" "$tmp/gfp-masks.h"
	for name in HIGH IO FS ZERO DIRECT_RECLAIM KSWAPD_RECLAIM NOWARN \
		COMP NOMEMALLOC HARDWALL; do
		grep -qx "$(printf '#define MASK_%s 0x%xu' "$name" $((1 << bit)))" \
			"$tmp/gfp-masks.h" || die "gfp-masks.h has the wrong MASK_$name"
		bit=$((bit + 1))
	done
	build_load "$tmp" "$tmp/swap-load"

	sample() {
		local kind=$1 mode=$2 fields=$3 dest=$4
		cat >"$dest" <<EOF
=== the guest
Linux 7.4.0
swap-table: kasan on
swap-table: lockdep on
swap-table: defrag_mode default 0
swap-table: result kernel=${kind} mode=${mode} ${fields}
=== dmesg
swap-table: debug_locks=1
swap-table: init 0 checks failed
reboot: Power down
EOF
	}
	rejects() {
		local log=$1 kind=$2 want=$3 mode=${4:-1}
		out=$(check_log "$log" "$kind" "$mode" 0 2>&1) && die "accepted, want '$want': $out"
		grep -q -- "$want" <<<"$out" || die "want '$want', got: $out"
	}
	# change FROM TO LOG
	change() {
		sed "s/ $1\\( \\|\$\\)/ $2\\1/" "$3" >"$tmp/bad.log"
		cmp -s "$3" "$tmp/bad.log" && die "the sample has no $1"
		return 0
	}
	off_old='free=40000 unmovable=0 whole=0 asked=80000 pswpout=80000 atomic=160 atomic_fail=0 wakes=0 retry=0 retry_fail=0 memcg=160 memcg_fail=0 memcg_retry=0 ms=60000 pswpin=80000 bad=0 warnings=0'
	off_new='free=40000 unmovable=0 whole=0 asked=80000 pswpout=80000 atomic=160 atomic_fail=0 wakes=160 retry=0 retry_fail=0 memcg=160 memcg_fail=0 memcg_retry=0 ms=60000 pswpin=80000 bad=0 warnings=0'
	old='free=40000 unmovable=0 whole=0 asked=80000 pswpout=2000 atomic=78000 atomic_fail=77990 wakes=0 retry=77990 retry_fail=77990 memcg=10 memcg_fail=0 memcg_retry=0 ms=60000 pswpin=2000 bad=0 warnings=6'
	new='free=40000 unmovable=0 whole=0 asked=80000 pswpout=80000 atomic=1000 atomic_fail=1 wakes=1000 retry=0 retry_fail=0 memcg=999 memcg_fail=0 memcg_retry=0 ms=60000 pswpin=80000 bad=0 warnings=0'
	sample old 0 "$off_old" "$tmp/off-old.log"
	sample new 0 "$off_new" "$tmp/off-new.log"
	sample old 1 "$old" "$tmp/old.log"
	sample new 1 "$new" "$tmp/new.log"
	check_log "$tmp/off-old.log" old 0 0 >/dev/null
	check_log "$tmp/off-new.log" new 0 0 >/dev/null
	check_log "$tmp/old.log" old 1 0 >/dev/null
	check_log "$tmp/new.log" new 1 0 >/dev/null

	# A log of one kernel under the name of the other.
	sed 's/kernel=old/kernel=new/' "$tmp/old.log" >"$tmp/bad.log"
	rejects "$tmp/bad.log" new 'did not pass __GFP_KSWAPD_RECLAIM'
	sed 's/kernel=new/kernel=old/' "$tmp/new.log" >"$tmp/bad.log"
	rejects "$tmp/bad.log" old 'the unpatched kernel passed'
	rejects "$tmp/new.log" old 'no single old result'
	rejects "$tmp/off-new.log" new 'for defrag_mode 1'
	# Each half of the patch alone.
	change retry=0 retry=1 "$tmp/new.log"
	rejects "$tmp/bad.log" new 'retried in reclaim'
	change memcg_retry=0 memcg_retry=1 "$tmp/new.log"
	rejects "$tmp/bad.log" new 'retried in reclaim'
	change warnings=0 warnings=1 "$tmp/new.log"
	rejects "$tmp/bad.log" new 'retried in reclaim'
	change wakes=1000 wakes=0 "$tmp/new.log"
	rejects "$tmp/bad.log" new 'did not pass __GFP_KSWAPD_RECLAIM'
	change atomic_fail=1 atomic_fail=100 "$tmp/new.log"
	rejects "$tmp/bad.log" new 'swap tables still fail'
	change atomic_fail=77990 atomic_fail=39000 "$tmp/old.log"
	rejects "$tmp/bad.log" old 'did not fail most attempts'
	change retry=77990 retry=0 "$tmp/old.log"
	rejects "$tmp/bad.log" old 'did not fail most attempts'
	change pswpout=2000 pswpout=75000 "$tmp/old.log"
	rejects "$tmp/bad.log" old 'did not fail most attempts'
	change pswpout=80000 pswpout=0 "$tmp/new.log"
	rejects "$tmp/bad.log" new 'nothing was swapped'
	change pswpout=80000 pswpout=70000 "$tmp/new.log"
	rejects "$tmp/bad.log" new 'swap tables still fail'
	change whole=0 whole=512 "$tmp/old.log"
	rejects "$tmp/bad.log" old 'not in the state under test'
	change unmovable=0 unmovable=17 "$tmp/old.log"
	rejects "$tmp/bad.log" old 'not in the state under test'
	change free=40000 free=900 "$tmp/old.log"
	rejects "$tmp/bad.log" old 'not in the state under test'
	sed 's/^swap-table: result .*/swap-table: no state unmovable=202 whole=0 warnings=0/' \
		"$tmp/new.log" >"$tmp/none.log"
	no_state "$tmp/none.log" 0 || die 'a guest without the state is not booted again'
	rejects "$tmp/none.log" new 'no single new result'
	no_state "$tmp/none.log" 124 && die 'a timeout is booted again'
	no_state "$tmp/new.log" 0 && die 'a guest with a result is booted again'
	printf 'BUG: KASAN: slab-use-after-free in swap_cluster_populate\n' >>"$tmp/none.log"
	no_state "$tmp/none.log" 0 && die 'a guest with a fault is booted again'
	# A failure with the sysctl at 0 says that memory was short.
	change atomic_fail=0 atomic_fail=150 "$tmp/off-old.log"
	rejects "$tmp/bad.log" old 'swap tables still fail' 0
	change bad=0 bad=3 "$tmp/new.log"
	rejects "$tmp/bad.log" new 'came back with other data'
	change atomic=1000 atomic=-4 "$tmp/new.log"
	rejects "$tmp/bad.log" new 'is not a count'
	sed 's/debug_locks=1/debug_locks=0/' "$tmp/new.log" >"$tmp/bad.log"
	rejects "$tmp/bad.log" new 'lockdep turned off'

	st=0
	timeout --kill-after=1 1 sleep 30 || st=$?
	[[ $st == 124 ]] || die "timeout returned $st, want 124"
	out=$(check_log "$tmp/old.log" old 1 "$st" 2>&1 || true)
	grep -q 'qemu timed out' <<<"$out" || die "timeout was not reported: $out"
	out=$(check_log "$tmp/old.log" old 1 2 2>&1 || true)
	grep -q 'qemu exited 2' <<<"$out" || die "a qemu failure was not reported: $out"
	while IFS= read -r line; do
		cp -- "$tmp/new.log" "$tmp/bad.log"
		printf '%s\n' "$line" >>"$tmp/bad.log"
		rejects "$tmp/bad.log" new 'reported a fault'
	done <<'EOF'
BUG: KASAN: slab-use-after-free in swap_cluster_populate
possible circular locking dependency detected
Kernel panic - not syncing: Fatal exception
Out of memory: Killed process 70 (swap-load)
WARNING: CPU: 0 PID: 1 at mm/swapfile.c:1
[    1.000000] WARNING: CPU: 0 PID: 1 at mm/swapfile.c:1
EOF
	cp -- "$tmp/old.log" "$tmp/bad.log"
	printf 'FAIL  swap-load 1 exited 137\n' >>"$tmp/bad.log"
	rejects "$tmp/bad.log" old 'a check failed'
	rm -rf -- "$tmp"
	echo 'swap-table log selftest: passed'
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
	for mode in 0 1; do
		check_log "${2:?usage: CHECK_ONLY=1 run.sh TREE WORKDIR}/serial-$mode.log" \
			"$kernel_kind" "$mode" 0
	done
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

usage='usage: ci/swap-table-defrag/run.sh TREE WORKDIR'
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
qemu=${QEMU:-qemu-system-x86_64}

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
	grep -qx 'CONFIG_DETECT_HUNG_TASK=y' "$config" || die 'hung task detection is off'
	grep -qx 'CONFIG_COMPACTION=y' "$config" || die 'compaction is off'
	grep -qx 'CONFIG_THP_SWAP=y' "$config" || die 'THP_SWAP is off'
	grep -qx 'CONFIG_HIST_TRIGGERS=y' "$config" || die 'histogram triggers are off'
	grep -qx 'CONFIG_DEBUG_VM=y' "$config" || die 'DEBUG_VM is off'
	grep -qx 'CONFIG_EVENT_TRACING=y' "$config" || die 'trace events are off'
	grep -qx 'CONFIG_PROC_FS=y' "$config" || die 'procfs is off'
	grep -qx 'CONFIG_SYSCTL=y' "$config" || die 'sysctl is off'
	if grep -q '^CONFIG_PAGE_OWNER=y' "$config"; then
		die 'PAGE_OWNER is on'
	fi
	kmake bzImage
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
	gfp_masks "$work/build/include/generated/autoconf.h" \
		"$tree/include/linux/gfp_types.h" "$work/gfp-masks.h"
	build_load "$work" "$stage/bin/swap-load"
	install "$here/init" "$stage/init"
	chmod 755 "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
	local mode=$1 append image accel cpu
	append="earlyprintk=serial,ttyS0,115200 console=ttyS0,115200"
	append+=" panic=1 oops=panic loglevel=7 tsc=reliable mitigations=off"
	append+=" sysctl.kernel.hung_task_timeout_secs=600"
	append+=" log_buf_len=16M swaptable.kernel=${kernel_kind}"
	append+=" swaptable.mode=${mode}"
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
	rm -f -- "$work/swap.img"
	truncate -s 4G "$work/swap.img"
	timeout --kill-after=20 "${TIMEOUT:-1800}" "$qemu" \
		-accel "$accel" -cpu "$cpu" -smp "${SMP:-2}" -m "${MEM:-1G}" \
		-display none -monitor none -no-reboot -nic none \
		-serial "file:$work/serial.raw" \
		-drive "file=$work/swap.img,format=raw,if=none,id=swap,cache=unsafe" \
		-device virtio-blk-pci,drive=swap,indirect_desc=off \
		-kernel "$image" -initrd "$work/initramfs.gz" \
		-append "$append"
}

if [[ -z ${IMAGE:-} && -z ${BOOT_ONLY:-} ]]; then
	if grep -q 'GFP_ATOMIC | __GFP_NOMEMALLOC' "$tree/mm/swapfile.c"; then
		[[ $kernel_kind == new ]] || die 'TREE has 0164, so it is not the old kernel'
	else
		[[ $kernel_kind == old ]] || die 'TREE does not have 0164'
	fi
	build
fi
[[ -z ${BUILD_ONLY:-} ]] || exit 0
for tool in busybox cpio gcc timeout; do
	command -v "$tool" >/dev/null || die "$tool is missing"
done
command -v "$qemu" >/dev/null || [[ -x $qemu ]] || die "$qemu is missing"
pack
for mode in 0 1; do
	log=$work/serial-$mode.log
	for try in 1 2 3; do
		status=0
		boot "$mode" || status=$?
		tr -d '\r' <"$work/serial.raw" >"$log"
		rm -f -- "$work/serial.raw" "$work/swap.img"
		no_state "$log" "$status" || break
		echo "run.sh: boot $try of defrag_mode $mode did not get to the state"
	done
	sed -n '/^=== the guest/,$p' "$log"
	check_log "$log" "$kernel_kind" "$mode" "$status"
done
