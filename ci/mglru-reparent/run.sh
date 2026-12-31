#!/usr/bin/env bash
# Build a kernel from TREE and remove memory cgroups under reclaim.
#
#   ci/mglru-reparent/run.sh TREE WORKDIR
#   ci/mglru-reparent/run.sh --selftest
#
# TREE is a Linux tree. KERNEL=new is the tree with 0155. KERNEL=old is
# the same tree without it. The configuration is defconfig,
# kvm_guest.config and guest.config. WORKDIR keeps the build and
# serial.log. From the environment:
#
#   ACCEL   kvm when /dev/kvm is readable and writable, otherwise tcg.
#           tcg uses thread=multi. ACCEL=kvm fails when /dev/kvm is not
#           readable and writable, including when it is set explicitly.
#   CPU     host,-hypervisor with kvm, qemu64,-hypervisor with tcg. With the
#           hypervisor bit the guest replaces its queued spinlocks with
#           unfair ones, and one CPU can then keep the LRU lock.
#   SMP     16
#   MEM     2G
#   ROUNDS  cgroups to remove, one after the other, default 5
#   LIMIT   seconds after which an offlining counts as stalled, default 60
#   RECLAIMERS  tasks that write to memory.reclaim, default 24
#   TIMEOUT of the guest, seconds, default 1800. A timeout fails the run
#   LOG     WORKDIR/serial.log. LOG.boot-N is a boot that ended in the
#           oops at boot_int3 below
#   IMAGE   boot this bzImage and do not build
#   BUILD_ONLY  1 does not start the guest
#   BOOT_ONLY   1 takes the kernel in WORKDIR, or IMAGE
#   CHECK_ONLY  1 reads LOG and does not build or boot. KERNEL selects
#               the verdict. TREE and WORKDIR are not used.
#
# An existing WORKDIR/build/.config is kept, so a second build of the
# same tree only recompiles what changed. Delete .config to configure
# again. reparent-load.c says what the guest does. The hung task detector
# reports a task that is blocked for 30 seconds. Only the old kernel may
# have such a report, and only for tasks that wait for cgroup_mutex while
# it retries. Neither kernel may report KASAN, lockdep, or a panic.
set -euo pipefail

export KBUILD_BUILD_USER=linux-rg
export KBUILD_BUILD_HOST=archlinux
export SOURCE_DATE_EPOCH=1766880000
export KBUILD_BUILD_TIMESTAMP
KBUILD_BUILD_TIMESTAMP=$(date -Ru -d "@${SOURCE_DATE_EPOCH}")
export KBUILD_BUILD_TIMESTAMP

here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
kernel_kind=${KERNEL:-new}
fault='KASAN:|UBSAN:|Oops:|BUG:|INFO: (rcu|possible|trying to register non-static key|lockdep is turned off)|(^WARNING:|\] WARNING:)|possible circular locking|suspicious RCU|Kernel panic'
hung='INFO: task .* blocked for more than'

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

field() {
	local key=$1 line=$2 value

	value=$(sed -n "s/.* ${key}=\\(-*[0-9][0-9]*\\).*/\\1/p" <<<"$line" | head -n 1)
	if [[ -z $value ]]; then
		printf 'FAIL: missing %s in: %s\n' "$key" "$line" >&2
		return 1
	fi
	printf '%s' "$value"
}

