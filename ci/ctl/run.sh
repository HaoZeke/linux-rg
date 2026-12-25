#!/usr/bin/env bash
# Build a KVM guest and run linux-rg-ctl in it.
#
#   ci/ctl/run.sh HEAD BASE WORKDIR SRCDEST
#
# HEAD is the checkout that contains this script. BASE is the v7.4-1 tree.
# When the patch series matches, one kernel is built from BASE: these
# programs do not change the kernel. The Before guest has no linux-rg-ctl.
# The After guest installs the programs built from HEAD.
set -euo pipefail
export LC_ALL=C

usage='usage: ci/ctl/run.sh HEAD BASE WORKDIR SRCDEST'
head=$(cd -- "${1:?$usage}" && pwd)
base=$(cd -- "${2:?$usage}" && pwd)
mkdir -p -- "${3:?$usage}"
work=$(cd -- "$3" && pwd)
mkdir -p -- "${4:?$usage}"
srcdest=$(cd -- "$4" && pwd)
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|Call Trace:'
stage=

die() {
  printf 'FAIL: %s\n' "$1" >&2
  exit 1
}

[[ -e /dev/kvm ]] || die "this run needs /dev/kvm"

list_patches() {
  (
    cd -- "$1"
    set +u
    # shellcheck disable=SC1091
    source ./PKGBUILD
    printf '%s\n' "${_patches[@]}"
  )
}

patches_match() {
  local pa pb p
  pa=$(list_patches "$1")
  pb=$(list_patches "$2")
  [[ $pa == "$pb" ]] || return 1
  while IFS= read -r p; do
    [[ -n $p ]] || continue
    cmp -s -- "$1/$p" "$2/$p" || return 1
  done <<<"$pa"
}

replay() {
  local repo=$1 dest=$2 tree
  rm -rf -- "$dest"
  # The replay script reports each check on stdout. This function's own
  # stdout is only the tree path, which the caller captures.
  bash "$repo/scripts/linux-rg-ci-replay" "$srcdest" "$dest" >&2
  tree=$(printf '%s\n' "$dest"/linux-* | head -n 1)
  [[ -d $tree ]] || die "no kernel tree in $dest"
  printf '%s\n' "$tree"
}

kmake() {
  local tree=$1 out=$2
  shift 2
  make -C "$tree" O="$out" ARCH=x86 -s -j"$(nproc)" "$@"
}

