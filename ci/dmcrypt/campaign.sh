#!/bin/sh
# Format a scratch block device as LUKS aes-xts-plain64, mount btrfs, and
# alternate the dm-crypt write workqueue with no_write_workqueue.
#
#   campaign.sh table ARM                 rewrite one dm table line on stdin
#   campaign.sh run DEVICE RECORDS SECONDS ROUNDS BULK_MIB READ_MIB
#   campaign.sh loop-file IMAGE RECORDS SECONDS ROUNDS BULK_MIB READ_MIB
#
# run formats DEVICE. It accepts a loop device, or /dev/vda in the KVM guest
# (LINUX_RG_DMCRYPT_GUEST=1 ). The guest has no other disk.
set -eu

fail() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

digits() {
	case $1 in
	'' | *[!0-9]*) fail "bad number" ;;
	esac
	[ "$1" -ge 1 ] || fail "bad number"
}

rewrite_table() {
	printf '%s\n' "$2" | awk -v arm="$1" '
		BEGIN {
			if (arm != "default" && arm != "no_write_workqueue")
				exit 2
		}
		NR > 1 { exit 2 }
		NF < 8 || $3 != "crypt" { exit 2 }
		{
			n = (NF >= 9) ? $9 + 0 : 0
			if (n > 0 && 10 + n - 1 > NF)
				exit 2
			opts = ""
			m = 0
			for (i = 0; i < n; i++) {
				f = $(10 + i)
				if (f == "no_write_workqueue" || f == "no_read_workqueue")
					continue
				opts = opts " " f
				m++
			}
			if (arm == "no_write_workqueue") {
				opts = opts " no_write_workqueue"
				m++
			}
			printf "%s %s %s %s %s %s %s %s %d%s\n", $1, $2, $3, $4, $5, $6, $7, $8, m, opts
		}
	'
}

# Print one field of `cryptsetup status`. sector is the sector size.
status_field() {
	text=$1
	label=$2
	set -f
	printf '%s\n' "$text" | while IFS= read -r row; do
		set -- $row
		[ $# -ge 1 ] || continue
		case $1 in
		cipher:)
			[ "$label" = cipher ] && printf '%s\n' "$2" && exit 0
			;;
		type:)
			[ "$label" = type ] && printf '%s\n' "$2" && exit 0
			;;
		device:)
			[ "$label" = device ] && printf '%s\n' "$2" && exit 0
			;;
		keysize:)
			[ "$label" = keysize ] && printf '%s\n' "$2" && exit 0
			;;
		sector)
			[ "$label" = sector ] && [ $# -ge 3 ] && printf '%s\n' "$3" && exit 0
			;;
		esac
	done || true
	set +f
}

dm() {
	dmsetup --noudevsync --noudevrules "$@"
}

mapper_node() {
	if [ -b "/dev/mapper/$name" ]; then
		return 0
	fi
	mkdir -p /dev/mapper
	line=$(dm info -C --noheadings -o major,minor --separator : "$name" | tr -d ' \n')
	major=${line%%:*}
	minor=${line##*:}
	if [ -z "$major" ] || [ -z "$minor" ] || [ "$major" = "$line" ]; then
		fail "dm-crypt has no device node"
	fi
	mknod "/dev/mapper/$name" b "$major" "$minor"
}

control_node() {
	if [ -c /dev/mapper/control ]; then
		return 0
	fi
	mkdir -p /dev/mapper
	minor=$(awk '$2 == "device-mapper" { print $1; exit }' /proc/misc)
	[ -n "$minor" ] || fail "device-mapper is not registered"
	mknod /dev/mapper/control c 10 "$minor"
}

kind_of() {
	base=${1#/dev/}
	if [ -e "/sys/block/$base/loop/backing_file" ]; then
		printf '%s\n' loop
		return 0
	fi
	drv=$(readlink -f "/sys/block/$base/device/driver" 2>/dev/null || true)
	drv=${drv##*/}
	if [ "$drv" = virtio_blk ]; then
		printf '%s\n' virtio-blk
		return 0
	fi
	printf '%s\n' unknown
}

safe_table() {
	dmsetup table "$name" | awk '{ $5 = "KEY"; print }'
}

# The live table, with the key hidden. The arm decides the write flag.
verify_arm() {
	safe=$(safe_table)
	printf '%s\n' "$safe" | grep -Fq 'plain64' || fail "table is not plain64"
	printf '%s\n' "$safe" | grep -Fq 'xts' || fail "table is not xts"
	printf '%s\n' "$safe" | grep -Fq 'sector_size:4096' || fail "sector size is not 4096"
	if printf '%s\n' "$safe" | grep -Fq 'no_read_workqueue'; then
		fail "read workqueue is bypassed"
	fi
	case $1 in
	default)
		if printf '%s\n' "$safe" | grep -Fq 'no_write_workqueue'; then
			fail "write workqueue is bypassed"
		fi
		;;
	no_write_workqueue)
		printf '%s\n' "$safe" | grep -Fq 'no_write_workqueue' || fail "write workqueue is not bypassed"
		;;
	*) fail "no arm $1" ;;
	esac
	printf 'dmcrypt arm %s: %s\n' "$1" "$safe"
}