check_log() {
	local log=$1 kind=$2 status=$3
	local result reason='' count result_at dump_at hung_reports
	local rounds stalled limit offline ages other scanned left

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
	grep -q '^mglru-reparent: kasan on$' "$log" || reason='kasan was off'
	grep -q '^mglru-reparent: lockdep on$' "$log" || reason='lockdep was off'
	grep -q '^mglru-reparent: multi-gen LRU on$' "$log" || reason='the multi-gen LRU was off'
	grep -q '^mglru-reparent: debug_locks=1$' "$log" || reason='lockdep turned off during the run'
	grep -qx 'mglru-reparent: init 0 checks failed' "$log" || reason='the guest did not pass'
	if [[ -n $reason ]]; then
		printf 'FAIL: %s, see %s\n' "$reason" "$log" >&2
		return 1
	fi
	count=$(grep -c '^mglru-reparent: result ' "$log" || true)
	[[ $count -eq 1 ]] || {
		printf 'FAIL: the guest did not print one result line, see %s\n' "$log" >&2
		return 1
	}
	result=$(grep -m 1 '^mglru-reparent: result ' "$log")
	result_at=$(grep -n '^mglru-reparent: result ' "$log" | head -n 1 | cut -d: -f1)
	dump_at=$(grep -n '^=== dmesg$' "$log" | head -n 1 | cut -d: -f1 || true)
	[[ -n $dump_at && $result_at -lt $dump_at ]] || {
		printf 'FAIL: the result is not ahead of the dmesg dump, see %s\n' "$log" >&2
		return 1
	}
	rounds=$(field rounds "$result") || return
	stalled=$(field stalled "$result") || return
	limit=$(field limit_ms "$result") || return
	offline=$(field max_offline_ms "$result") || return
	ages=$(field age_calls "$result") || return
	other=$(field max_other_cgroup_ms "$result") || return
	scanned=$(field scanned_pages "$result") || return
	left=$(field file_left "$result") || return
	[[ $rounds -ge 1 && $scanned -ge 1 ]] || {
		printf 'FAIL: nothing reclaimed from the parent: %s\n' "$result" >&2
		return 1
	}
	[[ $left -eq 0 ]] || {
		printf 'FAIL: reclaim did not reach the pages of the removed cgroups: %s\n' "$result" >&2
		return 1
	}
	hung_reports=$(grep -c -E "$hung" "$log" || true)
	if [[ $kind == old ]]; then
		grep -q '^mglru-reparent: reparenting ages the parent$' "$log" || {
			printf 'FAIL: the unpatched kernel has no max_lru_gen_memcg, see %s\n' "$log" >&2
			return 1
		}
		[[ $stalled -ge 1 && $offline -ge $limit && $ages -gt $rounds ]] || {
			printf 'FAIL: the unpatched kernel did not stall: %s\n' "$result" >&2
			return 1
		}
	else
		grep -q '^mglru-reparent: reparenting does not age the parent$' "$log" || {
			printf 'FAIL: the patched kernel has max_lru_gen_memcg, see %s\n' "$log" >&2
			return 1
		}
		[[ $stalled -eq 0 && $offline -lt $limit && $other -lt $limit && $ages -eq 0 ]] || {
			printf 'FAIL: the patched kernel stalled: %s\n' "$result" >&2
			return 1
		}
		[[ $hung_reports -eq 0 ]] || {
			printf 'FAIL: the patched kernel has a hung task, see %s\n' "$log" >&2
			return 1
		}
	fi
	echo "mglru-reparent guest: passed (kernel=$kind hung_task_reports=$hung_reports ${result#mglru-reparent: result })"
}

# The switch to high resolution timers patches set_next_task_fair() while
# every CPU runs it. With tcg,thread=multi a CPU sometimes takes the
# breakpoint after the kernel has let go of it, and the boot ends in
# "Oops: int3". That happens with 0155 and without it, before /init. True
# only for that oops, and only when the guest has not started. highres=off
# avoids it, but then the unpatched kernel does not stall either.
boot_int3() {
	local log=$1
	! grep -q '^=== the guest' "$log" &&
		[[ $(grep -c -E "$fault" "$log") -ge 1 ]] &&
		grep -m 1 -E "$fault" "$log" | grep -q 'Oops: int3' &&
		grep -m 1 'RIP: ' "$log" | grep -q ':set_next_task_fair+'
}

