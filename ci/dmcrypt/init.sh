#!/bin/sh
# First process of the guest. The virtio disk is the only block device.
# Records are one JSON document per line on the second serial port.
set -eu
PATH=/bin:/sbin
export PATH
export LINUX_RG_DMCRYPT_GUEST=1

mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev
mkdir -p /tmp /mnt /run /run/cryptsetup /dev/mapper /sbin
mount -t tmpfs tmpfs /tmp

if [ -s /modules.load ]; then
	while IFS= read -r ko; do
		[ -n "$ko" ] || continue
		if insmod "$ko" 2>/tmp/insmod.err; then
			continue
		fi
		if grep -qiE 'file exists|already' /tmp/insmod.err; then
			continue
		fi
		case $ko in
		*aesni* | *crc32c-intel* | *ghash-clmulni*)
			printf 'skipped %s\n' "$ko" >&2
			;;
		*)
			printf 'insmod failed: %s\n' "$ko" >&2
			cat /tmp/insmod.err >&2
			exit 1
			;;
		esac
	done </modules.load
fi

i=0
while [ ! -b /dev/vda ]; do
	i=$((i + 1))
	if [ "$i" -ge 30 ]; then
		printf 'no /dev/vda\n' >&2
		ls -l /dev >&2 || true
		exit 1
	fi
	sleep 1
done

seconds=8
rounds=1
bulk=256
readmib=64
for word in $(cat /proc/cmdline); do
	case $word in
	dmcrypt.seconds=*) seconds=${word#dmcrypt.seconds=} ;;
	dmcrypt.rounds=*) rounds=${word#dmcrypt.rounds=} ;;
	dmcrypt.bulk=*) bulk=${word#dmcrypt.bulk=} ;;
	dmcrypt.readmib=*) readmib=${word#dmcrypt.readmib=} ;;
	esac
done

trap 'sleep 1; poweroff -f' EXIT
campaign.sh run /dev/vda /dev/ttyS1 "$seconds" "$rounds" "$bulk" "$readmib"
