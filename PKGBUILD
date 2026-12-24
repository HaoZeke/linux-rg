# Maintainer: Jan Alexander Steffens (heftig) <heftig@archlinux.org>

pkgbase=linux-rg
pkgver=7.3.11.arch1
pkgrel=1
pkgdesc='Linux kernel for linux-rg machine profiles'
url='https://github.com/archlinux/linux'
arch=(
  x86_64
)
license=(GPL-2.0-only)
makedepends=(
  bc
  binutils
  cpio
  gettext
  glibc
  libelf
  libgcc
  openssl
  pahole
  perl
  python
  rust
  rust-bindgen
  rust-src
  tar
  xxhash
  xz
  zlib
  zstd

)
options=(
  !debug
  !strip
)
_srcname=linux-${pkgver%.*}
_srctag=v${pkgver%.*}-${pkgver##*.}
# The patches of this tree, in the order they are applied.
_patches=(
  0001-bore-cachy.patch
  0003-bbr3-zen.patch
  0005-v4l2loopback-pf.patch
  0006-ddcci-driver.patch
  0007-block-cachy.patch
  0008-adios-cachy.patch
  0009-asa-sched-router.patch
  0013-sched-migration-cost.patch
  0016-cpuidle-teo-default.patch
  0018-cachy-mm-ratios.patch
  0035-tcp-bbrrg.patch
)

# What is downloaded. The rest comes from this checkout, where git has the
# checksum of every file.
source=(
  https://cdn.kernel.org/pub/linux/kernel/v${pkgver%%.*}.x/${_srcname}.tar.{xz,sign}
  $url/releases/download/$_srctag/linux-$_srctag.patch.zst{,.sig}
)
validpgpkeys=(
  ABAF11C65A2970B130ABE3C479BE3E4300411886  # Linus Torvalds
  647F28654894E3BD457199BE38DBBDC86092693E  # Greg Kroah-Hartman
  83BC8889351B5DEBBB68416EB8AC08600F108CDF  # Jan Alexander Steffens (heftig)
)
sha256sums=('8113b22d40f3b971283e134e5c666b3ad7f3874d9c1e9bbc0356ca3ff6cfc65e'
            'SKIP'
            '14785d889ab2fca72ad3ecb28ea4b6ffb8bce42f9b7bc58a4d6b27c245c98887'
            'SKIP')
b2sums=('6fa6e6d31484c33c51e5c3f3952231c9255efacf1e7bbc13dce380eb58f149b1be93a106b5aef7a98c1e7c9393f0b70631028a0118cf4c57d9636d0f22d26e7a'
        'SKIP'
        '35da2aadc36735e5895efeaecd5c34ae43c22e27a102613217f4ca323c0c00f2d5eb8b45ea27456596a43bfa9ef6611eefb4c54c8c5eb5004b81d6359df517ee'
        'SKIP')

# https://www.kernel.org/pub/linux/kernel/v7.x/sha256sums.asc

export KBUILD_BUILD_HOST=archlinux
export KBUILD_BUILD_USER=$pkgbase
export KBUILD_BUILD_TIMESTAMP="$(date -Ru${SOURCE_DATE_EPOCH:+d @$SOURCE_DATE_EPOCH})"

# LINUX_RG_PROFILE names the overlay. Without it, this machine's own
# overlay when there is one, else the one that fits any machine.
_linux_rg_profile() {
  local name=${LINUX_RG_PROFILE:-$(uname -n)}
  [[ -n ${LINUX_RG_PROFILE:-} || -f $startdir/$name.config ]] || name=generic
  if [[ ! -f $startdir/$name.config ]]; then
    echo "there is no $name.config for this profile" >&2
    return 1
  fi
  echo "$name"
}

_linux_rg_apply_path_remap() {
  local map_path
  local map_paths=(
    "$PWD"
    "$srcdir"
    "$startdir"
  )
  for map_path in "${map_paths[@]}"; do
    [[ -n $map_path ]] || continue
    export KCPPFLAGS="${KCPPFLAGS:+$KCPPFLAGS }-fmacro-prefix-map=$map_path=."
    export KCFLAGS="${KCFLAGS:+$KCFLAGS }-fdebug-prefix-map=$map_path=. -ffile-prefix-map=$map_path=. -fmacro-prefix-map=$map_path=."
    export KRUSTFLAGS="${KRUSTFLAGS:+$KRUSTFLAGS }--remap-path-prefix=$map_path=."
  done
}

prepare() {
  cd $_srcname

  echo "Setting version..."
  echo "-$pkgrel" > localversion.10-pkgrel
  echo "${pkgbase#linux}" > localversion.20-pkgname
  local profile
  profile=$(_linux_rg_profile) || exit 1
  echo "Using linux-rg profile: $profile"

  # -F0 rejects context that does not match. Stop at the first failure
  # so a later patch cannot land on a half-applied tree.
  local src arch_patch
  arch_patch="linux-${_srctag}.patch"
  echo "Applying patch $arch_patch..."
  if ! patch -Np1 -F0 --batch --forward < "../$arch_patch"; then
    printf 'failed to apply %s\n' "$arch_patch" >&2
    exit 1
  fi
  for src in "${_patches[@]}"; do
    echo "Applying patch $src..."
    if ! patch -Np1 -F0 --batch --forward < "$startdir/$src"; then
      printf 'failed to apply %s\n' "$src" >&2
      exit 1
    fi
  done

  echo "Setting config..."
  "$startdir/scripts/linux-rg-configure" "$PWD" "$profile"

  make -s kernelrelease > version
  echo "Prepared $pkgbase version $(<version)"
}

build() {
  cd $_srcname
  _linux_rg_apply_path_remap
  make all
  make -C tools/bpf/bpftool vmlinux.h feature-clang-bpf-co-re=1
  gcc $CPPFLAGS $CFLAGS $LDFLAGS -pthread \
    -o "$srcdir/linux-rg-frame" "$startdir/bench/linux-rg-frame.c"
}

_package() {
  pkgdesc="The $pkgdesc kernel and modules"
  depends=(
    coreutils
    initramfs
    kmod
    linux-firmware
  )
  optdepends=(
    "$pkgbase-headers: headers and scripts for building modules"
    'ddcutil: userspace DDC/CI monitor controls'
    'dkms: build external modules for linux-rg'
    'python: linux-rg-bench'
    'scx-scheds: to use sched-ext schedulers'
    'scx-tools: ASA router expert scheduler switching with scx_loader'
    'sof-firmware: sound on laptops whose audio DSP runs SOF'
    'v4l2loopback-utils: utilities to control v4l2loopback devices'
    'wireless-regdb: to set the correct wireless channels of your country'
  )
  provides=(
    DDCCI-MODULE
    KSMBD-MODULE
    NTSYNC-MODULE
    V4L2LOOPBACK-MODULE
    VIRTUALBOX-GUEST-MODULES
    WIREGUARD-MODULE
  )
  replaces=(
    virtualbox-guest-modules-arch
    wireguard-arch
  )
  backup=(
    etc/dkms/ddcci.conf
    etc/dkms/v4l2loopback.conf
  )

  cd $_srcname
  local modulesdir="$pkgdir/usr/lib/modules/$(<version)"

  echo "Installing boot image..."
  # systemd expects to find the kernel here to allow hibernation
  # https://github.com/systemd/systemd/commit/edda44605f06a41fb86b7ab8128dcf99161d2344
  install -Dm644 "$(make -s image_name)" "$modulesdir/vmlinuz"

  # Used by mkinitcpio to name the kernel
  install -Dm644 "$startdir/rgx1gen11.config" "$pkgdir/usr/share/linux-rg/profiles/rgx1gen11.config"
  install -Dm644 "$startdir/rgam5terra.config" "$pkgdir/usr/share/linux-rg/profiles/rgam5terra.config"
  install -Dm644 "$startdir/rgSURFLat.config" "$pkgdir/usr/share/linux-rg/profiles/rgSURFLat.config"
  install -Dm644 "$startdir/rglat5340.config" "$pkgdir/usr/share/linux-rg/profiles/rglat5340.config"
  install -Dm644 "$startdir/os_linux_rg.png" "$pkgdir/usr/share/linux-rg/refind/os_linux_rg.png"
  echo "$pkgbase" | install -Dm644 /dev/stdin "$modulesdir/pkgbase"

  echo "Installing modules..."
  ZSTD_CLEVEL=19 make INSTALL_MOD_PATH="$pkgdir/usr" INSTALL_MOD_STRIP=1 \
    DEPMOD=/usr/bin/true modules_install  # Pacman hooks regenerate module indices.

  install -Dm755 "$startdir/asa-router" "$pkgdir/usr/bin/asa-router"
  install -Dm644 "$startdir/asa-router.service" \
    "$pkgdir/usr/lib/systemd/system/asa-router.service"
  install -Dm644 "$startdir/80-linux-rg.preset" \
    "$pkgdir/usr/lib/systemd/system-preset/80-linux-rg.preset"
  install -Dm644 "$startdir/50-linux-rg-grokos.conf" \
    "$pkgdir/usr/lib/sysctl.d/50-linux-rg-grokos.conf"
  local linux_rg_net_profile=${LINUX_RG_PROFILE:-rgx1gen11}
  case "$linux_rg_net_profile" in
    rglat5340|rgSURFLat|rgam5terra)
      install -Dm644 "$startdir/51-linux-rg-net-${linux_rg_net_profile}.conf" \
        "$pkgdir/usr/lib/sysctl.d/51-linux-rg-net-${linux_rg_net_profile}.conf"
      ;;
  esac
  install -Dm644 "$startdir/51-linux-rg-net-rglat5340.conf" \
    "$pkgdir/usr/share/linux-rg/net/51-linux-rg-net-rglat5340.conf"
  install -Dm644 "$startdir/51-linux-rg-net-rgSURFLat.conf" \
    "$pkgdir/usr/share/linux-rg/net/51-linux-rg-net-rgSURFLat.conf"
  install -Dm644 "$startdir/51-linux-rg-net-rgam5terra.conf" \
    "$pkgdir/usr/share/linux-rg/net/51-linux-rg-net-rgam5terra.conf"
  install -Dm644 "$startdir/80-linux-rg-grokos-sessiond.conf" \
    "$pkgdir/usr/lib/systemd/user/grokos-sessiond.service.d/linux-rg.conf"
  install -Dm755 "$startdir/scripts/linux-rg-grokos-sessiond-check" \
    "$pkgdir/usr/bin/linux-rg-grokos-sessiond-check"
  install -Dm755 "$startdir/scripts/linux-rg-grokos-seat-check" \
    "$pkgdir/usr/bin/linux-rg-grokos-seat-check"
  install -Dm755 "$startdir/scripts/linux-rg-criu-check" \
    "$pkgdir/usr/bin/linux-rg-criu-check"
  install -Dm755 "$startdir/scripts/rgx1gen11-network-policy-check" \
    "$pkgdir/usr/bin/rgx1gen11-network-policy-check"
  install -Dm755 "$startdir/scripts/linux-rg-grokos-tune-check" \
    "$pkgdir/usr/bin/linux-rg-grokos-tune-check"
  install -Dm755 "$startdir/scripts/linux-rg-asa-router-check" \
    "$pkgdir/usr/bin/linux-rg-asa-router-check"
  install -Dm755 "$startdir/scripts/linux-rg-bench" "$pkgdir/usr/bin/linux-rg-bench"
  install -Dm755 "$srcdir/linux-rg-frame" "$pkgdir/usr/lib/linux-rg/linux-rg-frame"
  install -Dm755 "$startdir/rg-terra-power" "$pkgdir/usr/bin/rg-terra-power"
  # The check programs source this file from their own directory.
  install -Dm644 "$startdir/linux-rg-check-lib" "$pkgdir/usr/bin/linux-rg-check-lib"
  install -Dm755 "$startdir/rgam5terra-memory-check" "$pkgdir/usr/bin/rgam5terra-memory-check"
  install -Dm755 "$startdir/rgam5terra-nvme-check" "$pkgdir/usr/bin/rgam5terra-nvme-check"
  install -Dm755 "$startdir/rgam5terra-thermal-check" "$pkgdir/usr/bin/rgam5terra-thermal-check"
  install -Dm755 "$startdir/rgx1gen11-ax211-check" "$pkgdir/usr/bin/rgx1gen11-ax211-check"
  install -Dm755 "$startdir/rgx1gen11-memory-check" "$pkgdir/usr/bin/rgx1gen11-memory-check"
  install -Dm755 "$startdir/rgx1gen11-pstore-check" "$pkgdir/usr/bin/rgx1gen11-pstore-check"
  install -Dm755 "$startdir/rgx1gen11-idle-check" "$pkgdir/usr/bin/rgx1gen11-idle-check"
  install -Dm755 "$startdir/rgx1gen11-gpu-check" "$pkgdir/usr/bin/rgx1gen11-gpu-check"
  install -Dm755 "$startdir/rgx1gen11-sof-check" "$pkgdir/usr/bin/rgx1gen11-sof-check"
  install -Dm755 "$startdir/rgx1gen11-nvme-check" "$pkgdir/usr/bin/rgx1gen11-nvme-check"
  install -Dm755 "$startdir/rgx1gen11-hibernate-check" "$pkgdir/usr/bin/rgx1gen11-hibernate-check"
  install -Dm755 "$startdir/rgx1gen11-hibernate-image-size" "$pkgdir/usr/bin/rgx1gen11-hibernate-image-size"
  install -Dm644 "$startdir/rgx1gen11-hibernate-image-size.service" \
    "$pkgdir/usr/lib/systemd/system/rgx1gen11-hibernate-image-size.service"
  install -Dm755 "$startdir/rgx1gen11-s0ix-preflight" "$pkgdir/usr/bin/rgx1gen11-s0ix-preflight"
  install -Dm755 "$startdir/rgx1gen11-s0ix-tool-sync" "$pkgdir/usr/bin/rgx1gen11-s0ix-tool-sync"
  install -Dm755 "$startdir/rgx1gen11-boot-check" "$pkgdir/usr/bin/rgx1gen11-boot-check"
  install -Dm755 "$startdir/rgx1gen11-live-check" "$pkgdir/usr/bin/rgx1gen11-live-check"
  install -Dm644 "$startdir/rgx1gen11-iwlwifi.conf" "$pkgdir/usr/lib/modprobe.d/rgx1gen11-iwlwifi.conf"
  install -Dm644 "$startdir/rgx1gen11-btusb.conf" "$pkgdir/usr/lib/modprobe.d/rgx1gen11-btusb.conf"
  install -Dm644 "$startdir/rgSURFLat-iwlwifi.conf" "$pkgdir/usr/lib/modprobe.d/rgSURFLat-iwlwifi.conf"
  install -Dm644 "$startdir/rgSURFLat-btusb.conf" "$pkgdir/usr/lib/modprobe.d/rgSURFLat-btusb.conf"
  install -Dm644 "$startdir/rglat5340-iwlwifi.conf" "$pkgdir/usr/lib/modprobe.d/rglat5340-iwlwifi.conf"
  install -Dm644 "$startdir/rglat5340-btusb.conf" "$pkgdir/usr/lib/modprobe.d/rglat5340-btusb.conf"
  # nouveau stays available on the Intel profiles. The blacklist is the
  # rgam5terra NVIDIA install.
  if [[ $linux_rg_net_profile == rgam5terra ]]; then
    install -Dm644 "$startdir/rgam5terra-nvidia.conf" \
      "$pkgdir/usr/lib/modprobe.d/rgam5terra-nvidia.conf"
  fi
  # dkms reads /etc/dkms/MODULE.conf after the module's own dkms.conf. These
  # files leave out the drivers that this kernel builds in its own tree.
  local driver
  for driver in DDCCI:ddcci V4L2_LOOPBACK:v4l2loopback; do
    if grep -qE "^CONFIG_${driver%%:*}=[ym]$" .config; then
      install -Dm644 "$startdir/linux-rg-dkms-skip.conf" \
        "$pkgdir/etc/dkms/${driver#*:}.conf"
    fi
  done

  # remove build link
  rm "$modulesdir"/build
}