selftest() {
	local tmp bad st out rest old_rest new_rest int3

	tmp=$(mktemp -d)
	gcc -O2 -Wall -Wextra -Werror -Wunused -static -o "$tmp/console-drain" \
		"$here/console-drain.c"
	gcc -O2 -Wall -Wextra -Werror -Wunused -static -o "$tmp/reparent-load" \
		"$here/reparent-load.c"
	"$tmp/console-drain"

	sample() {
		local kind=$1 rest=$2 dest=$3 ages='ages'
		[[ $kind == old ]] || ages='does not age'
		cat >"$dest" <<EOF
=== the guest
Linux 7.4.0
mglru-reparent: kasan on
mglru-reparent: lockdep on
mglru-reparent: multi-gen LRU on
mglru-reparent: reparenting ${ages} the parent
mglru-reparent: result ${rest}
=== dmesg
mglru-reparent: debug_locks=1
mglru-reparent: init 0 checks failed
reboot: Power down
EOF
	}
	# rejects LOG KERNEL STATUS TEXT
	rejects() {
		out=$(check_log "$1" "$2" "$3" 2>&1 || true)
		grep -q -- "$4" <<<"$out" || die "want '$4' for $1, got: $out"
	}
	# adds NAME FROM LINE writes FROM and one more line to NAME.
	adds() {
		bad=$tmp/$1
		cp -- "$tmp/$2.log" "$bad"
		printf '%s\n' "$3" >>"$bad"
	}
	old_rest='rounds=5 stalled=5 limit_ms=60000 max_offline_ms=60001 max_age_calls=90000 age_calls=400000 max_other_cgroup_ms=60010 max_after_reclaim_stopped_ms=20 scanned_pages=90000 other_cgroup_calls=40 file_left=0'
	new_rest='rounds=5 stalled=0 limit_ms=60000 max_offline_ms=80 max_age_calls=0 age_calls=0 max_other_cgroup_ms=90 max_after_reclaim_stopped_ms=0 scanned_pages=90000 other_cgroup_calls=40 file_left=0'
	sample old "$old_rest" "$tmp/old.log"
	sample new "$new_rest" "$tmp/new.log"
	check_log "$tmp/old.log" old 0 >/dev/null
	check_log "$tmp/new.log" new 0 >/dev/null
	rejects "$tmp/old.log" new 0 'the patched kernel has max_lru_gen_memcg'
	rejects "$tmp/new.log" old 0 'the unpatched kernel has no max_lru_gen_memcg'
	sample old "$new_rest" "$tmp/quiet.log"
	rejects "$tmp/quiet.log" old 0 'the unpatched kernel did not stall'
	sample new "$old_rest" "$tmp/stall.log"
	rejects "$tmp/stall.log" new 0 'the patched kernel stalled'
	sample new "${new_rest/other_cgroup_ms=90/other_cgroup_ms=60000}" "$tmp/other.log"
	rejects "$tmp/other.log" new 0 'the patched kernel stalled'
	sample new "${new_rest/file_left=0/file_left=4096}" "$tmp/left.log"
	rejects "$tmp/left.log" new 0 'did not reach the pages'
	sample new "${new_rest/scanned_pages=90000/scanned_pages=0}" "$tmp/idle.log"
	rejects "$tmp/idle.log" new 0 'nothing reclaimed'
	sample new "${new_rest/ stalled=0/}" "$tmp/short.log"
	rejects "$tmp/short.log" new 0 'missing stalled'

	adds hung-old.log old 'INFO: task kworker/0:1:9 blocked for more than 30 seconds.'
	check_log "$bad" old 0 >/dev/null
	adds hung-new.log new 'INFO: task kworker/0:1:9 blocked for more than 30 seconds.'
	rejects "$bad" new 0 'has a hung task'

	st=0
	timeout --kill-after=1 1 sleep 30 || st=$?
	[[ $st == 124 ]] || die "timeout returned $st, want 124"
	rejects "$tmp/old.log" old "$st" 'qemu timed out'
	rejects "$tmp/old.log" old 2 'qemu exited 2'
	for rest in \
		'BUG: KASAN: slab-use-after-free in lru_gen_reparent_memcg' \
		'possible circular locking dependency detected' \
		'INFO: rcu_preempt detected stalls on CPUs/tasks:' \
		'watchdog: BUG: soft lockup - CPU#0 stuck for 22s!' \
		'Kernel panic - not syncing: Fatal exception' \
		'WARNING: CPU: 0 PID: 1 at mm/vmscan.c:1' \
		'[    1.000000] WARNING: CPU: 0 PID: 1 at mm/vmscan.c:1'; do
		adds fault.log new "$rest"
		rejects "$bad" new 0 'reported a fault'
		adds fault.log old "$rest"
		rejects "$bad" old 0 'reported a fault'
	done
	int3=$'[    9.6] Oops: int3: 0000 [#1] SMP KASAN\n[    9.6] RIP: 0010:set_next_task_fair+0x710/0xb40'
	printf '%s\n' "$int3" >"$tmp/int3.log"
	boot_int3 "$tmp/int3.log" || die 'the int3 oops at boot was not recognized'
	rejects "$tmp/int3.log" new 0 'reported a fault'
	{ echo '=== the guest'; printf '%s\n' "$int3"; } >"$tmp/late.log"
	! boot_int3 "$tmp/late.log" || die 'an int3 oops in the guest would boot again'
	sed 's/set_next_task_fair/evict_folios/' "$tmp/int3.log" >"$tmp/else.log"
	! boot_int3 "$tmp/else.log" || die 'an int3 oops elsewhere would boot again'
	{ echo 'BUG: KASAN: use-after-free in f'; printf '%s\n' "$int3"; } >"$tmp/first.log"
	! boot_int3 "$tmp/first.log" || die 'a fault before the int3 would boot again'
	! boot_int3 "$tmp/new.log" || die 'a good log would boot again'
	adds guestfail.log old 'FAIL  no zram swap'
	rejects "$bad" old 0 'a check failed'
	adds twice.log new "mglru-reparent: result $new_rest"
	rejects "$bad" new 0 'did not print one result line'
	sed 's/debug_locks=1/debug_locks=0/' "$tmp/new.log" >"$tmp/locks.log"
	rejects "$tmp/locks.log" new 0 'lockdep turned off'
	sed 's/kasan on/kasan/' "$tmp/new.log" >"$tmp/nokasan.log"
	rejects "$tmp/nokasan.log" new 0 'kasan was off'
	if [[ -r /dev/kvm && -w /dev/kvm ]]; then
		out=$(ACCEL_CHECK_ONLY=1 "$here/run.sh")
		[[ $out == 'ACCEL=kvm' ]] || die "auto-select ignored a usable kvm: $out"
		out=$(ACCEL=kvm ACCEL_CHECK_ONLY=1 "$here/run.sh")
		[[ $out == 'ACCEL=kvm' ]] || die "explicit kvm was rejected: $out"
	else
		out=$(ACCEL_CHECK_ONLY=1 "$here/run.sh")
		[[ $out == 'ACCEL=tcg' ]] || die "auto-select did not fall back to tcg: $out"
		out=$(ACCEL=kvm ACCEL_CHECK_ONLY=1 "$here/run.sh" 2>&1 || true)
		grep -q 'this run needs /dev/kvm' <<<"$out" ||
			die "explicit kvm was accepted without /dev/kvm: $out"
	fi
	out=$(ACCEL=bogus ACCEL_CHECK_ONLY=1 "$here/run.sh" 2>&1 || true)
	grep -q 'ACCEL is tcg or kvm' <<<"$out" || die "a bad ACCEL was accepted: $out"
	rm -rf -- "$tmp"
	echo 'mglru-reparent log selftest: passed'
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
fi
case $ACCEL in
tcg | kvm) ;;
*) die "ACCEL is tcg or kvm" ;;
esac
if [[ $ACCEL == kvm && ( ! -r /dev/kvm || ! -w /dev/kvm ) ]]; then
	die "this run needs /dev/kvm"
