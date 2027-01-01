#!/usr/bin/env bash
# Time 4K random reads of null_blk from a non-root cgroup.
#
#   ci/bio-merge-adj/run.sh TREE WORKDIR
#   ci/bio-merge-adj/run.sh --compare OLD_IMAGE NEW_IMAGE WORKDIR
#   ci/bio-merge-adj/run.sh --selftest
#
# TREE is a Linux tree. KERNEL=new is the tree with 0162. KERNEL=old is
# the same tree without it. The configuration is defconfig, kvm_guest.config
# and guest.config. WORKDIR keeps the build and serial.log. From the
# environment:
#
#   ACCEL   kvm when /dev/kvm is readable and writable, otherwise tcg.
#           One vCPU uses thread=single. More than one uses thread=multi.
#           ACCEL=kvm fails when that device is not readable and writable.
#   CPU     host with kvm, qemu64 with tcg
#   SMP     1
#   MEM     1G
#   TIMEOUT of one guest, seconds, default 600. A timeout fails the run
#   READS   timed reads. Default is the value compiled into bench.c
#   WARMUP_N  warmup reads. Default is the value compiled into bench.c
#   IMAGE   boot this bzImage and do not build
#   BUILD_ONLY  1 does not start the guest
#   BOOT_ONLY   1 takes the kernel in WORKDIR, or IMAGE
#   RUNS    pairs for --compare, default 5. Old, then new, each pair
#
# A pass does not require the patched kernel to be faster. It requires one
# result line, a non-root cgroup, the none scheduler, an adjacent batch
# that merges, a gapped batch that does not, and no fault. --compare prints
# the median and the range of each kernel and a verdict. higher means the
# gain is larger than both ranges. noise means it is not.
set -euo pipefail

export KBUILD_BUILD_USER=linux-rg
export KBUILD_BUILD_HOST=archlinux
export SOURCE_DATE_EPOCH=1766880000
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
	local value
	value=$(printf ' %s\n' "$2" | sed -n "s/.* ${1}=\\([^ ]*\\).*/\\1/p" | head -n 1)
	printf '%s' "${value:-missing}"
}

integer() {
	[[ $1 =~ ^[0-9]+$ ]]
}

median_of() {
	local n=$#
	printf '%s\n' "$@" | sort -n | sed -n "$(((n + 1) / 2))p"
}

span_of() {
	local min max
	min=$(printf '%s\n' "$@" | sort -n | head -n 1)
	max=$(printf '%s\n' "$@" | sort -n | tail -n 1)
	printf '%s %s %s\n' "$((max - min))" "$min" "$max"
}

verdict_of() {
	local gain=$1 old_range=$2 new_range=$3
	if ((gain > 0 && gain > old_range && gain > new_range)); then
		printf 'higher'
	elif ((gain < 0 && -gain > old_range && -gain > new_range)); then
		printf 'lower'
	else
		printf 'noise'
	fi
}

check_log() {
	local log=$1 kind=$2 status=$3
	local result reads elapsed iops seq_n seq_ios seq_merges gap_n gap_ios gap_merges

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
	grep -qxF '=== the guest' "$log" || bad 'the log has no guest banner' || return
	grep -qxF '=== dmesg' "$log" || bad 'the log has no dmesg banner' || return
	grep -qxF 'bio-merge-adj: init 0 checks failed' "$log" ||
		bad 'the guest did not finish clean' || return
	grep -E -q '7\.4\.0 #[0-9]+ SMP PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00 \+0000' "$log" ||
		bad 'uname is not the package build' || return
	[[ $(grep -c '^bio-merge-adj: result ' "$log") -eq 1 ]] ||
		bad 'the guest did not print one result line' || return
	result=$(grep '^bio-merge-adj: result ' "$log")
	[[ $(field kernel "$result") == "$kind" ]] ||
		bad "the result is not from KERNEL=$kind: $result" || return
	[[ $(field scheduler "$result") == none && $(field nomerges "$result") == 0 &&
		$(field cgroup "$result") == bench ]] ||
		bad "the queue or the cgroup is wrong: $result" || return
	for key in iops reads elapsed_ns depth warmup rios seq_n seq_ios seq_merges \
		gap_n gap_ios gap_merges; do
		integer "$(field "$key" "$result")" ||
			bad "$key is not an integer: $result" || return
	done
	reads=$(field reads "$result")
	elapsed=$(field elapsed_ns "$result")
	iops=$(field iops "$result")
	((reads > 0 && elapsed > 0 && iops > 0)) ||
		bad "the timed run is empty: $result" || return
	((reads * 1000000000 / elapsed == iops)) ||
		bad "iops does not match the elapsed time: $result" || return
	(( $(field rios "$result") > 0 )) ||
		bad "the bench cgroup counted no reads: $result" || return
	seq_n=$(field seq_n "$result")
	seq_ios=$(field seq_ios "$result")
	seq_merges=$(field seq_merges "$result")
	gap_n=$(field gap_n "$result")
	gap_ios=$(field gap_ios "$result")
	gap_merges=$(field gap_merges "$result")
	((seq_n > 1 && seq_ios + seq_merges == seq_n && seq_merges > 0)) ||
		bad "adjacent reads did not merge: $result" || return
	((gap_n > 1 && gap_ios == gap_n && gap_merges == 0)) ||
		bad "gapped reads merged: $result" || return
	printf 'ok: KERNEL=%s iops=%s reads=%s elapsed_ns=%s rios=%s seq_merges=%s\n' \
		"$kind" "$iops" "$reads" "$elapsed" "$(field rios "$result")" "$seq_merges"
}

