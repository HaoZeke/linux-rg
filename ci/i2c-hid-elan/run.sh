#!/usr/bin/env bash
# Boot a kernel and a udev rule of the Latitude 5340 in a guest that has two
# I2C controllers at 0000:00:15.0 and 0000:00:15.1, each with an ELAN device,
# and record their runtime power management and their state in suspend-to-idle.
#
#   run.sh build TREE OUT
#   run.sh guest OUT RULES RECORD [PRODUCT [ARGUMENT]]
#   run.sh check RECORD OTHER
#   run.sh check-profile RECORD PLAIN
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves. RULES is
# rglat5340-elan-autosuspend.rules. PRODUCT is the DMI name of the machine,
# "Latitude 5340" by default. check wants the record of that machine and one of
# another product: the driver holds the controllers active on the first only,
# the rule pins them on neither, and both reach D3hot in suspend-to-idle.
#
# ARGUMENT is one more word of the kernel command line. check-profile wants the
# record of a guest with dmi_profile=generic and one of the same machine without
# it. With the profile the driver still holds the controllers active and the
# platform drivers of Dell still load, and no string that the firmware gave to
# the guest is in a file that userspace reads. The guest without it has those
# strings in the same files, which shows that the search finds them.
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
	cp "$here"/bus/{Kbuild,elan-bus.c,dmi-card.c} "$out/bus/"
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

# An SMBIOS structure for a notebook. QEMU has no option for the chassis type,
# and dell-laptop matches it.
chassis() {
	printf '\x03\x15\x00\x03\x01\x0a\x02\x03\x04\x03\x03\x03\x02\x00\x00\x00\x00\x00\x01\x00\x00'
	printf '%s\0' 'Dell Inc.' REAL5340-CV REAL5340-CS REAL5340-CA ''
}

# The structure of Dell that tells dell-smbios where to send a command: port
# 0x80, which does nothing. It has one token and the end of the list.
calling_interface() {
	printf '\xda\x17\x00\xda\x80\x00\x00\x00\x00\x00\x00'
	printf '\x01\x00\x00\x00\x00\x00\xff\xff\x00\x00\x00\x00\x00\x00'
}

guest() {
	local out rules=$2 record=$3 product=${4:-Latitude 5340} argument=${5:-}
	local stage name lib status=0
	out=$(cd -- "$1" && pwd)
	mkdir -p "$(dirname -- "$record")"
	rm -f -- "$record.raw"
	stage=$(mktemp -d)
	# This is the root directory of the guest, and nobody has to enter it.
	chmod 755 "$stage"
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
	printf 'root:x:0:0:root:/:/bin/sh\nnobody:x:65534:65534::/:/bin/sh\n' >"$stage/etc/passwd"
	printf 'root:x:0:\nnogroup:x:65534:\n' >"$stage/etc/group"
	install -m644 "$rules" "$stage/usr/lib/udev/rules.d/rglat5340-elan-autosuspend.rules"
	install "$here/init.sh" "$stage/init"
	install -m644 "$out"/bus/{elan-bus,dmi-card}.ko \
		"$out"/drivers/platform/x86/dell/dell-{wmi-descriptor,smbios,laptop}.ko \
		"$out/drivers/hwmon/dell-smm-hwmon.ko" "$stage/"
	gcc -O2 -Wall -Wextra -Werror -static -o "$stage/bin/dmi-warp-test" "$here/../dmi-warp-test.c"
	chassis >"$record.chassis"
	calling_interface >"$record.calling"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip) >"$record.initramfs"
	rm -rf -- "$stage"
	press_button "$record.raw" | timeout --kill-after=10 "${TIMEOUT:-300}" qemu-system-x86_64 \
		-machine pc -accel "${ACCEL:-kvm}" -cpu max -smp 2 -m 1G \
		-display none -monitor stdio -no-reboot -nic none \
		-device e1000e,id=touch,addr=15.0,multifunction=on,romfile= \
		-device e1000e,addr=15.1,romfile= \
		-acpitable "file=$out/elan.aml" \
		-smbios "type=0,vendor=Dell Inc.,version=9.8.7-REAL5340,date=06/01/2023" \
		-smbios "type=1,manufacturer=Dell Inc.,product=$product,version=REAL5340-PV,serial=REAL5340-PS,uuid=4c4c4544-0053-3410-8000-b5c04f535340,sku=REAL5340-SKU,family=Latitude" \
		-smbios "type=2,manufacturer=Dell Inc.,product=REAL5340-BN,version=REAL5340-BV,serial=REAL5340-BS,asset=REAL5340-BA" \
		-smbios "file=$record.chassis" \
		-smbios "file=$record.calling" \
		-smbios "type=11,value=Dell System" \
		-smbios "type=17,loc_pfx=REAL5340-DIMM,bank=REAL5340-BANK,manufacturer=REAL5340-MM,serial=REAL5340-MS" \
		-smbios "type=41,designation=REAL5340-LABEL,kind=ethernet,instance=1,pcidev=touch" \
		-serial "file:$record.raw" \
		-kernel "$out/arch/x86/boot/bzImage" -initrd "$record.initramfs" \
		-append 'console=ttyS0 loglevel=5 panic=-1 oops=panic dyndbg="file drivers/pci/pci-driver.c +p"'" $argument" >/dev/null ||
		status=$?
	rm -- "$record.initramfs" "$record.chassis" "$record.calling"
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