# cryptsetup puts the volume key in the kernel keyring. Reloading that
# reference with dmsetup fails with ENOKEY. refresh unlocks the same key
# file again and sets the write-queue flag without printing the key.
switch_arm() {
	arm=$1
	sync
	case $arm in
	default)
		cryptsetup refresh --batch-mode --disable-external-tokens \
			--disable-keyring --key-file "$keyfile" "$name" || fail "reload"
		;;
	no_write_workqueue)
		cryptsetup refresh --batch-mode --disable-external-tokens \
			--disable-keyring --key-file "$keyfile" \
			--perf-no_write_workqueue "$name" || fail "reload"
		;;
	*) fail "no arm $1" ;;
	esac
	verify_arm "$arm"
}

accept_device() {
	device=$1
	[ -b "$device" ] || fail "not a block device: $device"
	case $device in
	/dev/loop[0-9]*) ;;
	/dev/vda | /dev/vdb)
		[ "${LINUX_RG_DMCRYPT_GUEST:-}" = 1 ] || fail "refusing to format $device"
		;;
	*) fail "refusing to format $device" ;;
	esac
	root=$(awk '$2 == "/" { print $1; exit }' /proc/mounts)
	case $root in
	"$device" | "$device"[0-9]*) fail "device holds /" ;;
	esac
	if awk '{ print $1 }' /proc/mounts | grep -Fxq "$device"; then
		fail "device is mounted"
	fi
}

