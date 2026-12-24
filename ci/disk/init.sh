#!/bin/sh
# First process of the guest. fio runs on one null_blk disk. Records go to
# the second serial port, one JSON document in each line.
# situation=crypt stacks aes-xts-plain64 and compares the default table with
# no_write_workqueue. no_read_workqueue is not an arm: the measured work is
# buffered writes and fsync, and that flag only skips the read workqueue.
set -eu
PATH=/bin
export PATH
out=/dev/ttyS1
dev=/dev/disk0
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev
mkdir -p /dev/shm /sys/kernel/config /tmp
mount -t tmpfs tmpfs /tmp
mount -t tmpfs tmpfs /dev/shm
mount -t configfs configfs /sys/kernel/config
finish() {
	[ $? -eq 0 ] && echo '{"kind":"end"}' >"$out"
	sleep 1
	poweroff -f
}
trap finish EXIT
for word in $(cat /proc/cmdline); do
	case $word in disk.*=*) eval "${word#disk.}" ;; esac
done
# 32 bytes of 0x00 and 32 bytes of 0x11. XTS rejects two equal halves.
crypt_key=00000000000000000000000000000000000000000000000000000000000000001111111111111111111111111111111111111111111111111111111111111111
crypt_spec() {
	if [ "$2" = no_write_workqueue ]; then
		printf '0 %s crypt aes-xts-plain64 %s 0 %s 0 2 sector_size:4096 no_write_workqueue\n' \
			"$1" "$crypt_key" "$dev"
	else
		printf '0 %s crypt aes-xts-plain64 %s 0 %s 0 1 sector_size:4096\n' \
			"$1" "$crypt_key" "$dev"
	fi
}
# No udev in the guest. Global flags, so they apply to every command.
dm() {
	dmsetup --noudevsync --noudevrules "$@"
}
crypt_node() {
	if [ -b /dev/mapper/crypt ]; then
		return 0
	fi
	line=$(dm info -C --noheadings -o major,minor --separator : crypt | tr -d ' \n')
	major=${line%%:*}
	minor=${line##*:}
	if [ -z "$major" ] || [ -z "$minor" ] || [ "$major" = "$line" ]; then
		echo "dm-crypt has no device node" >&2
		exit 1
	fi
	mknod /dev/mapper/crypt b "$major" "$minor"
}
crypt_check() {
	table=$(dm table crypt)
	echo "$table" | grep -Fq aes-xts-plain64 || {
		echo "dm-crypt table has no aes-xts-plain64" >&2
		exit 1
	}
	echo "$table" | grep -Fq 'sector_size:4096' || {
		echo "dm-crypt sector size is not 4096" >&2
		exit 1
	}
	if echo "$table" | grep -Fq no_read_workqueue; then
		echo "dm-crypt read workqueue flag is set" >&2
		exit 1
	fi
	case $1 in
	default)
		if echo "$table" | grep -Fq no_write_workqueue; then
			echo "dm-crypt write workqueue is bypassed" >&2
			exit 1
		fi
		;;
	no_write_workqueue)
		echo "$table" | grep -Fq no_write_workqueue || {
			echo "dm-crypt write workqueue is not bypassed" >&2
			exit 1
		}
		;;
	*)
		echo "no arm $1" >&2
		exit 1
		;;
	esac
}
load_arm() {
	sync
	dm suspend --nolockfs crypt
	crypt_spec "$sectors" "$1" | dm reload crypt
	dm resume crypt
	echo 3 >/proc/sys/vm/drop_caches
	crypt_check "$1"
}
crypt_fio() {
	fio --eta=never "$@" \
		--name=save --filename=/mnt/save --rw=write --bs=16k --ioengine=psync \
		--fsync=1 --size=64m --direct=0 \
		--name=copya --filename=/mnt/copya --rw=write --bs=1m --ioengine=psync \
		--size=256m --direct=0 \
		--name=copyb --filename=/mnt/copyb --rw=write --bs=1m --ioengine=psync \
		--size=256m --direct=0
}
crypt_record() {
	crypt_fio --output=/dev/null --time_based=1 --runtime=3
	crypt_fio --output-format=json --output=/tmp/run.json --time_based=1 \
		--runtime=20 --percentile_list=50:99:99.9
	grep -Eq '"jobname" *: *"save"' /tmp/run.json || {
		echo "fio json has no save job" >&2
		exit 1
	}
	{
		printf '{"kind":"run","filesystem":"%s","arm":"%s","fio":' "$1" "$2"
		tr -d '\n\t' </tmp/run.json
		echo '}'
	} >"$out"
}
crypt_campaign() {
	[ ${#crypt_key} -eq 128 ] || { echo "crypt key length" >&2; exit 1; }
	sectors=$(cat /sys/block/disk0/size)
	mkdir -p /dev/mapper /mnt
	if [ ! -c /dev/mapper/control ]; then
		minor=$(awk '$2 == "device-mapper" { print $1; exit }' /proc/misc)
		[ -n "$minor" ] || { echo "device-mapper is not registered" >&2; exit 1; }
		mknod /dev/mapper/control c 10 "$minor"
	fi
	export DM_DISABLE_UDEV=1
	crypt_spec "$sectors" default | dm create crypt --addnodeoncreate
	crypt_node
	crypt_check default
	echo "dm-crypt campaign: aes-xts-plain64, 4096-byte sectors"
	printf '{"kind":"probe","queues":%s,"depth":%s,"scheduler":"%s","lat_ns":%s,"bw":%s,"cipher":"aes-xts-plain64","sector_size":4096,"no_write_workqueue":0,"no_read_workqueue":0}\n' \
		"$nq" "$nd" "$sched" "$lat" "$rate" >"$out"
	for fs in btrfs ext4; do
		load_arm default
		case $fs in
		btrfs) mkfs.btrfs -f -q -K /dev/mapper/crypt ;;
		ext4) mkfs.ext4 -F -q -E nodiscard /dev/mapper/crypt ;;
		esac
		case $fs in
		btrfs) mount -t btrfs -o noatime,nodatacow /dev/mapper/crypt /mnt ;;
		ext4) mount -t ext4 -o noatime /dev/mapper/crypt /mnt ;;
		esac
		crypt_fio --output=/dev/null
		round=0
		while [ "$round" -lt "$runs" ]; do
			if [ $((round % 2)) -eq 0 ]; then
				order="default no_write_workqueue"
			else
				order="no_write_workqueue default"
			fi
			for arm in $order; do
				load_arm "$arm"
				crypt_record "$fs" "$arm"
			done
			round=$((round + 1))
		done
		umount /mnt
	done
	dm remove crypt
	echo "crypt campaign finished"
}
# null_blk (drivers/block/null_blk/main.c), irqmode timer: one hrtimer of
# completion_nsec per accepted request, and the wait does not grow with size.
# Every 20 ms the budget is set to floor(2^20/50)*mbps bytes. The request
# that would make it negative is requeued and every queue stops. max_segments
# is 128, so a 1 MiB write is two 512 KiB requests. Depth 1 at 5 ms fits four
# of those in a tick, about 105 MB/s, so the slow card has depth 4.
# size is megabytes. Crypt keeps the bytes: mkfs reads the superblock back,
# and a discarding null device makes that open fail. Pages are allocated as
# they are written. The bandwidth probe below is limited so it cannot fill
# the 2 GB crypt disk inside the 4 GB guest.
size=1024
backed=0
if [ "$situation" = crypt ]; then
	size=2048
	backed=1
