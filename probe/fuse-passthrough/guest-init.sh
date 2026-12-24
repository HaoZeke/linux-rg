#!/usr/bin/env bash
# Minimal PID 1 inside the QEMU probe guest. Mounts virtual filesystems,
# sets up networking only during cache fill, runs probe-bench, and powers off.
set -uo pipefail

export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
export HOME=/root

poweroff_guest() {
  sync
  python3 -c 'import ctypes; ctypes.CDLL(None).reboot(0x4321fedc)' || true
  echo o > /proc/sysrq-trigger 2>/dev/null || true
  sleep 5
}

trap poweroff_guest EXIT

mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev 2>/dev/null || true
mkdir -p /dev/pts /dev/shm /run /tmp /mnt/out /mnt/cvmfs-cache /cvmfs/software.eessi.io
mount -t devpts devpts /dev/pts
mount -t tmpfs -o mode=1777 tmpfs /dev/shm
mount -t tmpfs tmpfs /run
mount -t tmpfs -o mode=1777 tmpfs /tmp
chmod 666 /dev/fuse /dev/null /dev/zero /dev/urandom /dev/tty 2>/dev/null || true

mkdir -p /run/cvmfs
chown cvmfs:cvmfs /run/cvmfs
ulimit -n 131072

# Share output directory with the host over virtio-9p.
mount -t 9p -o trans=virtio,version=9p2000.L,msize=1048576 probeout /mnt/out

mode=""
side=""
pair="0"
for token in $(cat /proc/cmdline); do
  case "$token" in
    probe_mode=*) mode=${token#probe_mode=} ;;
    probe_side=*) side=${token#probe_side=} ;;
    probe_pair=*) pair=${token#probe_pair=} ;;
  esac
done

ip link set lo up
if [[ $mode == fill ]]; then
  # Find the virtio-net interface (usually eth0 or enp0s*) and configure SLIRP.
  nic=$(ip -o link show | awk -F': ' '$2 != "lo" {print $2; exit}')
  if [[ -z $nic ]]; then
    echo "error: no network interface found for fill mode" >&2
    exit 1
  fi
  ip link set "$nic" up
  ip addr add 10.0.2.15/24 dev "$nic"
  ip route add default via 10.0.2.2 dev "$nic"
fi

rc=0
/usr/local/bin/probe-bench "$mode" "$side" "$pair" /mnt/out || rc=$?
printf '%s\n' "$rc" > /mnt/out/last_exit_code
sync
exit "$rc"
