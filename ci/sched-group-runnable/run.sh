#!/usr/bin/env bash
# Build a kernel from TREE and watch where the load balancer puts busy tasks.
#
#   ci/sched-group-runnable/run.sh TREE WORKDIR
#   ci/sched-group-runnable/run.sh --selftest
#
# TREE is a Linux tree. KERNEL=new is the tree with 0163. KERNEL=old is the
# same tree without it. TREE is not changed, and no hook is added. The
# configuration is defconfig, kvm_guest.config and guest.config. WORKDIR
# keeps the build and a serial log for each topology. From the environment:
#
#   ACCEL   kvm when /dev/kvm is readable and writable, otherwise tcg.
#           tcg uses thread=multi. ACCEL=kvm fails when that device is
#           not readable and writable.
#   TOPO    even, uneven, or both (default), see init
#   ROUNDS  of the even load, default 40
#   SECONDS_EACH  of each uneven load, default 30
#   DEBUG   1 adds debug.config. Only the absence of reports is judged
#   TIMEOUT of each guest, seconds, default 1800. A timeout fails the run
#   IMAGE   boot this bzImage and do not build
#   BUILD_ONLY  1 does not start a guest
#   BOOT_ONLY   1 takes the kernel in WORKDIR, or IMAGE
#
# The CPU model is fixed, because the topology needs hotplugged CPUs of a
# known type. An existing WORKDIR/build/.config is kept.
#
# The even run judges the rounds with one and two delayed sleepers together.
# The old kernel has to move a busy task in more than three quarters of them
# and the new kernel in fewer than half, for other balancing still moves one
# now and then. In the uneven run the new kernel has to keep two tasks in the
# small group, and the old kernel has to drift from that, when the tasks start
# spread or in the small group. The start in the large group is printed and not
# judged: with one task in the small group and five in the large one both have
# three idle CPUs, and the balancer stops at that before it gets to the code
# that 0163 changes. Neither kernel may report a fault.
set -euo pipefail

export KBUILD_BUILD_USER=linux-rg
export KBUILD_BUILD_HOST=archlinux
export SOURCE_DATE_EPOCH=1766880000
KBUILD_BUILD_TIMESTAMP=$(date -Ru -d "@${SOURCE_DATE_EPOCH}")
export KBUILD_BUILD_TIMESTAMP

here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
kernel_kind=${KERNEL:-new}
debug=${DEBUG:-0}
fault='KASAN:|UBSAN:|Oops:|BUG:|INFO: (task|rcu|possible|trying to register non-static key|lockdep is turned off)|(^WARNING:|\] WARNING:)|possible circular locking|suspicious RCU|Kernel panic'

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

field() {
	local value
	value=$(printf ' %s\n' "$2" | sed -n "s/.* ${1}=\\([^ ]*\\).*/\\1/p" | head -n 1)
	printf '%s' "${value:-missing}"
}

number() {
	[[ $1 =~ ^[0-9]+(\.[0-9]+)?$ ]]
}