fi
d=/sys/kernel/config/nullb/disk0
mkdir "$d"
set -- size "$size" blocksize 4096 max_sectors 2048 memory_backed "$backed" poll_queues 0 \
	irqmode 2 submit_queues "$queues" hw_queue_depth "$depth" \
	completion_nsec "$nsec" mbps "$mbps"
while [ $# -ge 2 ]; do echo "$2" >"$d/$1"; shift 2; done
echo 1 >"$d/power"
sched=$(awk '{for (i = 1; i <= NF; i++) if ($i ~ /^\[/) { gsub(/\[|\]/, "", $i); print $i; exit }}' \
	/sys/block/disk0/queue/scheduler)
have=$(cat /sys/block/disk0/queue/scheduler)
nq=$(($(ls -d /sys/block/disk0/mq/[0-9]* | wc -l)))
nd=$(cat /sys/block/disk0/mq/0/nr_tags)
echo none >/sys/block/disk0/queue/scheduler
# OUT RAMP SECONDS, then the fio jobs. The warm-up is its own fio: a request
# still in flight at the end of ramp_time is counted when it completes.
fio_run() {
	outf=$1; shift; ramp=$1; shift; secs=$1; shift
	[ "$ramp" -eq 0 ] || fio --output=/dev/null --eta=never --direct=1 \
		--ioengine=libaio --filename="$dev" --time_based=1 \
		--runtime="$ramp" "$@" >/dev/null
	fio --output-format=json --output="$outf" --eta=never --direct=1 \
		--ioengine=libaio --filename="$dev" --time_based=1 \
		--percentile_list=50:99:99.9 --runtime="$secs" "$@"
}
fio_run /tmp/lat.json 1 2 --name=lat --rw=randread --bs=4k --iodepth=1
if [ "$situation" = crypt ]; then
	fio_run /tmp/bw.json 1 5 --name=bw --rw=write --bs=1m --iodepth=256 --size=256m
else
	fio_run /tmp/bw.json 1 5 --name=bw --rw=write --bs=1m --iodepth=256
fi
# The first 50th in the file is submission latency. The completion one is next.
lat=$(sed -n '/"clat_ns"/,/}/s/.*"50.000000" *: *\([0-9][0-9]*\).*/\1/p' /tmp/lat.json | head -1)
lat=${lat:-0}
rate=$(sed -n 's/.*"bw_bytes" *: *\([0-9][0-9]*\).*/\1/p' /tmp/bw.json |
	awk 'BEGIN { m = 0 } { if ($1 + 0 > m) m = $1 + 0 } END { printf "%.0f\n", m }')
# Same bounds as ci/disk/report.py. A miss skips the campaign.
ok=$(awk -v lat="$lat" -v nsec="$nsec" -v rate="$rate" -v bw="$bw" \
	-v mbps="$mbps" -v nq="$nq" -v queues="$queues" -v nd="$nd" \
	-v depth="$depth" -v sched="$sched" 'BEGIN {
		budget = int(1048576 / 50) * mbps
		quantum = int(budget / 1048576) * 1048576 / 0.02
		want = (queues + 0 == 1 ? "mq-deadline" : "none")
		fit = quantum >= bw * 0.95 && quantum <= bw * 1.05 &&
			rate >= quantum * 0.97 && rate <= quantum * 1.03
		time = lat >= nsec / 2 && lat <= nsec * 2 + 50000
		print (fit && time && nq + 0 == queues && nd + 0 == depth &&
			sched == want) ? 1 : 0
	}')
for name in none mq-deadline kyber bfq adios; do
	echo "$have" | grep -qw "$name" || ok=0
done
# crypt writes its own probe, after the default table is up. A failed disk
# probe still records the plain line so the report can name the fault.
if [ "$situation" != crypt ] || [ "$ok" != 1 ]; then
	printf '{"kind":"probe","queues":%s,"depth":%s,"scheduler":"%s","lat_ns":%s,"bw":%s}\n' \
		"$nq" "$nd" "$sched" "$lat" "$rate" >"$out"
fi
[ "$ok" = 1 ] || exit 0
if [ "$situation" = crypt ]; then
	crypt_campaign
	exit 0
fi
copy="--name=copy --rw=write --bs=1m --iodepth=256"
one() {
	echo "$1" >/sys/block/disk0/queue/scheduler
	case $situation in
	read) fio_run /tmp/run.json 3 20 --name=short --rw=randread --bs=4k --iodepth=1 $copy ;;
	save) fio_run /tmp/run.json 3 20 --name=short --rw=write --bs=4k --iodepth=1 --fdatasync=1 $copy ;;
	build) fio_run /tmp/run.json 3 20 --name=build --rw=randrw --rwmixread=50 \
		--bs=4k --iodepth=1 --numjobs=8 --group_reporting=1 --unified_rw_reporting=mixed ;;
	alone) fio_run /tmp/run.json 3 20 $copy ;;
	*) echo "no situation $situation" >&2; exit 1 ;;
	esac
	{ printf '{"kind":"run","scheduler":"%s","fio":' "$1"
		tr -d '\n\t' </tmp/run.json; echo '}'; } >"$out"
}
round=0
while [ "$round" -lt "$runs" ]; do
	order="none mq-deadline kyber bfq adios"
	[ $((round % 2)) -eq 0 ] || order="adios bfq kyber mq-deadline none"
	for name in $order; do one "$name"; done
	round=$((round + 1))
done
