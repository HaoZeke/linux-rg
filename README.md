# linux-rg

`linux-rg` is an Arch Linux kernel package for four machines. It uses Arch's
`linux` packaging and installs next to it as `linux-rg` and `linux-rg-headers`.
`PKGBUILD` is the source for the version and the patch list. This page does
not repeat the version number.

## Machines

| Profile | Machine |
| --- | --- |
| rgx1gen11 | ThinkPad X1 Carbon Gen 11, Intel i7-1365U, Iris Xe |
| rglat5340 | Dell Latitude 5340, Intel i5-1345U, Iris Xe |
| rgSURFLat | Dell Latitude 7430, Intel Alder Lake-U, Iris Xe |
| rgam5terra | Fractal Terra, Ryzen 9 9950X, NVIDIA RTX 5070 |

Hardware, drivers, targets, and boot safety: `docs/rgx1gen11.org`,
`docs/rglat5340.org`, `docs/rgSURFLat.org`, `docs/rgam5terra.org`.

## How this differs from Arch's kernel

`prepare()` starts from Arch's `config.x86_64`, applies the numbered patches
below, and then applies one overlay. `LINUX_RG_PROFILE` selects the overlay.
The default profile is `rgx1gen11`. Every profile gets the same patches. The
kernel builds ddcci and v4l2loopback in its own tree, so the package installs
`/etc/dkms/MODULE.conf` files that keep dkms from building them a second time.

When `<profile>.lsmod` exists, `localmodconfig` runs first
(`LINUX_RG_LOCALMODCONFIG=0` skips it). The three laptop profiles then refuse
the build if the module count exceeds 1500, unless `LINUX_RG_MODULE_BUDGET`
is set higher. `rgam5terra` has no snapshot in the tree and no module cap.

The overlays share PSI, MGLRU, zswap (zstd, on), DAMON, BORE, sched_ext, ASA,
BFQ, modular ADIOS (not the default), and fq. `rgx1gen11`, `rgSURFLat`, and
`rgam5terra` build BBRv3 in and select it. `rglat5340` builds BBRv3 as a
module and selects cubic. `rgam5terra` leaves PCIe ASPM supersave off and
turns the Intel iGPU and iwlwifi options off. The desktop GPU driver is the
out-of-tree open NVIDIA module, not a patch in this tree.

Patch decisions: `docs/patches.org`. Measurements and papers:
`docs/literature.org`. Scheduler userspace: `docs/scheduler-userspace.org`.

## Patches

`scripts/linux-rg-patch-table` prints the table from the patch headers in
`PKGBUILD` order. `scripts/linux-rg-patch-table --check` exits 1 when this
block does not match.

<!-- linux-rg-patch-table:begin -->
| Number | What it does | Origin |
| --- | --- | --- |
| 0001 | sched/bore: BORE 7.0.6 for Linux 7.3.10 | Masahito Suzuki <firelzrd@gmail.com>: The stable release from https://github.com/firelzrd/bore-scheduler, commit 84da188d86c5, file patches/stable/0001-linux7.3.10-bore-7.0.6.patch. |
| 0003 | tcp/bbr3: add BBRv3 congestion control | Oleksandr Natalenko <oleksandr@natalenko.name>: [ naim: Split bbr3 into its own module ] commit 8cf22fefe701 |
| 0005 | media: add v4l2loopback 0.15.4 | IOhannes m zmoelnig <zmoelnig@iem.at>: The loopback video device of https://github.com/v4l2loopback/v4l2loopback at release 0.15.4, built as part of the media core. commit 0f9ee86760b7 |
| 0006 | ddcci: add the DDC/CI bus and monitor backlight 0.4.5 | Christoph Grenz <christophg+gitorious@grenz-bonn.de>: The bus driver and the backlight driver of https://gitlab.com/ddcci-driver-linux/ddcci-driver-linux at the commit above, built as part of the kernel. commit bbb7553373f8 |
| 0007 | block: try the scheduler lock on a bio merge | Peter Jung <admin@ptr1337.dev>: BFQ and mq-deadline take the scheduler lock from the bio merge path after the plug merge has already run. commit 030fce5a46c2 |
| 0008 | block: add the ADIOS I/O scheduler 3.3.0 | Masahito Suzuki <firelzrd@gmail.com>: Add the Adaptive Deadline I/O scheduler as a module option (the package does not select it as the default). commit 8117e935197f |
| 0009 | sched: recommend a sched_ext scheduler from workload samples | linux-rg <linux-rg@local>: The router samples PSI, run-queue depth, context switches and interrupt time of the machine or of one cgroup, votes over a window of samples with Algorithm 1 of arXiv:2511.11628 and publishes the name of the sched_ext scheduler that fits. |
| 0013 | sched/fair: take the desktop migration cost from CachyOS | linux-rg <linux-rg@local>: 400000 ns instead of 500000, the value of the CachyOS desktop kernels (CachyOS/linux commit 20b5544262ae, branches 7.3/cachy and 7.4/cachy). |
| 0016 | cpuidle: Prefer teo over menu governor | Christian Loehle <christian.loehle@arm.com>: Since menu no longer has the interactivity boost teo works better overall, so make it the default. commit aab6fa965088 |
| 0018 | mm: Add working set protection for anon and clean file pages | Masahito S <firelzrd@gmail.com>: sysctl vm.workingset_protection=1 by default. commit 402e95655a78 |
| 0035 | tcp_bbrrg: BBRv3 tuned for the linux-rg workflow | linux-rg <linux-rg@local>: A congestion control module derived from tcp_bbr3.c of 0003: |
<!-- linux-rg-patch-table:end -->

