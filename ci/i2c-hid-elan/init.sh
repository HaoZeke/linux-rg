#!/bin/sh
# The first process of the guest of ci/i2c-hid-elan/run.sh. Lines that start
# with "guest: " are the record.
export PATH=/bin:/usr/bin:/sbin
devices="0000:00:15.0 0000:00:15.1"

say() { echo "guest: $*"; }

# show LABEL: what sysfs says about both PCI functions.
show() {
	for dev in $devices; do
		power=/sys/bus/pci/devices/$dev/power
		say "$1 $dev control=$(cat $power/control) runtime_status=$(cat $power/runtime_status)"
	done
}

trigger() {
	udevadm trigger --action=add --subsystem-match=pci
	udevadm settle --timeout=30
}

mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev
mount -t tmpfs tmpfs /run
say "Linux $(uname -r) on $(cat /sys/class/dmi/id/sys_vendor) $(cat /sys/class/dmi/id/product_name)"
grep -v '^#' /usr/lib/udev/rules.d/rglat5340-elan-autosuspend.rules | while read -r line; do
	say "rule $line"
done
/usr/lib/systemd/systemd-udevd --daemon || say "udevd did not start"

# At boot udev applies the rule before it loads the driver of the controller,
# and that driver then allows runtime PM. A later "add" event, as after the
# switch from the initramfs, applies the rule once more.
trigger
for dev in $devices; do
	say "coldplug $dev control=$(cat /sys/bus/pci/devices/$dev/power/control)"
done

for dev in $devices; do echo elan_bus >/sys/bus/pci/devices/$dev/driver_override; done
insmod /elan-bus.ko || say "the controllers did not load"
for dev in $devices; do echo $dev >/sys/bus/pci/drivers_probe; done
tries=0
while [ "$(ls -d /sys/bus/hid/devices/*:04F3:* 2>/dev/null | wc -l)" != 2 ] && [ $tries -lt 100 ]; do
	sleep 0.1
	tries=$((tries + 1))
done
for hid in /sys/bus/hid/devices/*:04F3:*; do
	say "bound $(sed -n 's/^HID_NAME=//p' "$hid/uevent") $(basename "$(readlink -f "$hid/../driver")") $(readlink -f "$hid" | grep -o '0000:00:15\..')"
done
# The controllers suspend 1 s after the last transfer when nothing holds them.
sleep 3
show driver

trigger
sleep 3
show rule

# Suspend-to-idle until run.sh presses the power button. The PCI core logs the
# state that it gave each function.
echo s2idle >/sys/power/mem_sleep
dmesg -c >/tmp/before
say "suspend $(cat /sys/power/mem_sleep)"
echo mem >/sys/power/state || say "suspend failed"
dmesg >/tmp/after
for dev in $devices; do
	say "s2idle $dev $(sed -n "s/.*$dev: PCI PM: Sleep power state: //p" /tmp/after)"
done
grep -q 'PM: suspend exit' /tmp/after && say "suspend count $(cat /sys/power/suspend_stats/success)"
sleep 3
show resumed

# The console showed warnings only, so that no message splits a line above.
cat /tmp/before
dmesg
grep -h 'out of runtime suspend' /tmp/before | sed 's/^\[[^]]*\] /guest: kernel /'

# Without the driver nothing may hold a controller any longer.
for client in /sys/bus/i2c/drivers/i2c_hid_acpi/i2c-*; do
	basename "$client" >/sys/bus/i2c/drivers/i2c_hid_acpi/unbind
done
sleep 3
show unbound
say end
sleep 1
poweroff -f
