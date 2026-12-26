#!/usr/bin/env bash
# Boot the series on a mocked hybrid processor, without and with
# intel_pstate.hybrid_eas_smt=1, and check when EAS runs and where the wakeups
# go. The latencies are printed and not checked: a busy host moves them.
#
#   ci/hybrid-eas/run.sh TREE WORKDIR SRCDEST
#
# The arguments are those of build.sh, the environment is that of boot.sh.
set -euo pipefail
export LC_ALL=C

usage='usage: ci/hybrid-eas/run.sh TREE WORKDIR SRCDEST'
tree=${1:?$usage}
work=${2:?$usage}
srcdest=${3:?$usage}
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

# expect LOG TEXT: a line of the report has TEXT.
expect() {
	grep '^he:' "$work/$1" | grep -qF -- "$2" || die "$1 lacks: $2"
}

# check LOG LABEL FIELD MINIMUM: a percentage of a measurement.
check() {
	awk -v label="$2" -v field="$3" -v minimum="$4" '
		$2 == "bench" && $3 == label {
			for (i = 4; i < NF; i++)
				if ($i == field && $(i + 1) >= minimum)
					ok = 1
		}
		END { exit !ok }' "$work/$1" || die "$1: $3 of $2 is below $4"
}

boot() {
	printf '=== %s\n' "$1"
	"$here/boot.sh" "$work" "$work/serial-$1.log" "${@:2}"
}

"$here/build.sh" "$tree" "$work" "$srcdest"

# The files of the patch have no warning with W=1.
src=$(printf '%s\n' "$work/replay"/linux-*)
objects=(kernel/sched/fair.o kernel/sched/build_utility.o drivers/cpufreq/intel_pstate.o)
rm -f -- "${objects[@]/#/$work/build/}"
make -C "$src" O="$work/build" ARCH=x86 -s -j"$(nproc)" W=1 "${objects[@]}" 2>&1 | tee "$work/w1.log"
[[ ! -s $work/w1.log ]] || die 'make W=1 printed warnings'
echo "ok: make W=1 ${objects[*]} printed nothing"

boot smt-default smt
expect serial-smt-default.log 'hybrid_eas_smt N'
expect serial-smt-default.log 'state boot mode active driver intel_pstate governor powersave eas off'

schedutil=(intel_pstate=passive cpufreq.default_governor=schedutil)
boot nosmt-default nosmt "${schedutil[@]}"
expect serial-nosmt-default.log 'state boot mode passive driver intel_cpufreq governor schedutil eas on'

boot smt smt intel_pstate.hybrid_eas_smt=1 he_modes=1
expect serial-smt.log 'smt 1 siblings 0-1 0-1 2-3 2-3 4 5 6 7'
expect serial-smt.log 'capacity 1024 1024 1024 1024 632 632 632 632'
expect serial-smt.log 'state boot mode active driver intel_pstate governor powersave eas on'
expect serial-smt.log 'state active mode active driver intel_pstate governor powersave eas on'
expect serial-smt.log 'state performance mode passive driver intel_cpufreq governor performance eas off'
expect serial-smt.log 'state schedutil mode passive driver intel_cpufreq governor schedutil eas on'

boot nosmt nosmt intel_pstate.hybrid_eas_smt=1 "${schedutil[@]}"
expect serial-nosmt.log 'state boot mode passive driver intel_cpufreq governor schedutil eas on'

for log in serial-smt.log serial-nosmt.log; do
	check "$log" wakeup idle_hit_pct 95
	check "$log" wakeup background_ecore_pct 90
done
echo 'ok: hybrid_eas_smt=1 starts EAS with SMT and without schedutil, wakes the chain on idle CPUs and keeps the background on E-cores'
