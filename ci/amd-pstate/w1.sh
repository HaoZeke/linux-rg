#!/usr/bin/env bash
# Compile the amd-pstate objects with W=1.
#
#   ci/amd-pstate/w1.sh TREE WORKDIR
#
# GCC and LLVM=1. CONFIG_X86_AMD_PSTATE=y with the unit test built in and as
# a module, then CONFIG_X86_AMD_PSTATE=n. SCHED_MC_PRIO selects the driver, so
# that select is turned off before the n case. The unit test depends on the
# driver, so olddefconfig turns it off and there is no object to compile. A
# warning in the compiler log fails the run.
set -euo pipefail

usage='usage: ci/amd-pstate/w1.sh TREE WORKDIR'
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}"
work=$(cd -- "$2" && pwd)

die() {
  printf 'FAIL: %s\n' "$1" >&2
  exit 1
}

value_of() {
  local file=$1 key=$2 line
  line=$(grep -E "^CONFIG_${key}=|^# CONFIG_${key} is not set" "$file" || true)
  printf '%s\n' "$line"
}

one() {
  local cc=$1 mode=$2 odir llvm=() log pstate ut
  odir=$work/$cc
  log=$work/$cc-$mode.log
  case $cc in
    gcc) ;;
    llvm) llvm=(LLVM=1) ;;
    *) die "unknown compiler $cc" ;;
  esac
  mkdir -p "$odir"
  if [[ ! -f $odir/.config ]]; then
    make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" -j"$(nproc)" defconfig
  fi
  case $mode in
    yy)
      "$tree/scripts/config" --file "$odir/.config" -e X86_AMD_PSTATE -e X86_AMD_PSTATE_UT
      pstate=y
      ut=y
      ;;
    ym)
      "$tree/scripts/config" --file "$odir/.config" -e X86_AMD_PSTATE --set-val X86_AMD_PSTATE_UT m -e MODULES
      pstate=y
      ut=m
      ;;
    n)
      # SCHED_MC_PRIO selects X86_AMD_PSTATE whenever ACPI and CPU_SUP_AMD
      # are on, which they are in defconfig. Disable the select, turn the
      # driver off, and ask for the unit test. olddefconfig drops the test.
      "$tree/scripts/config" --file "$odir/.config" \
        -d SCHED_MC_PRIO -d X86_AMD_PSTATE -e X86_AMD_PSTATE_UT
      pstate=n
      ut=n
      ;;
    *) die "unknown mode $mode" ;;
  esac
  make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" olddefconfig
  printf 'config %s %s pstate=%s ut=%s\n' "$cc" "$mode" \
    "$(value_of "$odir/.config" X86_AMD_PSTATE)" \
    "$(value_of "$odir/.config" X86_AMD_PSTATE_UT)"
  if [[ $pstate == y ]]; then
    grep -q '^CONFIG_X86_AMD_PSTATE=y$' "$odir/.config" || die "$cc $mode left PSTATE off"
    grep -q "^CONFIG_X86_AMD_PSTATE_UT=$ut$" "$odir/.config" || die "$cc $mode left UT as $(value_of "$odir/.config" X86_AMD_PSTATE_UT)"
  else
    grep -q '^CONFIG_X86_AMD_PSTATE=y$' "$odir/.config" && die "$cc n kept PSTATE"
    if grep -q '^CONFIG_X86_AMD_PSTATE_UT=[ym]$' "$odir/.config"; then
      die "$cc n kept the unit test, which depends on X86_AMD_PSTATE"
    fi
    echo "ok: $cc PSTATE=n builds no amd-pstate object (unit test depends on the driver)"
    return 0
  fi
  : >"$log"
  # amd_pstate.o is the link of the two units. W=1 has to compile the units.
  # Drop stale objects so the log shows this compile. The directory appears
  # on the first build.
  if [[ -d $odir/drivers/cpufreq ]]; then
    rm -f "$odir/drivers/cpufreq/amd-pstate.o" \
      "$odir/drivers/cpufreq/amd-pstate-trace.o" \
      "$odir/drivers/cpufreq/amd-pstate-ut.o"
  fi
  make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" W=1 -j"$(nproc)" \
    drivers/cpufreq/amd-pstate.o \
    drivers/cpufreq/amd-pstate-trace.o \
    drivers/cpufreq/amd-pstate-ut.o >"$log" 2>&1 || {
      cat "$log"
      die "$cc $mode did not compile"
    }
  if grep -i -n 'warning:' "$log"; then
    die "$cc $mode has a warning, see $log"
  fi
  grep -q 'amd-pstate' "$log" || die "$cc $mode did not compile amd-pstate"
  echo "ok: $cc $mode has no warning"
}

for cc in gcc llvm; do
  one "$cc" yy
  one "$cc" ym
  one "$cc" n
done
echo 'amd-pstate W=1: passed'
