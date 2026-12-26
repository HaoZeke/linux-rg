#!/usr/bin/env bash
# Compiles the files that patch 0096 touches with W=1, with gcc and with clang,
# and with BPF_FAULT and USERFAULTFD on and off. A warning is an error.
#
#   ci/bpf-fault/warnings.sh TREE WORKDIR
set -euo pipefail

usage='usage: ci/bpf-fault/warnings.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}"
work=$(cd -- "$2" && pwd)
objects=(mm/memory.o mm/userfaultfd.o kernel/bpf/syscall.o kernel/bpf/btf.o
  kernel/fork.o fs/proc/task_mmu.o mm/huge_memory.o mm/mremap.o mm/vma.o mm/debug.o)

# check NAME BPF_FAULT USERFAULTFD MAKE-ARGUMENT...
check() {
  local name=$1 fault=$2 uffd=$3 out=$work/$1 want=("${objects[@]}")
  shift 3
  mkdir -p "$out"
  make -C "$tree" O="$out" ARCH=x86 "$@" -s defconfig kvm_guest.config
  {
    grep -v '^CONFIG_\(BPF_FAULT\|USERFAULTFD\)=' "$here/guest.config"
    echo "CONFIG_USERFAULTFD=$uffd"
    echo "CONFIG_BPF_FAULT=$fault"
  } >>"$out/.config"
  make -C "$tree" O="$out" ARCH=x86 "$@" -s olddefconfig
  if [[ $fault == y ]]; then
    want+=(mm/bpf_fault.o)
    grep -qx 'CONFIG_BPF_FAULT=y' "$out/.config"
  else
    if grep '^CONFIG_BPF_FAULT=' "$out/.config"; then exit 1; fi
  fi
  if [[ $uffd == y ]]; then
    grep -qx 'CONFIG_USERFAULTFD=y' "$out/.config"
  else
    if grep '^CONFIG_USERFAULTFD=' "$out/.config"; then exit 1; fi
    mapfile -t want < <(printf '%s\n' "${want[@]}" | grep -vx mm/userfaultfd.o)
  fi
  make -C "$tree" O="$out" ARCH=x86 "$@" -s -j"$(nproc)" prepare
  if ! make -C "$tree" O="$out" ARCH=x86 "$@" -j"$(nproc)" W=1 "${want[@]}" \
    >"$out.log" 2>&1; then
    cat "$out.log"
    exit 1
  fi
  if grep -i 'warning:' "$out.log"; then
    echo "FAIL: $name has warnings" >&2
    exit 1
  fi
  echo "ok: $name, $(grep -c ' CC ' "$out.log") objects without a warning"
}

for compiler in gcc clang; do
  arguments=()
  [[ $compiler == gcc ]] || arguments=(LLVM=1)
  check "$compiler-fault-y-uffd-y" y y "${arguments[@]}"
  check "$compiler-fault-n-uffd-y" n y "${arguments[@]}"
  check "$compiler-fault-n-uffd-n" n n "${arguments[@]}"
done
