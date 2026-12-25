#!/usr/bin/env bash
# Builds a kernel from the patched tree and runs ci/hwid-boundary/init in it
# under QEMU, with disks, a keyboard and a board that have serial numbers.
#
#   ci/hwid-boundary/run.sh TREE WORKDIR
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves. The
# configuration is defconfig, kvm_guest.config and guest.config. WORKDIR keeps
# the build and serial.log. ACCEL (kvm) and TIMEOUT (300 seconds) of the guest
# come from the environment. The programs lsblk, udevadm, libinput and unshare
# are those of the host, with the udev rules of the host.
set -euo pipefail

usage='usage: ci/hwid-boundary/run.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
log=$work/serial.log
fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|Call Trace:'

die() {
  printf 'FAIL: %s\n' "$1" >&2
  exit 1
}

kmake() {
  make -C "$tree" O="$work/build" ARCH=x86 -s -j"$(nproc)" "$@"
}

build() {
  local config=$work/build/.config dropped
  kmake defconfig kvm_guest.config
  cat -- "$here/guest.config" >>"$config"
  kmake olddefconfig
  dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$config" || true)
  [[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
  kmake bzImage modules_prepare
  # The fixture needs only symbols of vmlinux. This saves "make modules".
  cp -- "$work/build/vmlinux.symvers" "$work/build/Module.symvers"
  rm -rf -- "$work/fixture"
  mkdir -p "$work/fixture"
  cp -- "$here"/{fixture.c,Kbuild} "$work/fixture/"
  kmake M="$work/fixture" modules
}

# add PROGRAM [PLACE]: a program of the host with its libraries
add() {
  local lib from
  from=$(PATH=$PATH:/usr/sbin:/sbin command -v "$1") || die "there is no $1"
  rm -f "$stage${2:-/bin/$1}"
  install -D "$from" "$stage${2:-/bin/$1}"
  { ldd "$from" || true; } | grep -o '/[^ ]*' | while read -r lib; do
    install -D "$lib" "$stage$lib"
  done
}

pack() {
  local name rule
  stage=$work/stage
  rm -rf -- "$stage"
  mkdir -p "$stage"/{bin,dev,etc,proc,run,sys,tmp}
  for name in $(busybox --list); do
    ln -s busybox "$stage/bin/$name"
  done
  install "$(command -v busybox)" "$stage/bin/busybox"
  for name in lsblk udevadm unshare libinput; do add "$name"; done
  mkdir -p "$stage/lib/systemd" "$stage/usr/share"
  cp -r /usr/share/libinput "$stage/usr/share/"
  # udevadm is udevd when it is called by this name.
  ln -s /bin/udevadm "$stage/lib/systemd/systemd-udevd"
  for name in /usr/lib/udev/{ata_id,scsi_id} /usr/libexec/libinput/libinput-list-devices; do
    add "$name" "$name"
  done
  for rule in 50-udev-default 60-block 60-input-id 60-persistent-storage; do
    install -D -m 644 "/usr/lib/udev/rules.d/$rule.rules" \
      "$stage/usr/lib/udev/rules.d/$rule.rules"
  done
  printf '%s\n' 'root:x:0:0::/tmp:/bin/sh' 'nobody:x:65534:65534::/tmp:/bin/sh' \
    'desktop:x:1000:1000::/tmp:/bin/sh' >"$stage/etc/passwd"
  # The other groups are those that the rules name.
  printf '%s\n' root:x:0: nogroup:x:65534: desktop:x:1000: input:x:995:desktop \
    tty:x:5: dialout:x:20: kmem:x:15: video:x:44: audio:x:29: lp:x:7: disk:x:6: \
    cdrom:x:24: tape:x:26: render:x:993: kvm:x:994: sgx:x:992: >"$stage/etc/group"
  install "$here/init" "$stage/init"
  install -m 644 "$work/fixture/fixture.ko" "$stage/fixture.ko"
  (cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
  local disk
  : >"$work/serial.raw"
  for disk in nvme scsi ata usb; do truncate -s 64M "$work/$disk.img"; done
  timeout --kill-after=10 "${TIMEOUT:-300}" qemu-system-x86_64 \
    -accel "${ACCEL:-kvm}" -cpu max -smp 2 -m 2G \
    -display none -monitor none -no-reboot -serial "file:$work/serial.raw" \
    -smbios type=2,manufacturer=RG-VENDOR,product=RG-BOARD,asset=RG-BOARD-ASSET \
    -drive "file=$work/nvme.img,format=raw,if=none,id=nvme" \
    -device nvme-subsys,id=subsys,nqn=rg-nvme-0058 \
    -device nvme,id=ctrl,serial=RGNVME0058,subsys=subsys \
    -device nvme-ns,drive=nvme,bus=ctrl \
    -drive "file=$work/scsi.img,format=raw,if=none,id=scsi" \
    -device virtio-scsi-pci,id=hba \
    -device scsi-hd,drive=scsi,bus=hba.0,serial=RGSCSI0058,wwn=0x5000c50000000058 \
    -drive "file=$work/ata.img,format=raw,if=none,id=ata" \
    -device ahci,id=ahci -device ide-hd,drive=ata,bus=ahci.0,serial=RGATA0058 \
    -drive "file=$work/usb.img,format=raw,if=none,id=usb" \
    -device qemu-xhci -device usb-storage,drive=usb,serial=RGUSB0058 \
    -device usb-kbd,serial=RGKBD0058 -device usb-mouse,serial=RGMOUSE0058 \
    -kernel "$work/build/arch/x86/boot/bzImage" -initrd "$work/initramfs.gz" \
    -append "console=ttyS0 panic=1 oops=panic loglevel=5"
}

build
pack
status=0
boot || status=$?
tr -d '\r' <"$work/serial.raw" >"$log"
sed -n '/^=== the guest/,$p' "$log"
if grep -qE "$fault" "$log"; then
  grep -nE -m 1 -A 60 "$fault" "$log"
  die "the kernel reported a fault, see $log"
fi
grep -qx 'hwid-boundary test: 0 checks failed' "$log" ||
  die "the guest did not pass (QEMU exit status $status), see $log"
