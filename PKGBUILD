# Maintainer: Rohit Goswami <rgoswami@ieee.org>
# Contributor: Jan Alexander Steffens (heftig) <heftig@archlinux.org>

pkgbase=linux-rg
# Without .archN: a kernel.org release that Arch has not tagged yet. pacman
# takes 7.4.arch1 as newer than 7.4.
pkgver=7.4
pkgrel=23
pkgdesc="Arch's kernel with BORE, BBRv3 and a sched_ext router"
url='https://github.com/HaoZeke/linux-rg'
arch=(
  x86_64
)
license=(GPL-2.0-only)
makedepends=(
  bc
  binutils
  clang
  cpio
  gettext
  glibc
  libelf
  libgcc
  lld
  llvm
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
_srcname=linux-${pkgver%.arch*}
# The patches of this tree, in the order they are applied.
_patches=(
  0000-arch-userns-clone.patch
  0001-bore-cachy.patch
  0002-bore-group-weight.patch
  0003-bbr3-zen.patch
  0004-bore-penalty-cap.patch
  0005-v4l2loopback-pf.patch
  0006-ddcci-driver.patch
  0009-asa-sched-router.patch
  0016-cpuidle-teo-default.patch
  0017-cpuidle-teo-keep-tick.patch
  0035-tcp-bbrrg.patch
  0036-fuse-passthrough-unpriv-ro.patch
  0038-ipv4-onlink-fallback.patch
  0039-ipv4-pktinfo-l3scope.patch
  0040-cfg80211-netns-regdom.patch
  0041-timens-realtime-tcp-ts-warp.patch
  0042-netns-request-key-bt-vhci.patch
  0043-warp-lsm-underlay-allowlist.patch
  0044-dmi-profile-overwrite.patch
  0045-timens-rtc-tai-sock-ts-shield.patch
  0046-rust-remap-proc-macro-paths.patch
  0047-mglru-skip-boosted-aging.patch
  0048-mglru-cap-ttl-priority.patch
  0049-drm-ras-fence-genetlink-to-init-net.patch
  0050-bore-user-worker-and-vcpu-awareness.patch
  0051-kvm-x86-hide-host-wallclock.patch
  0052-kvm-adaptive-halt-poll-battery.patch
  0053-privacy-dmi-and-wireless-read-boundary.patch
  0054-warp-reversible-session-plane.patch
  0055-hid-i2c-hid-elan-runtime-pm-s2idle.patch
  0056-privacy-location-surfaces.patch
  0057-net-l3scope-vrf-parity.patch
  0058-privacy-hwid-powercap-boundary.patch
  0059-privacy-timing-pmu-boundary.patch
  0060-mm-pagecache-sidechannel-restrict.patch
  0061-net-icmp-timestamp-and-netns-secret.patch
  0062-kvm-pv-stealtime-shield.patch
  0063-mm-process-madvise-same-uid.patch
  0064-sched-bore-cgroup-burst-scale.patch
  0065-security-warp-secret-taint.patch
  0066-rust-hid-report-guard.patch
  0067-rust-lsm-bindings-and-module.patch
  0068-kernel-keyed-siphash-futex-posix-timers.patch
  0069-mm-kfence-skip-no-merge-and-jitter.patch
  0070-fs-inotify-restrict-unreadable-child.patch
  0071-drm-rust-edid-privacy-scrubber.patch
  0072-misc-rust-rg-lease-broker.patch
  0073-fuse-userns-mounts-disabled-sysctl.patch
  0074-landlock-tsync-drop-exec-update-lock.patch
  0075-mm-memcontrol-memory-high-kthread-zswap-fix.patch
  0076-usb-deny-new-usb-gadget-tcpm.patch
  0077-fs-device-sidechannel-restrict.patch
  0078-hardening-aslr-brk-stack-ro-after-init.patch
  0079-input-block-evdev-rcu-detach-no-part-scan.patch
  0080-mm-slub-slab-canary-rcu-numa-fixes.patch
  0081-mm-mdwe-close-memfd-hole-and-priv-wx-sysctl.patch
  0082-yama-relational-ptrace-mode-read.patch
  0083-mm-madv-wipeonrelease.patch
  0084-net-owner-only-sock-diag-and-proc-net.patch
  0085-mm-zswap-75-mthp-large-folio.patch
  0086-zram-75-split-streams-writeback-cursor.patch
  0087-mm-memcg-bpf-ops-dynamic-reclaim.patch
  0088-mm-bpf-oom-ops.patch
  0089-softirq-sched-ext-idle-tick-accounting.patch
  0090-drm-cgroup-weight-and-dmem-cap.patch
  0091-cpufreq-amd-pstate-75-resume-policy-fixes.patch
  0092-block-ufq-bpf-iosched.patch
  0093-misc-rust-rg-shmring-ipc.patch
  0094-mm-process-madvise-same-uid-willneed.patch
  0095-sched-intel-pstate-hybrid-eas-idle-pref.patch
  0096-mm-bpf-fault-ebpf-page-fault.patch
  0097-mm-mglru-frequency-guided-promotion-memcg-rotation.patch
  0098-net-sched-fq-deficit-refill-bound.patch
  0099-io-uring-copy-file-range.patch
  0100-fs-erofs-rwf-dontcache-fileio-bioset.patch
  0101-block-dont-take-i_rwsem-in-blkdev_llseek.patch
  0102-mm-gup-fast-pte-batch.patch
  0103-sched-ext-fair-load-wake-flag-idle-node.patch
  0104-net-dst-avoid-tclassid-rcuref-false-sharing.patch
  0105-btrfs-async-data-csum-off-experimental.patch
  0106-io-uring-queue-7-4-bugfixes.patch
  0107-kvm-ioeventfd-post-write.patch
  0108-net-sched-validate-size-table.patch
  0109-btrfs-evict-fsync-subvol-sync.patch
  0110-kvm-dirty-ring-unpushed-reset.patch
  0111-sched-deadline-admission-and-lost-tasks.patch
  0112-mm-zswap-writeback-oom.patch
  0113-block-gapped-discard-segment-count.patch
  0114-block-skip-quiesce-default-elevator.patch
  0115-fuse-async-readahead-congestion.patch
  0116-tick-nohz-user-enter-poll-idle.patch
  0117-xfs-dont-take-iolock-for-willneed.patch
  0118-io-uring-epoll-fixed-file.patch
  0119-fuse-short-writeback-bad-inode.patch
  0120-mm-memcg-memory-high-throttle-overflow.patch
  0121-btrfs-subvol-sync-wait-and-fslabel.patch
  0122-btrfs-refresh-space-info-failed-shrink.patch
  0123-zram-avoid-duplicate-writeback-slots.patch
  0124-tcp-restore-ipv6-ops-reused-dual-stack.patch
  0125-net-sched-htb-dequeue-active-row.patch
  0126-kvm-coalesced-mmio-reject-zone-size.patch
  0127-xfs-allow-remount-ro-after-shutdown.patch
  0128-io-uring-bpf-loop-timeout.patch
  0129-btrfs-qgroup-sysfs-race.patch
  0130-net-sched-qfq-bound-backward-slot-rotation.patch
  0131-net-sched-choke-ring-wrap.patch
  0132-loop-short-write.patch
  0133-virtio-blk-cache-restore.patch
  0134-btrfs-nowait-folio.patch
  0135-xfs-inode32-remount.patch
  0136-mptcp-tfo-siocinq.patch
  0137-kvm-set-vcpu-events.patch
  0138-so-passcred-thread.patch
  0139-tcp-bind-odd-port.patch
  0140-psi-trigger-last-byte.patch
  0141-iomap-dio-past-eof.patch
  0142-kvm-max-vcpu-id.patch
  0143-tcp-zerocopy-leftover.patch
  0144-sched-keep-params.patch
  0145-btrfs-features-ioctl.patch
  0146-fuse-ioctl-enotsys.patch
  0147-nohz-reset-got-idle-tick.patch
  0148-cpuidle-keep-paused.patch
  0149-intel-pmc-s0ix-u64.patch
  0150-r8169-runtime-pm-link-up.patch
  0151-thinkpad-acpi-charge-stop.patch
  0152-intel-rapl-hibernate-restore.patch
  0153-intel-idle-cst-guard.patch
  0154-blk-cgroup-fast-path.patch
  0155-mglru-reparent-no-aging.patch
  0156-mm-defrag-mode-bulk-capture.patch
  0157-mm-compaction-watermark-nofragment.patch
  0158-mglru-scan-folios-prefetch.patch
  0159-sof-hda-dai-null-ops-guard.patch
  0160-block-bfq-put-overwritten-stable-merge-ref.patch
  0161-blk-wbt-cap-close-io-boost.patch
  0162-block-check-adjacency-before-merge.patch
  0163-sched-fair-runnable-group-balance.patch
  0164-mm-swap-table-defrag-mode.patch
  0165-block-bfq-pos-tree-move-and-dispatch-lock.patch
)

# What is downloaded. The rest comes from this checkout, where git has the
# checksum of every file.
source=(
  https://cdn.kernel.org/pub/linux/kernel/v${pkgver%%.*}.x/${_srcname}.tar.{xz,sign}
)
validpgpkeys=(
  ABAF11C65A2970B130ABE3C479BE3E4300411886  # Linus Torvalds
  647F28654894E3BD457199BE38DBBDC86092693E  # Greg Kroah-Hartman
)
sha256sums=('59e4a4492710120c2bbbb4308a230137d40e5c3addfda656ef443153f02c5db6'
            'SKIP')
b2sums=('e88137891cdc4faf823dbc675ce05374a32c1f1704206c891834446a6025ff1e75d963caeb5f9014497633e0b4398f1f059b5dc4e87fbc1b891b093453e2cab8'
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

# Whether the configured tree builds CONFIG_$1.
_linux_rg_builds() {
  grep -qE "^CONFIG_$1=[ym]$" .config
}

# Rewrite the build directory out of the files the headers package ships.
# KCFLAGS covers vDSO C objects. KAFLAGS covers vDSO assembly, which does
# not inherit KCFLAGS. KRUSTFLAGS covers Rust library crates. Proc-macro
# crates take the same prefix from KBUILD_RUSTFLAGS.
_linux_rg_apply_path_remap() {
  local map_path real candidate seen
  local -a map_paths=()
  if [[ -n ${_linux_rg_path_remap:-} ]]; then
    return 0
  fi
  _linux_rg_path_remap=1
  seen=" "
  for map_path in "$PWD" "${srcdir:-}" "${startdir:-}"; do
    [[ -n $map_path ]] || continue
    real=$(realpath -m -- "$map_path" 2>/dev/null || true)
    for candidate in "$map_path" "$real"; do
      [[ -n $candidate ]] || continue
      [[ $seen == *" $candidate "* ]] && continue
      seen+="$candidate "
      map_paths+=("$candidate")
    done
  done
  # Shortest prefix first. rustc keeps the last matching prefix, and GCC
  # keeps the longest, so the build directory itself wins for both.
  if ((${#map_paths[@]} > 1)); then
    mapfile -t map_paths < <(printf '%s\n' "${map_paths[@]}" | LC_ALL=C sort)
  fi
  for map_path in "${map_paths[@]}"; do
    export KCPPFLAGS="${KCPPFLAGS:+$KCPPFLAGS }-fmacro-prefix-map=${map_path}=."
    export KCFLAGS="${KCFLAGS:+$KCFLAGS }-fdebug-prefix-map=${map_path}=. -ffile-prefix-map=${map_path}=. -fmacro-prefix-map=${map_path}=."
    export KAFLAGS="${KAFLAGS:+$KAFLAGS }-fdebug-prefix-map=${map_path}=. -ffile-prefix-map=${map_path}=. -fmacro-prefix-map=${map_path}=."
    export KRUSTFLAGS="${KRUSTFLAGS:+$KRUSTFLAGS }--remap-path-prefix=${map_path}=."
  done
}

# Kernel make. LINUX_RG_LLVM=1 adds LLVM=1 and LLVM_IAS=1, and a profile
# adds CLANG_AUTOFDO_PROFILE. The same switch asks linux-rg-configure for
# CONFIG_CFI, and for FineIBT-BHI when this Clang can emit kCFI arity.
# LINUX_RG_CFI=0 leaves that off. With the switches unset this is plain
# make, so the GCC build does not change.
_linux_rg_kmake() {
  local -a tool=() arg
  local list
  list=$(mktemp)
  "$startdir/scripts/linux-rg-configure" --make-args >"$list"
  while IFS= read -r arg; do
    [[ -n $arg ]] && tool+=("$arg")
  done <"$list"
  rm -f "$list"
  make "${tool[@]}" "$@"
}

prepare() {
  "$startdir/scripts/linux-rg-configure" --check
  cd $_srcname

  echo "Setting version..."
  echo "-$pkgrel" > localversion.10-pkgrel
  echo "${pkgbase#linux}" > localversion.20-pkgname
  local profile
  profile=$(_linux_rg_profile) || exit 1
  echo "Using linux-rg profile: $profile"

  # -F0 rejects context that does not match. Stop at the first failure
  # so a later patch cannot land on a half-applied tree.
  local src
  # LINUX_RG_TEST_PATCHES names patches that only a measurement needs.
  local -a test_patches
  read -ra test_patches <<< "${LINUX_RG_TEST_PATCHES:-}"
  for src in "${_patches[@]}" "${test_patches[@]}"; do
    echo "Applying patch $src..."
    if ! patch -Np1 -F0 --batch --forward < "$startdir/$src"; then
      printf 'failed to apply %s\n' "$src" >&2
      exit 1
    fi
  done

  echo "Setting config..."
  "$startdir/scripts/linux-rg-configure" "$PWD" "$profile"

  _linux_rg_kmake -s kernelrelease > version
  echo "Prepared $pkgbase version $(<version)"
}

build() {
  cd $_srcname
  _linux_rg_apply_path_remap
  _linux_rg_kmake all
  _linux_rg_kmake -C tools/bpf/bpftool vmlinux.h feature-clang-bpf-co-re=1
  gcc $CPPFLAGS $CFLAGS $LDFLAGS -pthread \
    -o "$srcdir/linux-rg-frame" "$startdir/bench/linux-rg-frame.c"
  gcc $CPPFLAGS $CFLAGS -Wall -Wextra $LDFLAGS \
    -o "$srcdir/linux-rg-location-clock" "$startdir/ci/linux-rg-location-clock.c"
  make -C "$startdir/warp" CC="${CC:-gcc}" OUT="$srcdir/warp-out"
  # The loaders take BTF from the vmlinux this function just built, and
  # bpftool and libbpf from this tree. clang compiles the BPF programs.
  "$startdir/net-fence/build" "$srcdir/fence-out" "$PWD" "$PWD/vmlinux"
  "$startdir/net-fence/build-agent-taint" "$srcdir/agent-taint-out" "$PWD" "$PWD/vmlinux"
  "$startdir/sandbox/build" "$srcdir/sandbox-out" "$PWD" "$PWD/vmlinux"
  "$startdir/net-qdisc/build" "$srcdir/qdisc-out" "$PWD" "$PWD/vmlinux"
  "$startdir/tools/uring-loop-build" "$srcdir/uring-out" "$PWD" "$PWD/vmlinux"
  "$startdir/tools/snapbpf/build" "$srcdir/snapbpf-out" "$PWD" "$PWD/vmlinux"
  "$startdir/memcg-ops/build" "$srcdir/memcg-out" "$PWD" "$PWD/vmlinux"
  "$startdir/oomd/build" "$srcdir/oomd-out" "$PWD" "$PWD/vmlinux"
  "$startdir/ufq/build" "$srcdir/ufq-out" "$PWD" "$PWD/vmlinux"
  "$startdir/scx/rg_seat/build" "$srcdir/rg-seat-out" "$PWD" "$PWD/vmlinux"
}

# Workload slices for the seat, local inference, coding-agent swarms, and
# the herdr server. Every package gets the four units, their two ancestors, and
# linux-rg-agent-run. linux-rg.slice is a unit. linux.slice is a
# drop-in, because that ancestor is created by the dash in the child
# names and is not a unit this tree owns outright. A fleet profile
# also gets the drop-in for its RAM: 16 GiB, 32 GiB, or the 48 GiB
# Terra, which adds a CCD pin and raises the ancestor memory floor.
# The same files are installed for the system manager and the user
# manager. generic and warp-guest have no per-machine drop-in.
_linux_rg_install_ai_slices() {
  local profile=$1 tier unit dir tree
  install -Dm755 "$startdir/scripts/linux-rg-agent-run" \
    "$pkgdir/usr/bin/linux-rg-agent-run"
  install -Dt "$pkgdir/usr/lib/systemd/system" -m644 \
    "$startdir/ai-slices/linux-rg-seat.slice" \
    "$startdir/ai-slices/linux-rg-llm.slice" \
    "$startdir/ai-slices/linux-rg-agent.slice" \
    "$startdir/ai-slices/linux-rg-herdr.slice" \
    "$startdir/ai-slices/linux-rg.slice"
  install -Dt "$pkgdir/usr/lib/systemd/user" -m644 \
    "$startdir/ai-slices/linux-rg-seat.slice" \
    "$startdir/ai-slices/linux-rg-llm.slice" \
    "$startdir/ai-slices/linux-rg-agent.slice" \
    "$startdir/ai-slices/linux-rg-herdr.slice" \
    "$startdir/ai-slices/linux-rg.slice"
  for tree in system user; do
    install -Dm644 "$startdir/ai-slices/linux.slice/10-linux-rg.conf" \
      "$pkgdir/usr/lib/systemd/$tree/linux.slice.d/10-linux-rg.conf"
  done
  case $profile in
    rglat5340|rgSURFLat) tier=16g ;;
    rgx1gen11) tier=32g ;;
    rgam5terra) tier=48g ;;
    *) return 0 ;;
  esac
  for unit in linux-rg-agent.slice linux-rg-llm.slice linux-rg.slice; do
    # Source dirs omit the .d suffix. The tree ignores names that end in .d.
    dir=$startdir/ai-slices/drop-in/$tier/$unit
    [[ -d $dir ]] || continue
    install -Dt "$pkgdir/usr/lib/systemd/system/$unit.d" -m644 "$dir"/*.conf
    install -Dt "$pkgdir/usr/lib/systemd/user/$unit.d" -m644 "$dir"/*.conf
  done
  dir=$startdir/ai-slices/drop-in/$tier/linux.slice
  if [[ -d $dir ]]; then
    for tree in system user; do
      install -Dt "$pkgdir/usr/lib/systemd/$tree/linux.slice.d" -m644 \
        "$dir"/*.conf
    done
  fi
  install -Dm644 "$startdir/ai-slices/attrs/$tier" \
    "$pkgdir/usr/lib/linux-rg/ai-slices/attrs"
}

_package() {
  depends=(
    coreutils
    initramfs
    kmod
    libelf
    linux-firmware
    zlib
  )
  optdepends=(
    "$pkgbase-headers: headers and scripts for building modules"
    'ddcutil: userspace DDC/CI monitor controls'
    'dkms: build external modules for linux-rg'
    'ethtool: enable UDP GRO forwarding on uplinks'
    'iw: configure a simulated radio with linux-rg-location-profile'
    'python: linux-rg-bench and a pseudo-terminal for linux-rg-gnss-sim'
    'scx-scheds: to use sched-ext schedulers'
    'scx-tools: ASA router expert scheduler switching with scx_loader'
    'sof-firmware: sound on laptops whose audio DSP runs SOF'
    'v4l2loopback-utils: utilities to control v4l2loopback devices'
    'wireless-regdb: to set the correct wireless channels of your country'
    'iproute2: warpctl boot'
  )

  cd $_srcname
  local modulesdir="$pkgdir/usr/lib/modules/$(<version)"
  local profile
  profile=$(_linux_rg_profile) || exit 1

  echo "Installing boot image..."
  # systemd expects to find the kernel here to allow hibernation
  # https://github.com/systemd/systemd/commit/edda44605f06a41fb86b7ab8128dcf99161d2344
  install -Dm644 "$(_linux_rg_kmake -s image_name)" "$modulesdir/vmlinuz"

  # Used by mkinitcpio to name the kernel
  echo "$pkgbase" | install -Dm644 /dev/stdin "$modulesdir/pkgbase"

  echo "Installing modules..."
  ZSTD_CLEVEL=19 _linux_rg_kmake INSTALL_MOD_PATH="$pkgdir/usr" INSTALL_MOD_STRIP=1 \
    DEPMOD=/usr/bin/true modules_install  # Pacman hooks regenerate module indices.

  # remove build link
  rm "$modulesdir"/build

  # Modules that other packages ask for by name. dkms reads
  # /etc/dkms/MODULE.conf after the module's own dkms.conf; these files leave
  # out the drivers that this kernel builds in its own tree.
  if _linux_rg_builds DDCCI; then
    provides+=(DDCCI-MODULE)
    backup+=(etc/dkms/ddcci.conf)
    install -Dm644 "$startdir/linux-rg-dkms-skip.conf" "$pkgdir/etc/dkms/ddcci.conf"
  fi
  if _linux_rg_builds SMB_SERVER; then
    provides+=(KSMBD-MODULE)
  fi
  if _linux_rg_builds NTSYNC; then
    provides+=(NTSYNC-MODULE)
  fi
  if _linux_rg_builds V4L2_LOOPBACK; then
    provides+=(V4L2LOOPBACK-MODULE)
    backup+=(etc/dkms/v4l2loopback.conf)
    install -Dm644 "$startdir/linux-rg-dkms-skip.conf" "$pkgdir/etc/dkms/v4l2loopback.conf"
  fi
  if _linux_rg_builds VBOXGUEST; then
    provides+=(VIRTUALBOX-GUEST-MODULES)
  fi
  if _linux_rg_builds WIREGUARD; then
    provides+=(WIREGUARD-MODULE)
  fi

  echo "Installing the programs..."
  install -Dm755 "$srcdir/warp-out/warpctl" "$pkgdir/usr/bin/warpctl"
  install -Dm755 "$srcdir/warp-out/warp-portal" "$pkgdir/usr/bin/warp-portal"
  install -Dm644 "$startdir/warp/initcpio/hooks/warp" \
    "$pkgdir/usr/lib/initcpio/hooks/warp"
  install -Dm644 "$startdir/warp/initcpio/install/warp" \
    "$pkgdir/usr/lib/initcpio/install/warp"
  install -Dt "$pkgdir/usr/bin" -m755 "$startdir/asa-router" \
    "$startdir/scripts/linux-rg-bench" "$startdir/scripts/linux-rg-eessi-load" \
    "$startdir/scripts/linux-rg-sysrq-check" \
    "$startdir/scripts/linux-rg-tailscale-gro" \
    "$startdir/scripts/linux-rg-location-audit" \
    "$srcdir/linux-rg-location-clock" \
    "$startdir/scripts/linux-rg-location-profile" \
    "$startdir/scripts/linux-rg-gnss-sim" \
    "$startdir/scripts/linux-rg-ctl"
  install -Dt "$pkgdir/usr/lib/linux-rg" -m644 \
    "$startdir/scripts/linux-rg-location-lib" \
    "$startdir/scripts/linux-rg-location.awk"
  install -Dt "$pkgdir/usr/lib/systemd/system" -m644 \
    "$startdir/linux-rg-tailscale-gro.service"
  install -Dm644 "$startdir/99-linux-rg-tailscale-gro.rules" \
    "$pkgdir/usr/lib/udev/rules.d/99-linux-rg-tailscale-gro.rules"
  install -Dm755 "$startdir/linux-rg-tailscale-gro-up" \
    "$pkgdir/usr/lib/networkd-dispatcher/routable.d/50-linux-rg-tailscale-gro"
  install -Dm755 "$startdir/linux-rg-tailscale-gro-up" \
    "$pkgdir/usr/lib/NetworkManager/dispatcher.d/50-linux-rg-tailscale-gro"
  install -Dm755 "$srcdir/fence-out/linux-rg-fence" "$pkgdir/usr/bin/linux-rg-fence"
  install -Dm755 "$srcdir/agent-taint-out/linux-rg-agent-taint" "$pkgdir/usr/bin/linux-rg-agent-taint"
  install -Dm755 "$srcdir/sandbox-out/linux-rg-sandbox" "$pkgdir/usr/bin/linux-rg-sandbox"
  install -Dm755 "$srcdir/qdisc-out/linux-rg-slice-fq" "$pkgdir/usr/bin/linux-rg-slice-fq"
  install -Dm755 "$srcdir/uring-out/linux-rg-uring-loop" "$pkgdir/usr/bin/linux-rg-uring-loop"
  install -Dm755 "$srcdir/snapbpf-out/snapbpf" "$pkgdir/usr/bin/snapbpf"
  install -Dm755 "$srcdir/memcg-out/linux-rg-memcg" "$pkgdir/usr/bin/linux-rg-memcg"
  install -Dm755 "$srcdir/oomd-out/linux-rg-oomd" "$pkgdir/usr/bin/linux-rg-oomd"
  install -Dm755 "$srcdir/ufq-out/linux-rg-ufq" "$pkgdir/usr/bin/linux-rg-ufq"
  install -Dm755 "$srcdir/rg-seat-out/scx_rg_seat" "$pkgdir/usr/bin/scx_rg_seat"
  # The units are installed and not enabled. Options come from
  # /etc/linux-rg/*.conf, which the units read only when the files exist.
  install -Dm644 "$startdir/net-fence/linux-rg-fence.service" \
    "$pkgdir/usr/lib/systemd/system/linux-rg-fence.service"
  install -Dm644 "$startdir/net-fence/linux-rg-fence-bluetooth.service" \
    "$pkgdir/usr/lib/systemd/system/linux-rg-fence-bluetooth.service"
  install -Dm644 "$startdir/sandbox/linux-rg-sandbox.service" \
    "$pkgdir/usr/lib/systemd/system/linux-rg-sandbox.service"
  install -Dm644 "$startdir/memcg-ops/linux-rg-memcg.service" \
    "$pkgdir/usr/lib/systemd/system/linux-rg-memcg.service"
  install -Dm644 "$startdir/oomd/linux-rg-oomd.service" \
    "$pkgdir/usr/lib/systemd/system/linux-rg-oomd.service"
  install -Dt "$pkgdir/usr/lib/linux-rg" -m755 "$srcdir/linux-rg-frame"
  install -Dt "$pkgdir/usr/lib/systemd/system" -m644 \
    "$startdir/asa-router.service" "$startdir/asa-router-power.service" \
    "$startdir/asa-router-sleep.service"
  install -Dm644 "$startdir/80-linux-rg-asa.rules" \
    "$pkgdir/usr/lib/udev/rules.d/80-linux-rg-asa.rules"
  install -Dm644 "$startdir/80-linux-rg-ethernet-fq.rules" \
    "$pkgdir/usr/lib/udev/rules.d/80-linux-rg-ethernet-fq.rules"
  install -Dt "$pkgdir/usr/lib/sysctl.d" -m644 "$startdir/50-linux-rg-sysrq.conf"
  # Every profile: the multi-gen LRU keeps the last second of the working
  # set. The hook refreshes the radio fence after a supplicant inode
  # changes, and does nothing when that unit is inactive. The privacy
  # preset is an example, not a system preset.
  install -Dm644 "$startdir/50-linux-rg-mglru.conf" \
    "$pkgdir/usr/lib/tmpfiles.d/50-linux-rg-mglru.conf"
  install -Dm644 "$startdir/90-linux-rg-fence-reload.hook" \
    "$pkgdir/usr/share/libalpm/hooks/90-linux-rg-fence-reload.hook"
  install -Dm755 "$startdir/linux-rg-fence-reload" \
    "$pkgdir/usr/share/libalpm/scripts/linux-rg-fence-reload"
  install -Dm644 "$startdir/80-linux-rg-privacy.preset" \
    "$pkgdir/usr/share/linux-rg/examples/80-linux-rg-privacy.preset"
  install -Dm644 "$startdir/50-linux-rg-privacy-perf.conf" \
    "$pkgdir/usr/share/linux-rg/examples/50-linux-rg-privacy-perf.conf"
  # The unit is installed and not enabled. The example preset is what
  # turns it on. A boot that does not use that preset leaves
  # hide_host_wallclock at the kernel default, which is off.
  install -Dm644 "$startdir/linux-rg-kvm-wallclock.service" \
    "$pkgdir/usr/lib/systemd/system/linux-rg-kvm-wallclock.service"
  install -Dm755 "$startdir/linux-rg-kvm-wallclock" \
    "$pkgdir/usr/lib/linux-rg/linux-rg-kvm-wallclock"
  install -Dm644 "$startdir/80-linux-rg-kvm-wallclock.rules" \
    "$pkgdir/usr/lib/udev/rules.d/80-linux-rg-kvm-wallclock.rules"
  # The sensor modes are opt-in with the privacy preset. The unit links
  # the rules into /run. They are not in the default udev directory.
  install -Dm755 "$startdir/linux-rg-privacy-sysfs" \
    "$pkgdir/usr/lib/linux-rg/linux-rg-privacy-sysfs"
  install -Dm644 "$startdir/80-linux-rg-privacy.rules" \
    "$pkgdir/usr/lib/linux-rg/80-linux-rg-privacy.rules"
  install -Dm644 "$startdir/80-linux-rg-privacy.rules" \
    "$pkgdir/usr/share/linux-rg/examples/80-linux-rg-privacy.rules"
  install -Dm644 "$startdir/linux-rg-privacy-sysfs.service" \
    "$pkgdir/usr/lib/systemd/system/linux-rg-privacy-sysfs.service"
  install -Dt "$pkgdir/usr/share/linux-rg/refind" -m644 "$startdir/os_linux_rg.png"
  install -d "$pkgdir/usr/share/linux-rg/profiles"
  "$startdir/scripts/linux-rg-configure" --print "$profile" \
    > "$pkgdir/usr/share/linux-rg/profiles/$profile.config"

  # What the overlays with config.seat share.
  if grep -qx '# include config.seat' "$startdir/$profile.config"; then
    # 16K, 32K, and 64K mTHP follow madvise. The 2M order already
    # follows the top-level policy. w- does not fail the boot when the
    # sysfs node is absent.
    install -Dm644 "$startdir/50-linux-rg-mthp.conf" \
      "$pkgdir/usr/lib/tmpfiles.d/50-linux-rg-mthp.conf"
    # FUSE is built in. The modprobe line covers a modular fuse, and the
    # tmpfiles line writes the built-in parameter when the node exists.
    install -Dm644 "$startdir/linux-rg-fuse.conf" \
      "$pkgdir/usr/lib/modprobe.d/linux-rg-fuse.conf"
    install -Dm644 "$startdir/50-linux-rg-fuse-uring.conf" \
      "$pkgdir/usr/lib/tmpfiles.d/50-linux-rg-fuse-uring.conf"
    install -Dt "$pkgdir/usr/lib/sysctl.d" -m644 "$startdir/50-linux-rg-grokos.conf"
    # The preset leaves asa-router off. A headless build host does not
    # install a seat preset. The mains rule is for the laptops only:
    # rgam5terra has no battery adapter to follow.
    if [[ $profile != rgam5terra ]]; then
      install -Dt "$pkgdir/usr/lib/systemd/system-preset" -m644 "$startdir/80-linux-rg.preset"
      install -Dm755 "$startdir/linux-rg-kvm-low-power" \
        "$pkgdir/usr/lib/udev/linux-rg-kvm-low-power"
      install -Dm644 "$startdir/80-linux-rg-kvm-low-power.rules" \
        "$pkgdir/usr/lib/udev/rules.d/80-linux-rg-kvm-low-power.rules"
    fi
    install -Dm644 "$startdir/80-linux-rg-grokos-sessiond.conf" \
      "$pkgdir/usr/lib/systemd/user/grokos-sessiond.service.d/linux-rg.conf"
    # The check programs source this file from their own directory.
    install -Dt "$pkgdir/usr/bin" -m644 "$startdir/linux-rg-check-lib"
    install -Dt "$pkgdir/usr/bin" -m755 \
      "$startdir/scripts/linux-rg-asa-router-check" \
      "$startdir/scripts/linux-rg-criu-check" \
      "$startdir/scripts/linux-rg-grokos-seat-check" \
      "$startdir/scripts/linux-rg-grokos-sessiond-check" \
      "$startdir/scripts/linux-rg-grokos-tune-check" \
      "$startdir/scripts/linux-rg-bpf-lsm-guard" \
      "$startdir/scripts/linux-rg-tailscale-check" \
      "$startdir/scripts/rgx1gen11-network-policy-check"
  fi

  # What one machine needs is named PROFILE-NAME.
  local file name
  for file in "$startdir/$profile"-*; do
    [[ -e $file ]] || continue
    name=${file##*/}
    case $name in
      *-selftest) ;;
      *.conf) install -Dt "$pkgdir/usr/lib/modprobe.d" -m644 "$file" ;;
      *.profile) install -Dt "$pkgdir/usr/lib/linux-rg" -m644 "$file" ;;
      *.rules) install -Dm644 "$file" "$pkgdir/usr/lib/udev/rules.d/$name" ;;
      *.service) install -Dt "$pkgdir/usr/lib/systemd/system" -m644 "$file" ;;
      *) install -Dt "$pkgdir/usr/bin" -m755 "$file" ;;
    esac
  done
  file=$startdir/51-linux-rg-net-$profile.conf
  if [[ -e $file ]]; then
    install -Dt "$pkgdir/usr/lib/sysctl.d" -m644 "$file"
  fi
  if [[ $profile == rgam5terra ]]; then
    install -Dt "$pkgdir/usr/bin" -m755 "$startdir/rg-terra-power"
    # poll_queues is the nvme module parameter. The modprobe file is
    # also installed by the profile glob above. rq_affinity for PCI
    # 15b7:5030 stays in rgam5terra-nvme.rules.
    install -Dm644 "$startdir/rgam5terra-nvme.conf" \
      "$pkgdir/usr/lib/modprobe.d/rgam5terra-nvme.conf"
  fi
  # S0ix residency is an Intel laptop question. generic has no such
  # contract, and the Terra is a desktop.
  if [[ $profile == rglat5340 || $profile == rgx1gen11 || $profile == rgSURFLat ]]; then
    install -Dt "$pkgdir/usr/bin" -m755 "$startdir/linux-rg-s0ix-preflight"
  fi
  _linux_rg_install_ai_slices "$profile"
}

# makepkg reads package_* as text, so a depends+= line in _package-headers
# is published for every build. GCC headers do not need this toolchain.
# The assignment stays here, where that scan does not look.
_linux_rg_llvm_header_depends() {
  [[ ${LINUX_RG_LLVM:-} == 1 ]] || return 0
  depends+=(clang lld llvm)
}

_package-headers() {
  pkgdesc="Headers and scripts for building modules for the $pkgbase kernel"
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
  # An LLVM build needs the same compiler for out-of-tree modules.
  _linux_rg_llvm_header_depends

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
  # Clang builds: Makefile defaults LLVM=1, and .kernelvariables names clang
  # for dkms. A GCC build leaves the installed Makefile untouched.
  "$startdir/scripts/linux-rg-configure" --stamp-headers "$builddir"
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
  _linux_rg_kmake INSTALL_MOD_PATH="$pkgdir/usr" vdso_install \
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
  pkgdesc="Documentation for the $pkgbase kernel"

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
