#!/usr/bin/env bash
# Run scripts/linux-rg-cpuidle-ab in a QEMU guest that has the idle states of a
# laptop.
#
#   run.sh build TREE OUT
#   run.sh guest OUT RECORDS [ARGUMENT]...
#   run.sh ab TREE WORKDIR
#   run.sh pair BEFORE AFTER WORKDIR
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves. ab adds the
# switch of teo-keep-tick-param.patch to a copy of it and measures menu, teo and
# teo+fix in one boot. pair boots two trees as they are and compares TEO in them.
# Both do it with each table of idle-states/idle-states.c. ROUNDS (6) and
# RUN_SECONDS (20) come from the environment.
#
# The guest needs no KVM, but its wake delays mean little without it. They mean
# little for a laptop in any case: a guest checks the governor and this harness.
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd -- "$here/../.." && pwd)
# The same faults as in scripts/linux-rg-boot-test.
fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|Call Trace:'

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

build() {
	local tree out dropped
	tree=$(cd -- "$1" && pwd)
	mkdir -p "$2/states"
	out=$(cd -- "$2" && pwd)
	kmake() { make -C "$tree" O="$out" ARCH=x86 -s -j"$(nproc)" "$@"; }
	kmake defconfig kvm_guest.config
	cat "$here/guest.config" >>"$out/.config"
	kmake olddefconfig
	dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$out/.config" || true)
	[[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
	kmake bzImage modules
	cp "$here"/idle-states/{Kbuild,idle-states.c} "$out/states/"
	kmake M="$out/states" modules
	gcc -O2 -Wall -Wextra -Werror -static -pthread -o "$out/wake" "$repo/bench/linux-rg-wake.c"
}

# The table of idle states is in TABLE.
guest() {
	local out records=$2 stage status=0
	out=$(cd -- "$1" && pwd)
	shift 2
	mkdir -p "$(dirname -- "$records")"
	stage=$(mktemp -d)
	mkdir -p "$stage"/{busybox,dev,proc,repo,sys,tmp,usr}
	install "$(command -v busybox)" "$stage/busybox/busybox"
	ln -s busybox "$stage/busybox/sh"
	ln -s usr/lib "$stage/lib"
	ln -s usr/lib64 "$stage/lib64"
	ln -s usr/bin "$stage/bin"
	install "$here/init.sh" "$stage/init"
	install "$out/wake" "$out/states/idle-states.ko" "$stage/"
	printf '%s\n' "$@" >"$stage/arguments"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip) >"$records.initramfs"
	rm -rf -- "$stage"
	timeout --kill-after=10 "${TIMEOUT:-3000}" qemu-system-x86_64 \
		-accel kvm -accel tcg -cpu max -smp 4 -m 2G -display none -monitor none \
		-no-reboot -serial "file:$records.console" -serial "file:$records.raw" \
		-virtfs local,path=/usr,mount_tag=usr,security_model=none,readonly=on \
		-virtfs "local,path=$repo,mount_tag=repo,security_model=none,readonly=on" \
		-kernel "$out/arch/x86/boot/bzImage" -initrd "$records.initramfs" \
		-append "console=ttyS0 panic=-1 oops=panic 8250.nr_uarts=2 guest.table=${TABLE:-acpi}" ||
		status=$?
	rm -- "$records.initramfs"
	tr -d '\r' <"$records.console" | sed -n 's/^guest: //p'
	tr -d '\r' <"$records.raw" >"$records"
	rm -- "$records.raw"
	if grep -qE "$fault" "$records.console"; then
		grep -nE -m 1 -A 60 "$fault" "$records.console" >&2
		die "the kernel reported a fault, see $records.console"
	fi
	grep -q '^guest: end' "$records.console" || {
		tail -n 40 "$records.console" >&2
		die "the guest did not finish (QEMU exit status $status), see $records.console"
	}
}

run=(run --load mixed --trace --settle 2 --rounds "${ROUNDS:-6}" --seconds "${RUN_SECONDS:-20}")

ab() {
	local work table status=0
	mkdir -p "$2"
	work=$(cd -- "$2" && pwd)
	rm -rf -- "$work/tree"
	cp -a -- "$1" "$work/tree"
	patch -d "$work/tree" -Np1 -F0 --batch --forward <"$here/teo-keep-tick-param.patch"
	build "$work/tree" "$work/build"
	for table in acpi adl; do
		TABLE=$table guest "$work/build" "$work/$table.jsonl" "${run[@]}"
		"$repo/scripts/linux-rg-cpuidle-ab" compare "$work/$table.jsonl"
		"$repo/scripts/linux-rg-cpuidle-ab" check "$work/$table.jsonl" || status=1
	done
	return $status
}

pair() {
	local work table side status=0
	mkdir -p "$3"
	work=$(cd -- "$3" && pwd)
	build "$1" "$work/before"
	build "$2" "$work/after"
	for table in acpi adl; do
		for side in before after; do
			TABLE=$table guest "$work/$side" "$work/$side-$table.jsonl" "${run[@]}" --arms as-is
		done
		"$repo/scripts/linux-rg-cpuidle-ab" check "$work"/{before,after}-$table.jsonl || status=1
	done
	return $status
}

case "${1:-} $#" in
"build 3") build "$2" "$3" ;;
guest\ [3-9] | guest\ [1-9][0-9]) guest "${@:2}" ;;
"ab 3") ab "$2" "$3" ;;
"pair 4") pair "$2" "$3" "$4" ;;
*)
	sed -n 's/^#   run.sh/usage: run.sh/p' "$0" >&2
	exit 2
	;;
esac
