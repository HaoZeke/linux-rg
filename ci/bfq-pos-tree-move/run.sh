#!/usr/bin/env bash
# Build a kernel from TREE, and move readers between cgroups and remove
# the cgroups under BFQ.
#
#   ci/bfq-pos-tree-move/run.sh TREE WORKDIR
#   ci/bfq-pos-tree-move/run.sh --selftest
#
# TREE is a Linux tree. KERNEL=new is the tree with 0165. KERNEL=old is
# the same tree without it. TREE is not changed, and no hook is added. The
# configuration is defconfig, kvm_guest.config and guest.config. WORKDIR
# keeps the build, tree.log and dispatch.log. From the environment:
#
#   CASES   tree dispatch. One boot for each, because the first report
#           turns lockdep off. init describes both
#   ACCEL   kvm when /dev/kvm is readable and writable, otherwise tcg.
#           tcg uses thread=multi. ACCEL=kvm fails when that device is
#           not readable and writable.
#   CPU     host with kvm, qemu64 with tcg
#   SMP     4
#   MEM     2G
#   TIMEOUT of one guest, seconds, default 1800. A timeout fails the run
#   IMAGE   boot this bzImage and do not build
#   BUILD_ONLY  1 does not start the guest
#   BOOT_ONLY   1 takes the kernel in WORKDIR, or IMAGE
#
# An existing WORKDIR/build/.config is kept. The run passes when the old
# kernel has the KASAN report of the position tree and the lockdep report
# of queue_lock, and when the new kernel finishes every round of both cases
# with no report. The old number of KASAN reports depends on timing, and
# only more than 0 is asked for.
#
# The disk is limited to 50 requests a second and has 16 tags, so the
# reads wait in BFQ while the readers move.
set -euo pipefail

export KBUILD_BUILD_USER=linux-rg
export KBUILD_BUILD_HOST=archlinux
export SOURCE_DATE_EPOCH=1766880000
KBUILD_BUILD_TIMESTAMP=$(date -Ru -d "@${SOURCE_DATE_EPOCH}")
export KBUILD_BUILD_TIMESTAMP

here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
kernel_kind=${KERNEL:-new}
fault='KASAN:|UBSAN:|Oops:|BUG:|INFO: (task|rcu|possible|trying to register non-static key|lockdep is turned off)|(^WARNING:|\] WARNING:)|possible circular locking|possible recursive locking|suspicious RCU|Kernel panic'

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

field() {
	local value
	value=$(printf ' %s\n' "$2" | sed -n "s/.* ${1}=\\([^ ]*\\).*/\\1/p" | head -n 1)
	printf '%s' "${value:-missing}"
}

positive() {
	[[ $1 =~ ^[1-9][0-9]*$ ]]
}

# The reports themselves, so a fault of another kind does not pass as the
# one that 0165 fixes.
has_tree_report() {
	grep -q 'BUG: KASAN: slab-use-after-free in rb_erase' "$1" &&
		grep -q ' bfq_remove_request+' "$1" &&
		grep -q ' bfq_pd_alloc+' "$1"
}

has_dispatch_report() {
	grep -q 'WARNING: possible recursive locking detected' "$1" &&
		grep -q '(&q->queue_lock)' "$1" &&
		grep -q ' bfq_pd_offline+' "$1"
}