run_campaign() {
	device=$1
	records=$2
	seconds=$3
	rounds=$4
	bulk=$5
	readmib=$6
	name=dmcrypt
	work=${LINUX_RG_DMCRYPT_WORK:-/bin/work}
	keyfile=/tmp/dmcrypt.key

	digits "$seconds"
	digits "$rounds"
	digits "$bulk"
	digits "$readmib"
	[ "$seconds" -le 600 ] || fail "seconds"
	[ "$rounds" -le 100 ] || fail "rounds"
	accept_device "$device"
	[ -x "$work" ] || fail "no work program"
	command -v cryptsetup >/dev/null || fail "cryptsetup is not installed"
	command -v dmsetup >/dev/null || fail "dmsetup is not installed"
	command -v mkfs.btrfs >/dev/null || fail "mkfs.btrfs is not installed"
	export DM_DISABLE_UDEV=1
	umask 077
	control_node
	dd if=/dev/urandom of="$keyfile" bs=32 count=1 2>/dev/null
	chmod 600 "$keyfile"
	trap 'rm -f "$keyfile"; umount /mnt 2>/dev/null || true; cryptsetup close dmcrypt 2>/dev/null || true; if [ -n "${LOOPDEV:-}" ]; then losetup -d "$LOOPDEV" 2>/dev/null || true; fi' EXIT
	cryptsetup --version
	cryptsetup luksFormat --batch-mode --type luks2 --cipher aes-xts-plain64 \
		--key-size 512 --sector-size 4096 --pbkdf pbkdf2 \
		--pbkdf-force-iterations 1000 --key-file "$keyfile" "$device"
	cryptsetup open --batch-mode --disable-external-tokens --disable-keyring \
		--key-file "$keyfile" "$device" "$name"
	mapper_node
	verify_arm default
	status=$(cryptsetup status "$name")
	cipher=$(status_field "$status" cipher)
	luks=$(status_field "$status" type)
	sector=$(status_field "$status" sector)
	keybits=$(status_field "$status" keysize)
	backing=$(status_field "$status" device)
	[ "$cipher" = aes-xts-plain64 ] || fail "cipher ${cipher:-missing}"
	[ "$luks" = LUKS2 ] || fail "not LUKS2"
	[ "$sector" = 4096 ] || fail "sector ${sector:-missing}"
	[ "$keybits" = 512 ] || fail "key size ${keybits:-missing}"
	kind=$(kind_of "$backing")
	case $kind in
	virtio-blk | loop) ;;
	*) fail "backing device is $kind" ;;
	esac
	grep -q btrfs /proc/filesystems || fail "btrfs is not available"
	mkfs.btrfs -f -q -K "/dev/mapper/$name"
	mkdir -p /mnt
	mount -t btrfs -o noatime "/dev/mapper/$name" /mnt
	grep -q ' /mnt btrfs ' /proc/mounts || fail "btrfs did not mount"
	mkdir -p /mnt/bench
	printf 'dmcrypt: aes-xts-plain64 btrfs %s rounds=%s seconds=%s\n' \
		"$kind" "$rounds" "$seconds"
	printf '{"kind":"probe","cipher":"aes-xts-plain64","sector_size":4096,"filesystem":"btrfs","device":"%s","luks":"LUKS2","key_bits":512,"no_write_workqueue":0,"no_read_workqueue":0,"rounds":%s,"seconds":%s,"bulk_mib":%s,"read_mib":%s}\n' \
		"$kind" "$rounds" "$seconds" "$bulk" "$readmib" >>"$records"
	round=1
	while [ "$round" -le "$rounds" ]; do
		if [ $((round % 2)) -eq 1 ]; then
			switch_arm default
			sync
			printf '%s\n' 3 >/proc/sys/vm/drop_caches || fail "drop_caches"
			"$work" --dir /mnt/bench --seconds "$seconds" --round "$round" \
				--arm default --bulk-mib "$bulk" --read-mib "$readmib" >>"$records" \
				|| fail "workload default"
			switch_arm no_write_workqueue
			sync
			printf '%s\n' 3 >/proc/sys/vm/drop_caches || fail "drop_caches"
			"$work" --dir /mnt/bench --seconds "$seconds" --round "$round" \
				--arm no_write_workqueue --bulk-mib "$bulk" --read-mib "$readmib" >>"$records" \
				|| fail "workload no_write_workqueue"
		else
			switch_arm no_write_workqueue
			sync
			printf '%s\n' 3 >/proc/sys/vm/drop_caches || fail "drop_caches"
			"$work" --dir /mnt/bench --seconds "$seconds" --round "$round" \
				--arm no_write_workqueue --bulk-mib "$bulk" --read-mib "$readmib" >>"$records" \
				|| fail "workload no_write_workqueue"
			switch_arm default
			sync
			printf '%s\n' 3 >/proc/sys/vm/drop_caches || fail "drop_caches"
			"$work" --dir /mnt/bench --seconds "$seconds" --round "$round" \
				--arm default --bulk-mib "$bulk" --read-mib "$readmib" >>"$records" \
				|| fail "workload default"
		fi
		round=$((round + 1))
	done
	printf '%s\n' '{"kind":"end"}' >>"$records"
	umount /mnt
	cryptsetup close "$name" || true
	rm -f "$keyfile"
	trap - EXIT
	printf 'dmcrypt: campaign finished\n'
}

loop_file() {
	image=$1
	shift
	command -v losetup >/dev/null || fail "losetup is not installed"
	LOOPDEV=$(losetup --find --show "$image")
	run_campaign "$LOOPDEV" "$@"
	losetup -d "$LOOPDEV" || true
	LOOPDEV=
}

cmd=${1:-}
[ -n "$cmd" ] || fail "usage: campaign.sh table|run|loop-file ..."
shift
case $cmd in
table)
	[ $# -eq 1 ] || fail "usage: campaign.sh table ARM"
	IFS= read -r line || fail "no table"
	rewrite_table "$1" "$line" || fail "bad table"
	;;
field)
	[ $# -eq 1 ] || fail "usage: campaign.sh field LABEL"
	status_field "$(cat)" "$1"
	;;
run)
	[ "$(id -u)" -eq 0 ] || fail "root is required"
	[ $# -eq 6 ] || fail "usage: campaign.sh run DEVICE RECORDS SECONDS ROUNDS BULK_MIB READ_MIB"
	run_campaign "$@"
	;;
loop-file)
	[ "$(id -u)" -eq 0 ] || fail "root is required"
	[ $# -eq 6 ] || fail "usage: campaign.sh loop-file IMAGE RECORDS SECONDS ROUNDS BULK_MIB READ_MIB"
	loop_file "$@"
	;;
*) fail "usage: campaign.sh table|run|loop-file ..." ;;
esac
