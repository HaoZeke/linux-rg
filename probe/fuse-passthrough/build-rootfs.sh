#!/usr/bin/env bash
# Build an Arch Linux rootfs image containing CernVM-FS 2.14.2 linked against
# Arch's libfuse3 (>= 3.17 so FUSE_CAP_PASSTHROUGH is compiled in) and EESSI's
# repository configuration and public key.
#
# Run inside an archlinux:base-devel container with --privileged:
#   build-rootfs.sh OUT_DIR
set -euo pipefail

out=${1:?usage: build-rootfs.sh OUT_DIR}
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)

cvmfs_ver=2.14.2
eessi_ver=0.6.0
cvmfs_sha256=5a88def2a6478d537dae1e268dd10821c60ad975ba271925ef487a27a4407093
eessi_sha256=a226bc24d984e611e5118a65e35ff283c2838576d778336c84f7a86b9b70e681

work=$(mktemp -d /tmp/cvmfs-rootfs.XXXXXX)
trap 'rm -rf -- "$work"' EXIT

pacman -Syu --noconfirm --needed \
  arch-install-scripts \
  attr \
  c-ares \
  cmake \
  curl \
  e2fsprogs \
  fuse3 \
  leveldb \
  libarchive \
  libcap \
  nlohmann-json \
  openssl \
  pacparser \
  sparsehash \
  sqlite \
  util-linux-libs \
  zlib \
  zstd

echo "Host Arch fuse3 version: $(pacman -Q fuse3)"

mkdir -p "$work/src" "$work/eessi" "$work/root" "$out"

curl -fsSL -o "$work/cvmfs-${cvmfs_ver}.tar.gz" \
  "https://github.com/cvmfs/cvmfs/archive/refs/tags/cvmfs-${cvmfs_ver}.tar.gz"
curl -fsSL -o "$work/cvmfs-config-eessi-${eessi_ver}.tar" \
  "https://github.com/EESSI/filesystem-layer/releases/download/v${eessi_ver}/cvmfs-config-eessi-${eessi_ver}.tar"

printf '%s  %s\n' \
  "$cvmfs_sha256" "$work/cvmfs-${cvmfs_ver}.tar.gz" \
  "$eessi_sha256" "$work/cvmfs-config-eessi-${eessi_ver}.tar" | sha256sum -c -

tar -xf "$work/cvmfs-${cvmfs_ver}.tar.gz" -C "$work/src"
tar -xf "$work/cvmfs-config-eessi-${eessi_ver}.tar" -C "$work/eessi"

cmake -S "$work/src/cvmfs-cvmfs-${cvmfs_ver}" -B "$work/build" \
  -DBUILTIN_EXTERNALS_LIST='libcrypto;protobuf;sha3' \
  -DFETCHCONTENT_FULLY_DISCONNECTED=ON \
  -DBUILD_SERVER=OFF \
  -DBUILD_RECEIVER=OFF \
  -DBUILD_GEOAPI=OFF \
  -DBUILD_LIBCVMFS=OFF \
  -DBUILD_LIBCVMFS_CACHE=OFF \
  -DBUILD_MANPAGES=OFF
cmake --build "$work/build" -j"$(nproc)"

# Confirm FUSE passthrough support was compiled into libcvmfs_fuse3.
fuse3_lib=$(find "$work/build" -name 'libcvmfs_fuse3.so.*' -type f -print -quit)
if [[ -z $fuse3_lib ]]; then
  echo "error: libcvmfs_fuse3.so not found in build output" >&2
  exit 1
fi
strings "$fuse3_lib" > "$work/fuse3.strings"
if ! grep -qF 'FUSE: Passthrough enabled.' "$work/fuse3.strings"; then
  echo "error: FUSE passthrough is NOT compiled into $fuse3_lib" >&2
  exit 1
fi
echo "Verified FUSE passthrough compiled into $fuse3_lib"

root=$work/root
pacstrap -c "$root" \
  base \
  attr \
  ca-certificates \
  c-ares \
  curl \
  fuse3 \
  iproute2 \
  leveldb \
  libcap \
  openssl \
  pacparser \
  procps-ng \
  python \
  sqlite \
  zlib

install -d "$root/etc/autofs"
DESTDIR="$root" cmake --install "$work/build"
sed -i 's|/etc/auto\.cvmfs|/etc/autofs/auto.cvmfs|g' "$root/usr/bin/cvmfs_config"

install -Dm644 -t "$root/etc/cvmfs/domain.d" \
  "$work/eessi/etc/cvmfs/domain.d/eessi.io.conf"
install -Dm644 -t "$root/etc/cvmfs/keys/eessi.io" \
  "$work/eessi/etc/cvmfs/keys/eessi.io/eessi.io.pub"

# Verify cvmfs binaries are installed and executable in the rootfs.
test -x "$root/usr/bin/cvmfs2"
test -x "$root/usr/bin/mount.cvmfs" || test -x "$root/sbin/mount.cvmfs"

# Create the unprivileged cvmfs daemon user and an unprivileged workload user.
useradd -R "$root" -r -d /var/lib/cvmfs -s /usr/bin/nologin cvmfs
useradd -R "$root" -m -s /bin/bash bench

install -d -m 755 "$root/cvmfs/software.eessi.io" "$root/mnt/cvmfs-cache" "$root/mnt/out"
install -d -m 755 "$root/var/lib/cvmfs" "$root/var/run/cvmfs"
chown -R "$(awk -F: '$1=="cvmfs"{print $3":"$4}' "$root/etc/passwd")" \
  "$root/var/lib/cvmfs" "$root/var/run/cvmfs"

# Configure QEMU SLIRP DNS for the online cache-fill boot.
rm -f "$root/etc/resolv.conf"
printf 'nameserver 10.0.2.3\n' > "$root/etc/resolv.conf"
printf 'probe-guest\n' > "$root/etc/hostname"
printf '127.0.0.1 localhost probe-guest\n' > "$root/etc/hosts"

install -Dm755 "$here/guest-init.sh" "$root/usr/local/bin/probe-init"
install -Dm755 "$here/guest-bench.py" "$root/usr/local/bin/probe-bench"

# Drop pacman cache inside the guest image to keep the artifact compact.
rm -rf "$root/var/cache/pacman/pkg"/*

# Size the ext4 image to actual content plus 256 MiB headroom.
used_mb=$(du -sm "$root" | awk '{print $1}')
size_mb=$((used_mb + 256))
echo "Creating ext4 rootfs image (${size_mb} MiB for ${used_mb} MiB content)"

truncate -s "${size_mb}M" "$work/arch.img"
mkfs.ext4 -q -F -d "$root" -L probe-root "$work/arch.img"
e2fsck -fy "$work/arch.img" || [[ $? == 1 ]]

zstd -T0 -3 -f "$work/arch.img" -o "$out/arch.img.zst"
ls -lh "$out/arch.img.zst"
