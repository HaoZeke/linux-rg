#!/bin/sh
# First process of the guest. fio runs on one null_blk disk. Records go to
# the second serial port, one JSON document in each line.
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
# null_blk (drivers/block/null_blk/main.c), irqmode timer: one hrtimer of
# completion_nsec per accepted request, and the wait does not grow with size.
# Every 20 ms the budget is set to floor(2^20/50)*mbps bytes. The request
# that would make it negative is requeued and every queue stops. max_segments
# is 128, so a 1 MiB write is two 512 KiB requests. Depth 1 at 5 ms fits four
# of those in a tick, about 105 MB/s, so the slow card has depth 4.
d=/sys/kernel/config/nullb/disk0
mkdir "$d"
set -- size 1024 blocksize 4096 max_sectors 2048 memory_backed 0 poll_queues 0 \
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
fio_run /tmp/bw.json 1 5 --name=bw --rw=write --bs=1m --iodepth=256
# The first 50th in the file is submission latency. The completion one is next.
lat=$(sed -n '/"clat_ns"/,/}/s/.*"50.000000" *: *\([0-9][0-9]*\).*/\1/p' /tmp/lat.json | head -1)
lat=${lat:-0}
rate=$(sed -n 's/.*"bw_bytes" *: *\([0-9][0-9]*\).*/\1/p' /tmp/bw.json |
	awk 'BEGIN { m = 0 } { if ($1 + 0 > m) m = $1 + 0 } END { printf "%.0f\n", m }')
printf '{"kind":"probe","queues":%s,"depth":%s,"scheduler":"%s","lat_ns":%s,"bw":%s}\n' \
	"$nq" "$nd" "$sched" "$lat" "$rate" >"$out"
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
[ "$ok" = 1 ] || exit 0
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
