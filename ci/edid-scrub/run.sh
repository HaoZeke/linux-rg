#!/usr/bin/env bash
# Read the EDID of a made-up monitor in a guest, as a user without privilege and
# as root.
#
#   run.sh build TREE OUT rust|stub
#   run.sh guest OUT LOG scrub|raw
#   run.sh package TREE LOG
#
# TREE is a source tree, for example the one that scripts/linux-rg-ci-replay
# leaves. The kernel is defconfig, kvm_guest.config and guest.config, with
# CONFIG_RUST=y for rust and without it for stub, which is the kernel of
# LINUX_RG_LLVM=1. OUT holds that build. guest says what a user without privilege
# has to read: scrub for a rust kernel, raw for a stub kernel or for one without
# patch 0071. package configures TREE itself as the package does and builds the
# objects of the patch there; no other build can use TREE after that.
#
# CONFIG_RUST needs rustc, its source and bindgen, at least of the versions in
# scripts/min-tool-version.sh of the kernel. MAKE_ARGS adds arguments to make,
# for example LLVM=1. ACCEL=tcg runs the guest without KVM. busybox and
# edid-decode are those of the host.
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd -- "$here/../.." && pwd)
# The same faults as in scripts/linux-rg-boot-test.
fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|Call Trace:'
read -ra make_args <<<"ARCH=x86 -j$(nproc) ${MAKE_ARGS:-}"

die() {
  printf 'FAIL: %s\n' "$1" >&2
  exit 1
}

# warning_free LOG OBJECT...: LOG has the compilation of each and no warning
warning_free() {
  local log=$1 object
  shift
  for object in "$@"; do
    grep -qE "(CC|RUSTC) .*$object" "$log" || die "$object was not compiled"
  done
  ! grep -iE 'warning|error' "$log" || die "the compiler complains, see $log"
}