# check_log LOG KIND TOPO QEMU_STATUS DEBUG
check_log() {
	local log=$1 kind=$2 topo=$3 status=$4 debugged=$5
	local want line rounds moved level n state=off all=0 sum=0

	bad() {
		printf 'FAIL: %s, see %s\n' "$1" "$log" >&2
		return 1
	}
	if [[ $status -eq 124 || $status -eq 137 ]]; then
		bad 'qemu timed out' || return
	fi
	[[ $status -eq 0 ]] || bad "qemu exited $status" || return
	if grep -n -E -m 1 -A 20 "$fault" "$log" >&2; then
		bad 'the kernel reported a fault' || return
	fi
	if grep '^FAIL' "$log" >&2; then
		bad 'a check failed' || return
	fi
	[[ $debugged != 1 ]] || state=on
	for want in "sched-group: mode=$kind topo=$topo" \
		"sched-group: kasan $state" "sched-group: lockdep $state" \
		'sched-group: init 0 checks failed' '=== dmesg'; do
		grep -qxF "$want" "$log" || bad "the log has no line '$want'" || return
	done
	if [[ $debugged == 1 ]]; then
		grep -qxF 'sched-group: debug_locks=1' "$log" ||
			bad 'lockdep turned itself off' || return
	fi
	case $topo in
	even)
		for n in 0 1 2; do
			line=$(grep "^sched-group: delayed sleepers=$n " "$log" || true)
			rounds=$(field rounds "$line")
			moved=$(field moved "$line")
			number "$rounds" && number "$moved" && ((rounds > 0)) ||
				bad "no result for $n sleepers: $line" || return
			if [[ $n == 0 ]]; then
				[[ $debugged == 1 ]] || ((moved * 4 <= rounds)) ||
					bad "a busy task moved with no sleeper: $line" || return
			else
				all=$((all + rounds)) sum=$((sum + moved))
			fi
		done
		if [[ $debugged == 1 ]]; then
			:
		elif [[ $kind == old ]]; then
			((sum * 4 > all * 3)) ||
				bad "the kernel without 0163 kept the busy tasks, $sum of $all" || return
		else
			((sum * 2 < all)) ||
				bad "a busy task moved for no gain, $sum of $all" || return
		fi
		;;
	uneven)
		for n in spread small large; do
			line=$(grep "^sched-group: unequal start=$n " "$log" || true)
			level=$(field level_pct "$line")
			number "$level" || bad "no result from $n: $line" || return
			[[ $debugged != 1 && $n != large ]] || continue
			if [[ $kind == new ]]; then
				((${level%.*} >= 80)) ||
					bad "the groups are not level: $line" || return
			else
				((${level%.*} < 50)) ||
					bad "the kernel without 0163 kept the groups level: $line" || return
			fi
		done
		;;
	esac
	printf 'ok: KERNEL=%s TOPO=%s\n' "$kind" "$topo"
}