fi

if [[ -z ${CPU:-} ]]; then
	if [[ $ACCEL == kvm ]]; then
		CPU=host,-hypervisor
	else
		CPU=qemu64,-hypervisor
	fi
fi
if [[ ${ACCEL_CHECK_ONLY:-} == 1 ]]; then
	printf 'ACCEL=%s\n' "$ACCEL"
	exit 0
fi

usage='usage: ci/mglru-reparent/run.sh TREE WORKDIR'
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
	grep -qx 'CONFIG_DETECT_HUNG_TASK=y' "$config" || die 'hung task detection is off'
	grep -qx 'CONFIG_LRU_GEN=y' "$config" || die 'the multi-gen LRU is off'
	grep -qx 'CONFIG_MEMCG=y' "$config" || die 'CONFIG_MEMCG is off'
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
	gcc -O2 -Wall -Wextra -Werror -Wunused -static -o "$stage/bin/reparent-load" \
		"$here/reparent-load.c"
	install "$here/init" "$stage/init"
	chmod 755 "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
	local append image accel cpu
	append="earlyprintk=serial,ttyS0,115200 console=ttyS0,115200"
	append+=" panic=1 oops=panic loglevel=7 tsc=reliable mitigations=off"
	append+=" sysctl.kernel.hung_task_timeout_secs=30"
	# A disk that takes half a second for each request, one at a time.
	append+=" null_blk.nr_devices=1 null_blk.irqmode=2 null_blk.submit_queues=1"
	append+=" null_blk.completion_nsec=500000000 null_blk.hw_queue_depth=1"
	append+=" mglru_reparent.kernel=${kernel_kind}"
	append+=" mglru_reparent.rounds=${ROUNDS:-5}"
	append+=" mglru_reparent.limit=${LIMIT:-60}"
	append+=" mglru_reparent.reclaimers=${RECLAIMERS:-24}"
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
	timeout --kill-after=20 "${TIMEOUT:-1800}" qemu-system-x86_64 \
		-accel "$accel" -cpu "$cpu" -smp "${SMP:-16}" -m "${MEM:-2G}" \
		-display none -monitor none -no-reboot -nic none \
		-serial "file:$work/serial.raw" \
		-kernel "$image" -initrd "$work/initramfs.gz" \
		-append "$append"
}

if [[ -z ${IMAGE:-} && -z ${BOOT_ONLY:-} ]]; then
	build
fi
[[ -z ${BUILD_ONLY:-} ]] || exit 0
for tool in busybox qemu-system-x86_64 cpio gcc timeout; do
	command -v "$tool" >/dev/null || die "$tool is missing"
done
pack
for try in 1 2 3; do
	status=0
	boot || status=$?
	tr -d '\r' <"$work/serial.raw" >"$log"
	rm -f -- "$work/serial.raw"
	if [[ $ACCEL != tcg || $try == 3 ]] || ! boot_int3 "$log"; then
		break
	fi
	cp -- "$log" "$log.boot-$try"
	echo "mglru-reparent: boot $try ended in Oops: int3 before /init, see $log.boot-$try. Booting again."
done
sed -n '/^=== the guest/,$p' "$log"
check_log "$log" "$kernel_kind" "$status"
