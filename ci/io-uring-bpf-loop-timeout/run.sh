#!/usr/bin/env bash
# Build a kernel from TREE and run one BPF io_uring loop with no CQE.
#
#   ci/io-uring-bpf-loop-timeout/run.sh TREE WORKDIR
#   ci/io-uring-bpf-loop-timeout/run.sh --selftest
#
# TREE is a Linux tree. KERNEL=new is the tree with 0128. KERNEL=old is
# the same tree without it. The configuration is defconfig,
# kvm_guest.config when that target exists, and guest.config. WORKDIR
# keeps the build and serial.log. From the environment:
#
#   ACCEL    kvm when /dev/kvm exists, otherwise tcg. tcg uses thread=multi
#   CPU      host with kvm, qemu64 with tcg
#   SMP      2
#   MEM      2G
#   TIMEOUT  of the guest, seconds, default 900. A timeout fails the run
#   LOG      WORKDIR/serial.log
#   IMAGE    boot this bzImage and do not build
#   BUILD_ONLY  1 does not start the guest
#   BOOT_ONLY   1 takes the kernel in WORKDIR, or IMAGE
#   CHECK_ONLY  1 reads LOG and does not build or boot. KERNEL selects
#               the verdict. TREE and WORKDIR are not used.
#
# The numbers come from timeout.h. The patched guest must wake on the
# deadline with wait_res -ETIME and a second step. The unpatched guest
# must still be asleep at that deadline and return only when the alarm
# fires, with no -ETIME. A log from one kernel must fail the other
# kernel's verdict.
set -euo pipefail

export KBUILD_BUILD_USER=linux-rg
export KBUILD_BUILD_HOST=archlinux
export SOURCE_DATE_EPOCH=1766880000
export KBUILD_BUILD_TIMESTAMP
KBUILD_BUILD_TIMESTAMP=$(date -Ru -d "@${SOURCE_DATE_EPOCH}")
export KBUILD_BUILD_TIMESTAMP

usage='usage: ci/io-uring-bpf-loop-timeout/run.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
fault='KASAN:|UBSAN:|Oops:|BUG:|INFO: (task|rcu|possible|trying to register non-static key|lockdep is turned off)|\] WARNING:'
kernel_kind=${KERNEL:-new}

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

case $kernel_kind in
new | old) ;;
*) die "KERNEL is new or old" ;;
esac

read_bounds() {
	timeout_ns=$(sed -n 's/^#define RG_TIMEOUT_NS \([0-9][0-9]*\).*/\1/p' "$here/timeout.h")
	alarm_sec=$(sed -n 's/^#define RG_ALARM_SEC \([0-9][0-9]*\).*/\1/p' "$here/timeout.h")
	etime=$(sed -n 's/^#define RG_ETIME \([0-9][0-9]*\).*/\1/p' "$here/timeout.h")
	[[ -n $timeout_ns && -n $alarm_sec && -n $etime ]] || die "timeout.h is missing a bound"
	slack_ns=20000000
	new_max_ns=1000000000
	((timeout_ns > slack_ns)) || die "RG_TIMEOUT_NS is shorter than the slack"
	deadline_min_ns=$((timeout_ns - slack_ns))
	((alarm_sec >= 3)) || die "RG_ALARM_SEC is below 3"
	old_min_ns=$(((alarm_sec - 1) * 1000000000))
	((old_min_ns > new_max_ns)) || die "the alarm window overlaps the deadline window"
	((deadline_min_ns < new_max_ns)) || die "the deadline does not fit under the new-kernel cap"
}

result_re='^uring-bpf-timeout: result steps=([0-9]+) wait_res_n=(-?[0-9]+) wake=(ETIME|none) etime=([01]) enter=(-?[0-9]+) elapsed_ns=([0-9]+) bpf_elapsed_ns=([0-9]+) delta_ns=([0-9]+) armed=([01]) timeout_ns=([0-9]+) cq_tail=([0-9]+) sq_tail=([0-9]+)$'

