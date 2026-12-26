#!/usr/bin/env bash
# Compile the qdisc objects the deficit-refill series touches, with W=1.
#
#   ci/fq-deficit/w1.sh TREE WORKDIR
#
# GCC, then LLVM=1. A warning in the compiler log fails the run.
set -euo pipefail

usage='usage: ci/fq-deficit/w1.sh TREE WORKDIR'
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}"
work=$(cd -- "$2" && pwd)
objs=(
  net/sched/sch_fq.o
  net/sched/sch_fq_codel.o
  net/sched/sch_fq_pie.o
  net/sched/sch_sfq.o
  net/sched/sch_drr.o
)

die() {
  printf 'FAIL: %s\n' "$1" >&2
  exit 1
}

one() {
  local cc=$1 odir llvm=() log obj
  odir=$work/$cc
  log=$work/$cc.log
  case $cc in
    gcc) ;;
    llvm) llvm=(LLVM=1) ;;
    *) die "unknown compiler $cc" ;;
  esac
  mkdir -p "$odir"
  if [[ ! -f $odir/.config ]]; then
    make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" -j"$(nproc)" defconfig
  fi
  "$tree/scripts/config" --file "$odir/.config" \
    -e NET_SCHED -e NET_SCH_FQ -e NET_SCH_FQ_CODEL -e NET_SCH_PIE \
    -e NET_SCH_FQ_PIE -e NET_SCH_SFQ -e NET_SCH_DRR
  make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" olddefconfig
  for obj in CONFIG_NET_SCH_FQ CONFIG_NET_SCH_FQ_CODEL CONFIG_NET_SCH_FQ_PIE \
             CONFIG_NET_SCH_SFQ CONFIG_NET_SCH_DRR; do
    grep -q "^${obj}=y$" "$odir/.config" || die "$cc left $obj unset"
  done
  : >"$log"
  rm -f "$odir/net/sched/sch_fq.o" \
    "$odir/net/sched/sch_fq_codel.o" \
    "$odir/net/sched/sch_fq_pie.o" \
    "$odir/net/sched/sch_sfq.o" \
    "$odir/net/sched/sch_drr.o"
  make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" W=1 -j"$(nproc)" \
    "${objs[@]}" >"$log" 2>&1 || {
      cat "$log"
      die "$cc did not compile"
    }
  if grep -i -n 'warning:' "$log"; then
    die "$cc has a warning, see $log"
  fi
  for obj in sch_fq.o sch_fq_codel.o sch_fq_pie.o sch_sfq.o sch_drr.o; do
    [[ -f $odir/net/sched/$obj ]] || die "$cc did not produce $obj"
  done
  echo "ok: $cc has no warning"
}

for cc in gcc llvm; do
  one "$cc"
done
echo 'fq-deficit W=1: passed'
