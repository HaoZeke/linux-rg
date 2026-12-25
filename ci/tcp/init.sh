#!/bin/sh
# First process of the guest. Three network namespaces are the sender, the
# line, and the receiver:
#
#   snd: veth-snd -- lin: veth-in   lin: veth-out -- rcv: veth-rcv
#
# Packets enter the line through an ifb device whose netem delays and loses
# them, and leave it through htb in front of a queue counted in bytes. The
# sender's device cuts the bundles of TCP into packets, so one loss is one
# packet. With tcp.bundles netem sits on the sender, one step before that,
# and one loss is a whole bundle.
#
# iperf3 sends. The records go to the second serial port, one JSON document
# in each line.
set -eu
PATH=/bin
export PATH
out=/dev/ttyS1

mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev
mount -t tmpfs tmpfs /run
mount -t tmpfs tmpfs /tmp

finish() {
	if [ $? -eq 0 ]; then
		echo '{"kind":"end"}' >"$out"
	else
		cat /tmp/flow || :
	fi
	sleep 1
	poweroff -f
}
trap finish EXIT

rate='' rtt='' loss='' queue='' runs='' bundles='' acks='' beside='' repeat=1
read -r cmdline </proc/cmdline
for word in $cmdline; do
	case $word in tcp.*=*) eval "${word#tcp.}" ;; esac
done

# busybox has a smaller ip of its own, and its shell prefers it.
ip() { /bin/ip "$@"; }
ns() {
	who=$1
	shift
	/bin/ip netns exec "$who" "$@"
}

for name in bbr bbr3 bbrrg; do insmod "/tcp_$name.ko"; done

# Buffers for the longest line, and a backlog that holds what netem lets go.
echo 67108864 >/proc/sys/net/core/rmem_max
echo 67108864 >/proc/sys/net/core/wmem_max
echo 65536 >/proc/sys/net/core/netdev_max_backlog

for name in snd lin rcv; do
	ip netns add "$name"
	# A run takes nothing over from the one before it.
	ns "$name" sh -c 'echo 1 >/proc/sys/net/ipv4/tcp_no_metrics_save'
done
ip link add veth-snd netns snd type veth peer name veth-in netns lin
ip link add veth-rcv netns rcv type veth peer name veth-out netns lin
attach() {
	ns "$1" ip addr add "$3" dev "$2"
	ns "$1" ip link set "$2" up
	ns "$1" ethtool -K "$2" tso off gso off gro off
}
attach snd veth-snd 10.0.1.1/24
attach lin veth-in 10.0.1.2/24
attach lin veth-out 10.0.2.2/24
attach rcv veth-rcv 10.0.2.1/24
ns snd ip route add default via 10.0.1.2
ns rcv ip route add default via 10.0.2.2
ns lin sh -c 'echo 1 >/proc/sys/net/ipv4/ip_forward'

# iperf3 sends on cpu 0 and receives on cpu 3. The line has cpu 1, and the
# receiver's packets arrive on cpu 2.
ns lin sh -c 'echo 2 >/sys/class/net/veth-in/queues/rx-0/rps_cpus'
ns rcv sh -c 'echo 4 >/sys/class/net/veth-rcv/queues/rx-0/rps_cpus'

# The bottleneck: a burst of one millisecond, and the queue as a multiple of
# what is in flight on the empty line.
burst=$((rate * 125))
bytes=$(awk -v rate="$rate" -v rtt="$rtt" -v queue="$queue" \
	'BEGIN { printf "%d", rate * rtt * queue * 125 }')
ns lin tc qdisc add dev veth-out root handle 1: htb default 10
ns lin tc class add dev veth-out parent 1: classid 1:10 htb \
	rate "${rate}mbit" burst "$burst" cburst "$burst" quantum 1514
ns lin tc qdisc add dev veth-out parent 1:10 bfifo limit "$bytes"

if [ -n "$bundles" ]; then
	place=snd device=veth-snd
else
	place=lin device=ifb0
	ns lin ip link add ifb0 type ifb
	ns lin ip link set ifb0 up
	ns lin tc qdisc add dev veth-in clsact
	ns lin tc filter add dev veth-in ingress matchall \
		action mirred egress redirect dev ifb0
fi
ns "$place" tc qdisc add dev "$device" root netem delay "${rtt}ms" limit 100000

for port in 5201 5202; do ns rcv iperf3 -4 -s -p "$port" >/dev/null & done
sleep 1

# flow CONTROL PORT SECONDS: one flow, counted after its first three seconds.
flow() {
	ns snd iperf3 -4 -c 10.0.2.1 -p "$2" -C "$1" -t "$3" -O 3 -w 32M -A 0,3 -J
}
# iperf3 spreads its document over many lines.
flat() { tr -d '\n\t' <"$1"; }
# The packets that netem passed on and those it lost.
counters() {
	ns "$place" tc -s qdisc show dev "$device" |
		tr -d '(,' | awk '$1 == "Sent" { print $4 "," $7; exit }'
}

# The line before it loses anything: its round trip, and what fits through.
ping=$(ns snd ping -q -c 5 10.0.2.1 |
	awk -F '[ /=]+' '/min\/avg\/max/ { print $5 }')
flow bbr 5201 4 >/tmp/flow
{
	printf '{"kind":"probe","ping_ms":%s,"flow":' "$ping"
	flat /tmp/flow
	echo '}'
} >"$out"

if [ "$loss" != 0 ]; then
	ns "$place" tc qdisc change dev "$device" root netem \
		delay "${rtt}ms" loss "${loss}%" limit 100000
fi
if [ -n "$acks" ]; then
	ns lin tc qdisc add dev veth-in root netem limit 100000 \
		slot "${acks%:*}" "${acks#*:}"
fi

# run ARM: ARM is a congestion control, or bbrrg+N for its loss_bundles=N.
allowance=/sys/module/tcp_bbrrg/parameters/loss_bundles
run() {
	control=${1%+*}
	case $1 in
	*+*) echo "${1#*+}" >"$allowance" ;;
	*) echo 0 >"$allowance" ;;
	esac
	sleep 1
	before=$(counters)
	flow "$control" 5201 20 >/tmp/flow &
	first=$!
	if [ -n "$beside" ]; then
		flow cubic 5202 20 >/tmp/beside &
		wait $!
	else
		echo null >/tmp/beside
	fi
	wait "$first"
	{
		printf '{"kind":"run","control":"%s","loss_bundles":%s,' \
			"$control" "$(cat "$allowance")"
		printf '"before":[%s],"after":[%s],"flow":' "$before" "$(counters)"
		flat /tmp/flow
		printf ',"beside":'
		flat /tmp/beside
		echo '}'
	} >"$out"
}

# A line with repeat= gets more rounds of the arms that the gate compares.
round=0
while [ "$round" -lt $((runs * repeat)) ]; do
	order='bbrrg bbrrg+1 bbrrg+2'
	[ $((round % 2)) -eq 0 ] || order='bbrrg+2 bbrrg+1 bbrrg'
	if [ "$round" -lt "$runs" ]; then
		if [ $((round % 2)) -eq 0 ]; then
			order="cubic bbr bbr3 $order"
		else
			order="$order bbr3 bbr cubic"
		fi
	fi
	for arm in $order; do run "$arm"; done
	round=$((round + 1))
done
