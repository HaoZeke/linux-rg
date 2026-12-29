#!/usr/bin/env bash
# Compile fs/btrfs/ioctl.c with W=1, generic KASAN and lockdep.
#
#   ci/btrfs-subvol-wait/w1.sh TREE WORKDIR
#
# GCC, then LLVM=1, unless W1_CC is gcc or llvm. The configuration is
# defconfig plus guest.config. The compile is a pipeline under pipefail.
# A non-zero compiler status fails the run, and so does a line that
# contains warning: or error:. CONFIG_WERROR prints a warning as error:,
# so both words are checked.
#
# W1_STUB_CMD runs that command instead of make. The selftest uses it.
set -euo pipefail

usage='usage: ci/btrfs-subvol-wait/w1.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}"
work=$(cd -- "$2" && pwd)

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

compile_log() {
	local log=$1
	local -a pipe_status
	shift
	set +e
	set -o pipefail
	"$@" 2>&1 | tee "$log"
	pipe_status=("${PIPESTATUS[@]}")
	set -e
	[[ ${pipe_status[1]:-1} -eq 0 ]] || die "could not record the compiler log $log"
	[[ ${pipe_status[0]:-1} -eq 0 ]] ||
		die "W=1 compile exited ${pipe_status[0]}, see $log"
	if grep -n -i -E 'warning:|error:' "$log"; then
		die "W=1 reported a diagnostic, see $log"
	fi
}

if [[ -n ${W1_STUB_CMD:-} ]]; then
	compile_log "$work/stub.log" bash -c "$W1_STUB_CMD"
	echo 'btrfs-subvol-wait W=1: passed'
	exit 0
fi

case ${W1_CC:-both} in
both) compilers=(gcc llvm) ;;
gcc | llvm) compilers=("$W1_CC") ;;
*) die "W1_CC is gcc, llvm, or both" ;;
esac

one() {
	local cc=$1 odir llvm=() log dropped config
	odir=$work/$cc
	log=$work/$cc.log
	config=$odir/.config
	case $cc in
	gcc) ;;
	llvm) llvm=(LLVM=1) ;;
	*) die "unknown compiler $cc" ;;
	esac
	mkdir -p "$odir"
	if [[ ! -f $config ]]; then
		make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" -j"$(nproc)" defconfig
		cat -- "$here/guest.config" >>"$config"
		make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" olddefconfig
	fi
	dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$config" || true)
	[[ -z $dropped ]] || die "$cc dropped options: $dropped"
	grep -qx 'CONFIG_BTRFS_FS=y' "$config" || die "$cc left CONFIG_BTRFS_FS unset"
	grep -qx 'CONFIG_KASAN_GENERIC=y' "$config" || die "$cc left generic KASAN unset"
	grep -qx 'CONFIG_PROVE_LOCKING=y' "$config" || die "$cc left lockdep unset"
	rm -f "$odir/fs/btrfs/ioctl.o"
	compile_log "$log" make -C "$tree" O="$odir" ARCH=x86 "${llvm[@]}" W=1 -j"$(nproc)" \
		fs/btrfs/ioctl.o
	grep -q 'fs/btrfs/ioctl.o' "$log" || die "$cc did not compile ioctl.o, see $log"
	grep -q 'fsanitize=kernel-address' "$odir/fs/btrfs/.ioctl.o.cmd" ||
		die "$cc did not compile with KASAN, see $odir/fs/btrfs/.ioctl.o.cmd"
	[[ -f $odir/fs/btrfs/ioctl.o ]] || die "$cc did not produce ioctl.o"
	echo "ok: $cc has no warning"
}

for cc in "${compilers[@]}"; do
	one "$cc"
done
echo 'btrfs-subvol-wait W=1: passed'