## Build one profile

```sh
LINUX_RG_PROFILE=rgx1gen11 makepkg -s
```

Use `rglat5340`, `rgSURFLat`, or `rgam5terra` for the other machines.

## Install beside the distribution kernel, and go back

Keep the distribution `linux` package installed. Install the built packages
with `pacman -U`. Leave the stock boot entry in place and default until the
new entry has booted.

On rgx1gen11, `scripts/rgx1gen11-install-refind-root` adds an rEFInd stanza
after the stock entry and writes a linux-rg initramfs whose early modules
are `nvme` and `i915`. The dry-run stops unless the running machine is that
laptop: encrypted btrfs on `/dev/mapper/luks`, and the stock rEFInd line
carrying `cryptdevice=`, `root=/dev/mapper/luks`, `rootflags=subvol=@`,
`resume=`, `resume_offset=`, `i915`, and `pcie_aspm.policy=powersave`. It stops
as well when `/boot` has no room for the new kernel and initramfs, or when
`/etc/vconsole.conf` sets no `KEYMAP`. It prints the keymap, because the disk
passphrase is typed on that layout. The installer also enables the hibernate
image cap of 8 GiB. It takes the newest package from the checkout or from
`~/.local/share/rg-kernel/artifacts/linux-rg`; `LINUX_RG_ARTIFACT_DIR` names
another directory.

```sh
scripts/rgx1gen11-install-refind-root --dry-run
sudo bash scripts/rgx1gen11-install-refind-root
```

To go back, select the stock Arch entry. Uninstalling `linux` is not how to
undo a bad linux-rg boot. The other profiles have no bootloader installer
here: add a non-default entry for the linux-rg image and keep the stock one.

## Taking a new kernel version

`scripts/linux-rg-upstream-check` compares `pkgver` with Arch's tags and with
kernel.org. The CI job `upstream` runs it on the weekly schedule and on a
manual dispatch, and fails when Arch has a newer tag in the packaged series
or has moved to a newer series.

Changing the version is a `PKGBUILD` edit. The CI job `replay` runs
`scripts/linux-rg-ci-replay`, which fetches the tarball and Arch patch named
in `.SRCINFO` and fails unless `scripts/linux-rg-reject-audit` can replay the
series with `patch -Np1` and no fuzz. The workflow `boot` builds a small kernel
from the same tree and uses what the series adds in a QEMU guest
(`scripts/linux-rg-boot-test`), once plain and once with KASAN. After the patch
list changes, refresh the table in this file with `scripts/linux-rg-patch-table`.
`scripts/linux-rg-rebase-fetch` downloads a tarball and Arch patch;
`scripts/linux-rg-rebase-apply` applies every patch in `_patches`.

## Measure a setting

`linux-rg-bench ab` switches between two settings by turns, seven times each,
and says which one lets a desktop program draw its frames on time beside a
load, finishes the load sooner, or uses less energy. A is the setting that
stays; it is switched on again at the end.

```sh
linux-rg-bench ab \
  --a 'echo 1 | sudo tee /proc/sys/kernel/sched_bore' \
  --b 'echo 0 | sudo tee /proc/sys/kernel/sched_bore' \
  --load 'make -C ~/tree clean && make -C ~/tree -j12'
```

For two kernels, `linux-rg-bench run --out FILE` on each and `linux-rg-bench
compare FILE FILE` afterwards.

## Where the rest is

- `docs/patches.org` -- carried, gated, and left out, with the source of each
- `docs/literature.org` -- reference, what was measured, what this package does
- `docs/scheduler-userspace.org` -- ASA router, session drop-in, sysctl floors
- `.github/workflows/ci.yml` -- jobs `lint`, `selftests`, `replay`, `upstream`
- `.github/workflows/boot.yml` -- the series in a virtual machine
