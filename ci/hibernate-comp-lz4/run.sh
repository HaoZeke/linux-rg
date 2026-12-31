#!/usr/bin/env bash
# Boot test_resume and record which compressor wrote the hibernation image.
#
#   ci/hibernate-comp-lz4/run.sh TREE WORKDIR
#   ci/hibernate-comp-lz4/run.sh --selftest
#
# TREE is a Linux tree. The configuration is x86_64 defconfig, guest.config,
# and the compressor lines for COMP. WORKDIR keeps the build and serial.log.
# From the environment:
#
#   COMP     lzo (the base config) or lz4 (the rgx1gen11 overlay)
#   IMAGE    boot this bzImage and do not build
#   ACCEL    kvm when /dev/kvm exists, otherwise tcg
#   CPU      host with kvm, qemu64 with tcg
#   SMP      2
#   MEM      1G
#   TIMEOUT  of the guest, seconds, default 900. A timeout fails the run.
#   LOG      WORKDIR/serial.log
#   BUILD_ONLY  1 does not start the guest
#   BOOT_ONLY   1 takes the kernel that is in WORKDIR, or IMAGE
set -euo pipefail

export KBUILD_BUILD_USER=linux-rg
export KBUILD_BUILD_HOST=archlinux
export SOURCE_DATE_EPOCH=1766880000
export KBUILD_BUILD_TIMESTAMP
KBUILD_BUILD_TIMESTAMP=$(date -Ru -d "@${SOURCE_DATE_EPOCH}")
export KBUILD_BUILD_TIMESTAMP

usage='usage: ci/hibernate-comp-lz4/run.sh TREE WORKDIR'
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
fault='KASAN:|UBSAN:|Oops:|BUG:|INFO: (task|rcu|possible|trying to register non-static key|lockdep is turned off)|\] WARNING:'

die() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

verdict() {
	local log=$1 comp=$2 status=$3 want other line
	case $comp in
	lzo)
		want=lzo
		other=lz4
		;;
	lz4)
		want=lz4
		other=lzo
		;;
	*)
		printf 'FAIL: COMP is lzo or lz4\n' >&2
		return 1
		;;
	esac
	if [[ $status != 0 ]]; then
		printf 'FAIL: qemu exited %s (timeout is 124), see %s\n' "$status" "$log" >&2
		return 1
	fi
	if grep -q -E "$fault" "$log"; then
		grep -n -E -m 1 -A 20 "$fault" "$log" >&2 || true
		printf 'FAIL: the kernel reported a fault, see %s\n' "$log" >&2
		return 1
	fi
	if grep -q '^FAIL' "$log"; then
		printf 'FAIL: a check failed, see %s\n' "$log" >&2
		return 1
	fi
	grep -q 'PM: hibernation: hibernation entry' "$log" || {
		printf 'FAIL: hibernation did not start, see %s\n' "$log" >&2
		return 1
	}
	grep -q "PM: Using [0-9][0-9]* thread(s) for ${want} compression" "$log" || {
		printf 'FAIL: the image was not compressed with %s, see %s\n' "$want" "$log" >&2
		return 1
	}
	if grep -q "PM: Using [0-9][0-9]* thread(s) for ${other} compression" "$log"; then
		printf 'FAIL: the image was also compressed with %s, see %s\n' "$other" "$log" >&2
		return 1
	fi
	grep -q "PM: Using [0-9][0-9]* thread(s) for ${want} decompression" "$log" || {
		printf 'FAIL: the image was not decompressed with %s, see %s\n' "$want" "$log" >&2
		return 1
	}
	grep -q 'PM: Compressing and saving image data' "$log" || {
		printf 'FAIL: the image was not compressed, see %s\n' "$log" >&2
		return 1
	}
	grep -q 'PM: Image saving done' "$log" || {
		printf 'FAIL: the image was not saved, see %s\n' "$log" >&2
		return 1
	}
	grep -q 'PM: Image loading done' "$log" || {
		printf 'FAIL: the image was not loaded, see %s\n' "$log" >&2
		return 1
	}
	grep -q 'PM: hibernation: hibernation exit' "$log" || {
		printf 'FAIL: hibernation did not return, see %s\n' "$log" >&2
		return 1
	}
	grep -q 'PM: Image size after compression: [0-9][0-9]* kbytes' "$log" || {
		printf 'FAIL: the compressed size was not printed, see %s\n' "$log" >&2
		return 1
	}
	grep -qx 'hibernate-comp: state_rc=0' "$log" || {
		printf 'FAIL: test_resume did not return success, see %s\n' "$log" >&2
		return 1
	}
	grep -qx "hibernate-comp: parameter ${want}" "$log" || {
		printf 'FAIL: the default compressor was not %s, see %s\n' "$want" "$log" >&2
		return 1
	}
	grep -qx 'hibernate-comp: init 0 checks failed' "$log" || {
		printf 'FAIL: the guest did not pass, see %s\n' "$log" >&2
		return 1
	}
	line=$(grep -m 1 "PM: Using [0-9][0-9]* thread(s) for ${want} compression" "$log")
	echo "hibernate-comp guest: passed ($line)"
}

