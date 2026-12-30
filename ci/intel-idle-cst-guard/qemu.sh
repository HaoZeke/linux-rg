#!/usr/bin/env bash
# Build QEMU 8.2.2 and install it under PREFIX.
#
#   ci/intel-idle-cst-guard/qemu.sh PREFIX
#
# Stock QEMU 8.2 TCG leaves CPUID leaf 5 EDX at 0. intel_idle then
# returns -ENODEV, because it requires a non-zero MWAIT substate count.
# qemu-mwait-edx.patch sets EDX to 0x10 when the accelerator left it at 0.
# That is one substate in the C1 nibble. It also lets MWAIT run with ECX
# bit 0 set. This QEMU advertises that break flag and otherwise raises
# #GP, and intel_idle sets the bit. A KVM accelerator that already filled
# EDX is left alone. This build does not include KVM. Boot it with -accel tcg.
set -euo pipefail

here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
prefix=$(mkdir -p -- "${1:?usage: ci/intel-idle-cst-guard/qemu.sh PREFIX}" && cd -- "$1" && pwd)
if [[ -x $prefix/bin/qemu-system-x86_64 ]]; then
	"$prefix/bin/qemu-system-x86_64" --version | head -n 1
	exit 0
fi

src=$prefix/src
if [[ ! -f $src/configure ]]; then
	rm -rf -- "$src"
	git clone --depth 1 --branch v8.2.2 https://github.com/qemu/qemu.git "$src"
fi
if ! grep -q 'cpu->mwait.edx = 0x10' "$src/target/i386/cpu.c"; then
	patch -d "$src" -Np1 -F0 <"$here/qemu-mwait-edx.patch"
fi
if [[ ! -f $src/build/build.ninja ]]; then
	(
		cd -- "$src"
		./configure --prefix="$prefix" --target-list=x86_64-softmmu \
			--disable-docs --disable-gtk --disable-sdl --disable-vnc \
			--disable-capstone --disable-libssh --disable-bzip2 \
			--disable-linux-aio --disable-glusterfs --disable-virtfs \
			--disable-libusb --disable-smartcard --disable-spice \
			--disable-opengl --disable-xen --disable-werror \
			--disable-curl --disable-gnutls --disable-nettle \
			--disable-gcrypt --disable-auth-pam --disable-kvm \
			--audio-drv-list= --disable-libnfs --disable-libiscsi
	)
fi
make -C "$src/build" -j"${JOBS:-$(nproc)}"
make -C "$src/build" install
"$prefix/bin/qemu-system-x86_64" --version | head -n 1
