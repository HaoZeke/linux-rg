#!/bin/sh
# Apply a damon_reclaim profile to a parameters directory.
#
#   apply.sh PROFILE PARAM_DIR on|off
#
# on writes every key except enabled, then sets enabled=Y (or commit_inputs
# when reclaim is already on). off sets enabled=N and leaves the rest.
# A monitor region of 0,0 may read back as the System RAM range the kernel
# chose. That range is accepted when its end is above its start.
# Numbers with a leading zero are refused. The kernel would read them as octal.
set -eu

profile=${1:?profile}
param_dir=${2:?parameters}
mode=${3:?mode}

case $mode in
on|off) ;;
*)
	echo "mode must be on or off" >&2
	exit 1
	;;
esac

[ -f "$profile" ] || {
	echo "missing profile $profile" >&2
	exit 1
}
[ -d "$param_dir" ] || {
	echo "missing parameters $param_dir" >&2
	exit 1
}

write_param() {
	key=$1
	val=$2
	if [ ! -e "$param_dir/$key" ]; then
		echo "missing parameter $key" >&2
		exit 1
	fi
	if ! printf '%s\n' "$val" >"$param_dir/$key"; then
		echo "cannot write $key" >&2
		exit 1
	fi
}

read_param() {
	if ! read -r got <"$param_dir/$1"; then
		echo "cannot read $1" >&2
		exit 1
	fi
	printf '%s' "$got"
}

if [ "$mode" = off ]; then
	write_param enabled N
	got=$(read_param enabled)
	[ "$got" = N ] || {
		echo "enabled stayed $got" >&2
		exit 1
	}
	exit 0
fi

tmp=$(mktemp)
trap 'rm -f "$tmp"' EXIT
want_start=
want_end=
seen_start=0
seen_end=0

while IFS= read -r line || [ -n "$line" ]; do
	case $line in
	'' | '#'*) continue ;;
	esac
	case $line in
	*[!A-Za-z0-9_=]*)
		echo "bad profile line" >&2
		exit 1
		;;
	esac
	key=${line%%=*}
	val=${line#*=}
	[ -n "$key" ] && [ "$key" != "$line" ] || {
		echo "bad profile line" >&2
		exit 1
	}
	if [ -s "$tmp" ] && grep -q "^${key}=" "$tmp"; then
		echo "duplicate $key" >&2
		exit 1
	fi
	case $key in
	enabled | autotune_monitoring_intervals | skip_anon)
		case $val in
		Y | N) ;;
		*)
			echo "bad bool $key" >&2
			exit 1
			;;
		esac
		;;
	*)
		case $val in
		'' | *[!0-9]*)
			echo "bad number $key" >&2
			exit 1
			;;
		0[0-9]*)
			echo "leading zero $key" >&2
			exit 1
			;;
		esac
		;;
	esac
	case $key in
	enabled)
		[ "$val" = N ] || {
			echo "profile enabled must be N" >&2
			exit 1
		}
		continue
		;;
	monitor_region_start)
		want_start=$val
		seen_start=1
		;;
	monitor_region_end)
		want_end=$val
		seen_end=1
		;;
	esac
	printf '%s\n' "$line" >>"$tmp"
done <"$profile"

profile_val() {
	val=
	while IFS= read -r line; do
		case $line in
		"$1"=*) val=${line#*=} ;;
		esac
	done <"$tmp"
	if [ -z "$val" ]; then
		echo "profile lacks $1" >&2
		exit 1
	fi
	printf '%s' "$val"
}

low=$(profile_val wmarks_low)
mid=$(profile_val wmarks_mid)
high=$(profile_val wmarks_high)
min_regions=$(profile_val min_nr_regions)
max_regions=$(profile_val max_nr_regions)
sample=$(profile_val sample_interval)
aggr=$(profile_val aggr_interval)
min_age=$(profile_val min_age)
wmarks_interval=$(profile_val wmarks_interval)
quota_reset=$(profile_val quota_reset_interval_ms)
addr_unit=$(profile_val addr_unit)

[ "$low" -lt "$mid" ] && [ "$mid" -lt "$high" ] && [ "$high" -le 1000 ] || {
	echo "watermarks must rise and stay within 1000" >&2
	exit 1
}
[ "$min_regions" -ge 3 ] && [ "$min_regions" -le "$max_regions" ] || {
	echo "min_nr_regions must be at least 3 and not above max_nr_regions" >&2
	exit 1
}
[ "$sample" -ge 1 ] && [ "$aggr" -ge "$sample" ] || {
	echo "aggr_interval must cover sample_interval" >&2
	exit 1
}
[ "$min_age" -ge "$aggr" ] || {
	echo "min_age is shorter than one aggregation interval" >&2
	exit 1
}
[ "$wmarks_interval" -ge 1 ] && [ "$quota_reset" -ge 1 ] || {
	echo "watermark and quota intervals must be at least 1" >&2
	exit 1
}
[ "$addr_unit" -ge 1 ] || {
	echo "addr_unit must be at least 1" >&2
	exit 1
}
if [ "$seen_start" = 1 ] && [ "$seen_end" = 1 ]; then
	if [ "$want_start" = 0 ] && [ "$want_end" = 0 ]; then
		:
	elif [ "$want_end" -gt "$want_start" ]; then
		:
	else
		echo "monitor region $want_start,$want_end is empty" >&2
		exit 1
	fi
fi

while IFS= read -r line; do
	key=${line%%=*}
	val=${line#*=}
	write_param "$key" "$val"
done <"$tmp"

current=$(read_param enabled)
if [ "$current" = Y ]; then
	write_param commit_inputs Y
else
	write_param enabled Y
fi
got=$(read_param enabled)
[ "$got" = Y ] || {
	echo "enabled is $got" >&2
	exit 1
}

while IFS= read -r line; do
	key=${line%%=*}
	val=${line#*=}
	case $key in
	monitor_region_start | monitor_region_end) continue ;;
	esac
	got=$(read_param "$key")
	[ "$got" = "$val" ] || {
		echo "$key is $got, profile says $val" >&2
		exit 1
	}
done <"$tmp"

start=$(read_param monitor_region_start)
end=$(read_param monitor_region_end)
if [ "$seen_start" = 1 ] && [ "$seen_end" = 1 ] &&
	[ "$want_start" = 0 ] && [ "$want_end" = 0 ]; then
	if [ "$start" = 0 ] && [ "$end" = 0 ]; then
		:
	elif [ "$end" -gt "$start" ]; then
		:
	else
		echo "monitor region $start,$end is empty" >&2
		exit 1
	fi
else
	[ "$start" = "$want_start" ] && [ "$end" = "$want_end" ] || {
		echo "monitor region $start,$end is not $want_start,$want_end" >&2
		exit 1
	}
fi
