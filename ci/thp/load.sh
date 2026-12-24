#!/usr/bin/env bash
# Run EESSI programs for the transparent huge pages study.
#
#   load.sh gromacs [STEPS]            11664 atoms of water on all CPUs
#   load.sh scipy import|warm|sparse|fft|pandas
#   load.sh glibc                      print EESSI glibc version and tunable
#
# Set THP_GLIBC_HUGETLB=1 to pass GLIBC_TUNABLES=glibc.malloc.hugetlb=1 to the
# target binary; otherwise GLIBC_TUNABLES is cleared for the target binary.
set -eo pipefail

here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
eessi=/cvmfs/software.eessi.io/versions/2025.06
water=${XDG_CACHE_HOME:-$HOME/.cache}/linux-rg/water

load_module() {
  if [[ ! -r $eessi/init/lmod/bash ]]; then
    echo "$eessi is not mounted" >&2
    exit 1
  fi
  # Redirect lmod chatter to stderr so stdout carries only workload JSON.
  # shellcheck disable=SC1091
  source "$eessi/init/lmod/bash" >&2 || true
  module load "$1" >&2
}

run_exec() {
  if [[ ${THP_GLIBC_HUGETLB:-0} == 1 ]]; then
    exec env GLIBC_TUNABLES=glibc.malloc.hugetlb=1 "$@"
  else
    exec env -u GLIBC_TUNABLES "$@"
  fi
}

prepare_water() {
  mkdir -p "$water"
  cd "$water"
  # Copies of an equilibrated SPC216 box tile cleanly from the first step.
  gmx genconf -f "$EBROOTGROMACS/share/gromacs/top/spc216.gro" -nbox 3 3 2 -o conf.gro >&2
  cat >topol.top <<TOP
#include "oplsaa.ff/forcefield.itp"
#include "oplsaa.ff/spc.itp"
[ system ]
water
[ molecules ]
SOL $(($(sed -n 2p conf.gro) / 3))
TOP
  cat >grompp.mdp <<MDP
dt         = 0.002
nstlist    = 20
coulombtype = PME
tcoupl     = V-rescale
tc-grps    = System
tau-t      = 0.1
ref-t      = 300
gen-vel    = yes
gen-temp   = 300
gen-seed   = 1
MDP
  gmx grompp -f grompp.mdp -c conf.gro -p topol.top -o topol.tpr >&2
}

case ${1:-} in
gromacs)
  load_module GROMACS/2026.2-foss-2025b
  [[ -s $water/topol.tpr ]] || (prepare_water)
  workdir=${THP_WORKDIR:-}
  if [[ -n $workdir ]]; then
    cd "$workdir"
    run_exec gmx mdrun -s "$water/topol.tpr" -nsteps "${2:-2500}" \
      -ntmpi 1 -ntomp "$(nproc)" -pin off -noconfout
  else
    written=$(mktemp -d)
    trap 'rm -rf -- "$written"' EXIT
    cd "$written"
    if [[ ${THP_GLIBC_HUGETLB:-0} == 1 ]]; then
      env GLIBC_TUNABLES=glibc.malloc.hugetlb=1 \
        gmx mdrun -s "$water/topol.tpr" -nsteps "${2:-2500}" \
        -ntmpi 1 -ntomp "$(nproc)" -pin off -noconfout
    else
      env -u GLIBC_TUNABLES \
        gmx mdrun -s "$water/topol.tpr" -nsteps "${2:-2500}" \
        -ntmpi 1 -ntomp "$(nproc)" -pin off -noconfout
    fi
  fi
  ;;
scipy)
  load_module SciPy-bundle/2025.07-gfbf-2025b
  case ${2:-} in
  import)
    run_exec python -c 'import scipy.stats, pandas'
    ;;
  warm|sparse|fft|pandas)
    run_exec python "$here/workloads.py" "$2"
    ;;
  *)
    echo "usage: load.sh scipy import|warm|sparse|fft|pandas" >&2
    exit 2
    ;;
  esac
  ;;
glibc)
  ldso=""
  for cand in \
    "$eessi/compat/linux/x86_64/lib64/ld-linux-x86-64.so.2" \
    "$eessi/compat/linux/x86_64/lib/ld-linux-x86-64.so.2" \
    "$eessi/compat/linux/x86_64/usr/lib64/ld-linux-x86-64.so.2"; do
    if [[ -x $cand ]]; then
      ldso=$cand
      break
    fi
  done
  if [[ -z $ldso ]]; then
    echo "unknown"
    exit 0
  fi
  ver=$("$ldso" --version | head -n1)
  if [[ ${THP_GLIBC_HUGETLB:-0} == 1 ]]; then
    tun=$(env GLIBC_TUNABLES=glibc.malloc.hugetlb=1 "$ldso" --list-tunables 2>/dev/null | grep '^glibc\.malloc\.hugetlb:' || true)
  else
    tun=$(env -u GLIBC_TUNABLES "$ldso" --list-tunables 2>/dev/null | grep '^glibc\.malloc\.hugetlb:' || true)
  fi
  printf '%s; %s\n' "$ver" "${tun:-tunable unavailable}"
  ;;
*)
  sed -n '4,6s/^# *//p' "${BASH_SOURCE[0]}" >&2
  exit 2
  ;;
esac
