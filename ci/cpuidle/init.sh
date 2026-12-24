#!/busybox/sh
# The first process of the guest. /usr and the checkout come from the host,
# read-only. The records leave through the second serial port.
export PATH=/busybox:/usr/bin LINUX_RG_WAKE=/wake
bb() { /busybox/busybox "$@"; }
bb mount -t proc proc /proc
bb mount -t sysfs sysfs /sys
bb mount -t devtmpfs devtmpfs /dev
bb mount -t tracefs tracefs /sys/kernel/tracing
for share in usr repo; do
	bb mount -t 9p -o trans=virtio,version=9p2000.L,ro,cache=loose,msize=262144 $share /$share
done

idle=/sys/devices/system/cpu/cpuidle
for word in $(bb cat /proc/cmdline); do
	case $word in guest.table=*) table=${word#*=} ;; esac
done
echo "guest: Linux $(bb uname -r), default governor $(bb cat $idle/current_governor)"
bb insmod /idle-states.ko table="$table" || echo "guest: no idle states"
echo "guest: idle states $(bb cat $idle/current_driver), governor $(bb cat $idle/current_governor)"
set --
while read -r word; do set -- "$@" "$word"; done </arguments
if /usr/bin/python3 -B /repo/scripts/linux-rg-cpuidle-ab "$@" --out /tmp/records; then
	bb cat /tmp/records >/dev/ttyS1
	echo "guest: governor $(bb cat $idle/current_governor) at the end"
	echo "guest: end"
fi
bb sleep 1
bb poweroff -f
