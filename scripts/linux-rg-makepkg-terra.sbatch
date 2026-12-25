#!/bin/bash
#SBATCH --job-name=linux-rg-pkg
#SBATCH --partition=cpu
#SBATCH --nodes=1
#SBATCH --ntasks=1
#SBATCH --cpus-per-task=12
#SBATCH --mem=5G
#SBATCH --time=02:00:00
#SBATCH --output=linux-rg-pkg-%j.out
#
# Arch linux-rg makepkg. One profile per invocation.
# On twelve cores a build holds at most 3 GB. The laptop profiles take 16
# minutes and rgam5terra takes 39. The rest of the request is page cache.
# Usage: sbatch scripts/linux-rg-makepkg-terra.sbatch
# LINUX_RG_PROFILE names another machine. Unset, this builds rgam5terra.
set -euo pipefail

profile=${LINUX_RG_PROFILE:-rgam5terra}

# The default work directory is named from pkgver. LINUX_RG_ROOT overrides
# it and does not need a PKGBUILD of its own. The version is read from
# LINUX_RG_REPO, then this script's repository, then the submit directory.
pkgbuild_for_version() {
  local candidate
  for candidate in \
    "${LINUX_RG_REPO:-}/PKGBUILD" \
    "$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)/PKGBUILD" \
    "${SLURM_SUBMIT_DIR:-}/PKGBUILD" \
    "$PWD/PKGBUILD"
  do
    if [[ -f $candidate ]]; then
      printf '%s\n' "$candidate"
      return 0
    fi
  done
  return 1
}

if [[ -n ${LINUX_RG_ROOT:-} ]]; then
  root=$LINUX_RG_ROOT
else
  version_pkgbuild=$(pkgbuild_for_version) || {
    printf 'set LINUX_RG_ROOT or run from a tree that contains PKGBUILD\n' >&2
    exit 2
  }
  # shellcheck disable=SC1090
  kver=$(bash -c 'source "$1"; printf %s "${pkgver%.arch*}"' _ "$version_pkgbuild")
  root=$HOME/tmp/linux-rg-$kver
fi
repo=${LINUX_RG_REPO:-$root/src}
srcdest=${LINUX_RG_SRCDEST:-$root/srcdest}
builddir=${LINUX_RG_BUILDDIR:-$root/build-$profile}
# One package directory per profile: every profile produces the same package
# name and version, and makepkg refuses to overwrite a built group.
pkgdest=${LINUX_RG_PKGDEST:-$root/pkgdest-$profile}
logdir=${LINUX_RG_LOGDIR:-$root}
jobs=${SLURM_CPUS_PER_TASK:-${LINUX_RG_JOBS:-12}}
toolchain=${LINUX_RG_RUST_TOOLCHAIN:-1.97.1}

mkdir -p "$srcdest" "$builddir" "$pkgdest" "$logdir" "$logdir/tmp-$profile"

if [[ ! -f $repo/PKGBUILD ]]; then
  printf 'missing PKGBUILD in %s\n' "$repo" >&2
  exit 2
fi

# With ccache in front of gcc the next build of a profile compiles only what
# has changed. The laptop profiles need 1.2 GB in it and rgam5terra 5 GB.
export PATH="$HOME/.cargo/bin:/usr/lib/ccache/bin:/usr/bin:$PATH"
export CCACHE_DIR=${CCACHE_DIR:-/var/cache/ccache} CCACHE_MAXSIZE=${CCACHE_MAXSIZE:-30G}
export RUSTUP_TOOLCHAIN="$toolchain"
if command -v rustup >/dev/null 2>&1; then
  rustup component add rust-src --toolchain "$toolchain"
fi

echo "host=$(hostname) job=${SLURM_JOB_ID:-none} profile=$profile rustc=$(rustc --version)"
echo "root=$root repo=$repo builddir=$builddir pkgdest=$pkgdest jobs=$jobs"
git -C "$repo" log -1 --format="commit=%h %s" || true
date -Is
free -h
df -h "$builddir" "$pkgdest"

cd "$repo"
# prepare() exits on the first patch that does not apply. Stop the job
# there instead of packaging a half-applied tree.
if ! env \
  LINUX_RG_PROFILE="$profile" \
  MAKEFLAGS="-j${jobs}" \
  SRCDEST="$srcdest" \
  BUILDDIR="$builddir" \
  PKGDEST="$pkgdest" \
  TMPDIR="$logdir/tmp-$profile" \
  PACKAGER="linux-rg remote <rgoswami@ieee.org>" \
  makepkg --nodeps --skippgpcheck --cleanbuild --log \
    --config /etc/makepkg.conf
then
  printf 'makepkg failed for profile %s\n' "$profile" >&2
  exit 1
fi

date -Is
echo "packages:"
ls -lh "$pkgdest"/linux-rg-*.pkg.tar.* || true
python3 - "$pkgdest" "$profile" <<'PY'
import glob, os, sys, tarfile
pkgdest, profile = sys.argv[1], sys.argv[2]
pkgs = sorted(glob.glob(os.path.join(pkgdest, "linux-rg-*.pkg.tar.*")))
if not pkgs:
    raise SystemExit("missing linux-rg package")
main = [p for p in pkgs if "-headers-" not in p and "-debug-" not in p]
if not main:
    raise SystemExit("missing linux-rg image package")
wanted = ["nft_socket", "xt_cgroup", "nft_reject", "nft_reject_inet", "nft_fib_inet",
          "nft_nat", "nft_masq", "xt_comment", "xt_owner", "cls_cgroup", "wireguard", "veth"]
for pkg in pkgs:
    with tarfile.open(pkg) as tf:
        names = tf.getnames()
    modules = sum(1 for n in names if n.endswith(".ko") or n.endswith(".ko.zst"))
    print(f"{os.path.basename(pkg)} bytes={os.path.getsize(pkg)} modules={modules}")
    if pkg != main[-1]:
        continue
    missing = [m for m in wanted
               if not any(n.endswith(f"/{m}.ko.zst") or n.endswith(f"/{m}.ko") for n in names)]
    if missing:
        raise SystemExit(f"{pkg} lacks network modules: {' '.join(missing)}")
    print("network modules present in", os.path.basename(pkg), "profile", profile)
PY