selftest() {
	local tmp

	tmp=$(mktemp -d)
	head_of() {
		cat <<EOF
=== the guest
sched-group: mode=$1 topo=$2
sched-group: kasan off
sched-group: lockdep off
EOF
	}
	tail_of() {
		printf '%s\n' '=== dmesg' 'sched-group: init 0 checks failed'
	}
	even() {
		local n
		head_of "$1" even
		for n in 0 1 2; do
			echo "sched-group: delayed sleepers=$n rounds=40 window_ms=250 moved=$([[ $n == 0 ]] && echo 0 || echo "$2") first_move_ms=9 still_delayed=9 set_up_again=0"
		done
		tail_of
	}
	uneven() {
		local n
		head_of "$1" uneven
		for n in spread small large; do
			echo "sched-group: unequal start=$n seconds=30 samples=1500 small_avg=2.00 small_last=2 level_pct=$2 shared_cores_avg=0.61 moves=3"
		done
		tail_of
	}
	reject() {
		if check_log "$tmp/$1" "$2" "$3" "$4" 0 >"$tmp/out" 2>&1; then
			die "$5 was accepted"
		fi
		grep -q -- "$6" "$tmp/out" || die "$5 was not named: $(cat "$tmp/out")"
	}
	even old 39 >"$tmp/old"
	even new 1 >"$tmp/new"
	uneven old 1.2 >"$tmp/uold"
	uneven new 99.0 >"$tmp/unew"
	check_log "$tmp/old" old even 0 0 >/dev/null
	check_log "$tmp/new" new even 0 0 >/dev/null
	check_log "$tmp/uold" old uneven 0 0 >/dev/null
	check_log "$tmp/unew" new uneven 0 0 >/dev/null
	reject old new even 0 'an old log as new' "mode=new topo=even"
	reject new new uneven 0 'an even log as uneven' "topo=uneven"
	even new 20 >"$tmp/a"
	reject a new even 0 'a new kernel that moves tasks' 'moved for no gain'
	even old 30 >"$tmp/a"
	reject a old even 0 'an old kernel that moves none' 'kept the busy tasks'
	uneven new 40.0 >"$tmp/a"
	reject a new uneven 0 'uneven groups with 0163' 'not level'
	uneven old 99.0 >"$tmp/a"
	reject a old uneven 0 'level groups without 0163' 'kept the groups level'
	sed 's/sleepers=0 rounds=40 window_ms=250 moved=0/sleepers=0 rounds=40 window_ms=250 moved=11/' \
		"$tmp/old" >"$tmp/a"
	reject a old even 0 'moves in the control' 'moved with no sleeper'
	grep -v 'sleepers=2' "$tmp/new" >"$tmp/a"
	reject a new even 0 'a missing result' 'no result for 2 sleepers'
	sed '/start=large/s/level_pct=99.0/level_pct=0.0/' "$tmp/unew" >"$tmp/a"
	check_log "$tmp/a" new uneven 0 0 >/dev/null
	sed '/start=small/s/level_pct=99.0/level_pct=0.0/' "$tmp/unew" >"$tmp/a"
	reject a new uneven 0 'a crowded small group' 'not level'
	grep -v 'start=large' "$tmp/unew" >"$tmp/a"
	reject a new uneven 0 'a missing start' 'no result from large'
	reject new new even 124 'a timeout' 'qemu timed out'
	reject new new even 2 'a qemu failure' 'qemu exited 2'
	sed '/=== dmesg/a [    9.1] BUG: unable to handle page fault' "$tmp/new" >"$tmp/a"
	reject a new even 0 'an oops' 'reported a fault'
	sed '/=== dmesg/i FAIL  sg-load: fork' "$tmp/new" >"$tmp/a"
	reject a new even 0 'a failed load' 'a check failed'
	if check_log "$tmp/new" new even 0 1 >/dev/null 2>&1; then
		die 'a plain kernel was accepted as DEBUG=1'
	fi
	rm -rf -- "$tmp"
	echo 'sched-group harness log selftest: passed'
}

if [[ ${1:-} == --selftest ]]; then
	selftest
	exit 0
fi

case $kernel_kind in
new | old) ;;
*) die 'KERNEL is new or old' ;;
esac
case ${TOPO:-both} in
both) topos=(even uneven) ;;
even | uneven) topos=("$TOPO") ;;
*) die 'TOPO is even, uneven or both' ;;
esac
if [[ -z ${ACCEL:-} ]]; then
	if [[ -r /dev/kvm && -w /dev/kvm ]]; then
		ACCEL=kvm
	else
		ACCEL=tcg
	fi
fi
case $ACCEL in
tcg) ;;
kvm) [[ -r /dev/kvm && -w /dev/kvm ]] || die 'this run needs /dev/kvm' ;;
*) die 'ACCEL is tcg or kvm' ;;
esac

usage='usage: ci/sched-group-runnable/run.sh TREE WORKDIR'
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)

check_tree() {
	if grep -q 'nr_running = rq->nr_running - cfs_h_nr_delayed(rq);' \
		"$tree/kernel/sched/fair.c"; then
		[[ $kernel_kind == new ]] || die 'TREE has 0163, so it is not the old kernel'
	else
		[[ $kernel_kind == old ]] || die 'TREE does not have 0163'
	fi
}

kmake() {
	make -C "$tree" O="$work/build" ARCH=x86 -j"${JOBS:-$(nproc)}" "$@"
}

