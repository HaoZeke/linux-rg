#!/usr/bin/env bash
# Boot a kernel and a udev rule of the Latitude 5340 in a guest that has two
# I2C controllers at 0000:00:15.0 and 0000:00:15.1, each with an ELAN device,
# and record their runtime power management and their state in suspend-to-idle.
#
#   run.sh build TREE OUT
#   run.sh guest OUT RULES RECORD [PRODUCT]
#   run.sh check RECORD OTHER
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves. RULES is
# rglat5340-elan-autosuspend.rules. PRODUCT is the DMI name of the machine,
# "Latitude 5340" by default. check wants the record of that machine and one of
# another product: the driver holds the controllers active on the first only,
# the rule pins them on neither, and both reach D3hot in suspend-to-idle.
#
# The controllers are the module in bus/, not LPSS hardware. The guest shows
# what the kernel decides. It cannot show the freeze or a power saving.
#
# ACCEL=tcg runs without KVM. A kernel with two processors that patches its own
# code can crash there, and that says nothing about the driver.
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
# The same faults as in scripts/linux-rg-boot-test.
fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|Call Trace:'

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

build() {
	local tree out dropped
	tree=$(cd -- "$1" && pwd)
	mkdir -p "$2/bus"
	out=$(cd -- "$2" && pwd)
	kmake() { make -C "$tree" O="$out" ARCH=x86 -s -j"$(nproc)" "$@"; }
	kmake defconfig kvm_guest.config
	cat "$here/guest.config" >>"$out/.config"
	kmake olddefconfig
	dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$out/.config" || true)
	[[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
	kmake bzImage modules
	cp "$here"/bus/{Kbuild,elan-bus.c} "$out/bus/"
	kmake M="$out/bus" W=1 modules
	iasl -p "$out/elan" "$here/elan.asl" >/dev/null
}

# The power button ends suspend-to-idle. The real-time clock of QEMU does not:
# it raises no ACPI event while the guest runs.
press_button() {
	local i
	for ((i = 0; i < 300; i++)); do
		if grep -qs '^guest: suspend ' "$1"; then
			sleep 5
			echo system_powerdown
			return
		fi
		sleep 1
	done
}

guest() {
	local out rules=$2 record=$3 product=${4:-Latitude 5340} stage name lib status=0
	out=$(cd -- "$1" && pwd)
	mkdir -p "$(dirname -- "$record")"
	rm -f -- "$record.raw"
	stage=$(mktemp -d)
	mkdir -p "$stage"/{bin,dev,etc/udev,proc,run,sbin,sys,tmp,usr/bin,usr/lib/systemd,usr/lib/udev/rules.d}
	for name in $(busybox --list); do
		ln -s busybox "$stage/bin/$name"
	done
	install "$(command -v busybox)" "$stage/bin/busybox"
	install "$(command -v udevadm)" "$stage/usr/bin/udevadm"
	ln -s ../../bin/udevadm "$stage/usr/lib/systemd/systemd-udevd"
	ldd "$stage/usr/bin/udevadm" | grep -o '/[^ ]*' | while read -r lib; do
		install -D "$lib" "$stage$lib"
	done
	printf 'root:x:0:0:root:/:/bin/sh\n' >"$stage/etc/passwd"
	printf 'root:x:0:\n' >"$stage/etc/group"
	install -m644 "$rules" "$stage/usr/lib/udev/rules.d/rglat5340-elan-autosuspend.rules"
	install "$here/init.sh" "$stage/init"
	install -m644 "$out/bus/elan-bus.ko" "$stage/"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip) >"$record.initramfs"
	rm -rf -- "$stage"
	press_button "$record.raw" | timeout --kill-after=10 "${TIMEOUT:-300}" qemu-system-x86_64 \
		-machine pc -accel "${ACCEL:-kvm}" -cpu max -smp 2 -m 1G \
		-display none -monitor stdio -no-reboot -nic none \
		-device e1000e,addr=15.0,multifunction=on,romfile= \
		-device e1000e,addr=15.1,romfile= \
		-acpitable "file=$out/elan.aml" \
		-smbios "type=1,manufacturer=Dell Inc.,product=$product" \
		-serial "file:$record.raw" \
		-kernel "$out/arch/x86/boot/bzImage" -initrd "$record.initramfs" \
		-append 'console=ttyS0 loglevel=5 panic=-1 oops=panic dyndbg="file drivers/pci/pci-driver.c +p"' >/dev/null ||
		status=$?
	rm -- "$record.initramfs"
	tr -d '\r' <"$record.raw" >"$record.console"
	rm -- "$record.raw"
	if grep -qE "$fault" "$record.console"; then
		grep -nE -m 1 -A 60 "$fault" "$record.console" >&2
		die "the kernel reported a fault, see $record.console"
	fi
	{
		grep -m 1 -o 'Hypervisor detected: .*' "$record.console" || echo 'No hypervisor'
		sed -n 's/^guest: //p' "$record.console"
	} | tee "$record"
	grep -qx end "$record" || {
		tail -n 40 "$record.console" >&2
		die "the guest did not finish (QEMU exit status $status), see $record.console"
	}
}

# want FILE LINE: the record has the line for both functions.
want() {
	local dev
	for dev in 0000:00:15.0 0000:00:15.1; do
		grep -qxF -- "${2/DEV/$dev}" "$1" || die "$1 lacks: ${2/DEV/$dev}"
	done
	printf 'ok %s: %s\n' "${1##*/}" "$2"
}

check() {
	local step
	[[ $(grep -c '^bound .*i2c_hid_acpi' "$1") == 2 ]] || die "$1 does not have two ELAN devices"
	[[ $(grep -c '^bound .*i2c_hid_acpi' "$2") == 2 ]] || die "$2 does not have two ELAN devices"
	[[ $(grep -c '^kernel .*out of runtime suspend' "$1") == 2 ]] || die "$1 has no message of the quirk"
	! grep -q '^kernel ' "$2" || die "$2 has the message of the quirk"
	want "$1" 'coldplug DEV control=auto'
	for step in driver rule resumed; do
		want "$1" "$step DEV control=auto runtime_status=active"
		want "$2" "$step DEV control=auto runtime_status=suspended"
	done
	want "$1" 's2idle DEV D3hot'
	want "$2" 's2idle DEV D3hot'
	want "$1" 'unbound DEV control=auto runtime_status=suspended'
}

case "${1:-} $#" in
"build 3") build "$2" "$3" ;;
"guest 4" | "guest 5") guest "${@:2}" ;;
"check 3") check "$2" "$3" ;;
*)
	sed -n 's/^#   run.sh/usage: run.sh/p' "$0" >&2
	exit 2
	;;
esac
