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

# From here on, what userspace and the drivers of the laptop get from DMI.
for field in bios_vendor bios_version bios_date sys_vendor product_name product_serial \
	product_uuid board_name chassis_type; do
	say "dmi $field=$(cat /sys/class/dmi/id/$field)"
done
# The udev database would keep the uevent of the coldplug, so ask the kernel.
say "dmi uevent $(cat /sys/class/dmi/id/uevent)"
chmod 0444 /sys/class/dmi/id/product_serial
say "dmi product_serial as nobody: $(su nobody -s /bin/sh -c 'cat /sys/class/dmi/id/product_serial' 2>&1)"
for profile in generic pc; do
	grep -q "dmi_profile=$profile" /proc/cmdline &&
		say "table $(dmi-warp-test profile $profile 2>&1)"
done

insmod /dmi-card.ko || say "the sound card did not load"
say "card $(tail -n 1 /proc/asound/cards | sed 's/^ *//')"

for name in dell-wmi-descriptor dell-smbios dell-laptop; do
	error=$(insmod /$name.ko 2>&1) && error=loaded
	say "module $name: $error"
done
# QEMU has no SMM handler of Dell. "force" makes the driver bind without one.
insmod /dell-smm-hwmon.ko force=1 || say "dell-smm-hwmon did not load"
say "i8k $(cut -d ' ' -f 1-3 /proc/i8k)"

# run.sh puts one of these in every SMBIOS string that it gives to the guest.
# The dcdbas driver logs "Dell Systems Management" on every machine.
strings='Dell Inc\|DellInc\|Dell System$\|Latitude\|REAL5340\|4c4c4544'
dmesg >/tmp/after
cat /tmp/before /tmp/after >/tmp/log
for where in /sys/class/dmi/id/ /sys/firmware/dmi/tables /sys/firmware/dmi/entries \
	/sys/bus/pci/devices/0000:00:15.0/label /proc/asound/cards /proc/i8k \
	/tmp/log; do
	[ -e $where ] || continue
	hits=$(find $where -follow -maxdepth 2 -type f 2>/dev/null | while read -r file; do
		tr '\0' '\n' <"$file" 2>/dev/null | grep -a -c "$strings"
	done | grep -vc '^0$')
	say "firmware strings in $where: $hits files"
done
cat /tmp/after
say end
sleep 1
poweroff -f