selftest() {
	local tmp
	tmp=$(mktemp -d)
	sample() {
		cat <<EOF
=== the guest
7.4.0 #1 SMP PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00 +0000
bio-merge-adj: result kernel=$1 iops=1000 reads=1000 elapsed_ns=1000000000 depth=64 warmup=65536 scheduler=none nomerges=0 cgroup=bench rios=1000 seq_n=32 seq_ios=1 seq_merges=31 gap_n=32 gap_ios=32 gap_merges=0
=== dmesg
bio-merge-adj: init 0 checks failed
EOF
	}
	reject() {
		if check_log "$tmp/$1" "$2" "$3" >"$tmp/out" 2>&1; then
			die "$4 was accepted"
		fi
		grep -q -- "$5" "$tmp/out" || die "$4 was not named: $(cat "$tmp/out")"
	}
	sample old >"$tmp/old"
	sample new >"$tmp/new"
	check_log "$tmp/old" old 0 >/dev/null
	check_log "$tmp/new" new 0 >/dev/null
	reject old new 0 'an old log as new' 'not from KERNEL=new'
	reject new new 124 'a timeout' 'qemu timed out'
	reject new new 2 'a qemu failure' 'qemu exited 2'
	sed '/=== dmesg/a [    9.1] BUG: KASAN: slab-use-after-free in blk_rq_merge_ok' \
		"$tmp/new" >"$tmp/kasan"
	reject kasan new 0 'a KASAN report' 'reported a fault'
	sed 's/cgroup=bench/cgroup=root/' "$tmp/new" >"$tmp/root"
	reject root new 0 'a root cgroup' 'cgroup is wrong'
	sed 's/seq_merges=31/seq_merges=0/; s/seq_ios=1/seq_ios=32/' "$tmp/new" >"$tmp/nomerge"
	reject nomerge new 0 'an adjacent batch with no merge' 'did not merge'
	sed 's/gap_merges=0/gap_merges=4/; s/gap_ios=32/gap_ios=28/' "$tmp/new" >"$tmp/gap"
	reject gap new 0 'a gapped batch that merged' 'gapped reads merged'
	sed 's/rios=1000/rios=0/' "$tmp/new" >"$tmp/norios"
	reject norios new 0 'a cgroup with no reads' 'counted no reads'
	sed 's/iops=1000/iops=999/' "$tmp/new" >"$tmp/math"
	reject math new 0 'an iops value that does not match' 'does not match'
	grep -v ' result ' "$tmp/new" >"$tmp/none"
	reject none new 0 'a log with no result' 'one result line'
	[[ $(median_of 10 30 20 40 50) == 30 ]] || die 'median of five is wrong'
	[[ $(median_of 1 2) == 1 ]] || die 'median of two is wrong'
	[[ $(verdict_of 100 10 20) == higher ]] || die 'a gain past both ranges is not higher'
	[[ $(verdict_of 5 10 20) == noise ]] || die 'a gain inside a range is not noise'
	[[ $(verdict_of -100 10 20) == lower ]] || die 'a loss past both ranges is not lower'
	[[ $(verdict_of 0 0 0) == noise ]] || die 'a zero gain is not noise'
	read -r range min max < <(span_of 10 30 20)
	[[ $range == 20 && $min == 10 && $max == 30 ]] || die 'the range is wrong'
	# The guest build uses every function. The selftest binary only calls udiv.
	gcc -std=c11 -O2 -Wall -Wextra -Werror -ffreestanding \
		-fno-stack-protector -fno-pie -no-pie -static -nostdlib \
		-Wl,-z,noexecstack -o "$tmp/guest" "$here/bench.c"
	gcc -std=c11 -O2 -Wall -Wextra -Werror -Wno-unused-function \
		-ffreestanding -fno-stack-protector -fno-pie -no-pie -static -nostdlib \
		-Wl,-z,noexecstack -DSELFTEST -o "$tmp/bench" "$here/bench.c"
	"$tmp/bench" | grep -qx 'bench selftest ok'
	rm -rf -- "$tmp"
	echo 'bio-merge-adj harness log selftest: passed'
}