verdict() {
	local log=$1 kind=$2 status=$3 line nsteps nwait wake netime nenter nelapsed nbpf ndelta narmed ntimeout ncq nsq
	local reason='' want_feature

	read_bounds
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
	grep -qx 'uring-bpf-timeout: lockdep on' "$log" || reason='lockdep was off'
	grep -qx 'uring-bpf-timeout: kasan on' "$log" || reason='kasan was off'
	grep -qx 'uring-bpf-timeout: debug_locks=1' "$log" || reason='lockdep turned off during the run'
	grep -qx 'uring-bpf-timeout: init 0 checks failed' "$log" || reason='the guest did not pass'
	if [[ -n $reason ]]; then
		printf 'FAIL: %s, see %s\n' "$reason" "$log" >&2
		return 1
	fi
	mapfile -t lines < <(grep -E '^uring-bpf-timeout: result ' "$log" || true)
	[[ ${#lines[@]} -eq 1 ]] || {
		printf 'FAIL: expected one result line, got %s, see %s\n' "${#lines[@]}" "$log" >&2
		return 1
	}
	line=${lines[0]}
	[[ $line =~ $result_re ]] || {
		printf 'FAIL: the result line is incomplete: %s\n' "$line" >&2
		return 1
	}
	nsteps=${BASH_REMATCH[1]}
	nwait=${BASH_REMATCH[2]}
	wake=${BASH_REMATCH[3]}
	netime=${BASH_REMATCH[4]}
	nenter=${BASH_REMATCH[5]}
	nelapsed=${BASH_REMATCH[6]}
	nbpf=${BASH_REMATCH[7]}
	ndelta=${BASH_REMATCH[8]}
	narmed=${BASH_REMATCH[9]}
	ntimeout=${BASH_REMATCH[10]}
	ncq=${BASH_REMATCH[11]}
	nsq=${BASH_REMATCH[12]}
	[[ $ncq == 0 && $nsq == 0 ]] || {
		printf 'FAIL: a completion was already pending: %s\n' "$line" >&2
		return 1
	}
	if [[ $wake == ETIME && $nwait != "-$etime" ]]; then
		printf 'FAIL: wake=ETIME does not match wait_res_n: %s\n' "$line" >&2
		return 1
	fi
	if [[ $wake == none && $nwait == "-$etime" ]]; then
		printf 'FAIL: wait_res is -ETIME but wake is none: %s\n' "$line" >&2
		return 1
	fi
	case $kind in
	new)
		want_feature=timeout
		grep -qx "uring-bpf-timeout: feature $want_feature" "$log" || {
			printf 'FAIL: the initramfs was not packed with the timeout field, see %s\n' "$log" >&2
			return 1
		}
		[[ $nsteps == 2 && $nwait == "-$etime" && $wake == ETIME && $netime == 1 &&
			$nenter == 0 && $narmed == 1 && $ndelta == "$timeout_ns" && $ntimeout != 0 ]] || {
			printf 'FAIL: patched wake was not -ETIME on the next step: %s\n' "$line" >&2
			return 1
		}
		((nbpf >= deadline_min_ns && nbpf < new_max_ns)) || {
			printf 'FAIL: bpf elapsed %s is outside %s..%s\n' "$nbpf" "$deadline_min_ns" "$new_max_ns" >&2
			return 1
		}
		((nelapsed >= deadline_min_ns && nelapsed < new_max_ns)) || {
			printf 'FAIL: userspace elapsed %s is outside %s..%s\n' "$nelapsed" "$deadline_min_ns" "$new_max_ns" >&2
			return 1
		}
		;;
	old)
		want_feature=absent
		grep -qx "uring-bpf-timeout: feature $want_feature" "$log" || {
			printf 'FAIL: the initramfs was packed with the timeout field, see %s\n' "$log" >&2
			return 1
		}
		if grep -q -E 'wake=ETIME|wait_res_n=-'"$etime" "$log"; then
			printf 'FAIL: the unpatched log woke with -ETIME, see %s\n' "$log" >&2
			return 1
		fi
		[[ $nsteps == 1 && $nwait == 0 && $wake == none && $netime == 0 &&
			$nenter == -4 && $narmed == 0 && $ndelta == 0 && $nbpf == 0 && $ntimeout == 0 ]] || {
			printf 'FAIL: unpatched wait did not stay asleep: %s\n' "$line" >&2
			return 1
		}
		((nelapsed >= old_min_ns)) || {
			printf 'FAIL: unpatched elapsed %s is under %s, so it woke on the deadline\n' \
				"$nelapsed" "$old_min_ns" >&2
			return 1
		}
		;;
	*)
		printf 'FAIL: KERNEL is new or old\n' >&2
		return 1
		;;
	esac
	echo "uring-bpf-timeout guest: passed ($line)"
}

