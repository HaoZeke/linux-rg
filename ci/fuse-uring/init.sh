#!/bin/sh
# First process of the guest. passthrough_hp serves a tmpfs tree. Records
# go to the second serial port, one JSON document on each line. Rounds
# alternate which mode runs first. std is /dev/fuse. uring is io_uring.
set -eu
PATH=/bin
export PATH
out=/dev/ttyS1
src=/tmp/src
mnt=/tmp/mnt
param=/sys/module/fuse/parameters/enable_uring
runs=7

finish() {
	[ $? -eq 0 ] && printf '%s\n' '{"kind":"end"}' >>"$out"
	sleep 1
	poweroff -f
}
trap finish EXIT

mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev
mkdir -p /tmp /dev/shm
mount -t tmpfs -o size=1G tmpfs /tmp
mount -t tmpfs tmpfs /dev/shm
mkdir -p /sys/fs/fuse/connections
mount -t fusectl fusectl /sys/fs/fuse/connections
[ -c "$out" ] || {
	echo "no second serial" >&2
	exit 1
}
[ -e "$param" ] || {
	echo "fuse enable_uring is not built in" >&2
	exit 1
}
[ -c /dev/fuse ] || {
	echo "no /dev/fuse" >&2
	exit 1
}
for word in $(cat /proc/cmdline); do
	case $word in
	bench.runs=*) runs=${word#bench.runs=} ;;
	esac
done
case $runs in
'' | *[!0-9]*) echo "bad bench.runs" >&2; exit 1 ;;
esac
rel=$(uname -r)
case $rel in
*[!A-Za-z0-9._-]*) echo "unexpected kernel release" >&2; exit 1 ;;
esac
boot=$(cat "$param")
case $boot in
Y | N | 0 | 1) ;;
*) echo "bad enable_uring" >&2; exit 1 ;;
esac
printf '{"kind":"probe","kernel":"%s","libfuse":"3.18.3","enable_uring":"%s","threads":4,"direct_io":1,"nocache":1,"nopassthrough":1,"splice":1}\n' \
	"$rel" "$boot" >>"$out"
mkdir -p "$src" "$mnt"
/bin/work prep "$src" >>"$out"

one() {
	round=$1
	mode=$2
	pid=""
	if [ "$mode" = uring ]; then
		printf '%s\n' 1 >"$param"
		want=Y
	else
		printf '%s\n' 0 >"$param"
		want=N
		mode=std
	fi
	got=$(cat "$param")
	[ "$got" = "$want" ] || {
		echo "enable_uring stayed $got" >&2
		exit 1
	}
	echo "round $round $mode" >&2
	set -- --nopassthrough --nocache --direct-io --foreground --num-threads=4
	if [ "$mode" = uring ]; then
		set -- "$@" -o io_uring
	fi
	/bin/passthrough_hp "$@" "$src" "$mnt" >/dev/null 2>/dev/console &
	pid=$!
	i=0
	while [ "$i" -lt 50 ]; do
		if ! kill -0 "$pid" 2>/dev/null; then
			echo "passthrough_hp exited" >&2
			exit 1
		fi
		if grep -q " $mnt " /proc/mounts; then
			break
		fi
		# A tenth of a second, from busybox sleep.
		sleep 0.1
		i=$((i + 1))
	done
	grep -q " $mnt " /proc/mounts || {
		echo "mount did not appear" >&2
		exit 1
	}
	/bin/work run "$round" "$mode" "$mnt" "$pid" >>"$out"
	umount "$mnt" 2>/dev/null || true
	i=0
	while kill -0 "$pid" 2>/dev/null && [ "$i" -lt 50 ]; do
		sleep 0.1
		i=$((i + 1))
	done
	if kill -0 "$pid" 2>/dev/null; then
		kill "$pid" 2>/dev/null || true
		sleep 0.2
		kill -9 "$pid" 2>/dev/null || true
		umount -l "$mnt" 2>/dev/null || true
	fi
	wait "$pid" 2>/dev/null || true
	# The mount is usually already gone. A failing grep would make this
	# function return non-zero, and the shell would stop before the other mode.
	if grep -q " $mnt " /proc/mounts; then
		umount -l "$mnt" || true
	fi
	return 0
}

# passthrough_hp keeps one O_PATH descriptor for every inode it looks up.
# The default limit is 1024, and this tree is larger than that.
# busybox sh implements ulimit -H and -S.
# shellcheck disable=SC3045
ulimit -Hn 65536 || {
	echo "cannot raise the hard file limit" >&2
	exit 1
}
# shellcheck disable=SC3045
ulimit -Sn 65536 || {
	echo "cannot raise the file limit" >&2
	exit 1
}

round=0
while [ "$round" -lt "$runs" ]; do
	if [ $((round % 2)) -eq 0 ]; then
		one "$round" std
		one "$round" uring
	else
		one "$round" uring
		one "$round" std
	fi
	round=$((round + 1))
done
