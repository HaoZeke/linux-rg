#!/usr/bin/env bash
# Boot a kernel in a guest with an xHCI controller, plug USB devices in while
# it runs, and record what becomes of them with kernel.deny_new_usb off and on.
# The guest also connects a USB gadget and a USB-C dock with DisplayPort.
#
#   run.sh build TREE OUT
#   run.sh guest OUT RECORD
#   run.sh check RECORD
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves. The disk,
# the keyboard and the mouse are devices of QEMU, plugged in through its
# monitor. dummy_hcd connects the gadget to a host in the same guest. The dock
# and the port that it is plugged into are the module in dock/.
#
# ACCEL=tcg runs without KVM. guest also takes a kernel without the patch, and
# its record shows what the patch changes.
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
	mkdir -p "$2/dock"
	out=$(cd -- "$2" && pwd)
	kmake() { make -C "$tree" O="$out" ARCH=x86 -s -j"$(nproc)" "$@"; }
	kmake defconfig kvm_guest.config
	cat "$here/guest.config" >>"$out/.config"
	kmake olddefconfig
	dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$out/.config" || true)
	[[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
	kmake bzImage modules
	cp "$here"/dock/{Kbuild,usb-dock.c} "$out/dock/"
	kmake M="$out/dock" W=1 modules
}

# Pass each "host: COMMAND" line of the guest to the monitor. The empty lines
# in between do nothing there, and end this function once QEMU is gone.
monitor() {
	local part line='' fd
	exec {fd}<"$1"
	while :; do
		if IFS= read -r part <&"$fd"; then
			line+=$part
			line=${line%$'\r'}
			if [[ $line == 'host: '* ]]; then
				printf '%s\n' "${line#host: }" || return 0
			fi
			line=''
		else
			line+=$part
			echo 2>/dev/null || return 0
			sleep 0.2
		fi
	done
}

guest() {
	local out record=$2 stage name status=0
	out=$(cd -- "$1" && pwd)
	mkdir -p "$(dirname -- "$record")"
	stage=$(mktemp -d)
	mkdir -p "$stage"/{bin,dev,proc,sys}
	for name in $(busybox --list); do
		[[ $name == busybox ]] || ln -s busybox "$stage/bin/$name"
	done
	install "$(command -v busybox)" "$stage/bin/busybox"
	install "$here/init.sh" "$stage/init"
	install -m644 "$out"/drivers/usb/gadget/{libcomposite,udc/dummy_hcd,legacy/g_zero,function/usb_f_ss_lb}.ko \
		"$out/drivers/usb/roles/roles.ko" \
		"$out/drivers/usb/typec/tcpm/tcpm.ko" \
		"$out/drivers/usb/typec/altmodes/typec_displayport.ko" \
		"$out/dock/usb-dock.ko" "$stage/"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip) >"$record.initramfs"
	rm -rf -- "$stage"
	: >"$record.raw"
	# append=on keeps QEMU from cutting the file that monitor() reads.
	monitor "$record.raw" | timeout --kill-after=10 "${TIMEOUT:-600}" qemu-system-x86_64 \
		-machine q35 -accel "${ACCEL:-kvm}" -cpu max -smp 2 -m 1G \
		-display none -monitor stdio -no-reboot -nic none \
		-device qemu-xhci,id=xhci \
		-blockdev driver=null-co,node-name=stick,size=8388608,read-zeroes=on \
		-chardev "file,id=serial,path=$record.raw,append=on" -serial chardev:serial \
		-kernel "$out/arch/x86/boot/bzImage" -initrd "$record.initramfs" \
		-append 'console=ttyS0 loglevel=5 panic=-1 oops=panic' >"$record.monitor" ||
		status=$?
	rm -- "$record.initramfs"
	tr -d '\r' <"$record.raw" >"$record.console"
	rm -- "$record.raw"
	if grep -qE "$fault" "$record.console"; then
		grep -nE -m 1 -A 60 "$fault" "$record.console" >&2
		die "the kernel reported a fault, see $record.console"
	fi
	sed -n 's/^guest: //p' "$record.console" | tee "$record"
	grep -qx end "$record" || {
		tail -n 40 "$record.console" >&2
		die "the guest did not finish (QEMU exit status $status), see $record.console"
	}
}

check() {
	local record=$1
	# has LINE and lacks PATTERN: an exact line, and a regular expression.
	has() {
		grep -qxF -- "$1" "$record" || die "$record lacks: $1"
		printf 'ok %s\n' "$1"
	}
	lacks() {
		! grep -qE -- "$1" "$record" || die "$record has: $(grep -E -m 1 -- "$1" "$record")"
		printf 'ok no line with %s\n' "$1"
	}
	local kbd='0627:0001 QEMU USB Keyboard authorized=1 driver=usbhid'

	has 'default deny_new_usb=0'
	has "off: $kbd"
	# On: the keyboard from before stays, the disk and the mouse do not come.
	has "on: $kbd"
	has 'on: disks none'
	has "on-usb2: $kbd"
	lacks '^on(-usb2)?: [0-9a-f:]+ QEMU USB (HARDDRIVE|Mouse)'
	[[ $(grep -c '^kernel: .*denied insert of USB device on port' "$record") == 2 ]] ||
		die "$record does not have one refusal for each of two devices"
	has 'write from a user namespace: refused'
	has 'after both and a write of 2: deny_new_usb=1'
	has 'off-again: 46f4:0001 QEMU USB HARDDRIVE authorized=1 driver=usb-storage'
	has 'off-again: disks sda'

	has "gadget-on: gadget not attached, driver ''"
	grep -q '^kernel: .*denied connection of USB gadget' "$record" ||
		die "$record has no refusal of the gadget"
	has "gadget-off: gadget configured, driver 'zero'"

	has 'dock-off: svid=ff01 active=yes hpd=0, port sent identity,svids,modes,enter, mux mode'
	has 'dock-was-active: svid=ff01 active=yes hpd=1, port sent identity,svids,modes,enter, mux mode'
	has 'dock-on: no alternate mode, port sent identity, mux usb'
	has 'default ignore_alt_modes=N'
	has 'dock-parameter: no alternate mode, port sent identity, mux usb'
	has 'dock-off-again: svid=ff01 active=yes hpd=0, port sent identity,svids,modes,enter, mux mode'
	has 'dock-left: svid=ff01 active=no hpd=0, port sent identity,svids,modes,enter,exit, mux usb'
	has 'enter by hand: refused'
	has 'dock-by-hand: svid=ff01 active=no hpd=0, port sent identity,svids,modes,enter,exit, mux usb'
}

case "${1:-} $#" in
"build 3") build "$2" "$3" ;;
"guest 3") guest "$2" "$3" ;;
"check 2") check "$2" ;;
*)
	sed -n 's/^#   run.sh/usage: run.sh/p' "$0" >&2
	exit 2
	;;
esac
