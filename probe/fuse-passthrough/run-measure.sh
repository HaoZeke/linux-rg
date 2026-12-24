#!/usr/bin/env bash
# Run the KVM measurement probe on an ubuntu-24.04 host with /dev/kvm:
#   run-measure.sh BZIMAGE ARCH_IMG PAIRS OUT_DIR
set -euo pipefail

bzimage=${1:?usage: run-measure.sh BZIMAGE ARCH_IMG PAIRS OUT_DIR}
arch_img=${2:?usage: run-measure.sh BZIMAGE ARCH_IMG PAIRS OUT_DIR}
pairs=${3:?usage: run-measure.sh BZIMAGE ARCH_IMG PAIRS OUT_DIR}
out=${4:?usage: run-measure.sh BZIMAGE ARCH_IMG PAIRS OUT_DIR}

mkdir -p "$out"
cache_img=$out/cvmfs-cache.img

run_vm() {
  local mode=$1 side=$2 pair=$3 cache_snap=$4 with_net=$5 log_file=$6
  local -a args=(
    qemu-system-x86_64
    -enable-kvm
    -cpu host
    -smp 4
    -m 8G
    -nographic
    -no-reboot
    -kernel "$bzimage"
    -append "root=/dev/vda rw init=/usr/local/bin/probe-init console=ttyS0 panic=-1 probe_mode=${mode} probe_side=${side} probe_pair=${pair}"
    -drive "if=virtio,file=${arch_img},format=raw,snapshot=on"
    -drive "if=virtio,file=${cache_img},format=raw,snapshot=${cache_snap}"
    -virtfs "local,path=${out},mount_tag=probeout,security_model=none"
  )
  if [[ $with_net == on ]]; then
    args+=(-nic user,model=virtio-net-pci)
  else
    args+=(-nic none)
  fi

  sudo chmod 666 /dev/kvm
  rm -f "$out/last_exit_code"
  timeout 20m "${args[@]}" >"$log_file" 2>&1 || {
    echo "=== VM FAILED (${mode}/${side}/${pair}) ===" >&2
    tail -n 120 "$log_file" >&2
    return 1
  }
  if [[ ! -f $out/last_exit_code ]] || [[ $(cat "$out/last_exit_code") != "0" ]]; then
    echo "=== GUEST FAILED (${mode}/${side}/${pair}) rc=$(cat "$out/last_exit_code" 2>/dev/null || echo missing) ===" >&2
    tail -n 120 "$log_file" >&2
    return 1
  fi
}

echo "=== Phase A: online cache fill ==="
truncate -s 8G "$cache_img"
mkfs.ext4 -q -F -L cvmfs-cache "$cache_img"
run_vm fill none 0 off on "$out/boot-fill.log"
e2fsck -fy "$cache_img" || [[ $? == 1 ]]
echo "Cache image populated:"
du -h --apparent-size "$cache_img"
du -h "$cache_img"
cat "$out/libs-meta.json"

echo "=== Phase B: offline unprivileged passthrough verification ==="
cat "$cache_img" >/dev/null
run_vm verify none 0 on off "$out/boot-verify.log"
cat "$out/verify.json"

echo "=== Phase C: alternating A/B measurement (${pairs} pairs) ==="
: >"$out/records.jsonl"
for ((pair = 0; pair < pairs; pair++)); do
  if ((pair % 2)); then
    order=(on off)
  else
    order=(off on)
  fi
  for side in "${order[@]}"; do
    echo "Running pair ${pair}, side ${side}..."
    # Warm the host page cache for the guest cache disk so rented-host I/O
    # jitter stays out of the guest measurement.
    cat "$cache_img" >/dev/null
    run_vm measure "$side" "$pair" on off "$out/boot-p${pair}-${side}.log"
  done
done

echo "Completed ${pairs} alternating pairs ($(wc -l < "$out/records.jsonl") records)."