# line FILE LINE: the record has the line.
line() {
	grep -qxF -- "$2" "$1" || die "$1 lacks: $2"
	printf 'ok %s: %s\n' "${1##*/}" "$2"
}

check_profile() {
	local record step where
	for record in "$1" "$2"; do
		[[ $(grep -c '^bound .*i2c_hid_acpi' "$record") == 2 ]] || die "$record does not have two ELAN devices"
		[[ $(grep -c '^kernel .*out of runtime suspend' "$record") == 2 ]] || die "$record has no message of the quirk"
		for step in driver rule resumed; do
			want "$record" "$step DEV control=auto runtime_status=active"
		done
		line "$record" 'module dell-smbios: loaded'
		line "$record" 'module dell-laptop: loaded'
		grep -q '^dmi product_serial as nobody: .*Permission denied' "$record" ||
			die "$record shows the serial number to an unprivileged user"
	done

	line "$2" 'dmi sys_vendor=Dell Inc.'
	line "$2" 'dmi product_name=Latitude 5340'
	line "$2" 'card DellInc.-Latitude5340-REAL5340_PV-REAL5340_BN'
	line "$2" 'i8k 1.0 9.8 REAL5340-PS'
	[[ $(grep -c '^firmware strings in ' "$2") == 7 ]] || die "$2 did not search seven places"
	! grep '^firmware strings in .*: 0 files' "$2" || die "the search missed the strings of the firmware"

	line "$1" 'dmi sys_vendor=Generic'
	line "$1" 'dmi product_name=Generic System'
	line "$1" 'card Generic-GenericSystem-1.0-GenericBoard'
	line "$1" 'i8k 1.0 1.0 00000000'
	grep '^table ok ' "$1" || die "$1 has a bad synthetic table"
	! grep '^firmware strings in .*label' "$1" || die "$1 has the label of a PCI function"
	[[ $(grep -c '^firmware strings in .*: 0 files' "$1") == 6 ]] || {
		grep '^firmware strings in ' "$1" >&2
		die "$1 shows strings of the firmware to userspace"
	}
	for where in dmi/id/ dmi/tables dmi/entries asound/cards i8k /tmp/log; do
		grep "^firmware strings in .*$where: 0 files" "$1" || die "$1 did not search $where"
	done
}

case "${1:-} $#" in
"build 3") build "$2" "$3" ;;
"guest 4" | "guest 5" | "guest 6") guest "${@:2}" ;;
"check 3") check "$2" "$3" ;;
"check-profile 3") check_profile "$2" "$3" ;;
*)
	sed -n 's/^#   run.sh/usage: run.sh/p' "$0" >&2
	exit 2
	;;
esac
