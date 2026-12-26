#!/bin/sh
# The first process of the guest of ci/usb-deny/run.sh. Lines that start with
# "guest: " are the record. Lines that start with "host: " are commands that
# run.sh gives to the QEMU monitor: they plug a USB device in and out.
export PATH=/bin
knob=/proc/sys/kernel/deny_new_usb
ignore=/sys/module/tcpm/parameters/ignore_alt_modes
dock=/sys/devices/platform/usb-dock
dp=/sys/class/typec/port0-partner/port0-partner.0

say() { echo "guest: $*"; }
host() { echo "host: $*"; }

# run COMMAND: the command as it was typed, and what it printed.
run() {
	say "# $*"
	"$@" 2>&1 | while read -r line; do say "$line"; done
}

# Each USB device below a root hub, and the drivers of its interfaces.
devices() {
	found=0
	for dev in /sys/bus/usb/devices/*-*; do
		case ${dev##*/} in *:* | '*-*') continue ;; esac
		found=1
		drivers=
		for link in "$dev":*/driver; do
			[ -e "$link" ] && drivers="$drivers $(basename "$(readlink "$link")")"
		done
		say "$1: $(cat "$dev/idVendor"):$(cat "$dev/idProduct")" \
			"$(cat "$dev/product") authorized=$(cat "$dev/authorized") driver=${drivers# }"
	done
	[ $found = 1 ] || say "$1: no USB device"
	disks=$(cd /sys/block && echo sd*)
	[ "$disks" = 'sd*' ] && disks=none
	say "$1: disks $disks"
}

# What the kernel said about USB since the last call. No time stamp.
messages() {
	dmesg -c | sed 's/^\[[^]]*\] //' |
		grep -E '^(usb |usb-storage|hub |input: QEMU|sd .*Attached|dummy_udc|zero |gadget)' |
		while read -r line; do say "kernel: $line"; done
}

load() {
	insmod "/$1.ko" || say "$1.ko does not load"
}

count() {
	total=0
	for dev in /sys/bus/usb/devices/*-*; do
		case ${dev##*/} in *:* | '*-*') ;; *) total=$((total + 1)) ;; esac
	done
	echo $total
}

# plug STEP DEVICE...: ends when the device has an address or was denied, and
# then gives it 4 s more for whatever follows.
plug() {
	step=$1
	shift
	before=$(count)
	dmesg -c >/dev/null
	say "plug $*"
	host "device_add $*"
	tries=0
	while [ $tries -lt 200 ]; do
		[ "$(count)" -gt "$before" ] && break
		dmesg | grep -q 'denied insert' && break
		sleep 0.1
		tries=$((tries + 1))
	done
	sleep 4
	messages
	devices "$step"
}

unplug() {
	host "device_del $1"
	sleep 3
}

set_knob() {
	run sysctl -w "kernel.deny_new_usb=$1"
}

mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev
mount -t debugfs debugfs /sys/kernel/debug
say "Linux $(uname -r)"

if [ -e $knob ]; then
	say "default deny_new_usb=$(cat $knob)"
else
	say "default deny_new_usb is absent"
fi

# The switch is off after boot.
plug off usb-kbd,id=kbd,bus=xhci.0,port=1

# The switch is on. The keyboard stays, and nothing new gets in: neither a
# disk on a USB 3 port nor a mouse on a USB 2 port.
set_knob 1
plug on usb-storage,id=stick,drive=stick,bus=xhci.0,port=2
plug on-usb2 usb-mouse,id=mouse,bus=xhci.0,port=3

if [ -e $knob ]; then
	# Root of a user namespace owns the file but lacks the capability.
	if unshare -U -r sh -c "echo 0 >$knob" 2>/dev/null; then
		say "write from a user namespace: accepted"
	else
		say "write from a user namespace: refused"
	fi
	sysctl -w kernel.deny_new_usb=2 >/dev/null 2>&1
	say "after both and a write of 2: deny_new_usb=$(cat $knob)"
fi

# Off again. The disk goes into the port that refused it.
unplug stick
unplug mouse
set_knob 0
plug off-again usb-storage,id=stick2,drive=stick,bus=xhci.0,port=2
unplug stick2
unplug kbd

# The device side: this machine as a gadget on the port of another host. The
# host is the same machine here, so the state of the controller tells.
gadget() {
	dmesg -c >/dev/null
	insmod /g_zero.ko 2>/dev/null
	sleep 4
	messages
	say "$1: gadget $(cat /sys/class/udc/dummy_udc.0/state), driver" \
		"'$(cat /sys/class/udc/dummy_udc.0/function)'"
	rmmod g_zero 2>/dev/null
	sleep 1
}
load libcomposite
load usb_f_ss_lb
load dummy_hcd
sleep 1
set_knob 1
gadget gadget-on
set_knob 0
gadget gadget-off
rmmod dummy_hcd

# USB-C: a dock that offers DisplayPort.
partner() {
	if [ ! -e /sys/class/typec/port0-partner ]; then
		mode="no partner"
	elif [ ! -e $dp ]; then
		mode="no alternate mode"
	else
		mode="svid=$(cat $dp/svid) active=$(cat $dp/active) hpd=$(cat $dp/displayport/hpd)"
	fi
	say "$1: $mode, port sent $(cat $dock/sent), mux $(cat $dock/mux)"
}
dock_in() {
	echo 1 >$dock/plugged
	sleep 5
	partner "$1"
}
dock_out() {
	echo 0 >$dock/plugged
	sleep 3
}
load roles
load tcpm
load typec_displayport
load usb-dock
sleep 2
dock_in dock-off
set_knob 1
echo 1 >$dock/hpd
sleep 1
partner dock-was-active
dock_out
dock_in dock-on
dock_out
set_knob 0
if [ -e $ignore ]; then
	say "default ignore_alt_modes=$(cat $ignore)"
	echo 1 >$ignore
	dock_in dock-parameter
	dock_out
	echo 0 >$ignore
fi
dock_in dock-off-again
echo 0 >$dp/active
sleep 2
partner dock-left
set_knob 1
if echo 1 2>/dev/null >$dp/active; then
	say "enter by hand: accepted"
else
	say "enter by hand: refused"
fi
sleep 2
partner dock-by-hand
set_knob 0
dock_out

say end
sleep 1
poweroff -f
