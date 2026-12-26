#!/usr/bin/env bash
# Boot a guest with eight CPUs from a WORKDIR of build.sh and print its report.
#
#   ci/hybrid-eas/boot.sh WORKDIR LOG smt|nosmt [KERNEL ARGUMENT]...
#
# CPUs 4 to 7 are E-cores. CPUs 0 to 3 are two P-cores with two threads each,
# or with nosmt four P-cores. ACCEL (kvm) and TIMEOUT (300 seconds) come from
# the environment.
set -euo pipefail
export LC_ALL=C

usage='usage: ci/hybrid-eas/boot.sh WORKDIR LOG smt|nosmt [KERNEL ARGUMENT]...'
work=${1:?$usage}
log=${2:?$usage}
cores=${3:?$usage}
shift 3
fault='\] WARNING:|BUG:|KASAN:|UBSAN:|Oops|INFO: (task|rcu)|Call Trace:'

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

case $cores in
smt)
	# An E-core has one thread, so its second place stays empty.
	smp=(-smp "cpus=1,maxcpus=12,sockets=1,dies=1,cores=6,threads=2")
	for place in 0,1 1,0 1,1 2,0 3,0 4,0 5,0; do
		smp+=(-device "max-x86_64-cpu,socket-id=0,die-id=0,core-id=${place%,*},thread-id=${place#*,}")
	done
	;;
nosmt)
	smp=(-smp "cpus=8,sockets=1,cores=8,threads=1")
	;;
*)
	die "$usage"
	;;
esac

status=0
: >"$log.raw"
timeout --kill-after=10 "${TIMEOUT:-300}" qemu-system-x86_64 \
	-accel "${ACCEL:-kvm}" -cpu max,vendor=GenuineIntel,family=6,model=154,stepping=3 \
	"${smp[@]}" -m 2G \
	-display none -monitor none -no-reboot -nic none -serial "file:$log.raw" \
	-kernel "$work/build/arch/x86/boot/bzImage" -initrd "$work/initramfs.gz" \
	-append "console=ttyS0 panic=1 oops=panic loglevel=5 sched_verbose possible_cpus=8 mock_hybrid_ecpus=4-7 $*" ||
	status=$?
tr -d '\r' <"$log.raw" >"$log"
rm -- "$log.raw"
grep '^he:' "$log" || true

if grep -qE "$fault" "$log"; then
	grep -nE -m 1 -A 40 "$fault" "$log" >&2
	die "the kernel reported a fault, see $log"
fi
if grep -q '^he: FAIL' "$log" || ! grep -qx 'he: done' "$log"; then
	die "the guest did not finish (QEMU status $status), see $log"
fi