check_log() {
	local log=$1 kind=$2 case=$3 status=$4 want result key

	bad() {
		printf 'FAIL: %s, see %s\n' "$1" "$log" >&2
		return 1
	}
	if [[ $status -eq 124 || $status -eq 137 ]]; then
		bad 'qemu timed out' || return
	fi
	[[ $status -eq 0 ]] || bad "qemu exited $status" || return
	if [[ $kind == new ]] && grep -n -E -m 1 -A 30 "$fault" "$log" >&2; then
		bad 'the kernel reported a fault' || return
	fi
	if grep '^FAIL' "$log" >&2; then
		bad 'a check failed' || return
	fi
	for want in 'bfq-pos-tree: kasan on' 'bfq-pos-tree: lockdep on' \
		'bfq-pos-tree: init 0 checks failed' '=== dmesg'; do
		grep -qxF "$want" "$log" || bad "the log has no line '$want'" || return
	done
	[[ $(grep -c '^bfq-pos-tree: result ' "$log") -eq 1 ]] ||
		bad 'the guest did not print one result line' || return
	result=$(grep '^bfq-pos-tree: result ' "$log")
	[[ $(field kernel "$result") == "$kind" ]] ||
		bad "the result is not from KERNEL=$kind: $result" || return
	[[ $(field case "$result") == "$case" ]] ||
		bad "the result is not from case $case: $result" || return
	# The old dispatch kernel locks up the CPU of the first rmdir, often before
	# that is counted. Its report has to come from bfq_pd_offline().
	for key in removed moves; do
		[[ $kind-$case-$key != old-dispatch-removed ]] || continue
		positive "$(field "$key" "$result")" ||
			bad "$key is not a positive count: $result" || return
	done
	case $kind-$case in
	old-tree)
		for key in kasan uaf; do
			positive "$(field "$key" "$result")" ||
				bad "$key is not a positive count: $result" || return
		done
		has_tree_report "$log" ||
			bad 'the kernel without 0165 has no use-after-free in rb_erase' || return
		;;
	old-dispatch)
		has_dispatch_report "$log" ||
			bad 'the kernel without 0165 has no recursive queue_lock report' || return
		;;
	new-*)
		[[ $(field rounds "$result") == 10 ]] ||
			bad "the guest did not finish 10 rounds: $result" || return
		positive "$(field reads "$result")" ||
			bad "reads is not a positive count: $result" || return
		[[ $(field kasan "$result") == 0 && $(field uaf "$result") == 0 &&
			$(field lockdep "$result") == 0 ]] ||
			bad "the guest counted a report: $result" || return
		[[ $(field debug_locks "$result") == 1 ]] ||
			bad "debug_locks is not 1: $result" || return
		;;
	esac
	printf 'ok: KERNEL=%s %s\n' "$kind" "${result#bfq-pos-tree: result kernel="$kind" }"
}