build() {
	local config=$work/build/.config dropped parts=("$here/guest.config")
	[[ $debug != 1 ]] || parts+=("$here/debug.config")
	if [[ ! -f $config ]]; then
		kmake defconfig kvm_guest.config
		cat -- "${parts[@]}" >>"$config"
		kmake olddefconfig
	fi
	dropped=$(cat -- "${parts[@]}" | grep '^CONFIG_' | grep -vxFf "$config" || true)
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
	"${CC:-gcc}" -O2 -Wall -Wextra -Werror -static -o "$stage/bin/sg-load" "$here/sg-load.c"
	install -m 755 "$here/init" "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
	local topo=$1 accel=$ACCEL append status=0 watch args a b n place core thread socket
	local image=${IMAGE:-$work/build/arch/x86/boot/bzImage} log=$work/serial-$1.log
	local cpu=max,vendor=GenuineIntel,family=6,model=154,stepping=3

	if [[ $topo == even ]]; then
		watch=4
		args=(-smp "cpus=5,sockets=3,cores=2,threads=1,maxcpus=6")
	else
		# The guest numbers CPUs by socket, core and thread, whatever
		# order they are plugged in. Sockets 0 and 1 are the small
		# group, 2 and 3 the large one, and the last core of socket 3
		# has the CPU of the sampler.
		watch=12
		args=(-smp "cpus=1,sockets=4,cores=3,threads=2,maxcpus=24")
		for place in 0,0,1 1,0,0 1,0,1 2,0,0 2,0,1 2,1,0 2,1,1 \
			3,0,0 3,0,1 3,1,0 3,1,1 3,2,0; do
			IFS=, read -r socket core thread <<<"$place"
			args+=(-device "max-x86_64-cpu,socket-id=$socket,core-id=$core,thread-id=$thread")
		done
		for n in 0 1 2 3; do
			args+=(-object "memory-backend-ram,id=m$n,size=512M"
				-numa "node,nodeid=$n,memdev=m$n"
				-numa "cpu,node-id=$n,socket-id=$n")
		done
		args+=(-numa "dist,src=0,dst=1,val=12" -numa "dist,src=2,dst=3,val=12")
		for a in 0 1; do
			for b in 2 3; do
				args+=(-numa "dist,src=$a,dst=$b,val=20")
			done
		done
	fi
	append='console=ttyS0,115200 panic=1 oops=panic loglevel=7 sched_verbose'
	append+=' tsc=reliable mitigations=off'
	append+=" isolcpus=domain,$watch sgr.kernel=$kernel_kind sgr.topo=$topo"
	append+=" sgr.rounds=${ROUNDS:-40} sgr.seconds=${SECONDS_EACH:-30}"
	if [[ $accel == tcg ]]; then
		accel='tcg,thread=multi'
		append+=' no_timer_check'
	fi
	# The guest says Intel, so it makes hypercalls with vmcall. KVM on an AMD
	# host rewrites that to vmmcall in place, and the write faults on
	# read-only kernel text. Without the KVM signature it makes none.
	[[ $ACCEL != kvm ]] || cpu+=,kvm=off
	[[ -f $image ]] || die "no kernel $image"
	: >"$work/serial.raw"
	timeout --kill-after=20 "${TIMEOUT:-1800}" qemu-system-x86_64 \
		-accel "$accel" -cpu "$cpu" -m 2G "${args[@]}" \
		-display none -monitor none -no-reboot -nic none \
		-serial "file:$work/serial.raw" \
		-kernel "$image" -initrd "$work/initramfs.gz" \
		-append "$append" || status=$?
	tr -d '\r' <"$work/serial.raw" >"$log"
	rm -f -- "$work/serial.raw"
	echo "sched-group: accel=$ACCEL"
	sed -n '/^=== the guest/,/^=== dmesg/p' "$log"
	check_log "$log" "$kernel_kind" "$topo" "$status" "$debug"
}

if [[ -z ${IMAGE:-} && -z ${BOOT_ONLY:-} ]]; then
	check_tree
	build
fi
[[ -z ${BUILD_ONLY:-} ]] || exit 0
for tool in busybox qemu-system-x86_64 cpio timeout; do
	command -v "$tool" >/dev/null || die "$tool is missing"
done
pack
failed=0
for topo in "${topos[@]}"; do
	boot "$topo" || failed=1
done
exit "$failed"
