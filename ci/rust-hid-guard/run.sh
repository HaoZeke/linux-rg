#!/usr/bin/env bash
# Boot a kernel in a guest that makes HID devices through /dev/uhid, and compare
# what happens to them with expected/.
#
#   run.sh build TREE OUT guard|stub
#   run.sh guest OUT RECORD guard|stub
#   run.sh package TREE LOG
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves. The kernel is
# defconfig, kvm_guest.config and guest.config, with CONFIG_RUST=y for guard and
# without it for stub. stub is the kernel of LINUX_RG_LLVM=1, where the hooks in
# the HID core are empty inline functions, so its record is what 7.4 does by
# itself. OUT holds that build. package configures TREE itself as the package
# does, and builds the objects of the guard there; no other build can use TREE
# after that.
#
# CONFIG_RUST needs rustc, its source and bindgen, at least of the versions in
# scripts/min-tool-version.sh of the kernel. ACCEL=tcg runs the guest without KVM.
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd -- "$here/../.." && pwd)
# The same faults as in scripts/linux-rg-boot-test.
fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|Call Trace:'
make_args=(ARCH=x86 -j"$(nproc)")

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

# warning_free LOG OBJECT...: LOG has the compilation of each and no warning
warning_free() {
	local log=$1 object
	shift
	for object in "$@"; do
		grep -qE "(CC|RUSTC) .*$object" "$log" || die "$object was not compiled"
	done
	! grep -iE 'warning|error' "$log" || die "the compiler complains, see $log"
}

build() {
	local tree out kind=$3 dropped
	tree=$(cd -- "$1" && pwd)
	mkdir -p "$2"
	out=$(cd -- "$2" && pwd)
	kmake() { make -C "$tree" O="$out" "${make_args[@]}" "$@"; }
	kmake -s defconfig kvm_guest.config
	{
		cat "$here/guest.config"
		if [[ $kind == guard ]]; then
			printf '%s\n' CONFIG_RUST=y CONFIG_RG_RUST_HID_GUARD=y
		else
			echo '# CONFIG_RUST is not set'
		fi
	} >"$out/guest.config"
	cat "$out/guest.config" >>"$out/.config"
	kmake -s olddefconfig
	dropped=$(grep '^CONFIG_' "$out/guest.config" | grep -vxFf "$out/.config" || true)
	[[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
	kmake -s bzImage
	if [[ $kind == stub ]]; then
		! grep -E '^CONFIG_(RUST|RG_RUST_HID_GUARD)=' "$out/.config" || die "stub has Rust"
		rm -f "$out/drivers/hid/hid-core.o"
		kmake W=1 drivers/hid/hid-core.o 2>&1 | tee "$out/w1.log"
		warning_free "$out/w1.log" drivers/hid/hid-core.o
		! nm "$out/drivers/hid/hid-core.o" | grep rg_hid || die "the stub left a symbol"
	fi
}

guest() {
	local out=$1 record=$2 kind=$3 stage name status=0
	mkdir -p "$(dirname -- "$record")"
	stage=$(mktemp -d)
	mkdir -p "$stage"/{bin,dev,proc,sys,tmp}
	for name in $(busybox --list); do
		ln -s busybox "$stage/bin/$name"
	done
	install "$(command -v busybox)" "$stage/bin/busybox"
	gcc -O2 -static -Wall -Wextra -Werror -o "$stage/bin/uhid-probe" "$here/uhid-probe.c"
	install "$here/init" "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$record.initramfs"
	rm -rf -- "$stage"
	: >"$record.raw"
	timeout --kill-after=10 "${TIMEOUT:-600}" qemu-system-x86_64 \
		-accel "${ACCEL:-kvm}" -cpu max -smp 2 -m 1G -display none -monitor none \
		-no-reboot -nic none -serial "file:$record.raw" \
		-kernel "$out/arch/x86/boot/bzImage" -initrd "$record.initramfs" \
		-append 'console=ttyS0 panic=-1 oops=panic printk.devkmsg=on' || status=$?
	rm -- "$record.initramfs"
	tr -d '\r' <"$record.raw" >"$record.console"
	rm -- "$record.raw"
	if grep -qE "$fault" "$record.console"; then
		grep -nE -m 1 -A 60 "$fault" "$record.console" >&2
		die "the kernel reported a fault, see $record.console"
	fi
	sed -n '/^=== begin$/,/^=== end$/{/^===/d;p}' "$record.console" >"$record"
	cat "$record"
	grep -qx '=== end' "$record.console" || {
		tail -n 40 "$record.console" >&2
		die "the guest did not finish (QEMU exit status $status), see $record.console"
	}
	# The first two lines name the kernel and the hypervisor.
	diff -u --label "expected/$kind" --label "$record" "$here/expected/$kind" \
		<(tail -n +3 "$record") || die "this is not what $kind has to do"
	echo "ok: the $kind kernel does what expected/$kind says"
}

package() {
	local tree log=$2 objects=(drivers/hid/hid-core.o drivers/hid/rg_hid_policy.o drivers/hid/rg_hid_guard.o)
	tree=$(cd -- "$1" && pwd)
	LINUX_RG_LOCALMODCONFIG=0 "$repo/scripts/linux-rg-configure" "$tree" generic
	grep -x 'CONFIG_RG_RUST_HID_GUARD=y' "$tree/.config" || die "the package has no guard"
	make -C "$tree" "${make_args[@]}" W=1 prepare >"$log.prepare" 2>&1 || {
		tail -n 40 "$log.prepare" >&2
		die "the kernel crate does not build"
	}
	rm -f -- "${objects[@]/#/$tree/}"
	make -C "$tree" "${make_args[@]}" W=1 "${objects[@]}" 2>&1 | tee "$log"
	warning_free "$log" "${objects[@]}"
	# A panic in this parser would be a way to stop the machine from outside.
	echo 'what rg_hid_guard.o takes from the rest of the kernel:'
	nm -u "$tree/drivers/hid/rg_hid_guard.o"
	! nm -u "$tree/drivers/hid/rg_hid_guard.o" | grep -E 'panic|bug|alloc|unwrap|slice.*fail' ||
		die "the parser can panic or allocate"
}

case "${1:-} $# ${!#}" in
"build 4 guard" | "build 4 stub") build "$2" "$3" "$4" ;;
"guest 4 guard" | "guest 4 stub") guest "$2" "$3" "$4" ;;
"package 3 "*) package "$2" "$3" ;;
*)
	sed -n 's/^#   run.sh/usage: run.sh/p' "$0" >&2
	exit 2
	;;
esac