build_kernel() {
  local tree=$1 out=$2
  local config=$out/.config dropped
  mkdir -p -- "$out"
  kmake "$tree" "$out" defconfig kvm_guest.config
  cat -- "$here/guest.config" >>"$config"
  kmake "$tree" "$out" olddefconfig
  dropped=$(grep -h '^CONFIG_' "$here/guest.config" | grep -vxFf "$config" || true)
  [[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
  kmake "$tree" "$out" vmlinux bzImage
  [[ -f $out/vmlinux && -f $out/arch/x86/boot/bzImage ]] || die "the kernel did not build"
}

add_bin() {
  local from=$1 dest=$2 lib
  install -D -- "$from" "$dest"
  { ldd "$from" || true; } | grep -o '/[^ ]*' | while read -r lib; do
    install -D -- "$lib" "$stage$lib"
  done
}

pack() {
  local mode=$1 initrd=$2 applet bb
  stage=$work/stage-$mode
  rm -rf -- "$stage"
  mkdir -p -- "$stage"/{bin,dev,proc,sys,tmp,usr/bin}
  bb=$(command -v busybox)
  # --list names busybox itself. The real binary has to replace that link,
  # or every applet is a loop and the kernel cannot execute init.
  for applet in $($bb --list); do
    ln -sf busybox "$stage/bin/$applet"
  done
  install -- "$bb" "$stage/bin/busybox"
  ln -sfn /bin/env "$stage/usr/bin/env"
  if [[ $mode == after ]]; then
    add_bin "$(command -v bash)" "$stage/bin/bash"
    add_bin "$work/fence/linux-rg-fence" "$stage/usr/bin/linux-rg-fence"
    add_bin "$work/sandbox/linux-rg-sandbox" "$stage/usr/bin/linux-rg-sandbox"
    install -D -m755 -- "$head/scripts/linux-rg-ctl" "$stage/usr/bin/linux-rg-ctl"
  fi
  install -m755 -- "$here/guest-$mode" "$stage/init"
  (cd -- "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$initrd"
}

boot_guest() {
  local initrd=$1 raw=$2 bz=$3
  : >"$raw"
  timeout --kill-after=10 "${TIMEOUT:-180}" qemu-system-x86_64 \
    -accel kvm -cpu max -smp 2 -m "${MEMORY:-2G}" \
    -display none -monitor none -no-reboot -nic none \
    -serial "file:$raw" \
    -kernel "$bz" -initrd "$initrd" \
    -append "console=ttyS0 panic=1 oops=panic loglevel=5 dmi_profile=generic dmi_warp=0"
}

clean_log() {
  tr -d '\r' <"$1" >"$2"
}

base_tree=
head_tree=
if patches_match "$base" "$head"; then
  printf 'patches match %s; one kernel build\n' "$(git -C "$base" rev-parse --short HEAD)"
  base_tree=$(replay "$base" "$work/replay")
  build_kernel "$base_tree" "$work/build"
  before_bz=$work/build/arch/x86/boot/bzImage
  after_bz=$before_bz
  after_vmlinux=$work/build/vmlinux
  tool_tree=$base_tree
else
  printf 'patches differ; two kernel builds\n'
  base_tree=$(replay "$base" "$work/replay-base")
  head_tree=$(replay "$head" "$work/replay-head")
  build_kernel "$base_tree" "$work/build-base"
  build_kernel "$head_tree" "$work/build-head"
  before_bz=$work/build-base/arch/x86/boot/bzImage
  after_bz=$work/build-head/arch/x86/boot/bzImage
  after_vmlinux=$work/build-head/vmlinux
  tool_tree=$head_tree
fi

# The packaged programs are what PKGBUILD's build() produces.
"$head/net-fence/build" "$work/fence" "$tool_tree" "$after_vmlinux"
"$head/sandbox/build" "$work/sandbox" "$tool_tree" "$after_vmlinux"
[[ -x $work/fence/linux-rg-fence && -x $work/sandbox/linux-rg-sandbox ]] ||
  die "the loaders did not build"

pack before "$work/before.img"
pack after "$work/after.img"
status=0
boot_guest "$work/before.img" "$work/before.raw" "$before_bz" || status=$?
clean_log "$work/before.raw" "$work/before.log"
boot_guest "$work/after.img" "$work/after.raw" "$after_bz" || status=$?
clean_log "$work/after.raw" "$work/after.log"

printf '\n=== before serial ===\n'
sed -n '/^=== the guest/,$p' "$work/before.log"
printf '\n=== after serial ===\n'
sed -n '/^=== the guest/,$p' "$work/after.log"

if grep -qE "$fault" "$work/before.log" || grep -qE "$fault" "$work/after.log"; then
  die "the kernel reported a fault"
fi
grep -q 'linux-rg-ctl: not found' "$work/before.log" || die "the base guest has linux-rg-ctl"
grep -q 'linux-rg-fence: not found' "$work/before.log" || die "the base guest has linux-rg-fence"
grep -q 'linux-rg-sandbox: not found' "$work/before.log" || die "the base guest has linux-rg-sandbox"
grep -q 'ctl test: 0 checks failed' "$work/before.log" || die "the base guest failed (QEMU $status)"
grep -q 'ctl test: 0 checks failed' "$work/after.log" || die "the guest failed (QEMU $status)"

python3 - "$work/after.log" <<'PY'
import json, sys
text = open(sys.argv[1], encoding="utf-8", errors="replace").read()

def section(banner):
    part = text.split(banner, 1)[1]
    for line in part.splitlines():
        line = line.strip()
        if line.startswith("{") and line.endswith("}"):
            return json.loads(line)
    raise SystemExit("no JSON after " + banner)

hard = section("=== status after hardened ===")
minimal = section("=== status after minimal ===")
if not (hard["radio"]["active"] is True and hard["radio"]["mode"] == "enforce"):
    raise SystemExit("hardened radio is not active")
if not (hard["sensor"]["active"] is True and hard["sensor"]["mode"] == "enforce"):
    raise SystemExit("hardened sensor is not active")
if "bpf" not in hard["lsm"]:
    raise SystemExit("bpf is not an active LSM")
if hard["dmi_profile"] != "generic" or hard["dmi_warp"] != "0":
    raise SystemExit("boot flags were not reported")
if not (minimal["radio"]["active"] is False and minimal["sensor"]["active"] is False):
    raise SystemExit("minimal did not unload the fences")
warp = text.split("=== ts-warp ===", 1)[1].split("=== sandbox run ===", 1)[0]
if "net.ipv4.tcp_ts_warp_ppm=1000" not in warp or "net.ipv4.tcp_ts_warp_ppm=0" not in warp:
    raise SystemExit("ts-warp did not report both values")
run = text.split("=== sandbox run ===", 1)[1].split("=== guest done ===", 1)[0]
if "exit=0" not in run:
    raise SystemExit("sandbox run did not exit 0")
print("ctl kvm checks passed")
PY