choose_accel() {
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
	SMP=${SMP:-1}
	MEM=${MEM:-1G}
}

compile_bench() {
	local out=$1
	local flags=(-std=c11 -O2 -Wall -Wextra -Werror -ffreestanding)
	flags+=(-fno-stack-protector -fno-pie -no-pie -static -nostdlib)
	flags+=(-Wl,-z,noexecstack)
	[[ -n ${READS:-} ]] && flags+=(-DMEASURE_N="$READS")
	[[ -n ${WARMUP_N:-} ]] && flags+=(-DWARMUP_N="$WARMUP_N")
	gcc "${flags[@]}" -o "$out" "$here/bench.c"
}

pack_into() {
	local dest=$1 bench=$2 stage
	stage=$(mktemp -d)
	mkdir -p -- "$stage"/{bin,dev,proc,sys,tmp}
	local name
	for name in $(busybox --list); do
		ln -s busybox "$stage/bin/$name"
	done
	rm -f -- "$stage/bin/busybox"
	install "$(command -v busybox)" "$stage/bin/busybox"
	install -m 755 "$here/init" "$stage/init"
	install -m 755 "$bench" "$stage/bench"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$dest"
	rm -rf -- "$stage"
}

boot_one() {
	local kind=$1 image=$2 log=$3 initrd=$4
	local append accel=$ACCEL status=0 raw pin=()
	append='earlyprintk=serial,ttyS0,115200 console=ttyS0,115200'
	append+=' panic=1 oops=panic loglevel=7 tsc=reliable mitigations=off'
	append+=" bio_merge.kernel=${kind}"
	append+=' cgroup_no_v1=all'
	append+=' null_blk.nr_devices=1 null_blk.gb=1 null_blk.bs=512'
	append+=' null_blk.irqmode=1 null_blk.completion_nsec=0'
	append+=' null_blk.submit_queues=1 null_blk.no_sched=1'
	append+=' null_blk.max_sectors=1024 null_blk.hw_queue_depth=256'
	if [[ $accel == tcg ]]; then
		if [[ $SMP == 1 ]]; then
			accel='tcg,thread=single'
		else
			accel='tcg,thread=multi'
		fi
		append+=' no_timer_check'
	fi
	[[ -f $image ]] || die "no kernel $image"
	raw=${log}.raw
	: >"$raw"
	if command -v taskset >/dev/null; then
		pin=(taskset -c "${CPUSET:-0}")
	fi
	printf 'bio-merge-adj: qemu'
	printf ' %q' "${pin[@]}" timeout --kill-after=20 "${TIMEOUT:-600}" \
		qemu-system-x86_64 -accel "$accel" -cpu "$CPU" -smp "$SMP" -m "$MEM" \
		-display none -monitor none -no-reboot -nic none \
		-serial "file:$raw" -kernel "$image" -initrd "$initrd" -append "$append"
	printf '\n'
	"${pin[@]}" timeout --kill-after=20 "${TIMEOUT:-600}" qemu-system-x86_64 \
		-accel "$accel" -cpu "$CPU" -smp "$SMP" -m "$MEM" \
		-display none -monitor none -no-reboot -nic none \
		-serial "file:$raw" \
		-kernel "$image" -initrd "$initrd" \
		-append "$append" || status=$?
	tr -d '\r' <"$raw" >"$log"
	rm -f -- "$raw"
	sed -n '/^=== the guest/,$p' "$log"
	check_log "$log" "$kind" "$status"
}