selftest() {
	local tmp c

	tmp=$(mktemp -d)
	# sample KERNEL CASE ROUNDS KASAN LOCKDEP DEBUG_LOCKS
	sample() {
		cat <<EOT
=== the guest
bfq-pos-tree: kasan on
bfq-pos-tree: lockdep on
bfq-pos-tree: result kernel=$1 case=$2 rounds=$3 removed=30 moves=480 reads=30000 kasan=$4 uaf=$4 lockdep=$5 debug_locks=$6
=== dmesg
EOT
		if [[ $4 != 0 ]]; then
			cat <<'EOT'
[    9.1] BUG: KASAN: slab-use-after-free in rb_erase+0x10/0x20
[    9.1]  bfq_remove_request+0x10/0x20
[    9.1]  bfq_pd_alloc+0x10/0x20
EOT
		fi
		if [[ $5 != 0 ]]; then
			cat <<'EOT'
[    9.1] WARNING: possible recursive locking detected
[    9.1] ffff888000000000 (&q->queue_lock){-.-.}-{3:3}, at: blk_mq_run_hw_queue+0x10/0x20
[    9.1]  bfq_pd_offline+0x10/0x20
EOT
		fi
		echo 'bfq-pos-tree: init 0 checks failed'
	}
	# reject LOG KERNEL CASE STATUS WHAT MESSAGE
	reject() {
		if check_log "$tmp/$1" "$2" "$3" "$4" >"$tmp/out" 2>&1; then
			die "$5 was accepted"
		fi
		grep -q -- "$6" "$tmp/out" || die "$5 was not named: $(cat "$tmp/out")"
	}
	sample old tree 10 9 0 0 >"$tmp/old-tree"
	sample old dispatch 0 0 1 0 >"$tmp/old-dispatch"
	for c in tree dispatch; do
		sample new "$c" 10 0 0 1 >"$tmp/new-$c"
		check_log "$tmp/old-$c" old "$c" 0 >/dev/null
		check_log "$tmp/new-$c" new "$c" 0 >/dev/null
		reject "new-$c" new "$c" 124 'a timeout' 'qemu timed out'
		reject "new-$c" new "$c" 2 'a qemu failure' 'qemu exited 2'
		reject "new-$c" old "$c" 0 'a new log as old' 'not from KERNEL=old'
		sample old "$c" 10 0 0 1 >"$tmp/clean"
		reject clean old "$c" 0 'an old kernel with no report' 'kernel without 0165 has no\|kasan is not a positive count'
		sed 's/rounds=10/rounds=9/' "$tmp/new-$c" >"$tmp/short"
		reject short new "$c" 0 'a run that stopped early' 'finish 10 rounds'
	done
	reject new-tree new dispatch 0 'a tree log as dispatch' 'not from case dispatch'
	# Each old report belongs to its own case.
	sed 's/case=dispatch/case=tree/' "$tmp/old-dispatch" >"$tmp/crossed"
	reject crossed old tree 0 'a lockdep report as the tree case' 'kasan is not a positive count'
	sed '/BUG: KASAN/d' "$tmp/old-tree" >"$tmp/unseen"
	reject unseen old tree 0 'a count with no report' 'no use-after-free'
	sed 's/case=tree/case=dispatch/' "$tmp/old-tree" >"$tmp/crossed"
	reject crossed old dispatch 0 'a KASAN report as the dispatch case' 'no recursive'
	sample new tree 10 1 0 1 >"$tmp/uaf"
	reject uaf new tree 0 'a KASAN report' 'reported a fault'
	sample new dispatch 10 0 1 1 >"$tmp/recursive"
	reject recursive new dispatch 0 'a lockdep report' 'reported a fault'
	sed 's/kasan=0/kasan=1/' "$tmp/new-tree" >"$tmp/counted"
	reject counted new tree 0 'a counted report' 'counted a report'
	for c in kasan uaf; do
		sed "s/ $c=9/ $c=0/" "$tmp/old-tree" >"$tmp/uncounted"
		reject uncounted old tree 0 "an old run with $c=0" "$c is not a positive count"
	done
	sed 's/debug_locks=1/debug_locks=0/' "$tmp/new-tree" >"$tmp/locks"
	reject locks new tree 0 'debug_locks=0' 'debug_locks is not 1'
	sed 's/moves=480/moves=0/' "$tmp/new-tree" >"$tmp/still"
	reject still new tree 0 'a run with no move' 'moves is not a positive count'
	sed 's/removed=30/removed=0/' "$tmp/new-dispatch" >"$tmp/kept"
	reject kept new dispatch 0 'a run with no removal' 'removed is not a positive count'
	sed 's/removed=30/removed=0/' "$tmp/old-dispatch" >"$tmp/locked"
	check_log "$tmp/locked" old dispatch 0 >/dev/null
	sed '/bfq_pd_offline/d' "$tmp/locked" >"$tmp/elsewhere"
	reject elsewhere old dispatch 0 'a report from another path' 'no recursive'
	sed 's/reads=30000/reads=0/' "$tmp/new-tree" >"$tmp/idle"
	reject idle new tree 0 'a run with no read' 'reads is not a positive count'
	grep -v ' result ' "$tmp/new-tree" >"$tmp/none"
	reject none new tree 0 'a log with no result' 'one result line'
	{ echo 'FAIL  a reader failed'; cat "$tmp/new-tree"; } >"$tmp/failed"
	reject failed new tree 0 'a failed check' 'a check failed'
	rm -rf -- "$tmp"
	echo 'bfq-pos-tree harness log selftest: passed'
}

if [[ ${1:-} == --selftest ]]; then
	selftest
	exit 0
fi

case $kernel_kind in
new | old) ;;
*) die 'KERNEL is new or old' ;;
esac

read -r -a cases <<<"${CASES:-tree dispatch}"
for c in "${cases[@]}"; do
	[[ $c == tree || $c == dispatch ]] || die 'CASES takes tree and dispatch'
done

if [[ -z ${ACCEL:-} ]]; then
	if [[ -r /dev/kvm && -w /dev/kvm ]]; then
		ACCEL=kvm
	else
		ACCEL=tcg
	fi
fi
case $ACCEL in
tcg) CPU=${CPU:-qemu64} ;;
kvm)
	[[ -r /dev/kvm && -w /dev/kvm ]] || die 'this run needs /dev/kvm'
	CPU=${CPU:-host}
	;;