selftest() {
	local tmp bad
	tmp=$(mktemp -d)
	sample() {
		local algo=$1 dest=$2
		cat >"$dest" <<EOF
=== the guest
Linux 7.4.0
hibernate-comp: parameter ${algo}
hibernate-comp: swap on
hibernate-comp: disk [test_resume] reboot shutdown
[    1.000000] PM: hibernation: hibernation entry
[    2.000000] PM: Using 1 thread(s) for ${algo} compression
[    2.100000] PM: Compressing and saving image data (100 pages)...
[    3.000000] PM: Image size after compression: 40 kbytes
[    3.100000] PM: Image saving done
[    4.000000] PM: Using 1 thread(s) for ${algo} decompression
[    4.100000] PM: Image loading done
[    5.000000] PM: hibernation: hibernation exit
hibernate-comp: state_rc=0
=== dmesg
hibernate-comp: init 0 checks failed
reboot: Power down
EOF
	}
	sample lzo "$tmp/lzo.log"
	sample lz4 "$tmp/lz4.log"
	verdict "$tmp/lzo.log" lzo 0 >/dev/null
	verdict "$tmp/lz4.log" lz4 0 >/dev/null
	if verdict "$tmp/lzo.log" lz4 0 >/dev/null 2>&1; then
		die 'an LZO image was accepted as LZ4'
	fi
	if verdict "$tmp/lz4.log" lzo 0 >/dev/null 2>&1; then
		die 'an LZ4 image was accepted as LZO'
	fi
	bad=$tmp/both.log
	cp -- "$tmp/lz4.log" "$bad"
	printf '[    2.000000] PM: Using 1 thread(s) for lzo compression\n' >>"$bad"
	if verdict "$bad" lz4 0 >/dev/null 2>&1; then
		die 'a log that compressed with both algorithms was accepted'
	fi
	bad=$tmp/nocompress.log
	sed '/compression/d' "$tmp/lz4.log" >"$bad"
	if verdict "$bad" lz4 0 >/dev/null 2>&1; then
		die 'a log with no compression line was accepted'
	fi
	st=0
	timeout --kill-after=1 1 sleep 30 || st=$?
	[[ $st == 124 ]] || die "timeout returned $st, want 124"
	if verdict "$tmp/lzo.log" lzo "$st" >/dev/null 2>&1; then
		die 'a qemu timeout was accepted'
	fi
	bad=$tmp/oops.log
	cp -- "$tmp/lzo.log" "$bad"
	printf 'Oops: 0000 [#1] SMP\n' >>"$bad"
	if verdict "$bad" lzo 0 >/dev/null 2>&1; then
		die 'an Oops was accepted'
	fi
	# A resume printk that shares the result line is not state_rc=0.
	# The guest drains the UART and prints that line on its own.
	bad=$tmp/joined.log
	sed 's/^hibernate-comp: state_rc=0$/hibernate-comp: state_rc=0[    9.000000] PM: hibernation: leftover/' \
		"$tmp/lzo.log" >"$bad"
	out=$(verdict "$bad" lzo 0 2>&1 || true)
	grep -q 'test_resume did not return success' <<<"$out" ||
		die "a printk on the state_rc line was accepted: $out"
	bad=$tmp/joined-init.log
	sed 's/^hibernate-comp: init 0 checks failed$/hibernate-comp: init 0 checks failed[    1.652587] ata2: found unknown device (class 0)/' \
		"$tmp/lzo.log" >"$bad"
	out=$(verdict "$bad" lzo 0 2>&1 || true)
	grep -q 'the guest did not pass' <<<"$out" ||
		die "a printk on the init line was accepted: $out"
	gcc -O2 -Wall -Wextra -Werror -Wunused -static -o "$tmp/console-drain" \
		"$here/console-drain.c"
	"$tmp/console-drain"
	rm -rf -- "$tmp"
	echo 'hibernate-comp harness selftest: passed'
}

if [[ ${1:-} == --selftest ]]; then
	selftest
	exit 0
fi

tree=$(cd -- "${1:?$usage}" && pwd)
mkdir -p -- "${2:?$usage}/build"
work=$(cd -- "$2" && pwd)
log=${LOG:-$work/serial.log}
comp=${COMP:-}

case $comp in
lzo | lz4) ;;
*) die "COMP is lzo or lz4" ;;
esac

for tool in busybox qemu-system-x86_64 cpio timeout gcc; do
	command -v "$tool" >/dev/null || die "$tool is missing"
