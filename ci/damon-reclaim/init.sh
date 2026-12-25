#!/bin/sh
# First process of the guest. Metrics go to the second serial port.
# The first arm leaves damon_reclaim off. The second arm applies
# pressure.profile and sets enabled=Y. The harness then turns it off.
set -eu
PATH=/bin
export PATH

mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev
mkdir -p /tmp

cleanup() {
	status=$?
	if [ "$status" -ne 0 ]; then
		echo "guest: fail status $status"
	fi
	sleep 1
	poweroff -f
}
trap cleanup EXIT

cold=768
hot=8
hold=20
for word in $(cat /proc/cmdline); do
	case $word in
	pressure.cold_mib=*) cold=${word#*=} ;;
	pressure.hot_mib=*) hot=${word#*=} ;;
	pressure.hold_sec=*) hold=${word#*=} ;;
	esac
done

param=/sys/module/damon_reclaim/parameters
[ -d "$param" ] || {
	echo "guest: damon_reclaim parameters are missing" >&2
	exit 1
}
[ "$(cat "$param/enabled")" = N ] || {
	echo "guest: reclaim started enabled" >&2
	exit 1
}
n=0
while [ ! -b /dev/vda ]; do
	n=$((n + 1))
	if [ "$n" -gt 20 ]; then
		echo "guest: /dev/vda missing" >&2
		ls -l /dev >&2 || true
		exit 1
	fi
	sleep 1
done
swapon /dev/vda
echo "guest: swaps $(tr '\n' ';' </proc/swaps)"

admin=/sys/kernel/mm/damon/admin
if [ -d "$admin" ]; then
	[ -r "$admin/kdamonds/nr_kdamonds" ] || {
		echo "guest: admin kdamonds unreadable" >&2
		exit 1
	}
	echo "guest: admin nr_kdamonds=$(cat "$admin/kdamonds/nr_kdamonds")"
else
	echo "guest: admin absent"
fi

mem() {
	echo "guest: $1 $(awk '/^(MemTotal|MemFree|MemAvailable):/ {printf "%s=%s ", $1, $2}' /proc/meminfo) enabled=$(cat "$param/enabled") pid=$(cat "$param/kdamond_pid") region=$(cat "$param/monitor_region_start"),$(cat "$param/monitor_region_end")"
}

# Both arms score latency from this age onward, so the off arm uses the
# same window as the on arm. The cold buffer is anonymous.
window=
while IFS= read -r line; do
	case $line in
	min_age=*) window=${line#min_age=} ;;
	esac
done </pressure.profile
[ -n "$window" ] || {
	echo "guest: profile has no min_age" >&2
	exit 1
}
mem before-off
echo "guest: arm off"
/pressure off "$cold" "$hot" "$hold" "$param" "$window" >/dev/ttyS1
mem after-off

echo "guest: arm on"
/apply.sh /pressure.profile "$param" on
pid=$(cat "$param/kdamond_pid")
[ "$pid" -gt 0 ] || {
	echo "guest: kdamond pid $pid" >&2
	exit 1
}
mem before-on
/pressure on "$cold" "$hot" "$hold" "$param" "$window" >/dev/ttyS1
mem after-on

/apply.sh /pressure.profile "$param" off
[ "$(cat "$param/enabled")" = N ] || {
	echo "guest: reclaim stayed enabled" >&2
	exit 1
}
echo "guest: end"
exit 0
