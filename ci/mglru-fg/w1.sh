#!/usr/bin/env bash
# Compiles what 0097 touches with W=1, for GCC and Clang and for the options
# that its code depends on. Fails when there is a warning.
#
#   ci/mglru-fg/w1.sh TREE WORKDIR
set -euo pipefail

usage='usage: ci/mglru-fg/w1.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}"
work=$(cd -- "$2" && pwd)
failed=0

# compile NAME COMPILER OPTION... takes the options of scripts/config.
compile() {
  local name=$1 llvm=() build=$work/$1 option warnings status=0
  [[ $2 != clang ]] || llvm=(LLVM=1)
  shift 2
  mkdir -p "$build"
  make -C "$tree" O="$build" ARCH=x86 "${llvm[@]}" -s defconfig kvm_guest.config
  cat -- "$here/guest.config" >>"$build/.config"
  "$tree/scripts/config" --file "$build/.config" -e EROFS_FS -e EROFS_FS_ZIP \
    -e BTRFS_FS -e DAMON -e DAMON_PADDR -e DAMON_VADDR -e LRU_GEN_STATS "$@"
  make -C "$tree" O="$build" ARCH=x86 "${llvm[@]}" -s olddefconfig
  while (($#)); do
    option=CONFIG_$2
    case $1 in
      -e) grep -qx "$option=y" "$build/.config" ;;
      -d) ! grep -q "^$option=" "$build/.config" ;;
    esac || { echo "FAIL: $name: $1 $2 did not survive olddefconfig"; failed=1; }
    shift 2
  done
  make -C "$tree" O="$build" ARCH=x86 "${llvm[@]}" W=1 -j"$(nproc)" \
    mm/ kernel/bounds.o fs/proc/ fs/erofs/ fs/btrfs/compression.o \
    >"$build/w1.log" 2>&1 || status=$?
  grep -q 'CC .*mm/vmscan.o' "$build/w1.log" || status=1
  warnings=$(grep -ci 'warning:' "$build/w1.log" || true)
  printf '%-16s exit status %s, %s files, %s warnings\n' "$name" "$status" \
    "$(grep -c ' CC ' "$build/w1.log" || true)" "$warnings"
  if ((status || warnings)); then
    grep -iE -A 8 'warning:|error:' "$build/w1.log" || true
    failed=1
  fi
}

compile gcc gcc -e LRU_GEN -e MEMCG
compile clang clang -e LRU_GEN -e MEMCG
compile gcc-debug-vm gcc -e DEBUG_VM
compile gcc-no-lru-gen gcc -d LRU_GEN
compile clang-no-lru-gen clang -d LRU_GEN
compile gcc-no-memcg gcc -d MEMCG
compile clang-no-memcg clang -d MEMCG
compile gcc-small gcc -d MEMCG -d LRU_GEN -d TRANSPARENT_HUGEPAGE -d SMP
exit "$failed"