*) die 'ACCEL is tcg or kvm' ;;
esac

usage='usage: ci/bfq-pos-tree-move/run.sh TREE WORKDIR'
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)

# Every commit, so a tree with a part of 0165 is neither kernel.
check_tree() {
	local move=0 dispatch=0 delay=0
	if sed -n '/^void bfq_bfqq_move(/,/^}/p' "$tree/block/bfq-cgroup.c" |
		grep -q 'rb_erase(&bfqq->pos_node, bfqq->pos_root)'; then
		move=1
	fi
	if sed -n '/^void bfq_schedule_dispatch(/,/^}/p' "$tree/block/bfq-iosched.c" |
		grep -q 'blk_mq_delay_run_hw_queues(bfqd->queue, 0)'; then
		dispatch=1
	fi
	if sed -n '/^void blk_mq_delay_run_hw_queues(/,/^}/p' "$tree/block/blk-mq.c" |
		grep -q 'if (msecs && delayed_work_pending(&hctx->run_work))'; then
		delay=1
	fi
	case $kernel_kind-$move$dispatch$delay in
	new-111 | old-000) ;;
	new-*) die 'TREE does not have 0165' ;;
	old-*) die 'TREE has 0165, so it is not the old kernel' ;;
	esac
}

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
	kmake bzImage
}

pack() {
	local name stage=$work/stage
	rm -rf -- "$stage"
	mkdir -p -- "$stage"/{bin,dev,proc,sys,tmp}
	for name in $(busybox --list); do
		ln -s busybox "$stage/bin/$name"
	done
	rm -f -- "$stage/bin/busybox"
	install "$(command -v busybox)" "$stage/bin/busybox"
	gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/bfqio" "$here/bfqio.c"
	install -m 755 "$here/init" "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
	local case=$1 append accel=$ACCEL status=0 log=$work/$1.log
	local image=${IMAGE:-$work/build/arch/x86/boot/bzImage}
	append='earlyprintk=serial,ttyS0,115200 console=ttyS0,115200'
	append+=' panic=1 oops=panic loglevel=7 tsc=reliable mitigations=off'
	append+=' sysctl.kernel.hung_task_timeout_secs=600 log_buf_len=4M'
	# Report every round, not only the first use after free.
	append+=' kasan_multi_shot'
	append+=" cgroup_no_v1=io bfqpos.kernel=${kernel_kind} bfqpos.case=${case}"
	if [[ $accel == tcg ]]; then
		accel='tcg,thread=multi'
		append+=' no_timer_check'
	fi
	[[ -f $image ]] || die "no kernel $image"
	rm -f -- "$work/disk.img"
	truncate -s 64M "$work/disk.img"
	: >"$work/serial.raw"
	timeout --kill-after=20 "${TIMEOUT:-1800}" qemu-system-x86_64 \
		-accel "$accel" -cpu "$CPU" -smp "${SMP:-4}" -m "${MEM:-2G}" \
		-display none -monitor none -no-reboot -nic none \
		-serial "file:$work/serial.raw" \
		-drive "file=$work/disk.img,if=none,format=raw,id=disk0,throttling.iops-total=50" \
		-device virtio-blk-pci,drive=disk0,num-queues=1,queue-size=16 \
		-kernel "$image" -initrd "$work/initramfs.gz" \
		-append "$append" || status=$?
	tr -d '\r' <"$work/serial.raw" >"$log"
	rm -f -- "$work/serial.raw" "$work/disk.img"
	echo "=== KERNEL=$kernel_kind case=$case accel=$accel cpu=$CPU"
	sed -n '/^=== the guest/,$p' "$log"
	check_log "$log" "$kernel_kind" "$case" "$status"
}

if [[ -z ${IMAGE:-} && -z ${BOOT_ONLY:-} ]]; then
	check_tree
	build
fi
[[ -z ${BUILD_ONLY:-} ]] || exit 0
for tool in busybox qemu-system-x86_64 cpio gcc timeout; do
	command -v "$tool" >/dev/null || die "$tool is missing"
done
pack
for c in "${cases[@]}"; do
	boot "$c"
done