done

if [[ -z ${ACCEL:-} ]]; then
	if [[ -c /dev/kvm ]]; then
		ACCEL=kvm
	else
		ACCEL=tcg
	fi
fi
case $ACCEL in
kvm | tcg) ;;
*) die "ACCEL is kvm or tcg" ;;
esac
if [[ -z ${CPU:-} ]]; then
	if [[ $ACCEL == kvm ]]; then
		CPU=host
	else
		CPU=qemu64
	fi
fi

kmake() {
	make -C "$tree" O="$work/build" ARCH=x86 -s -j"$(nproc)" "$@"
}

pins() {
	case $comp in
	lzo)
		printf '%s\n' \
			'CONFIG_HIBERNATION_COMP_LZO=y' \
			'# CONFIG_HIBERNATION_COMP_LZ4 is not set' \
			'CONFIG_HIBERNATION_DEF_COMP="lzo"'
		;;
	lz4)
		printf '%s\n' \
			'CONFIG_HIBERNATION_COMP_LZ4=y' \
			'# CONFIG_HIBERNATION_COMP_LZO is not set' \
			'CONFIG_HIBERNATION_DEF_COMP="lz4"'
		;;
	esac
}

build() {
	local config=$work/build/.config dropped
	mkdir -p -- "$work/build"
	kmake defconfig
	cat -- "$here/guest.config" >>"$config"
	pins >>"$config"
	kmake olddefconfig
	dropped=$(grep '^CONFIG_' "$here/guest.config" | grep -vxFf "$config" || true)
	[[ -z $dropped ]] || die "these options did not survive olddefconfig: $dropped"
	while IFS= read -r line; do
		grep -qxF -- "$line" "$config" || die "olddefconfig dropped $line"
	done < <(pins)
	grep -qx 'CONFIG_HIBERNATION=y' "$config" || die 'hibernation is off'
	grep -qx 'CONFIG_SWAP=y' "$config" || die 'swap is off'
	grep -qx 'CONFIG_VIRTIO_BLK=y' "$config" || die 'virtio-blk is off'
	grep -qx 'CONFIG_CRYPTO_LZO=y' "$config" || die 'CRYPTO_LZO is not built in'
	grep -qx 'CONFIG_CRYPTO_LZ4=y' "$config" || die 'CRYPTO_LZ4 is not built in'
	kmake bzImage
}

pack() {
	local name stage=$work/stage
	rm -rf -- "$stage"
	mkdir -p "$stage"/{bin,dev,proc,sys,tmp}
	for name in $(busybox --list); do
		ln -s busybox "$stage/bin/$name"
	done
	install "$(command -v busybox)" "$stage/bin/busybox"
	gcc -O2 -Wall -Wextra -Werror -Wunused -static -o "$stage/bin/console-drain" \
		"$here/console-drain.c"
	install "$here/init" "$stage/init"
	chmod 755 "$stage/init"
	(cd "$stage" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1) >"$work/initramfs.gz"
}

boot() {
	local append image accel cpu status=0 swap
	append="earlyprintk=serial,ttyS0,115200 console=ttyS0,115200"
	append+=" ignore_loglevel no_console_suspend"
	append+=" panic=1 oops=panic loglevel=7 tsc=reliable mitigations=off"
	accel=$ACCEL
	cpu=$CPU
	if [[ $accel == tcg ]]; then
		accel='tcg,thread=multi'
	fi
	if [[ -n ${IMAGE:-} ]]; then
		image=$IMAGE
	else
		image=$work/build/arch/x86/boot/bzImage
	fi
	[[ -f $image ]] || die "no kernel $image"
	swap=$work/swap.img
	if [[ ! -s $swap ]]; then
		truncate -s 2G "$swap"
	fi
	: >"$work/serial.raw"
	timeout --kill-after=20 "${TIMEOUT:-900}" qemu-system-x86_64 \
		-accel "$accel" -cpu "$cpu" -smp "${SMP:-2}" -m "${MEM:-1G}" \
		-display none -monitor none -no-reboot -nic none \
		-serial "file:$work/serial.raw" \
		-kernel "$image" -initrd "$work/initramfs.gz" \
		-append "$append" \
		-drive file="$swap",format=raw,if=virtio,index=0 || status=$?
	tr -d '\r' <"$work/serial.raw" >"$log"
	rm -f -- "$work/serial.raw"
	return "$status"
}

if [[ -z ${IMAGE:-} && -z ${BOOT_ONLY:-} ]]; then
	build
fi
[[ -z ${BUILD_ONLY:-} ]] || exit 0
pack
boot_status=0
boot || boot_status=$?
if [[ -f $log ]]; then
	sed -n '/^=== the guest/,$p' "$log"
fi
verdict "$log" "$comp" "$boot_status"