build() {
  local tree out kind=$3 dropped objects=(drivers/gpu/drm/drm_{edid,sysfs}.o)
  tree=$(cd -- "$1" && pwd)
  mkdir -p "$2"
  out=$(cd -- "$2" && pwd)
  kmake() { make -C "$tree" O="$out" "${make_args[@]}" "$@"; }
  kmake -s defconfig kvm_guest.config
  {
    cat "$here/guest.config"
    if [[ $kind == rust ]]; then
      echo CONFIG_RUST=y
    else
      echo '# CONFIG_RUST is not set'
    fi
  } >"$out/guest.config"
  cat "$out/guest.config" >>"$out/.config"
  kmake -s olddefconfig
  dropped=$(grep '^CONFIG_' "$out/guest.config" | grep -vxFf "$out/.config" || true)
  [[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
  kmake -s bzImage
  # A tree without the patch has nothing else to check.
  [[ -e $tree/drivers/gpu/drm/rg_edid_scrub.rs ]] || return 0
  if [[ $kind == rust ]]; then
    grep -qx CONFIG_DRM_RG_EDID_SCRUB=y "$out/.config" || die "the kernel has no scrubber"
    objects+=(drivers/gpu/drm/rg_edid_scrub.o)
  else
    ! grep -E '^CONFIG_(RUST|DRM_RG_EDID_SCRUB)=' "$out/.config" || die "stub has Rust"
  fi
  rm -f -- "${objects[@]/#/$out/}"
  kmake W=1 "${objects[@]}" 2>&1 | tee "$out/w1.log"
  warning_free "$out/w1.log" "${objects[@]}"
  if [[ $kind == stub ]]; then
    ! nm "$out/drivers/gpu/drm/drm_edid.o" | grep -E 'rg_edid|privacy_scrub' ||
      die "the stub left a symbol"
  else
    cannot_panic "$out/drivers/gpu/drm/rg_edid_scrub.o"
  fi
}

# The bytes come from outside. A panic would be a way to stop the machine.
cannot_panic() {
  echo "what ${1##*/} takes from the rest of the kernel:"
  nm -u "$1"
  ! nm -u "$1" | grep -E 'panic|bug|alloc|unwrap|slice.*fail' ||
    die "the scrubber can panic or allocate"
}

# add PROGRAM: a program of the host with its libraries
add() {
  local lib from
  from=$(PATH=$PATH:/usr/sbin:/sbin command -v "$1") || die "there is no $1"
  rm -f "$stage/bin/$1"
  install -D "$from" "$stage/bin/$1"
  { ldd "$from" || true; } | grep -o '/[^ ]*' | while read -r lib; do
    install -D "$lib" "$stage$lib"
  done
}

guest() {
  local out=$1 log=$2 expect=$3 name status=0
  mkdir -p "$(dirname -- "$log")"
  stage=$(mktemp -d)
  trap 'rm -rf -- "$stage"' EXIT
  # It becomes the root directory, which nobody has to be able to enter.
  chmod 755 "$stage"
  mkdir -p "$stage"/{bin,dev,etc,proc,sys,tmp,lib/firmware/edid}
  for name in $(busybox --list); do
    ln -s busybox "$stage/bin/$name"
  done
  install "$(command -v busybox)" "$stage/bin/busybox"
  for name in edid-decode od unshare; do add "$name"; done
  install "$here/init" "$stage/init"
  "$here/make-edid" "$stage/lib/firmware/edid/rg-test.bin"
  (cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$log.initramfs"
  : >"$log.raw"
  timeout --kill-after=10 "${TIMEOUT:-600}" qemu-system-x86_64 \
    -accel "${ACCEL:-kvm}" -cpu max -smp 2 -m 1G -display none -monitor none \
    -no-reboot -nic none -vga std -serial "file:$log.raw" \
    -kernel "$out/arch/x86/boot/bzImage" -initrd "$log.initramfs" \
    -append "console=ttyS0 panic=-1 oops=panic loglevel=5 drm.edid_firmware=edid/rg-test.bin drm.edid_privacy_scrub=1 rg.expect=$expect" ||
    status=$?
  rm -- "$log.initramfs"
  tr -d '\r' <"$log.raw" >"$log"
  rm -- "$log.raw"
  sed -n '/^=== the guest/,$p' "$log"
  if grep -qE "$fault" "$log"; then
    grep -nE -m 1 -A 60 "$fault" "$log" >&2
    die "the kernel reported a fault, see $log"
  fi
  grep -qx 'edid-scrub test: 0 checks failed' "$log" ||
    die "the guest did not pass (QEMU exit status $status), see $log"
}

package() {
  local tree log=$2 objects=(drivers/gpu/drm/{drm_edid,drm_sysfs,rg_edid_scrub}.o)
  tree=$(cd -- "$1" && pwd)
  LINUX_RG_LOCALMODCONFIG=0 "$repo/scripts/linux-rg-configure" "$tree" generic
  grep -x CONFIG_DRM_RG_EDID_SCRUB=y "$tree/.config" || die "the package has no scrubber"
  make -C "$tree" "${make_args[@]}" W=1 prepare >"$log.prepare" 2>&1 || {
    tail -n 40 "$log.prepare" >&2
    die "the kernel crate does not build"
  }
  rm -f -- "${objects[@]/#/$tree/}"
  make -C "$tree" "${make_args[@]}" W=1 "${objects[@]}" 2>&1 | tee "$log"
  warning_free "$log" "${objects[@]}"
  cannot_panic "$tree/drivers/gpu/drm/rg_edid_scrub.o"
}

case "${1:-} $# ${!#}" in
  "build 4 rust" | "build 4 stub") build "$2" "$3" "$4" ;;
  "guest 4 scrub" | "guest 4 raw") guest "$2" "$3" "$4" ;;
  "package 3 "*) package "$2" "$3" ;;
  *)
    sed -n 's/^#   run.sh/usage: run.sh/p' "$0" >&2
    exit 2
    ;;
esac
