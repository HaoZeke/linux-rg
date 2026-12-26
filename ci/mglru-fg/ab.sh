#!/usr/bin/env bash
# Boots a kernel without 0097 and one with it in turn, and compares what
# ci/mglru-fg/init measures.
#
#   ci/mglru-fg/ab.sh OLD_TREE NEW_TREE WORKDIR [ROUNDS]
#
# Prints each run, and then the median and the range of both. Fails when the
# new kernel does not read faster with fewer refaults and major faults, or does
# not get through the cgroups at least twice as fast. The variables of run.sh work here too.
set -euo pipefail

usage='usage: ci/mglru-fg/ab.sh OLD_TREE NEW_TREE WORKDIR [ROUNDS]'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
declare -A tree=([old]=${1:?$usage} [new]=${2:?$usage})
mkdir -p -- "${3:?$usage}"
work=$(cd -- "$3" && pwd)
rounds=${4:-5}
export DISK=$work/disk.img PARTS=${PARTS:-refs,zipf,rotate}

if [[ -z ${BOOT_ONLY:-} ]]; then
  for kernel in old new; do
    BUILD_ONLY=1 "$here/run.sh" "${tree[$kernel]}" "$work/$kernel"
  done
fi

: >"$work/results"
for ((round = 1; round <= rounds; round++)); do
  for kernel in old new; do
    printf '\n##### round %s, %s kernel\n' "$round" "$kernel"
    BOOT_ONLY=1 KERNEL=$kernel "$here/run.sh" "${tree[$kernel]}" "$work/$kernel"
    sed -n "s/^RESULT /$kernel /p" "$work/$kernel/serial.log" >>"$work/results"
  done
done

printf '\n##### the median and the range of %s rounds\n' "$rounds"
awk '
  function sorted(key, out,    n, i, j, t) {
    n = split(values[key], out, " ")
    for (i = 2; i <= n; i++)
      for (j = i; j > 1 && out[j - 1] + 0 > out[j] + 0; j--) {
        t = out[j]; out[j] = out[j - 1]; out[j - 1] = t
      }
    return n
  }
  function text(key,    v, n) {
    n = sorted(key, v)
    middle[key] = n % 2 ? v[(n + 1) / 2] : (v[n / 2] + v[n / 2 + 1]) / 2
    return sprintf("%.6g (%s to %s)", middle[key], v[1], v[n])
  }
  function want(name, sign, factor,    old, new) {
    old = middle["old " name]; new = middle["new " name]
    if (sign == ">" ? new > old * factor : new < old * factor) {
      print "ok    " name
    } else {
      print "FAIL  " name
      failed = 1
    }
  }
  {
    for (i = 3; i <= NF; i++) {
      split($i, part, "=")
      name = $2 " " part[1]
      if (!(name in seen)) { seen[name] = 1; order[++count] = name }
      values[$1 " " name] = values[$1 " " name] " " part[2]
    }
  }
  END {
    for (i = 1; i <= count; i++) {
      name = order[i]
      old = text("old " name); new = text("new " name)
      printf "%-28s old %-34s new %s\n", name, old, new
    }
    print ""
    if ("zipf-read refaults" in seen) {
      want("zipf-read ops_per_second", ">", 1)
      want("zipf-read refaults", "<", 1)
      want("zipf-read io_stall_ms", "<", 1)
      want("zipf-mmap ops_per_second", ">", 1)
      want("zipf-mmap major_faults", "<", 1)
    }
    if ("rotate mean_us" in seen)
      want("rotate writes_per_second", ">", 2)
    exit failed
  }' "$work/results"