_package-headers() {
  pkgdesc="Headers and scripts for building modules for the $pkgdesc kernel"
  depends=(
    binutils
    glibc
    libelf
    libgcc
    openssl
    pahole
    xxhash
    zlib
    zstd
  )
  provides=(LINUX-HEADERS)

  cd $_srcname
  _linux_rg_apply_path_remap
  local builddir="$pkgdir/usr/lib/modules/$(<version)/build"

  local karch
  case $CARCH in
    x86_64) karch=x86 ;;
    *) echo "Unknown CARCH $CARCH"; exit 1 ;;
  esac

  echo "Installing build files..."
  # Module.symvers is the build's modversion table. CONFIG_MODVERSIONS=y
  # stores a real CRC there. Rewriting a CRC as 0x00000000 makes a module
  # built against this tree record that zero, and the kernel then refuses
  # the load ("disagrees about version of symbol").
  install -Dt "$builddir" -m644 .config Makefile Module.symvers System.map \
    localversion.* version vmlinux tools/bpf/bpftool/vmlinux.h
  install -Dt "$builddir/kernel" -m644 kernel/Makefile
  install -Dt "$builddir/arch/$karch" -m644 arch/$karch/Makefile
  cp -t "$builddir" -a --no-preserve=ownership scripts
  ln -srt "$builddir" "$builddir/scripts/gdb/vmlinux-gdb.py"

  if [[ $(scripts/config -s CONFIG_HAVE_STACK_VALIDATION) = y ]]; then
    install -Dt "$builddir/tools/objtool" tools/objtool/objtool
  fi

  if [[ $(scripts/config -s CONFIG_DEBUG_INFO_BTF_MODULES) = y ]]; then
    install -Dt "$builddir/tools/bpf/resolve_btfids" tools/bpf/resolve_btfids/resolve_btfids
  fi

  echo "Installing headers..."
  cp -t "$builddir" -a --no-preserve=ownership include
  cp -t "$builddir/arch/$karch" -a --no-preserve=ownership arch/$karch/include
  install -Dt "$builddir/arch/$karch/kernel" -m644 arch/$karch/kernel/asm-offsets.s

  install -Dt "$builddir/drivers/md" -m644 drivers/md/*.h
  install -Dt "$builddir/net/mac80211" -m644 net/mac80211/*.h

  # https://bugs.archlinux.org/task/13146
  install -Dt "$builddir/drivers/media/i2c" -m644 drivers/media/i2c/msp3400-driver.h

  # https://bugs.archlinux.org/task/20402
  install -Dt "$builddir/drivers/media/usb/dvb-usb" -m644 drivers/media/usb/dvb-usb/*.h
  install -Dt "$builddir/drivers/media/dvb-frontends" -m644 drivers/media/dvb-frontends/*.h
  install -Dt "$builddir/drivers/media/tuners" -m644 drivers/media/tuners/*.h

  # https://bugs.archlinux.org/task/71392
  install -Dt "$builddir/drivers/iio/common/hid-sensors" -m644 drivers/iio/common/hid-sensors/*.h

  echo "Installing KConfig files..."
  find . -name 'Kconfig*' -exec install -Dm644 {} "$builddir/{}" \;

  echo "Installing Rust files..."
  if [[ $(scripts/config -s CONFIG_RUST) = y ]]; then
    install -Dt "$builddir/rust" -m644 rust/*.rmeta
    install -Dt "$builddir/rust" rust/*.so
  fi

  echo "Installing unstripped VDSO..."
  make INSTALL_MOD_PATH="$pkgdir/usr" vdso_install \
    link=  # Suppress build-id symlinks

  echo "Removing unneeded architectures..."
  local arch
  for arch in "$builddir"/arch/*/; do
    [[ $arch = */$karch/ ]] && continue
    echo "Removing $(basename "$arch")"
    rm -r "$arch"
  done

  echo "Removing documentation..."
  rm -r "$builddir/Documentation"

  echo "Removing broken symlinks..."
  find -L "$builddir" -type l -printf 'Removing %P\n' -delete

  echo "Removing loose objects..."
  find "$builddir" -type f -name '*.o' -printf 'Removing %P\n' -delete

  echo "Stripping build tools..."
  local file
  while read -rd '' file; do
    case "$(file -Sib "$file")" in
      application/x-sharedlib\;*)      # Libraries (.so)
        strip -v $STRIP_SHARED "$file" ;;
      application/x-archive\;*)        # Libraries (.a)
        strip -v $STRIP_STATIC "$file" ;;
      application/x-executable\;*)     # Binaries
        strip -v $STRIP_BINARIES "$file" ;;
      application/x-pie-executable\;*) # Relocatable binaries
        strip -v $STRIP_SHARED "$file" ;;
    esac
  done < <(find "$builddir" -type f -perm -u+x ! -name vmlinux -print0)

  echo "Stripping vmlinux..."
  strip -v $STRIP_STATIC "$builddir/vmlinux"

  echo "Adding symlink..."
  mkdir -p "$pkgdir/usr/src"
  ln -sr "$builddir" "$pkgdir/usr/src/$pkgbase"
}

_package-docs() {
  pkgdesc="Documentation for the $pkgdesc kernel"

  cd $_srcname
  local builddir="$pkgdir/usr/lib/modules/$(<version)/build"

  echo "Installing documentation..."
  local src dst
  while read -rd '' src; do
    dst="${src#Documentation/}"
    dst="$builddir/Documentation/${dst#output/}"
    install -Dm644 "$src" "$dst"
  done < <(find Documentation -name '.*' -prune -o ! -type d -print0)

  echo "Adding symlink..."
  mkdir -p "$pkgdir/usr/share/doc"
  ln -sr "$builddir/Documentation" "$pkgdir/usr/share/doc/$pkgbase"
}

pkgname=(
  "$pkgbase"
  "$pkgbase-headers"
)
for _p in "${pkgname[@]}"; do
  eval "package_$_p() {
    $(declare -f "_package${_p#$pkgbase}")
    _package${_p#$pkgbase}
  }"
done

# vim:set ts=8 sts=2 sw=2 et:
