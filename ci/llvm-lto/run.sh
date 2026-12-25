#!/usr/bin/env bash
# Build a small linux-rg kernel with LINUX_RG_LLVM=1 and LINUX_RG_LTO=thin
# set, then boot it under KVM. The tree's own configure script decides
# whether those variables change the toolchain. A tree that does not read
# them builds with GCC and CONFIG_LTO_NONE.
#
#   ci/llvm-lto/run.sh --expect gcc|clang TREE WORKDIR [SRCDEST]
#
# --expect gcc requires CONFIG_LTO_NONE=y, CONFIG_CC_IS_GCC=y, and a gcc
# identity in /proc/version. --expect clang requires CONFIG_LTO_CLANG_THIN=y,
# CONFIG_CC_IS_CLANG=y, and a clang identity in /proc/version. The guest
# has to print linux-rg-llvm-boot-ok. There is no emulator fallback.
set -euo pipefail

usage='usage: ci/llvm-lto/run.sh --expect gcc|clang TREE WORKDIR [SRCDEST]'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)

die() {
  printf 'FAIL: %s\n' "$1" >&2
  exit 1
}

[[ ${1:-} == --expect ]] || die "$usage"
expect=${2:-}
[[ $expect == gcc || $expect == clang ]] || die "$usage"
repo=$(cd -- "${3:?$usage}" && pwd)
mkdir -p -- "${4:?$usage}"
work=$(cd -- "$4" && pwd)
srcdest=${5:-${SRCDEST:-$work/srcdest}}

export LINUX_RG_LLVM=1
export LINUX_RG_LTO=thin
unset LINUX_RG_AUTOFDO_PROFILE || true

if [[ ! -c /dev/kvm || ! -r /dev/kvm || ! -w /dev/kvm ]]; then
  die "/dev/kvm is not readable and writable"
fi

eval "$({
  # shellcheck disable=SC1090,SC1091
  source "$repo/PKGBUILD"
  # shellcheck disable=SC2154
  printf 'pkgver=%q\n' "$pkgver"
  # shellcheck disable=SC2154
  printf 'pkgrel=%q\n' "$pkgrel"
  printf '_patches=('
  # shellcheck disable=SC2154
  printf '%q ' "${_patches[@]}"
  printf ')\n'
})"

kver=${pkgver%.arch*}
mkdir -p "$srcdest"
tarball=$srcdest/linux-${kver}.tar.xz
sum=$(sed -n 's/^\tsha256sums = //p' "$repo/.SRCINFO" | head -n 1)
[[ -n $sum && $sum != SKIP ]] || die ".SRCINFO has no tarball checksum"
if [[ ! -s $tarball ]]; then
  curl -fsSL --retry 3 -o "$tarball.part" \
    "https://cdn.kernel.org/pub/linux/kernel/v${kver%%.*}.x/linux-${kver}.tar.xz"
  mv "$tarball.part" "$tarball"
fi
echo "$sum  $tarball" | sha256sum -c --quiet - || die "$tarball checksum failed"

rm -rf "$work/src"
mkdir -p "$work/src"
tar -xf "$tarball" -C "$work/src"
src=$work/src/linux-${kver}
[[ -d $src ]] || die "no source tree at $src"

for patch in "${_patches[@]}"; do
  echo "Applying patch $patch..."
  if ! patch -Np1 -F0 --batch --forward -d "$src" <"$repo/$patch"; then
    die "failed to apply $patch"
  fi
done
printf '%s\n' "-${pkgrel}" >"$src/localversion.10-pkgrel"
printf '%s\n' '-rg' >"$src/localversion.20-pkgname"

tool=()
frag=$work/fragment
: >"$frag"
set +e
"$repo/scripts/linux-rg-configure" --make-args >"$work/make-args" 2>"$work/make-args.err"
rc=$?
set -e
if [[ $rc -eq 0 ]]; then
  while IFS= read -r arg; do
    [[ -n $arg ]] && tool+=("$arg")
  done <"$work/make-args"
  "$repo/scripts/linux-rg-configure" --config-fragment >"$frag"
elif [[ $rc -eq 2 ]]; then
  echo "this tree does not read LINUX_RG_LLVM or LINUX_RG_LTO"
else
  cat "$work/make-args.err" >&2
  die "linux-rg-configure --make-args failed (rc=$rc)"
fi
printf 'make-args:'; printf ' %q' "${tool[@]+"${tool[@]}"}"; printf '\n'