selftest() {
	local tmp good bad st
	tmp=$(mktemp -d)
	read_bounds
	gcc -O2 -Wall -Wextra -Werror -static -o "$tmp/console-drain" "$here/console-drain.c"

	sample() {
		local feature=$1 line=$2 dest=$3
		cat >"$dest" <<EOF
=== the guest
uring-bpf-timeout: feature ${feature}
uring-bpf-timeout: lockdep on
uring-bpf-timeout: kasan on
${line}
=== dmesg
uring-bpf-timeout: debug_locks=1
uring-bpf-timeout: init 0 checks failed
reboot: Power down
EOF
	}
	sample absent \
		'uring-bpf-timeout: result steps=1 wait_res_n=0 wake=none etime=0 enter=-4 elapsed_ns=3000000000 bpf_elapsed_ns=0 delta_ns=0 armed=0 timeout_ns=0 cq_tail=0 sq_tail=0' \
		"$tmp/old.log"
	sample timeout \
		"uring-bpf-timeout: result steps=2 wait_res_n=-${etime} wake=ETIME etime=1 enter=0 elapsed_ns=${timeout_ns} bpf_elapsed_ns=${timeout_ns} delta_ns=${timeout_ns} armed=1 timeout_ns=5000000000 cq_tail=0 sq_tail=0" \
		"$tmp/new.log"
	verdict "$tmp/old.log" old 0 >/dev/null
	verdict "$tmp/new.log" new 0 >/dev/null
	if verdict "$tmp/old.log" new 0 >/dev/null; then
		die 'the unpatched log was accepted as the patched kernel'
	fi
	if verdict "$tmp/new.log" old 0 >/dev/null; then
		die 'the patched log was accepted as the unpatched kernel'
	fi
	st=0
	timeout --kill-after=1 1 sleep 30 || st=$?
	[[ $st == 124 ]] || die "timeout returned $st, want 124"
	if verdict "$tmp/old.log" old "$st" >/dev/null; then
		die 'a qemu timeout was accepted'
	fi

	edit() {
		local name=$1
		cp -- "$tmp/new.log" "$tmp/$name.log"
	}
	edit kasan
	printf 'KASAN: slab-out-of-bounds in io_loop_wait\n' >>"$tmp/kasan.log"
	if verdict "$tmp/kasan.log" new 0 >/dev/null; then
		die 'a KASAN report was accepted'
	fi
	edit lock
	printf '] WARNING: possible circular locking dependency detected\n' >>"$tmp/lock.log"
	if verdict "$tmp/lock.log" new 0 >/dev/null; then
		die 'a lockdep warning was accepted'
	fi
	edit early
	sed -i 's/bpf_elapsed_ns='"$timeout_ns"'/bpf_elapsed_ns=1000/' "$tmp/early.log"
	if verdict "$tmp/early.log" new 0 >/dev/null; then
		die 'an instant -ETIME was accepted as a deadline'
	fi
	edit syscall
	sed -i 's/enter=0/enter=-'"$etime"'/' "$tmp/syscall.log"
	if verdict "$tmp/syscall.log" new 0 >/dev/null; then
		die 'a syscall return of -ETIME was accepted in place of wait_res'
	fi
	edit steps
	sed -i 's/steps=2/steps=1/' "$tmp/steps.log"
	if verdict "$tmp/steps.log" new 0 >/dev/null; then
		die 'a single step was accepted on the patched kernel'
	fi
	edit tail
	sed -i 's/cq_tail=0/cq_tail=1/' "$tmp/tail.log"
	if verdict "$tmp/tail.log" new 0 >/dev/null; then
		die 'a pending completion was accepted'
	fi
	edit split
	sed -i 's/ wake=ETIME /\n wake=ETIME /' "$tmp/split.log"
	if verdict "$tmp/split.log" new 0 >/dev/null; then
		die 'a split result line was accepted'
	fi
	edit feature
	sed -i 's/feature timeout/feature absent/' "$tmp/feature.log"
	if verdict "$tmp/feature.log" new 0 >/dev/null; then
		die 'a patched verdict accepted an initramfs without the field'
	fi
	cp -- "$tmp/old.log" "$tmp/forged.log"
	sed -i 's/wake=none/wake=ETIME/; s/wait_res_n=0/wait_res_n=-'"$etime"'/; s/etime=0/etime=1/' \
		"$tmp/forged.log"
	if verdict "$tmp/forged.log" old 0 >/dev/null; then
		die 'an edited unpatched log that claims -ETIME was accepted'
	fi
	cp -- "$tmp/old.log" "$tmp/soon.log"
	sed -i 's/elapsed_ns=3000000000/elapsed_ns=100000000/' "$tmp/soon.log"
	if verdict "$tmp/soon.log" old 0 >/dev/null; then
		die 'an unpatched wake inside the deadline window was accepted'
	fi
	bad=$tmp/locks.log
	cp -- "$tmp/old.log" "$bad"
	sed -i 's/debug_locks=1/debug_locks=0/' "$bad"
	if verdict "$bad" old 0 >/dev/null; then
		die 'debug_locks=0 was accepted'
	fi
	rm -rf -- "$tmp"
	echo 'uring-bpf-timeout harness selftest: passed'
}

