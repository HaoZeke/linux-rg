#!/usr/bin/env bash
# Builds the files that patch 0090 touches with W=1, and fails for a warning.
#
#   ci/drm-dmem-cgroup/w1.sh TREE WORKDIR [MAKE-ARGUMENT...]
#
# TREE is the source tree that scripts/linux-rg-ci-replay leaves. Each
# combination of the two controllers has its own build, with the scheduler in
# the kernel and as a module. LLVM=1 is a MAKE-ARGUMENT.
set -euo pipefail

usage='usage: ci/drm-dmem-cgroup/w1.sh TREE WORKDIR [MAKE-ARGUMENT...]'
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}"
work=$(cd -- "$2" && pwd)
shift 2
makeargs=("$@")

core=(
  drivers/gpu/drm/drm_file.o
  drivers/gpu/drm/drm_drv.o
  drivers/gpu/drm/scheduler/
  drivers/gpu/drm/ttm/
)
drivers=(
  drivers/gpu/drm/amd/amdgpu/amdgpu_{ctx,drv,vram_mgr}.o
  drivers/gpu/drm/nouveau/nouveau_ttm.o
  drivers/gpu/drm/xe/xe_{device,exec_queue,guc_submit,ttm_vram_mgr}.o
)

kmake() {
  make -C "$tree" O="$out" ARCH=x86 -s -j"$(nproc)" "${makeargs[@]}" "$@"
}

# w1 NAME "OPTIONS OF scripts/config" CONFIG-LINE... -- TARGET...
w1() {
  local name=$1 options=$2 line
  shift 2
  out=$work/$name
  mkdir -p -- "$out"
  kmake defconfig
  # shellcheck disable=SC2086
  "$tree/scripts/config" --file "$out/.config" $options
  kmake olddefconfig
  while [[ $1 != -- ]]; do
    line=$1
    shift
    grep -qxF -- "$line" "$out/.config" ||
      { printf 'FAIL: %s has no line %s\n' "$name" "$line" >&2; exit 1; }
  done
  shift
  kmake W=1 "$@" 2>&1 | tee "$out/w1.log"
  if grep -qi 'warning:' "$out/w1.log"; then
    printf 'FAIL: %s has warnings\n' "$name" >&2
    exit 1
  fi
  printf 'ok: %s: no warning for %s\n' "$name" "$*"
}

on='-e CGROUPS -e DRM -e EXPERT -e KUNIT'
gpus='-m DRM_AMDGPU -m DRM_NOUVEAU -m DRM_XE'
w1 both-m "$on $gpus -m DRM -m DRM_SCHED -m DRM_SCHED_KUNIT_TEST -e CGROUP_DRM -e CGROUP_DMEM" \
  CONFIG_DRM_SCHED=m CONFIG_CGROUP_DRM=y CONFIG_CGROUP_DMEM=y \
  CONFIG_DRM_AMDGPU=m CONFIG_DRM_NOUVEAU=m CONFIG_DRM_XE=m CONFIG_DRM_SCHED_KUNIT_TEST=m \
  -- kernel/cgroup/ "${core[@]}" "${drivers[@]}"
w1 both-y "$on -e DRM_SCHED_KUNIT_TEST -e DRM_NOUVEAU -e CGROUP_DRM -e CGROUP_DMEM" \
  CONFIG_DRM_SCHED=y CONFIG_CGROUP_DRM=y CONFIG_CGROUP_DMEM=y \
  -- kernel/cgroup/ "${core[@]}"
w1 drm-only "$on $gpus -m DRM -e CGROUP_DRM -d CGROUP_DMEM" \
  CONFIG_CGROUP_DRM=y '# CONFIG_CGROUP_DMEM is not set' \
  -- kernel/cgroup/ "${core[@]}" "${drivers[@]}"
w1 dmem-only "$on $gpus -m DRM -d CGROUP_DRM -e CGROUP_DMEM" \
  CONFIG_CGROUP_DMEM=y '# CONFIG_CGROUP_DRM is not set' \
  -- kernel/cgroup/ "${core[@]}" "${drivers[@]}"
w1 no-cgroups "$on $gpus -m DRM -d CGROUPS" \
  '# CONFIG_CGROUPS is not set' \
  -- "${core[@]}" "${drivers[@]}"