if [[ ${1:-} == --selftest ]]; then
	selftest
	exit 0
fi

choose_accel

if [[ ${1:-} == --compare ]]; then
	usage='usage: ci/bio-merge-adj/run.sh --compare OLD_IMAGE NEW_IMAGE WORKDIR'
	old_image=$(cd -- "$(dirname -- "${2:?$usage}")" && pwd)/$(basename -- "${2:?$usage}")
	new_image=$(cd -- "$(dirname -- "${3:?$usage}")" && pwd)/$(basename -- "${3:?$usage}")
	mkdir -p -- "${4:?$usage}"
	work=$(cd -- "$4" && pwd)
	runs=${RUNS:-5}
	[[ $runs =~ ^[1-9][0-9]*$ ]] || die 'RUNS is a positive integer'
	for tool in busybox qemu-system-x86_64 cpio timeout gcc; do
		command -v "$tool" >/dev/null || die "$tool is missing"
	done
	compile_bench "$work/bench"
	pack_into "$work/initramfs.gz" "$work/bench"
	old_iops=()
	new_iops=()
	i=1
	while ((i <= runs)); do
		boot_one old "$old_image" "$work/old-$i.log" "$work/initramfs.gz"
		old_iops+=("$(field iops "$(grep '^bio-merge-adj: result ' "$work/old-$i.log")")")
		boot_one new "$new_image" "$work/new-$i.log" "$work/initramfs.gz"
		new_iops+=("$(field iops "$(grep '^bio-merge-adj: result ' "$work/new-$i.log")")")
		i=$((i + 1))
	done
	old_median=$(median_of "${old_iops[@]}")
	new_median=$(median_of "${new_iops[@]}")
	read -r old_range old_min old_max < <(span_of "${old_iops[@]}")
	read -r new_range new_min new_max < <(span_of "${new_iops[@]}")
	gain=$((new_median - old_median))
	verdict=$(verdict_of "$gain" "$old_range" "$new_range")
	printf 'bio-merge-adj: samples kernel=old iops=%s\n' "$(IFS=,; printf '%s' "${old_iops[*]}")"
	printf 'bio-merge-adj: samples kernel=new iops=%s\n' "$(IFS=,; printf '%s' "${new_iops[*]}")"
	printf 'bio-merge-adj: compare accel=%s cpu=%s smp=%s mem=%s runs=%s old_median=%s old_min=%s old_max=%s new_median=%s new_min=%s new_max=%s gain=%s old_range=%s new_range=%s verdict=%s\n' \
		"$ACCEL" "$CPU" "$SMP" "$MEM" "$runs" \
		"$old_median" "$old_min" "$old_max" \
		"$new_median" "$new_min" "$new_max" \
		"$gain" "$old_range" "$new_range" "$verdict"
	exit 0
fi

case $kernel_kind in
new | old) ;;
*) die 'KERNEL is new or old' ;;
esac

usage='usage: ci/bio-merge-adj/run.sh TREE WORKDIR'
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
log=${LOG:-$work/serial.log}

check_tree() {
	if grep -q 'Check for a contiguous or discard merge first' "$tree/block/blk-merge.c"; then
		[[ $kernel_kind == new ]] || die 'TREE has 0162, so it is not the old kernel'
	else
		[[ $kernel_kind == old ]] || die 'TREE does not have 0162'
	fi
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
	if grep -qx 'CONFIG_KASAN=y' "$config"; then
		die 'KASAN is on, and it hides a small merge-path difference'
	fi
	kmake bzImage
}

if [[ -z ${IMAGE:-} && -z ${BOOT_ONLY:-} ]]; then
	check_tree
	build
fi
[[ -z ${BUILD_ONLY:-} ]] || exit 0
for tool in busybox qemu-system-x86_64 cpio timeout gcc; do
	command -v "$tool" >/dev/null || die "$tool is missing"
done
compile_bench "$work/bench"
pack_into "$work/initramfs.gz" "$work/bench"
image=${IMAGE:-$work/build/arch/x86/boot/bzImage}
boot_one "$kernel_kind" "$image" "$log" "$work/initramfs.gz"