if [[ ${1:-} == --selftest ]]; then
	selftest
	exit 0
fi

if [[ ${CHECK_ONLY:-} == 1 ]]; then
	verdict "${LOG:?LOG is required with CHECK_ONLY}" "$kernel_kind" 0
	exit 0
fi

tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
log=${LOG:-$work/serial.log}

for tool in busybox qemu-system-x86_64 cpio gcc clang python3 make timeout; do
	command -v "$tool" >/dev/null || die "$tool is missing"
done

if [[ -z ${ACCEL:-} ]]; then
	if [[ -c /dev/kvm ]]; then
		ACCEL=kvm
	else
		ACCEL=tcg
	fi
fi
case $ACCEL in
kvm | tcg) ;;
*) die "ACCEL is kvm or tcg" ;;
esac
if [[ -z ${CPU:-} ]]; then
	if [[ $ACCEL == kvm ]]; then
		CPU=host
	else
		CPU=qemu64
	fi
fi

kmake() {
	make -C "$tree" O="$work/build" ARCH=x86 -s -j"${JOBS:-$(nproc)}" "$@"
}

build() {
	local config=$work/build/.config dropped
	mkdir -p -- "$work/build"
	if [[ ! -f $config ]]; then
		if [[ -f $tree/kernel/configs/kvm_guest.config || -f $tree/arch/x86/configs/kvm_guest.config ]]; then
			kmake defconfig kvm_guest.config
		else
			kmake defconfig
		fi
		cat -- "$here/guest.config" >>"$config"
		kmake olddefconfig
	fi
	dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$config" || true)
	[[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
	grep -qx 'CONFIG_IO_URING=y' "$config" || die 'CONFIG_IO_URING is off'
	grep -qx 'CONFIG_IO_URING_BPF=y' "$config" || die 'CONFIG_IO_URING_BPF is off'
	grep -qx 'CONFIG_IO_URING_BPF_OPS=y' "$config" || die 'CONFIG_IO_URING_BPF_OPS is off'
	grep -qx 'CONFIG_DEBUG_INFO_BTF=y' "$config" || die 'CONFIG_DEBUG_INFO_BTF is off'
	grep -qx 'CONFIG_KASAN=y' "$config" || die 'CONFIG_KASAN is off'
	grep -qx 'CONFIG_KASAN_GENERIC=y' "$config" || die 'generic KASAN is off'
	grep -qx 'CONFIG_KASAN_STACK=y' "$config" || die 'KASAN stack instrumentation is off'
	grep -qx 'CONFIG_PROVE_LOCKING=y' "$config" || die 'lockdep is off'
	kmake bzImage
}

copy_bin() {
	local src dest lib stage=$1
	src=$(readlink -f -- "$2")
	dest=$3
	[[ -f $src ]] || die "missing $2"
	install -D "$src" "$stage$dest"
	while IFS= read -r lib; do
		[[ -n $lib && -f $lib ]] || continue
		install -D "$lib" "$stage$lib"
	done < <(ldd "$src" | awk '/=> \// { print $3 } $1 ~ /^\// { print $1 }')
}

btf_has_timeout() {
	python3 - "$1" <<'PY'
import re, sys
text = open(sys.argv[1], errors="replace").read()
match = re.search(r"struct iou_loop_params \{.*?\};", text, re.S)
if not match:
    raise SystemExit(2)
raise SystemExit(0 if "timeout_ns" in match.group(0) else 1)
PY
}

build_probe() {
	local out=$work/probe bpftool vmlh has=0
	local -a cflags=()
	rm -rf -- "$out"
	mkdir -p "$out"/{bpftool,libbpf,skel}
	make -s -C "$tree/tools/bpf/bpftool" OUTPUT="$out/bpftool/" VMLINUX_BTF= VMLINUX_H= bootstrap
	make -s -C "$tree/tools/lib/bpf" OUTPUT="$out/libbpf/" DESTDIR="$out/libbpf/" prefix= \
		EXTRA_CFLAGS="-O2 -ffile-prefix-map=$tree=. -ffile-prefix-map=$out=." \
		"$out/libbpf/libbpf.a" install_headers
	bpftool=$out/bpftool/bootstrap/bpftool
	vmlh=$out/skel/vmlinux.h
	"$bpftool" btf dump file "$work/build/vmlinux" format c >"$vmlh"
	if btf_has_timeout "$vmlh"; then
		has=1
		cflags+=(-DRG_LOOP_TIMEOUT=1)
		printf 'timeout\n' >"$work/feature"
	else
		st=$?
		[[ $st == 1 ]] || die "vmlinux.h has no struct iou_loop_params"
		printf 'absent\n' >"$work/feature"
	fi
	clang -O2 -g -target bpf -mcpu=v3 -D__TARGET_ARCH_x86 \
		-Wall -Wextra -Werror -Wno-unused-parameter -Wno-missing-declarations \
		-ffile-prefix-map="$here"=./ -ffile-prefix-map="$out"=./ \
		"${cflags[@]}" \
		-I"$here" -I"$out/skel" -isystem "$out/libbpf/include" \
		-c "$here/timeout.bpf.c" -o "$out/skel/timeout.bpf.o"
	"$bpftool" gen skeleton "$out/skel/timeout.bpf.o" name timeout_loop \
		>"$out/skel/timeout_loop.skel.h"
	gcc -O2 -Wall -Wextra -Werror -D__EXPORTED_HEADERS__ \
		-ffile-prefix-map="$here"=./ -ffile-prefix-map="$tree"=./ -ffile-prefix-map="$out"=./ \
		-I"$here" -I"$out/skel" -I"$tree/include/uapi" -I"$tree/arch/x86/include/uapi" \
		-isystem "$out/libbpf/include" \
		-o "$work/uring-timeout" "$here/probe.c" \
		"$out/libbpf/libbpf.a" -lelf -lz
	if [[ $has == 1 ]]; then
		[[ $kernel_kind == new ]] || die "KERNEL=old but vmlinux BTF has timeout_ns"
	else
		[[ $kernel_kind == old ]] || die "KERNEL=new but vmlinux BTF has no timeout_ns"
	fi
}

pack() {
	local name stage=$work/stage
	[[ -f $work/build/vmlinux ]] || die "no vmlinux in $work/build"
	build_probe
	rm -rf -- "$stage"
	mkdir -p "$stage"/{bin,dev,proc,sys,tmp,etc}
	for name in $(busybox --list); do
		ln -s busybox "$stage/bin/$name"
	done
	install "$(command -v busybox)" "$stage/bin/busybox"
	gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/console-drain" "$here/console-drain.c"
	copy_bin "$stage" "$work/uring-timeout" /bin/uring-timeout
	install -m 644 "$work/feature" "$stage/etc/feature"
	install "$here/init" "$stage/init"
	chmod 755 "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
	local append image accel cpu status=0
	append="earlyprintk=serial,ttyS0,115200 console=ttyS0,115200"
	append+=" panic=1 oops=panic loglevel=7 tsc=reliable mitigations=off"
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
		-append "$append" || status=$?
	tr -d '\r' <"$work/serial.raw" >"$log"
	rm -f -- "$work/serial.raw"
	return "$status"
}

if [[ -z ${IMAGE:-} && -z ${BOOT_ONLY:-} ]]; then
	build
fi
[[ -z ${BUILD_ONLY:-} ]] || exit 0
pack
boot_status=0
boot || boot_status=$?
if [[ -f $log ]]; then
	sed -n '/^=== the guest/,$p' "$log"
fi
verdict "$log" "$kernel_kind" "$boot_status"