obj=$work/build
kmake() {
  make -C "$src" O="$obj" ARCH=x86 -j"$(nproc)" "${tool[@]+"${tool[@]}"}" "$@"
}
kmake defconfig kvm_guest.config
cat -- "$here/guest.config" "$frag" >>"$obj/.config"
kmake olddefconfig
dropped=$(grep -h '^CONFIG_' "$here/guest.config" "$frag" | grep -vxFf "$obj/.config" || true)
[[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"

has() { grep -qxF -- "$1" "$obj/.config"; }
passed_llvm=0
if [[ ${#tool[@]} -gt 0 ]] && printf '%s\n' "${tool[@]}" | grep -qx 'LLVM=1'; then
  passed_llvm=1
fi
if [[ $expect == clang ]]; then
  [[ $passed_llvm == 1 ]] || die "Clang build was not passed LLVM=1"
  has 'CONFIG_LTO_CLANG_THIN=y' || die "config missed CONFIG_LTO_CLANG_THIN=y"
  has 'CONFIG_CC_IS_CLANG=y' || die "config missed CONFIG_CC_IS_CLANG=y"
  if has 'CONFIG_LTO_NONE=y'; then
    die "config still has CONFIG_LTO_NONE=y"
  fi
else
  [[ $passed_llvm == 0 ]] || die "GCC build was passed LLVM=1"
  has 'CONFIG_LTO_NONE=y' || die "config missed CONFIG_LTO_NONE=y"
  has 'CONFIG_CC_IS_GCC=y' || die "config missed CONFIG_CC_IS_GCC=y"
  if has 'CONFIG_LTO_CLANG_THIN=y'; then
    die "config has CONFIG_LTO_CLANG_THIN=y"
  fi
fi
grep -E '^(CONFIG_LTO_|# CONFIG_LTO_|CONFIG_CC_IS_|CONFIG_AUTOFDO_)' "$obj/.config" \
  | tee "$work/built.config"

echo "Building bzImage ($(nproc) jobs)..."
kmake bzImage

stage=$work/stage
rm -rf "$stage"
mkdir -p "$stage/bin" "$stage/proc" "$stage/sys"
install "$(command -v busybox)" "$stage/bin/busybox"
cat >"$stage/init" <<'EOF'
#!/bin/busybox sh
/bin/busybox mount -t proc proc /proc
/bin/busybox mount -t sysfs sysfs /sys
# Boot messages share this UART. Quiet the console and let the bytes
# already queued drain, so /proc/version stays one line.
/bin/busybox echo 0 >/proc/sys/kernel/printk
/bin/busybox sleep 1
/bin/busybox echo '--- /proc/version ---'
/bin/busybox cat /proc/version
/bin/busybox echo '--- config ---'
/bin/busybox zcat /proc/config.gz | /bin/busybox grep -E '^(# )?CONFIG_(LTO_|CC_IS_|AUTOFDO_)'
/bin/busybox echo linux-rg-llvm-boot-ok
/bin/busybox sleep 1
/bin/busybox reboot -f
EOF
chmod 755 "$stage/init"
(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip) >"$work/initramfs.gz"

raw=$work/serial.raw
log=$work/serial.log
: >"$raw"
set +e
timeout --kill-after=20 180 qemu-system-x86_64 \
  -accel kvm -cpu host -smp 2 -m 2048 \
  -display none -monitor none -no-reboot \
  -serial "file:${raw}" \
  -kernel "$obj/arch/x86/boot/bzImage" \
  -initrd "$work/initramfs.gz" \
  -append "console=ttyS0,115200 earlyprintk=serial panic=1 quiet"
qrc=$?
set -e
tr -d '\r' <"$raw" >"$log"
echo "qemu exit ${qrc}"
if ! grep -qx 'linux-rg-llvm-boot-ok' "$log"; then
  tail -n 60 "$log" >&2 || true
  die "the guest did not finish (qemu ${qrc})"
fi
version=$(awk '
  $0 == "--- /proc/version ---" { grab = 1; next }
  grab && /^Linux version / { print; exit }
' "$log" || true)
[[ -n $version ]] || die "the guest did not print /proc/version"
case $version in
  *'#'*) ;;
  *) die "version line was cut: $version" ;;
esac
printf '%s\n' "$version"
if [[ $expect == clang ]]; then
  [[ $version == *clang* ]] || die "compiler identity is not clang: $version"
  if [[ $version == *gcc* ]]; then
    die "clang build still names gcc: $version"
  fi
  grep -qx 'CONFIG_LTO_CLANG_THIN=y' "$log" || die "guest missed CONFIG_LTO_CLANG_THIN=y"
  grep -qx 'CONFIG_CC_IS_CLANG=y' "$log" || die "guest missed CONFIG_CC_IS_CLANG=y"
  if grep -qx 'CONFIG_LTO_NONE=y' "$log"; then
    die "guest still has CONFIG_LTO_NONE=y"
  fi
else
  [[ $version == *gcc* ]] || die "compiler identity is not gcc: $version"
  if [[ $version == *clang* ]]; then
    die "gcc build names clang: $version"
  fi
  grep -qx 'CONFIG_LTO_NONE=y' "$log" || die "guest missed CONFIG_LTO_NONE=y"
  grep -qx 'CONFIG_CC_IS_GCC=y' "$log" || die "guest missed CONFIG_CC_IS_GCC=y"
  if grep -qx 'CONFIG_LTO_CLANG_THIN=y' "$log"; then
    die "guest has CONFIG_LTO_CLANG_THIN=y"
  fi
fi
echo "ok: ${expect} guest"
