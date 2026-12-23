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
The default profile is `rgx1gen11`. `0022-amd-znver5-rdseed.patch` is applied
only when the profile is `rgam5terra`. The `*-linux-7.0.patch` files are DKMS
overlays; `prepare()` does not apply them to the kernel tree.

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
| 0001 | bore-cachy: BORE 6.8.0 for Arch 7.2.7 | linux-rg <linux-rg@local>: CachyOS kernel-patches 7.2/sched/0001-bore-cachy.patch at c9ed808e86 (BORE 6.8.0, forward-ported to 7.2-rc5), with its six fair.c rejects on Arch 7.2.7 resolved: the tunables and base-slice block, vslice starting at 0 in place_entity, the flags parameter on requeue_delayed_entity and both of its enqueue_task_fair callers, and the sleep-dequeue restart_burst_bore call. |
| 0003 | tcp/bbr3: add BBRv3 congestion control | Oleksandr Natalenko <oleksandr@natalenko.name>: [ naim: Split bbr3 into its own module ] commit f7f00444a9ad |
| 0005 | no Subject header | no origin |
| 0006 | no Subject header | no origin |
| 0007 | block | Peter Jung <admin@ptr1337.dev> commit 030fce5a46c2 |
| 0008 | no Subject header | no origin |
| 0009 | sched: ASA router prototype (arXiv:2511.11628) | linux-rg <linux-rg@local>: Adaptive Scheduling Agent kernel router for sched_ext expert selection. |
| 0011 | sched/fair: detach_tasks loop_max fix (#09) | linux-rg maintainers <linux-rg@local> |
| 0013 | sched/fair: lower default migration_cost (Cachy/Kolivas-adjacent) | linux-rg maintainers <linux-rg@local>: CachyOS desktop policy uses 300000 ns vs mainline 500000. |
| 0014 | mm: keep kswapd awake while allocators are waiting | damentz <damentz@users.noreply.github.com>: Cherry-picked from Liquorix zen/v7.0.12-lqx1.patch (MM subset only). |
| 0015 | sched: cpufreq_schedutil: use limits_changed for DL boost | damentz <damentz@users.noreply.github.com>: Cherry-picked from Liquorix zen/v7.0.12-lqx1.patch (schedutil subset only). |
| 0016 | cpuidle: Prefer teo over menu governor | Christian Loehle <christian.loehle@arm.com>: Since menu no longer has the interactivity boost teo works better overall, so make it the default. commit aab6fa965088 |
| 0018 | mm: anon and clean file ratio floors on 7.2 | linux-rg <linux-rg@local>: Carry vm.anon_min_ratio, vm.clean_low_ratio, vm.clean_min_ratio, and vm.workingset_protection onto the 7.2 reclaim paths. |
| 0022 | x86/cpu/amd: Don't clear RDSEED32 bit on znver5 | Eric Naim <dnaim@cachyos.org>: Extracted from sirlucjan/cachyos-fixes-patches-v27 (#19/46) for rgam5terra (Ryzen 9 9950X / Zen 5). |
| 0023 | sched/asa: sample on workqueue and classify from seat PSI | linux-rg <linux-rg@local>: Move ASA sampling off a timer so PSI and cgroup lookup run in process context. |
| 0024 | sched/asa: vote with paper Algorithm 1 | linux-rg <linux-rg@local>: Gate each sample class by theta, weight with alpha^(W-t), and index the ring without unsigned underflow. |
| 0025 | sched/asa: fix review bugs in sample vote and cooldown | linux-rg <linux-rg@local>: Use FIXED_1 PSI percents, raw ctxsw/s, skip zero-weight ages, clamp sysfs stores, hold asa.lock on readers, and apply cooldown to recommended before uevent. |
| 0026 | sched/asa: classify from seat-scoped runqueue and ctxsw | linux-rg <linux-rg@local>: BARMA 16/16: next change is seat-local nr_running and nvcsw, plus irq/iowait/load1 from Wang Table 1. |
| 0027 | sched/asa: count goal leaves, notify, and wrap the vote ring | linux-rg <linux-rg@local>: Count populated grokos-goal-* descendants for classify bias. |
| 0028 | sched/asa: build the router without BTF or sched_ext | linux-rg <linux-rg@local>: SCHED_CLASS_EXT depends on DEBUG_INFO_BTF. |
| 0030 | sched/asa: drop userspace goal-prefix classify bias | linux-rg <linux-rg@local>: ASA classifies from seat PSI and seat-scoped runqueue/ctxsw. |
| 0031 | sched/asa: pin descendants across the seat walk | linux-rg <linux-rg@local>: css_for_each_descendant_pre requires rcu_read_lock for the whole loop. |
| 0034 | tcp_bbr3: give bbr3 its own kfunc names | linux-rg <linux-rg@local>: zen's tcp_bbr3.c exports its struct_ops kfuncs under the same names as stock tcp_bbr.c (bbr_init, bbr_main, ...) and the same set name, tcp_bbr_check_kfunc_ids. |
| 0035 | tcp_bbrrg: BBRv3 tuned for the linux-rg workflow | linux-rg <linux-rg@local>: A congestion control module derived from zen's tcp_bbr3.c (with 0034): |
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
laptop: encrypted btrfs on `/dev/mapper/luks`, the stock rEFInd line carrying
`cryptdevice=`, `root=/dev/mapper/luks`, `rootflags=subvol=@`, `resume=`,
`resume_offset=`, `i915`, and `pcie_aspm.policy=powersave`, and
`KEYMAP=colemak`. It also enables the hibernate image cap of 8 GiB.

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
series with `patch -Np1` and no fuzz. After the patch list changes, refresh
the table in this file with `scripts/linux-rg-patch-table`.
`scripts/linux-rg-rebase-fetch` downloads a tarball and Arch patch;
`scripts/linux-rg-rebase-apply` applies every numbered patch except `0022`
and the DKMS overlays.

## Where the rest is

- `docs/patches.org` -- carried, gated, and left out, with the source of each
- `docs/literature.org` -- reference, what was measured, what this package does
- `docs/scheduler-userspace.org` -- ASA router, session drop-in, sysctl floors
- `.github/workflows/ci.yml` -- jobs `lint`, `selftests`, `replay`, `upstream`
