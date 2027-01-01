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
| rgSURFLat | Dell Latitude 7430, Intel i7-1255U, Iris Xe |
| rgam5terra | Fractal Terra, Ryzen 9 9950X, NVIDIA RTX 5070 |

Hardware, drivers, targets, and boot safety: `docs/rgx1gen11.org`,
`docs/rglat5340.org`, `docs/rgSURFLat.org`, `docs/rgam5terra.org`.

`warp-guest` is the interactive guest of the split-kernel layout, not one
of these machines. The overlay, the launcher, and the virtio-only device
list are in `docs/warp-vm.org`.

## How this differs from Arch's kernel

`prepare()` starts from Arch's `config.x86_64`, applies the numbered patches
below, and then applies one overlay. `LINUX_RG_PROFILE` selects the overlay.
The default profile is `rgx1gen11`. Every profile gets the same patches. Where
a profile builds ddcci or v4l2loopback in the kernel tree, the package installs
`/etc/dkms/MODULE.conf`, which keeps dkms from building that driver a second
time.

When `<profile>.lsmod` exists, `localmodconfig` runs first
(`LINUX_RG_LOCALMODCONFIG=0` skips it). The three laptop profiles then refuse
the build if the module count exceeds 1500, unless `LINUX_RG_MODULE_BUDGET`
is set higher. `rgam5terra` has no snapshot in the tree and no module cap.
`generic.config` pins the virtual machine drivers a module list misses, so
a laptop image keeps KVM for Intel and AMD, bridge and macvtap, VFIO,
virtio guest drivers, 9p, e1000, and device-mapper snapshots and thin
pools. `warp-guest.config` is applied later and still turns passthrough,
9p, and virtio-vsock off.

`binfmt_misc` is built in, so `qemu-user-static` can register a handler.
`qemu-system-riscv64` on these x86_64 machines is a user program and uses
the same tun, bridge, and vhost devices as any other system emulator.
Intel VFIO passthrough needs `intel_iommu=on iommu=pt` on the kernel
command line. VT-d is built and stays off until that is set. Do not mark
a `virbr`, `veth`, or `tap` device as a Warp underlay NIC. Guest traffic
is forwarded out the physical device, and an underlay device cannot move
to another network namespace.

The machine overlays share PSI, MGLRU (`min_ttl_ms` 1000 at boot), zswap
(zstd, on), DAMON, BORE, sched_ext, ASA, BFQ, and fq. `rgx1gen11.config`
is the one overlay that compresses the hibernation image with LZ4
(`CONFIG_HIBERNATION_COMP_LZ4=y`, `CONFIG_HIBERNATION_DEF_COMP="lz4"`).
`config.x86_64` and the other machine overlays keep LZO.
`CONFIG_CRYPTO_LZ4=y` is already set in the base. One QEMU TCG
`test_resume` of `x86_64_defconfig` plus the base compressor lines,
not the full laptop image, printed
`PM: Using 1 thread(s) for lzo compression` and
`PM: Image size after compression: 19753 kbytes` (13502 pages,
`PM: hibernation: Wrote 54008 kbytes in 0.80 seconds (67.51 MB/s)`).
The same guest plus the resolved `rgx1gen11` compressor lines printed
`PM: Using 1 thread(s) for lz4 compression` and
`PM: Image size after compression: 20866 kbytes` (13473 pages,
`PM: hibernation: Wrote 53892 kbytes in 0.56 seconds (96.23 MB/s)`).
The page counts differ, so these times stay with this pair. Repeated
boots of the same guests did not keep the write or read direction.
One TCG boot does not measure resume on the X1 disk. Speed on the X1
is unmeasured. The read lines are in `CHANGELOG.md` and
`docs/rgx1gen11.org`. `0086` gives zram
separate compression and decompression streams. A read then does not
wait for a preempted write on the same CPU, and there is no switch.
`0096` (`CONFIG_BPF_FAULT`, on in `config.x86_64`) lets a `fault_ops`
program fill a missing page, or read a protected page before the first
write, inside the fault. Nothing runs until a program is attached.
Loading one needs `CAP_BPF` and `CAP_PERFMON`. Shared memory, tmpfs,
hugetlb, and DAX are refused. Seat profiles install
`50-linux-rg-mthp.conf`, which sets the 16K, 32K, and 64K transparent
hugepage orders to `madvise` at boot. The 2M order keeps the top-level
policy. Orders from 128K through 1024K stay off. `generic` and `warp-guest`
do not install that file. Seat profiles also install `linux-rg-fuse.conf`
and `50-linux-rg-fuse-uring.conf`, which set `fuse.enable_uring` to 1.
FUSE is built in, so the tmpfiles line writes the parameter. Their
sysctls set `net.ipv4.tcp_ecn` to 3. `generic.config` keeps
`CONFIG_NET_SCH_DUALPI2` as a module, and keeps the FUSE io-uring channel
and `memfd_secret(2)` built in, when a module snapshot would drop them.
`rgx1gen11`, `rgSURFLat`, and
`rgam5terra` build BBRv3 in and select it. `rglat5340` builds BBRv3 as a
module and selects cubic. `rgam5terra` leaves PCIe ASPM supersave off and
turns the Intel iGPU and iwlwifi options off. That profile also installs
`nvme.poll_queues=4` in `rgam5terra-nvme.conf`. The desktop GPU driver is the
out-of-tree open NVIDIA module, not a patch in this tree.

Patch decisions: `docs/patches.org`. Measurements and papers:
`docs/literature.org`. The before and after for `0085`, `0088` to
`0090`, `0092`, and `0097` to `0100`, which first shipped in 7.4-11, with
the guest and the limits of the run: `docs/v74-11-evidence.org`.
The before and after for `0101` through `0112`, which shipped in v7.4-13,
v7.4-14 and v7.4-15: `docs/v74-15-evidence.org` and `CHANGELOG.md`.
The before and after for `0113` through `0118`, which shipped in v7.4-16:
`CHANGELOG.md`.
The before and after for `0119` through `0124`, which shipped in v7.4-17:
`CHANGELOG.md`.
The before and after for `0125` through `0131`, which shipped in v7.4-18:
`CHANGELOG.md`.
The before and after for `0132` through `0138`, which shipped in v7.4-19:
`CHANGELOG.md`.
The before and after for `0139` through `0146`, which shipped in v7.4-20:
`CHANGELOG.md`.
The before and after for `0147` through `0153`, which shipped in v7.4-21:
`CHANGELOG.md`.
`0149` shipped in 7.4-21. `drivers/platform/x86/intel/pmc/core.o`
was compiled with `make W=1` for GCC and Clang, and the series of 128 patches
replayed with `patch -Np1 -F0`. A suspend longer than 71.6 minutes is still
unread on `rgx1gen11`, `rglat5340`, and `rgSURFLat`. The latch write with
every substate disabled was not run on hardware.
`0150` shipped in 7.4-21. Its record is in `CHANGELOG.md`. The upstream
author compile-tested only. This tree checks `r8169_main.o` with
`make W=1` under GCC and Clang and replays the series. A live link-up
and cable-out check of `power/runtime_status` needs a physical RTL8125
on `rgam5terra`, with `power/control` set to `auto`. PCI leaves
`power/control` at `on`.
`0151` shipped in 7.4-21, and its record is in `CHANGELOG.md`.
`0152` shipped in 7.4-21. It is compile-verified with `make W=1`
for GCC and Clang and strict-replay verified. Live PL1/PL2 persistence
across hibernation needs physical Intel laptop hardware (`rgx1gen11`,
`rglat5340`, `rgSURFLat`). The notes are in `CHANGELOG.md`.
`0153` shipped in 7.4-21. Its before and after are in `CHANGELOG.md`.
The before and after for `0154`, `0155`, and `0156`, which shipped in
v7.4-22, and for the `rgx1gen11` LZ4 hibernation image, are in
`CHANGELOG.md`.
One QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no
KVM, 2 vCPUs, 2 GiB, generic KASAN and lockdep. That guest has no RAM
above 4 GiB, so `ZONE_NORMAL` is empty and those boots do not show a
Normal-zone bulk allocation. The sysctl still comes up 0. At 0, a bulk
request that may wake kswapd gets `ALLOC_KSWAPD`, capture refuses a
HIGHATOMIC page and converts a whole block it takes, and a `GFP_KERNEL`
bulk allocation whose preferred zone is `ZONE_NORMAL` gets
`ALLOC_NOFRAGMENT` when DMA32 is populated below it. An audit of this
harness on a 6 GiB guest, with the probe asking for `GFP_KERNEL`,
measured `flags_off=0x901` and `bulk_off=1` with the patch, and
`flags_off=0x1` and `bulk_off=0` without it.
`no_partial_pageblock_steal()` is the shared test. `0083` edits
`__free_pages_prepare()` only in `mm/page_alloc.c`. 7.4 also lacks
`bfbc73f7588a` and `c0b1c272333d`, so `__compact_finished()` can still
accept a partial foreign block that capture and the freelists refuse.
That is an efficiency gap, and `0157` closes it.
Without the patch the result was
`defrag-mode: result kernel=old sysctl_default=0 sysctl_on=1 sysctl_off=0 sysctl_reject=1 restored=0 initial=0 seen_off=1 flags_off=0x1 bulk_off=0 seen_on=1 flags_on=0x1 bulk_on=0 partial=1 highatomic=1 block_alloc=1 block_capture=1 converted=0 block_order=9 grouped=1 nof_mask=0x100 enabled=1`.
With the patch the result was
`defrag-mode: result kernel=new sysctl_default=0 sysctl_on=1 sysctl_off=0 sysctl_reject=1 restored=0 initial=0 seen_off=1 flags_off=0x801 bulk_off=0 seen_on=1 flags_on=0x901 bulk_on=1 partial=0 highatomic=0 block_alloc=1 block_capture=1 converted=1 block_order=9 grouped=1 nof_mask=0x100 enabled=1`.
`debug_locks` stayed 1. `bulk_on=0` without the patch and `bulk_on=1`
with it. `partial=1` and `highatomic=1` and `converted=0` without it.
`partial=0` and `highatomic=0` and `converted=1` with it.
`0157` shipped in 7.4-23. With `vm.defrag_mode=1` the slow
path sets `ALLOC_NOFRAGMENT`, so a request below `pageblock_order` may
take a free page of its own migratetype or claim a whole pageblock, and
nothing else. The high-order watermark check counted the free blocks of
every migratetype. When only unmovable and reclaimable pageblocks had a
block of the order, direct compaction returned success before it scanned
a page, and the allocation still failed. `__zone_watermark_ok_mt()`
takes the migratetype of the request and skips the blocks it may not
take. `__compact_finished()` skips them too, so compaction goes on until
there is a block the request can take. `should_reclaim_retry()` drops
the flag for its check, because compaction can free a whole pageblock.
The recorded pair is the first of five QEMU TCG boots of each kernel,
`qemu64` with `thread=multi` and no KVM, 2 vCPUs, 1 GiB, generic KASAN
with stack instrumentation, lockdep and `CONFIG_DEBUG_VM`. QEMU is
8.2.2. The kernel without the patch is the series `0000` through `0156`.
No kernel hook is added. `wmark-load` pins unmovable pageblocks with 192
pipes, fills the movable free lists with 4 KiB pages, drops every second
page of 96 MiB, and faults 256 folios of 64 KiB with `MADV_HUGEPAGE`.
When the faults of the recorded pair start, 48 pages without the patch
and 32 with it are free in movable blocks of order 4 to 8, and no whole
pageblock is free. The counts are those of these faults, from the mTHP
counters, `/proc/vmstat`, and the compaction trace events of the
process. The program runs as `SCHED_FIFO` on CPU 0, where `kswapd0` and
`kcompactd0` are pinned, so background compaction does not make the
folios. Without the patch the result at 1 was
`compaction-watermark: result kernel=old mode=1 faults=256 alloc=10 fallback=246 stall=493 fail=493 success=0 scanned=0 tries=493 begins=0 finished=0 no_suitable=0 fin_success=0 foreign=45872 whole=0 bad=0`.
`begins=0` and `scanned=0`. None of the 493 calls into direct compaction
went past the watermark check, and 10 of 256 folios were allocated,
while 45872 pages were free in unmovable and reclaimable blocks of order
4 to 8. With the patch the result at 1 was
`compaction-watermark: result kernel=new mode=1 faults=256 alloc=171 fallback=85 stall=98 fail=16 success=82 scanned=129024 tries=256 begins=98 finished=510 no_suitable=408 fin_success=0 foreign=46176 whole=0 bad=0`.
98 compactions began and scanned 129024 pages, 82 of them gave a folio,
and 171 of 256 folios were allocated. `no_suitable=408` counts the times
`__compact_finished()` found no block the request may take and went on,
while the blocks of other migratetypes were free. All five boots of each
kernel gave the same verdict. Without the patch `begins` and `scanned`
were 0 in all five and 9 to 14 folios were allocated. With it `begins`
was 40 to 99, `scanned` 66631 to 144943, `no_suitable` 202 to 428, and
63 to 193 folios were allocated. The folio count moves from boot to boot
and is not judged. With `vm.defrag_mode=0` both kernels allocated 256 of
256 in each boot and did not compact. A one-off kernel with the
watermark change and without the one in `__compact_finished()` had
`begins=487`, `fin_success=487`, `scanned=0`, and 13 folios, so both are
needed. The harness fails that kernel, and it fails the kernel without
the patch when that is booted as the patched one. No boot reported a
KASAN fault or a lockdep warning, and `debug_locks` stayed 1.
The sysctl still comes up 0, and nothing in the patch assigns it. At 0
the slow path does not set `ALLOC_NOFRAGMENT`. The first pass over the
freelists sets it for a `ZONE_NORMAL` request when DMA32 is populated
below it, which is RAM above 4 GiB, so the high-order check can refuse
there, and the allocator then tries again without the flag. That is read
from the code. The guest has 1 GiB and an empty `ZONE_NORMAL`, so it is
not measured. The load is built to reach this state and is not a
workload. Allocation latency, and any effect on hardware, are
unmeasured. The numbers in the upstream messages are not repeated here.
The shipping config leaves KASAN and lockdep off. The measured boots
used TCG, not KVM.

`0158` shipped in 7.4-23. It prefetches the previous folio in `scan_folios()`.
It is Ridong Chen's `95f73c733d6c`. `ea7406582bed` is not included. The
i7-13700HX figures are from commit `95f73c733d6c`, including 24-thread
throughput +15.5%. This tree did not run that hardware. Upstream
measured file reads. This TCG guest reclaims anonymous pages.
`scan_hits` counts `isolate_folios()` entries, because GCC inlines
`scan_folios()`. The record is in `CHANGELOG.md`.

`0159` returns `-EINVAL` from `hda_dai_hw_params_data()` and
`hda_dai_hw_free()` when the DAI widget is missing. It is Chen Yuxi's
`4c30a6661e53`. Only `sound/soc/sof/intel/hda-dai.c` changes. The
hw_params error path uses `dai->dev`. `fb79f7e11a77` is not included.
The series is 134 patches, `0000` through
`0159`. The SOF driver on `rgx1gen11`, `rglat5340`, and `rgSURFLat` is
the one this change guards.
One QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no
KVM, 2 vCPUs, 2 GiB, generic KASAN with stack instrumentation and
lockdep. QEMU is `QEMU emulator version 8.2.2 (Debian 1:8.2.2+ds-0ubuntu1.20)`.
This machine has no `/dev/kvm`. `uname -rv` prints
`7.4.0 #1 SMP PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00 +0000`.
The guest is built by `gcc (Ubuntu 13.3.0-6ubuntu2~24.04.2) 13.3.0`.
Both boots printed `No soundcards found.` The probe is not part of the
series. The shipping configs leave KASAN and lockdep off.
Without the patch the log has
`BUG: KASAN: null-ptr-deref in hda_dai_hw_params_data+0x5f/0x380`
and `RIP: 0010:hda_dai_hw_free+0x4c/0xf0`, and the result is
`sof-hda-null-ops: result kernel=old params_child=137 free_child=137 params_ret=1 free_ret=1`
with `sof-hda-null-ops: debug_locks_after=0`.
With the patch the log has `sof-hda-null-ops: params ret=-22` and
`sof-hda-null-ops: free ret=-22`, and the result is
`sof-hda-null-ops: result kernel=new params_child=0 free_child=0 params_ret=-22 free_ret=-22`
with `sof-hda-null-ops: debug_locks_after=1`.
`make W=1` of `sound/soc/sof/intel/hda-dai.o` reported 0 warnings from
GCC `gcc (Ubuntu 13.3.0-6ubuntu2~24.04.2) 13.3.0` and from Clang
`Ubuntu clang version 18.1.3 (1ubuntu1)`. The 134 patches
replay with `patch -Np1 -F0` and unique context. A live HDA link
mismatch on the three laptops is not what this guest measures.

`0160` shipped in 7.4-23. It puts the BFQ queue reference
that a second delayed stable merge overwrites, so a cgroup that was
removed after its tasks moved no longer keeps a dying io css until
reboot. Its before and after are in `CHANGELOG.md`.

`0161` shipped in 7.4-24. It caps the `wb_recent_wait()` writeback boost
at `wb_normal` while `close_io()` sees a recent read. Its before and
after are in `CHANGELOG.md`.

`0162` shipped in 7.4-24. It checks sector adjacency in
`blk_attempt_bio_merge()` before `blk_rq_merge_ok()`. It is Fengnan
Chang's `5705367ccee679`. Only
`block/blk-merge.c` changes. `0113` stays in `blk_recalc_rq_segments()`
in that file. Five alternating QEMU TCG boots, old
then new, `qemu64` with `thread=single` and no KVM, 1 vCPU pinned to
CPU 0, 1 GiB. This machine has no `/dev/kvm`. QEMU is
`QEMU emulator version 8.2.2 (Debian 1:8.2.2+ds-0ubuntu1.20)`.
`null_blk` uses the `none` scheduler, `nomerges=0`, softirq completion,
and a non-root cgroup. Each boot times 262144 direct 4K random reads
through io_uring at depth 64 after 65536 warmup reads.
`bio-merge-adj: samples kernel=old iops=170257,163821,163220,169161,170022`
`bio-merge-adj: samples kernel=new iops=175039,172850,154546,167752,168614`
`bio-merge-adj: compare accel=tcg cpu=qemu64 smp=1 mem=1G runs=5 old_median=169161 old_min=163220 old_max=170257 new_median=168614 new_min=154546 new_max=175039 gain=-547 old_range=7037 new_range=20493 verdict=noise`
The median with the patch is 547 IOPS lower, and that difference is
smaller than either range. This guest does not show a higher 4K
random-read rate. Every boot printed `rios=327744`, `seq_merges=31`,
and `gap_merges=0`.
`bio-merge-adj: result kernel=old iops=170257 reads=262144 elapsed_ns=1539695306 depth=64 warmup=65536 scheduler=none nomerges=0 cgroup=bench rios=327744 seq_n=32 seq_ios=1 seq_merges=31 gap_n=32 gap_ios=32 gap_merges=0`
`bio-merge-adj: result kernel=new iops=175039 reads=262144 elapsed_ns=1497631678 depth=64 warmup=65536 scheduler=none nomerges=0 cgroup=bench rios=327744 seq_n=32 seq_ios=1 seq_merges=31 gap_n=32 gap_ios=32 gap_merges=0`
Commit 5705367ccee679 reports +1.8% to +4.1% on NVMe, incremental
over patch 3 of that series. The low end is raw IRQ and the high end
is ext4 polled in the root cgroup. The raw IRQ non-root cgroup v2
case is +2.1%. This tree did not run that hardware. The measured
boots used TCG, not KVM.
`PKGBUILD` lists 137 patches. `0162` follows `0161`. Every one of
them replays with `patch -Np1 -F0`, with no fuzz and with unique
context. `block/blk-merge.o` has no warning with `W=1` for GCC
`gcc (Ubuntu 13.3.0-6ubuntu2~24.04.2) 13.3.0` or Clang
`Ubuntu clang version 18.1.3 (1ubuntu1)`, for the boot configuration
and for generic KASAN with lockdep. The record is in `CHANGELOG.md`.

| Change | Before | After | Guest |
| --- | --- | --- | --- |
| `0162`, 262144 direct 4K random reads on `null_blk` in cgroup `bench` | median 169161 IOPS (163220 to 170257) | median 168614 IOPS (154546 to 175039) | five alternating QEMU TCG boots, `qemu64` with `thread=single` and no KVM, 1 vCPU pinned to CPU 0, 1 GiB. The median with the patch is 547 IOPS lower, and that difference is smaller than either range. This guest does not show a higher 4K random-read rate |

`0163` shipped in 7.4-24. It balances scheduling groups by the
tasks that can run, so a sleeper whose dequeue is delayed no longer makes an
idle CPU pull the busy task next to it. Its before and after are in
`CHANGELOG.md`.

`0164` shipped in 7.4-24. It lets reclaim allocate its swap tables with
`vm.defrag_mode=1` when the free pages are all in movable pageblocks,
and skips a retry that cannot reclaim. The sysctl still comes up 0. Its
before and after are in `CHANGELOG.md`.

`0165` shipped in 7.4-24. It unlinks a BFQ queue from the position
tree of its old cgroup when it moves, and restarts dispatch without
`queue_lock`. It closes a use after free and a deadlock. Its before and
after are in `CHANGELOG.md`.

`0037`, which read program text in 16K folios on Zen, is not carried.
The slowdown came from one hosted Zen 5 guest machine. No measurement
was made on a 9950X.

Scheduler userspace: `docs/scheduler-userspace.org`.

## Patches

`scripts/linux-rg-patch-table` prints the table from the patch headers in
`PKGBUILD` order. `scripts/linux-rg-patch-table --check` exits 1 when this
block does not match.

<!-- linux-rg-patch-table:begin -->
| Number | What it does | Origin |
| --- | --- | --- |
| 0000 | add sysctl to allow disabling unprivileged CLONE_NEWUSER | Serge Hallyn <serge.hallyn@canonical.com>: Arch's kernel carries this switch, and Arch has not tagged Linux 7.4 yet. commit 75745bc7aa13 |
| 0001 | sched/bore: BORE 7.0.6 for Linux 7.4 | Masahito S <firelzrd@gmail.com>: The stable release from https://github.com/firelzrd/bore-scheduler, commit 84da188d86c5, file patches/stable/0001-linux7.4-rc7-bore-7.0.6.patch. commit a67bbe6714b5 |
| 0002 | sched/bore: keep the penalty inside of the task's cgroup | linux-rg <linux-rg@local>: BORE lowers se->load.weight of a task that runs without a pause. |
| 0003 | tcp/bbr3: add BBRv3 congestion control | Oleksandr Natalenko <oleksandr@natalenko.name>: [ naim: Split bbr3 into its own module ] commit 8cf22fefe701 |
| 0004 | sched/bore: limit the penalty to that of the neighbours | linux-rg <linux-rg@local>: BORE lowers the weight of a task for as long as its burst lasts, and only a sleep or a yield ends a burst. |
| 0005 | media: add v4l2loopback 0.15.4 | IOhannes m zmoelnig <zmoelnig@iem.at>: The loopback video device of https://github.com/v4l2loopback/v4l2loopback at release 0.15.4, built as part of the media core. commit 0f9ee86760b7 |
| 0006 | ddcci: add the DDC/CI bus and monitor backlight 0.4.5 | Christoph Grenz <christophg+gitorious@grenz-bonn.de>: The bus driver and the backlight driver of https://gitlab.com/ddcci-driver-linux/ddcci-driver-linux, built as part of the kernel: release 0.4.5 and the build fixes after it, up to the commit above. commit bbb7553373f8 |
| 0009 | sched: recommend a sched_ext scheduler from workload samples | linux-rg <linux-rg@local>: The router samples PSI, run-queue depth, context switches and interrupt time of the machine or of one cgroup, votes over a window of samples with Algorithm 1 of arXiv:2511.11628 and publishes the name of the sched_ext scheduler that fits. |
| 0016 | cpuidle: Prefer teo over menu governor | Christian Loehle <christian.loehle@arm.com>: Since menu no longer has the interactivity boost teo works better overall, so make it the default. |
| 0017 | cpuidle: teo: Keep the tick when intercepts predict a short idle period | Rafael J. Wysocki <rafael@kernel.org>: When early wakeups make TEO pick a shallow state, it no longer stops the tick. |
| 0035 | tcp_bbrrg: BBRv3 for lines with random loss | linux-rg <linux-rg@local>: A module made from tcp_bbr3.c of 0003 that does not take every lost packet for a full queue. |
| 0036 | fuse: read-only passthrough for servers without privilege | linux-rg <linux-rg@local>: With passthrough the kernel reads a file of a FUSE file system from a backing file that the server has registered, without asking the server and without a second copy in the page cache. |
| 0038 | ipv4: restrict on-link fallback to lookup misses | Liam Smith <liamsmith827@proton.me>: Backport of the upstream commits ebcfb8e24044 ("ipv4: add FIB_LOOKUP_REPORT_MISS") and 67de0b38f68a ("ipv4: restrict on-link fallback to lookup misses"). commit 67de0b38f68a |
| 0039 | ipv4: honor the socket binding in IP_PKTINFO on send | linux-rg <linux-rg@local>: A program without privilege cannot leave the device or the VRF that its socket is bound to by naming another device in IP_PKTINFO. |
| 0040 | wifi: cfg80211: isolate regulatory domain reads and events per netns | linux-rg <linux-rg@local>: Isolate cfg80211 regulatory domain queries, synthetic overrides, and multicast notifications by network namespace so non-initial namespaces do not observe the host country code or cross-namespace wiphy regulatory domains. |
| 0041 | timens, tcp: add per-namespace CLOCK_REALTIME offsets and wire-level TCP TS warp | linux-rg <linux-rg@local>: Extend time namespaces to support per-namespace CLOCK_REALTIME and CLOCK_REALTIME_COARSE offsets through /proc/<pid>/timens_offsets while preserving host wall-clock integrity, and add an opt-in admin-only per-netns sysctl net.ipv4.tcp_ts_warp_ppm for wire-level synthetic TCP timestamp rate warping. |
| 0042 | netns: isolate dns_resolver request_key upcalls and Bluetooth HCI/vhci | linux-rg <linux-rg@local>: Block non-init_net network-domain request_key() upcalls by default and scope Bluetooth HCI devices and vhci controllers per network namespace. |
| 0043 | security: add Warp LSM, portal genl, and underlay TX allowlist | Rohit Goswami <rgoswami@ieee.org>: Add the optional Warp Linux Security Module (CONFIG_SECURITY_WARP, LSM_ID_WARP = 114, LSM_ORDER_MUTABLE), a shared UAPI header (include/uapi/linux/warp.h), a bounded "warp" generic netlink portal family (version 1: WARP_PORTAL_GET=1, WARP_PORTAL_SUBMIT=2, WARP_PORTAL_STATUS=3), and a physical-device underlay TX allowlist gate in __netdev_start_xmit(). |
| 0044 | firmware: dmi: add opt-in boot-time DMI/SMBIOS profile for userspace | linux-rg <linux-rg@local>: Add opt-in early boot kernel command-line parameters (dmi_profile=<name> and dmi_warp=1\|0\|<name>) that show userspace a synthetic DMI identity while the kernel keeps matching the real machine. |
| 0045 | timens, net, rtc: shield adjtimex, socket timestamps, and RTC inside warped time namespaces | linux-rg <linux-rg@local>: Extend 0041-timens-realtime-tcp-ts-warp.patch to close remaining wall-clock and NTP side channels exposed to tasks inside a non-init time namespace while staying completely default-inert in init_time_ns. |
| 0046 | rust: remap build paths in proc-macro crates | linux-rg <linux-rg@local>: Proc-macro crates are compiled without KBUILD_RUSTFLAGS, so the headers package keeps the build directory in Rust metadata. |
| 0047 | mm/mglru: skip lru_gen_age_node() during boosted reclaim | Xiang Liu <liuxiang.277@bytedance.com>: Before commit 30d77b7eef01 ("mm/mglru: fix ineffective protection calculation"), lru_gen_age_node() returned early when sc->priority == DEF_PRIORITY. commit 7a623259501a |
| 0048 | mm/mglru: cap priority in lruvec_is_reclaimable() | Xiang Liu <liuxiang.277@bytedance.com>: lruvec_is_reclaimable() currently evaluates lruvec_is_sizable() using total >> sc->priority. commit 38bc3863359f |
| 0049 | drm: fence drm-ras generic netlink to init_net | linux-rg <linux-rg@local>: Keep drm-ras queries, counters, and error reports in the initial network namespace. |
| 0050 | sched/bore: exempt user workers and bound the penalty of vCPUs | linux-rg <linux-rg@local>: BORE gives a penalty to each thread that computes without a pause, also to the kernel threads that serve a program and to those that run a guest. |
| 0051 | KVM: x86: add a switch that hides the host clocks from guests | linux-rg <linux-rg@local>: Add kvm.hide_host_wallclock, which stops KVM from telling a guest what time it is on the host. |
| 0052 | KVM: cap halt polling on efficiency cores and on battery | linux-rg <linux-rg@local>: Limit halt polling to kvm.halt_poll_ns_low_power, 10 us by default, on an efficiency core and on every CPU while kvm.low_power_mode is set. |
| 0053 | firmware: dmi: restrict unprivileged identifying reads | linux-rg <linux-rg@local>: Hide product_uuid, product_serial, board_serial, chassis_serial and chassis_asset_tag, and /proc/net/wireless, from a task that lacks CAP_SYS_ADMIN in the initial user namespace. kernel.dmi_restrict defaults to 1. dmi_match() and the firmware strings in-kernel quirks read are unchanged. |
| 0054 | security: warp: add a reversible session plane | linux-rg <linux-rg@local>: session_seal on /sys/kernel/security/warp/seal puts the caller and the children it forks or execs into a Warp plane without setting warp_global_sealed. |
| 0055 | HID: i2c-hid: keep the bus of ELAN devices active on the Latitude 5340 | linux-rg <linux-rg@local>: The touchscreen ELAN900C and the touchpad 04F3:328E of the Dell Latitude 5340 freeze when the LPSS I2C controller above them is runtime suspended. |
| 0056 | privacy: restrict sensor and Wi-Fi scan reads, drop EUI-64 by default | linux-rg <linux-rg@local>: A program without privilege can find out where a machine is from three places that 7.4 leaves open. |
| 0057 | net: hold sockets to the device or the VRF they are bound to | linux-rg <linux-rg@local>: A program without privilege can leave the device or the VRF that its socket is bound to in four ways. |
| 0058 | privacy: restrict hardware serial numbers and power readings to root | linux-rg <linux-rg@local>: A program without privilege can recognize a machine from the serial numbers of its parts, and can follow what the CPU does from its power draw. |
| 0059 | genirq, perf: hide interrupt counts and add perf_event_paranoid 3 | linux-rg <linux-rg@local>: The count of the keyboard or touchpad interrupt goes up with every key press. |
| 0060 | mm: restrict page cache eviction and probes to writable files | linux-rg <linux-rg@local>: Stop a task from evicting or probing the page cache of a file that it could not open for writing, while vm.pagecache_sidechannel_restrict is 1, the default. |
| 0061 | net: add icmp_timestamp_ignore_all and give each netns its own net_secret | linux-rg <linux-rg@local>: Add a switch that stops ICMP Timestamp replies, and stop sharing one TCP secret between all network namespaces. |
| 0062 | KVM: x86: add a switch that hides steal time from guests | linux-rg <linux-rg@local>: Add kvm.hide_host_steal_time, which stops KVM from telling a guest how long its vCPUs waited for a CPU of the host. |
| 0063 | mm/madvise: allow remote cold and pageout hints to a ptrace-capable caller | linux-rg <linux-rg@local>: process_madvise() on another process needs CAP_SYS_NICE for every hint. |
| 0064 | sched/bore: scale the burst penalty per cgroup | linux-rg <linux-rg@local>: BORE gives a penalty to each thread that computes without a pause. |
| 0065 | security: warp: deny egress after a secret-labeled file is opened | Rohit Goswami <rgoswami@ieee.org>: A process without privilege can arm itself so that opening a secret file takes away its network beyond loopback. prctl(PR_WARP_SET_TAINT_ENFORCE, 1) arms it and sets no_new_privs. |
| 0066 | HID: check report descriptors in Rust, lock out new keyboards | linux-rg <linux-rg@local>: A device that is plugged in sends the HID core a program of up to 4 KiB, the report descriptor, and a C parser in the kernel runs it. |
| 0067 | security: add LSM registration for Rust and the module rg_rust_lsm | Rohit Goswami <rgoswami@ieee.org>: Let a built-in Linux Security Module be written in Rust, and add one that can deny socket families and programs in a memfd. |
| 0068 | kernel: keyed SipHash for futex and pointer-free POSIX timer buckets | linux-rg <linux-rg@local>: Unkeyed jhash2 over futex keys (including raw mm_struct pointers in global private futex keys) and raw signal_struct pointers in POSIX timer hash buckets allows unprivileged bucket-collision timing probes (NDSS 2025 KernelSnitch) to leak kernel heap addresses and build cross-process covert channels. |
| 0069 | mm/kfence: skip isolated slab caches and jitter sample interval | linux-rg <linux-rg@local>: Exclude SLAB_NO_MERGE caches from the KFENCE pool and jitter the KFENCE sample timer to reduce slab-segregation overlap and timing predictability. |
| 0070 | inotify: optionally hide events on files the watcher cannot read | linux-rg <linux-rg@local>: inotify_add_watch() wants read permission on what it watches. |
| 0071 | drm: hide the serial number of a monitor from unprivileged reads | linux-rg <linux-rg@local>: Every program can read the EDID of a connected monitor at /sys/class/drm/card*-*/edid. |
| 0072 | misc: rg_lease: capability leases with a deadline and a deadman switch | linux-rg <linux-rg@local>: A supervisor that lifts a restriction for a cgroup for a short time has to put it back itself, and it never does when it crashes, is killed or is stopped. |
| 0073 | fuse: allow to refuse mounts from user namespaces | Christian Brauner <brauner@kernel.org>: Backport of the three patches of https://lore.kernel.org/r/20261207-work-fuse-userns_sysctl-v1-0-80c8613af5f9@kernel.org to Linux 7.4 on top of the read-only passthrough. |
| 0074 | landlock: serialize TSYNC without exec_update_lock | Christian Brauner <brauner@kernel.org>: Backport of the upstream commits 111ba87e521a ("landlock: use TASK_IDLE in the TSYNC task work"), 504648012463 ("landlock: wait for the TSYNC siblings in TASK_IDLE"), a739eede4a0a ("landlock: serialize TSYNC without exec_update_lock") and a66d6f5a7e08 ("selftests/landlock: add a TSYNC test with a sibling in vfork()"). commit a739eede4a0a |
| 0075 | memcg: clean up memory.high enforcement | Shakeel Butt <shakeel.butt@linux.dev>: Five upstream commits of the mm pull for 7.5, the v2 series "memcg: clean up memory.high enforcement", as one patch. commit c9359f2b66a7 |
| 0076 | usb: add a switch that refuses new devices, gadgets and alternate modes | linux-rg <linux-rg@local>: Adapted from "usb: add toggle for disabling newly added USB devices" of linux-hardened (commit 58d1c32d852e, by Daniel Micay, after grsecurity) and from two commits of GrapheneOS by Dmitry Muhomor, 7371d1bc1c07 ("extend deny_new_usb to USB gadgets") and 47001c1d7fef ("usb: typec: tcpm: add option to ignore alt modes"). |
| 0077 | fs: hide the times and events of devices from other users | linux-rg <linux-rg@local>: Based on "restrict device timing side channels" in linux-hardened. stat() takes no permission on a device, so every user can see when a tty was last read and written. |
| 0078 | hardening: sub-page brk/argv ASLR, stack entropy, and __ro_after_init metadata | linux-rg <linux-rg@local>: Harden userspace ASLR and move init-only kernel metadata and sysctl bounds into read-only kernel memory. |
| 0079 | Input, block: free evdev clients after RCU, and add block.no_part_scan | linux-rg <linux-rg@local>: Two small changes, after "Input: evdev - use call_rcu when detaching client" by Kenny Levinsen in the zen tree and "block: add no_part_scan module parameter" by Rusty Bird in the Qubes OS kernel. |
| 0080 | mm/slub: check a random canary behind every slab object | linux-rg <linux-rg@local>: Put a word behind every slab object with CONFIG_SLAB_CANARY, which is off by default, and stop with a BUG when it changed. |
| 0081 | mm: mdwe: require F_SEAL_WRITE on memfd RX and add privileged W^X sysctl | linux-rg <linux-rg@local>: Close the writable-memfd bypass of PR_SET_MDWE (kernel bug 219227) via shmem and hugetlbfs sealing, and add an opt-in sysctl kernel.yama.mdwe_privileged (default 0) that enables MMF_HAS_MDWE automatically on execve(2) of privileged binaries. |
| 0082 | yama: let ptrace_scope cover PTRACE_MODE_READ | linux-rg <linux-rg@local>: A process can read /proc/PID/maps of every dumpable process of the same user, although Yama keeps it from attaching to them. |
| 0083 | mm: add MADV_WIPEONRELEASE to zero private pages when freed | linux-rg <linux-rg@local>: After the series that Matthew Garrett posted in April 2019 (v4, "mm: add MADV_WIPEONRELEASE"), written again for folios: https://lists.openwall.net/linux-kernel/2019/04/29/927 |
| 0084 | net: add opt-in owner-only visibility for inet_diag and /proc/net | linux-rg <linux-rg@local>: Add a per-netns sysctl net.ipv4.diag_owner_only (default 0) that restricts inet_diag socket queries (TCP, UDP, RAW, MPTCP, both dumps and exact lookups, IPv4 and IPv6) and /proc/net/{tcp,tcp6,udp,udp6,raw,raw6} to sockets owned by the reader's effective UID unless the reader holds CAP_NET_ADMIN in the target network namespace. |
| 0085 | mm/zswap: swap large folios in from zswap, and the zswap changes of 7.5 | linux-rg <linux-rg@local>: Backport of ten zswap commits from after Linux 7.4, with large-folio swapin and a batched zswap_store() on top. |
| 0086 | zram: separate read and write streams and a cursor for writeback | Sergey Senozhatsky <senozhatsky@chromium.org>: Backport of 19 zram commits that mainline merged for Linux 7.5. commit 93069ce4a264 |
| 0087 | mm: memcg: BPF struct_ops for protection and async reclaim | linux-rg <linux-rg@local>: memory.low is a number that stays the same when nobody uses the cgroup, so an idle desktop keeps its cache while a compiler next to it runs out of memory. |
| 0088 | mm: let a BPF policy handle an OOM event | linux-rg <linux-rg@local>: Based on "mm: BPF OOM" by Roman Gushchin and Ben Gardon, version 6, posted 2026-12-17 for bpf-next (https://lwn.net/Articles/1114809/). |
| 0089 | softirq: Treat an interrupted idle task as idle in tick_irq_exit() | Radu Toader <radu.m.toader@gmail.com>: tick_irq_exit() only runs tick_nohz_irq_exit() if sched_core_idle_cpu(), which is idle_cpu() unless core scheduling is built in. idle_cpu() is false when the run queue has tasks while the idle task runs. commit 2d64c33370f8 |
| 0090 | cgroup: add drm.weight and the size of dmem regions as a limit | linux-rg <linux-rg@local>: Port "DRM scheduling cgroup controller" by Tvrtko Ursulin to the fair policy of drm_sched in 7.4, and limit the regions of dmem to their size. |
| 0091 | cpufreq: amd-pstate: clamp resume perf and enforce policy limits | Mario Limonciello <mario.limonciello@amd.com>: Backport of tag amd-pstate-v7.5-2026-12-04, tip 320d3b0a3b950c87c555333965895bb368b0bc06, which Linux 7.4 does not contain. commit 320d3b0a3b95 |
| 0092 | block: add UFQ BPF-extensible blk-mq I/O scheduler | Rohit Goswami <rgoswami@ieee.org>: Inspired by Kaitao Cheng's UFQ RFC v3 (October 2026), add UFQ (User-programmable Flexible Queueing), a blk-mq I/O scheduler that delegates scheduling policy to a BPF struct_ops program while keeping request ownership, locking, and safe fallback queues inside the kernel. |
| 0093 | misc: rust: add rg_shmring safe zero-copy shared-memory ring-buffer IPC driver | Rohit Goswami <rgoswami@ieee.org>: Written for this package, with kernel::ringbuffer backported from Andreas Hindborg's RingBuffer v5 series (Dec 2026). |
| 0094 | mm/madvise: allow same-uid read-only remote WILLNEED | linux-rg <linux-rg@local>: process_madvise() still refuses MADV_WILLNEED without CAP_SYS_NICE. |
| 0095 | sched, intel_pstate: opt-in EAS for hybrid CPUs with SMT and HWP | linux-rg <linux-rg@local>: Energy-aware scheduling never starts on a hybrid Intel processor with SMT, and without SMT it needs schedutil, so intel_pstate has to leave its active mode. |
| 0096 | mm: handle page faults of a memory range in BPF programs | linux-rg <linux-rg@local>: userfaultfd puts the thread that faults to sleep and wakes up another thread, which answers with a system call. |
| 0097 | mm/mglru: promote by access frequency, rotate memcgs in constant time | linux-rg <linux-rg@local>: Two series that mainline merged for 7.5, and what they need in 7.4. |
| 0098 | net/sched: bound the deficit-refill dequeue loops | Victor Nogueira <victor@mojatatu.com>: Backport of the net-next v5 series posted on 2026-12-21, which Linux 7.4 does not contain. |
| 0099 | io_uring: add support for copy_file_range | Henrik Ma Johansson <dahankzter@gmail.com>: Backport of commit 00ec376dcd6550794a92abf7fa47191cc6390f1d from Jens Axboe's for-7.5/io_uring-20261221 pull request, which Linux 7.4 does not contain. commit 00ec376dcd65 |
| 0100 | erofs: buffered RWF_DONTCACHE reads and larger file-backed requests | Wenjie Qi <qiwenjie@xiaomi.com>: Backport of two commits of the tag erofs-for-7.5-rc1, tip 4df0770d65011cc5d96925561c8db5089f4d5b10, which Linux 7.4 does not contain. commit 9968f13782b0 |
| 0101 | block: don't take i_rwsem in blkdev_llseek() | Frederic Nass <frederic.nass@clyso.com>: Backport of commit 755f95521055, which Linux 7.4 does not contain. commit 755f95521055 |
| 0102 | mm: gup: batch PTE-mapped large folios in GUP-fast | Yeoreum Yun <yeoreum.yun@arm.com>: Backport of five commits that mainline merged for Linux 7.5 and that Linux 7.4 does not contain. commit 3d738020eaa6 |
| 0103 | sched_ext: flush removed fair load, keep the CPU-selected flag, skip nodes without CPUs | Peng Huang <penghuang@google.com>: Backport of three commits of the branch for-7.5 of tj/sched_ext, tip afaeb6719b9a, which Linux 7.4 does not contain. commit 822f7ebbcd14 |
| 0104 | net: dst: avoid false sharing between tclassid and __rcuref | Jiebin Sun <jiebin.sun@intel.com>: Backport of commit 24f23927ee6d, which Linux 7.4 does not contain. commit 24f23927ee6d |
| 0105 | btrfs: calculate data checksums outside the experimental option | Qu Wenruo <wqu@suse.com>: Backport of Qu Wenruo's data checksum series and Josef Bacik's fast fsync waits from Linux 7.5. |
| 0106 | io_uring: 24 fixes queued for Linux 7.4 stable | Hang Zhengyang <hang.zhengyang1010@gmail.com>: Backport of the 24 io_uring fixes in queue-7.4 of the stable-queue tree at e82fed8294d154d1d5fd7be111db494307b601e4. commit d7b3d59c8d1e |
| 0107 | KVM: Add support for posting writes to userspace on ioeventfd writes | Thanos Makatos <thanos.makatos@nutanix.com>: Backport of two commits that mainline merged for Linux 7.5 and that Linux 7.4 does not contain. commit c1962eaba76c |
| 0108 | net/sched: validate the size table before a qdisc change | Jamal Hadi Salim <jhs@mojatatu.com>: Backport of commit 9a03520119de, which Linux 7.4 does not contain. commit 9a03520119de |
| 0109 | btrfs: fix fsync of an evicted file and subvolume sync peeks | Miroslav Cimerman <mc@raidlab.org>: Backport of three commits that mainline merged for Linux 7.5 and that Linux 7.4 does not contain. commit cdf31e7ac250 |
| 0110 | KVM: Don't reset dirty ring entries that KVM hasn't pushed | James Houghton <jthoughton@google.com>: Backport of two commits that mainline merged for Linux 7.5 and that Linux 7.4 does not contain. commit 2f64289f7ced |
| 0111 | sched/deadline: do not lose a throttled task or its bandwidth | Mathieu Desnoyers <mathieu.desnoyers@efficios.com>: Backport of six commits that mainline merged for Linux 7.5 and that Linux 7.4 does not contain. commit a1c968bb8079 |
| 0112 | mm: zswap: avoid OOM kills during zswap writeback | Yosry Ahmed <yosry@kernel.org>: Backport of commit 78d2f14c6b12, which mainline merged for Linux 7.5 and which Linux 7.4 does not contain. commit 78d2f14c6b12 |
| 0113 | block: fix segment count of a gapped discard on a single-range queue | Alexander Ivanov <alexander.ivanov@virtuozzo.com>: Backport of commit 2b61605ba140, which mainline merged for Linux 7.5 and which Linux 7.4 does not contain. commit 2b61605ba140 |
| 0114 | block: skip quiescing the queue for the default elevator | Qiliang Yuan <qiliang.yuan@linux.dev>: Backport of commit 335fb7c7b897, which mainline merged for Linux 7.5 and which Linux 7.4 does not contain. commit 335fb7c7b897 |
| 0115 | fuse: fix async readahead check during congestion | Luis Henriques <luis@igalia.com>: Backport of commit 7a44c4abe110, which Linux 7.4 does not contain. commit 7a44c4abe110 |
| 0116 | tick/nohz: stop the tick on user return and on polling idle | Marco Crivellari <marco.crivellari@suse.com>: Backport of 726f0bebc686 and 9a4096ac1229, which mainline merged for Linux 7.5 and which Linux 7.4 does not contain. commit 726f0bebc686 |
| 0117 | xfs: don't take the IOLOCK for POSIX_FADV_WILLNEED | Josef Bacik <josef@bacik.io>: Backport of commit 4544bb18ff1c, which mainline merged for Linux 7.5 and which Linux 7.4 does not contain. commit 4544bb18ff1c |
| 0118 | io_uring/epoll: support fixed files for IORING_OP_EPOLL_CTL | Dominik Maier <dmnk@google.com>: Backport of commit 2fead013c623, which Linux 7.4 does not contain. commit 2fead013c623 |
| 0119 | fuse: report a short writeback and a bad-inode store | Miklos Szeredi <mszeredi@redhat.com>: Backport of 2bb86348b073, 2e8bc2927fa5, and 7eb8743b0639, which mainline merged for Linux 7.5 and which Linux 7.4 does not contain. commit 2bb86348b073 |
| 0120 | mm: memcg: fix memory.high throttle lost to u64 overflow | Hui Zhu <zhuhui@kylinos.cn>: Backport of commit 8c39188733b1, which Linux 7.4 does not contain. commit 8c39188733b1 |
| 0121 | btrfs: succeed a finished subvolume wait and NUL-terminate the label | Shao Mingyin <shao.mingyin@zte.com.cn>: Backport of two commits that mainline merged for Linux 7.5 and that Linux 7.4 does not contain. commit aa897643068d |
| 0122 | btrfs: refresh space info after undoing a failed device shrink | Qu Wenruo <wqu@suse.com>: Backport of commit b6064073f5e3, which Linux 7.4 does not contain. commit b6064073f5e3 |
| 0123 | zram: avoid duplicate slots in batched writeback | Xu Rao <raoxu@uniontech.com>: Backport of commit a8869aa1c361, which mainline merged for Linux 7.5 and which Linux 7.4 does not contain. commit a8869aa1c361 |
| 0124 | tcp: restore IPv6 operations when reconnecting a reused dual-stack socket | Eric Dumazet <edumazet@kernel.org>: Backport of a970e67a3d50 ("tcp: restore IPv6 operations when reconnecting a reused dual-stack socket"). commit a970e67a3d50 |
| 0125 | net/sched: htb: keep dequeue start in the active row | Dickson Wu <dickson.wu@certik.com>: Backport of 23f91f156659 ("net/sched: htb: keep dequeue start in the active row"). commit 23f91f156659 |
| 0126 | KVM: coalesced_mmio: reject zone sizes that don't fit in an int | Hang Nan <2122295973@qq.com>: Backport of 9afe49408a4e ("KVM: coalesced_mmio: reject zone sizes that don't fit in an int"). commit 9afe49408a4e |
| 0127 | xfs: allow remounting read-only after a shutdown | Christian Brauner <brauner@kernel.org>: Backport of commit 6a985960bac7, which mainline merged for Linux 7.5 and which Linux 7.4 does not contain. commit 6a985960bac7 |
| 0128 | io_uring/loop: add timeout support for BPF event loops | Artem Andreenko <miolini@gmail.com>: Backport of 96eacb802b8515b38c6c958e3f60e9520f7e6829 ("io_uring/loop: add timeout support for BPF event loops"). commit 96eacb802b85 |
| 0129 | btrfs: fix race between removing a qgroup and sysfs access | Filipe Manana <fdmanana@suse.com>: Backport of b64271a138d6 ("btrfs: fix race between removing a qgroup and sysfs access"). commit b64271a138d6 |
| 0130 | net/sched: sch_qfq: bound backward slot rotation | Lin Jiapeng <jiapenglin@tencent.com>: Backport of 00f3452069c904 ("net/sched: sch_qfq: bound backward slot rotation"). commit 00f3452069c9 |
| 0131 | net/sched: sch_choke: fix skb leak on packet ring wrap | Junyoung Jang <graypanda.inzag@gmail.com>: Backport of e6e7752ec141 ("net/sched: sch_choke: fix skb leak on packet ring wrap"). commit e6e7752ec141 |
| 0132 | loop: retry short writes | Ville Baillie <ville@vmb-tech.com>: Backport of 59c18a860a42 ("loop: retry short writes"). commit 59c18a860a42 |
| 0133 | virtio_blk: restore the cache mode after a device reset | Haishuang Yan <yanhaishuang@cmss.chinamobile.com>: Backport of fe225321b902 ("virtio_blk: restore the cache mode after a device reset"). commit fe225321b902 |
| 0134 | btrfs: fix folio preparation for nowait buffered writes | Filipe Manana <fdmanana@suse.com>: If we have a nowait buffered write, in copy_one_range(), we are always passing false as the nowait argument to prepare_one_folio(), instead of passing the value of the nowait argument that copy_one_range() receives. commit 31ac0b8de66b |
| 0135 | xfs: don't drop inode32 on a remount without inode32 or inode64 | Yifan Feng <evanfengff@gmail.com>: Backport of 20aad2c2cca73c7fcc87d586f6d76dbdfa955856 ("xfs: don't drop inode32 on a remount without inode32 or inode64"). commit 20aad2c2cca7 |
| 0136 | mptcp: fix TFO SIOCINQ overflow in mptcp_inq_hint | Geliang Tang <tanggeliang@kylinos.cn>: On passive TFO, the map_seq of the skb carrying the data from the SYN is set to -skb->len, computed on 32 bits, then shifted by ack_seq at the 3rd ACK until commit f03afb3aeb9d ("mptcp: drop __mptcp_fastopen_gen_msk_ackseq()"). commit 4d7816260f9e |
| 0137 | KVM: x86: Validate all KVM_SET_VCPU_EVENTS inputs before mutating state | Daolong Zhang <dlzhangak@isoftstone.com>: In kvm_vcpu_ioctl_x86_set_vcpu_events(), the validation checks for KVM_VCPUEVENT_VALID_SMM (when !CONFIG_KVM_SMM) and KVM_VCPUEVENT_VALID_TRIPLE_FAULT (when KVM_CAP_X86_TRIPLE_FAULT_EVENT is not enabled) are performed after mutating vCPU state. commit 6aadc7e0642e |
| 0138 | net: add SO_PASSCRED_THREAD to get a thread-specific SCM_CREDENTIALS | Andrew Halaney <andrew@amutable.com>: Backport of d006eac7b099 ("net: add SO_PASSCRED_THREAD to get a thread-specific SCM_CREDENTIALS"). commit d006eac7b099 |
| 0139 | tcp: avoid false bind exhaustion with odd-sized port ranges | Florin Badita-Nistor <baditaflorin@gmail.com>: inet_csk_find_open_port() rounds the range length down to an even number but keeps the original exclusive upper bound for wrapping. commit c7d11f97e8a2 |
| 0140 | sched/psi: don't drop the last byte of a trigger write | Christian Brauner <brauner@kernel.org>: Backport of 62be324b54e4 ("sched/psi: don't drop the last byte of a trigger write"). commit 62be324b54e4 |
| 0141 | iomap: cap DIO reads at the last block of the file | Zizhi Wo <wozizhi@huawei.com>: __iomap_dio_rw() only rejects reads that start at or past EOF. commit 7e51399bf330 |
| 0142 | KVM: x86: Fix off-by-one in max_vcpu_ids bounds checks | Dmytro Maluka <dmaluka@chromium.org>: max_vcpu_ids and KVM_CAP_MAX_VCPU_ID are exclusive, i.e. the maximum allowed vcpu_id value is max_vcpu_ids minus one, not max_vcpu_ids. commit c36d436e7335 |
| 0143 | tcp: avoid spurious leftover copy in tcp_zerocopy_receive() | Octavian Purdila <tavip@google.com>: Backport of 0c4c1066d3ed ("tcp: avoid spurious leftover copy in tcp_zerocopy_receive()"). commit 0c4c1066d3ed |
| 0144 | sched/core: Refuse SCHED_FLAG_KEEP_PARAMS that would change the policy or the class | Mathieu Desnoyers <mathieu.desnoyers@efficios.com>: Backport of 9e86bd0f478d ("sched/core: Refuse SCHED_FLAG_KEEP_PARAMS that would change the policy or the class"). commit 9e86bd0f478d |
| 0145 | btrfs: fix incorrect memory copying in BTRFS_IOC_GET_SUPPORTED_FEATURES | Filipe Manana <fdmanana@suse.com>: In btrfs_control_ioctl() we always assume the argument from user space matches a 4096 bytes buffer, for a struct btrfs_ioctl_vol_args. commit 9420a407be0c |
| 0146 | fuse: cache unsupported ioctl requests | Stanislav Kinsburskii <skinsburskii@gmail.com>: A server that does not implement FUSE_IOCTL returns -ENOSYS for each request. commit 3ad2a1439bb8 |
| 0147 | tick/nohz: Reset got_idle_tick when entering dynticks idle | Marco Crivellari <marco.crivellari@suse.com>: A tick firing after the last tick_nohz_idle_got_tick() and before tick_nohz_idle_exit() leaves got_idle_tick set, and the next cpuidle_idle_call() then assumes that a later dynticks idle period was ended by the tick. commit beac82621024 |
| 0148 | cpuidle: Do not reinstall the idle handler while paused | Wondertan <hlibwondertan@gmail.com>: The PM core pauses cpuidle before taking secondary CPUs offline during system-wide transitions and resumes it after bringing them back online (pm_sleep_disable_secondary_cpus()/pm_sleep_enable_secondary_cpus()), so that CPUs do not enter cpuidle-managed idle states in that window. commit e70bfb144a97 |
| 0149 | platform/x86/intel/pmc: Don't truncate HW sleep time and match an enabled LPM latch | HyeongJun An <sammiee5311@gmail.com>: Backport of a3418c3fe52e16f25953e63524bf63df3f98809e ("platform/x86/intel/pmc: Don't truncate HW sleep time to 32 bits") by HyeongJun An and 6af355b5a0125871f0ede905c303b80bfae34d7e ("platform/x86/intel/pmc: Fix mode check in pmc_core_lpm_latch_mode_write()") by Ian Rogers. commit a3418c3fe52e |
| 0150 | r8169: hold runtime PM reference while link is up | Brian Norris <briannorris@chromium.org>: Backport of 4b1a661697a3 and b297340771f7, which mainline merged after Linux 7.4 and which Linux 7.4 does not contain. commit 4b1a661697a3 |
| 0151 | platform/x86: thinkpad_acpi: Update charge_stop after it was applied and default it to 100 | Tom Hu <huxiaoying@kylinos.cn>: Backport of 9922b7609948781556189d6494508823de6b0fb2 ("platform/x86: thinkpad_acpi: Update charge_stop only after it was applied") and 8ccaa116651bd33e0ec9a80cf41ad753e39dfa04 ("platform/x86: thinkpad_acpi: Default charge_stop to 100 when unsupported"). commit 8ccaa116651b |
| 0152 | powercap: intel_rapl: Restore power limits after hibernation | Sebastien WALD <contact@sebastien-wald.fr>: rapl_pm_callback() saves the package power limits on PM_SUSPEND_PREPARE and restores them on PM_POST_SUSPEND, but does nothing for hibernation. commit a41dba949a2e |
| 0153 | intel_idle: disregard an empty ACPI _CST and allow _CST to be preferred | Rafael J. Wysocki <rafael.j.wysocki@intel.com>: Linux 7.4 does not contain 61f0ab20b98e ("intel_idle: Disregard ACPI _CST evaluation returning no states") or 1d7b1029b36f ("intel_idle: Allow ACPI _CST to be preferred to ACPI _LPI"). commit 61f0ab20b98e |
| 0154 | blk-cgroup: take one RCU lookup and refresh the blkg hint | Fengnan Chang <changfengnan@bytedance.com>: Linux 7.4 does not contain f35d17334448 ("blk-cgroup: skip bio association until a non-root blkcg is created"), a1d4406472c2 ("blk-cgroup: unify bio blkg lookup into a single RCU path"), or f3fa588da2a2 ("blk-cgroup: update the blkg lookup hint from the I/O path"). commit f35d17334448 |
| 0155 | mm/mglru: reparent without aging the parent memcg | Chris Mason <mason@kernel.org>: With MGLRU, steady reclaim from a parent memcg can livelock the offlining of a child and stall other cgroup operations behind cgroup_mutex. commit 9104a488e4d1 |
| 0156 | mm: page_alloc: honour defrag_mode in bulk alloc and capture | Kiryl Shutsemau (Meta) <kas@kernel.org>: Linux 7.4 does not contain Kiryl Shutsemau's 5ae57815ad6ba24d5d58cbfafa5ddafbd3a95f97 ("mm: page_alloc: add no_partial_pageblock_steal()"), Vlastimil Babka's b8513191ac65f05a2057e225d8752b462a131a4e ("mm, page_alloc: honour defrag_mode in the bulk allocation"), Kiryl Shutsemau's b26df3e3a1eef1d5309e4eaa0fcc67e5e3ba4ec2 ("mm: page_alloc: make compaction_capture() honour ALLOC_NOFRAGMENT"), Qi Wu's bc809e1ce98cfd7c7f6108118d5e5c515d3fd406 ("mm: page_alloc: do not capture HIGHATOMIC pages"), or Kiryl Shutsemau's 8bfa2f344e0bb4567eab4d5fe0496d5f10f73d6a ("mm: page_alloc: convert a whole block taken by compaction_capture()"). commit 8bfa2f344e0b |
| 0157 | mm: page_alloc: make watermark and compaction checks honour ALLOC_NOFRAGMENT | Kiryl Shutsemau (Meta) <kas@kernel.org>: Linux 7.4 does not contain Kiryl Shutsemau's bfbc73f7588a5605c028c0f132e4b800a10839c4 ("mm: page_alloc: add a watermark check that knows the migratetype") or c0b1c272333dafa5a947b1762f326f0871136ffa ("mm: page_alloc: make the high-order watermark check honour ALLOC_NOFRAGMENT"). commit c0b1c272333d |
| 0158 | mm/mglru: prefetch the previous folio in scan_folios() | Ridong Chen <chenridong@xiaomi.com>: isolate_lru_folios() and inc_min_seq() prefetch the next folio on the list while walking it, but scan_folios() does not. scan_folios() runs under the lruvec lock, so the cache miss on each folio's flags and lru fields is paid while the lock is held. commit 95f73c733d6c |
| 0159 | ASoC: SOF: Intel: hda: Fix NULL deref in hw_params and hw_free | Chen Yuxi <chenyuxi19@huawei.com>: When the topology and the machine driver DAI links do not match, the DAI widget may be missing and hda_dai_get_ops() returns NULL. commit 4c30a6661e53 |
| 0160 | block, bfq: put the stable merge ref that a new one overwrites | Rohit Goswami <rgoswami@ieee.org>: Local fix for a bfq_queue reference leak that Linux 7.4 and mainline have. |
| 0161 | blk-wbt: cap wb_recent_wait() boost to wb_normal under close_io() | Xing Ma <maxing.lan@bytedance.com>: In get_limit(), wb_recent_wait() currently shares the REQ_HIPRIO branch and unconditionally raises the writeback depth limit to max_depth. commit e592f40751d7 |
| 0162 | block: check request adjacency before blk_rq_merge_ok() | Fengnan Chang <changfengnan@bytedance.com>: Backport of commit 5705367ccee679, which mainline has and which Linux 7.4 does not contain. commit 5705367ccee6 |
| 0163 | sched/fair: balance groups by the tasks that can run | Srikar Dronamraju <srikar@linux.ibm.com>: Linux 7.4 does not contain Srikar Dronamraju's 02846e7c35c5fa7700da2a55f517d477f4a0d1d4 ("sched/fair: Exclude delayed-dequeued tasks from sum_nr_running") or 305ff902a21e35fcf199088dde3f4f6c7375fa7c ("sched/fair: Use runnable task imbalance for asymmetric groups"). commit 305ff902a21e |
| 0164 | mm/swap: make swap table allocation work under defrag_mode | Joshua Hahn <joshua.hahnjy@gmail.com>: Neither Linux 7.4 nor mainline contains Joshua Hahn's 1a76a1489a8b13b81f62b84c25c8d25f3651ea3f ("mm/swap: make swap table allocation more reliable for defrag_mode") or 0547b69ed82e47248999e4b12e82d56ca6fc4953 ("mm/swap: don't retry swap table allocation from reclaim context"); both ids are from the 7.4/fixes branch of CachyOS. commit 0547b69ed82e |
| 0165 | block, bfq: unlink a moved bfqq from the old position tree, and dispatch without queue_lock | Weiming Shi <bestswngs@gmail.com>: Linux 7.4 does not contain Weiming Shi's fc44bb70e4e451383dff101a067f0f99eb10b4b5 ("block, bfq: unlink bfqq from old group position tree on move") or Sasha Levin's 55587c73d4304b3b59a935923a11a24cf6256c53 ("blk-mq: don't skip a run without delay in blk_mq_delay_run_hw_queues()") and cc0210eaef31fc885b6aae0acadbfb6b355f93d2 ("block, bfq: don't take queue_lock under bfqd->lock in bfq_schedule_dispatch()"). commit fc44bb70e4e4 |
<!-- linux-rg-patch-table:end -->

`0105` calculates data checksums without `CONFIG_BTRFS_EXPERIMENTAL` and a
fast fsync waits for ordered IO before it copies the sums. The option stays
off. Zone placement is not included, and the include added by `0097` in
`fs/btrfs/compression.c` is unchanged. develop had already published `0104`
for the dst tclassid backport in 7.4-13, so this backport is `0105`. A QEMU
TCG guest, with `thread=multi` and no KVM, 4 vCPUs, 2 GiB, virtio-blk,
crc32c, KASAN and lockdep, and the experimental option unset, wrote 64 MiB
seven times on each kernel, alternating. fio `job_runtime` median was
134394 ms without this patch (range 124766 to 144281) and 135063 ms with it
(range 128372 to 148121). The ranges overlap, so that is not a measured
speed change. A later 4 MiB write entered `csum_one_bio_work` on a kworker
only with this patch: work hits were 0 on every round without it and 2, 3,
2, 3, 2, 3, 3 with it. The guest reported no KASAN or lockdep fault. The
same kernel, with 1 GiB of RAM and twelve processes spinning, overwrote 16
MiB by asynchronous `O_DIRECT` while a fast fsync ran, fsynced again after
the writes completed, and reset without unmounting. Five rounds each read
4096 blocks after remount, with eio 0, stale 0 and bad 0. Each fsync during
the writes returned 0, and all 16 writes had finished by the time it
returned. No checksum failure was reported.

`0109` keeps the data of a file that a directory fsync logged only as
existing, once that inode has been evicted, and it returns the ends of
the subvolume sync queue in deletion order. `CONFIG_BTRFS_EXPERIMENTAL`
stays off. `0105` is not touched. A QEMU TCG guest, with `thread=multi`
and no KVM, 4 vCPUs, 2 GiB, virtio-blk, crc32c, KASAN and lockdep, deleted
two subvolumes one after the other, did a 64 KiB direct write, dropped
caches with the directory held open, fsynced the directory and then the
file, and reset without unmounting. Without this patch the file came back
at size 0. With it the size was 65536 and every byte was the written
value. The deleted ids were 257 then 258, and both were still queued:
`PEEK_LAST` was 257 without this patch and 258 with it. An open of a name
in a deleted subvolume, while a directory fd there was still open, returned
`ENOENT` on both kernels, so this guest does not show that lookup change.
No KASAN report and no lockdep warning.

`0110` stops KVM from resetting a dirty ring entry it has not pushed, and
disables preemption for the push. Only `virt/kvm/dirty_ring.c` changes.
One QEMU TCG boot of each kernel, 4 vCPUs, 2 GiB, generic KASAN and
lockdep, on an emulated AMD processor with SVM. VMX is not supported on
that CPU. The guest loads `kvm_amd` (`npt Y`) and runs the VM on
`/dev/kvm` inside the guest. Without the patch the push warned once and
the harvest cleared 0. With it there was no warning and the harvest
cleared 1. The page was slot 1, offset 0. This run did not preempt the
push, so the preemption race from `8edb2a45c382` was not shown.
`virt/kvm/dirty_ring.c` has no warning with `W=1`. The `w1` job checks
that build. `ci/kvm-dirty-ring` runs the guest.

`0111` is six deadline fixes from Linux 7.5, and only
`kernel/sched/deadline.c` changes. A throttled task switched out and
back before its 0-lag time was still alive 2 s after `SIGKILL` in each
of eight boots, and with the patch it exited in 10 ms to 996 ms.
A second reservation of 3.1 s every 4 s returned `EBUSY` without the
patch and 0 with it. The guest has 4 vCPUs and `sched_rt_runtime_us`
of 300000, so one such reservation fits beside the fair servers and two
do not. `5582a6d907c9` can leave real-time and fair tasks on that CPU
waiting until an rtmutex owner unlocks. `ci/sched-deadline` checks both.

`0112` avoids OOM kills during zswap writeback. One QEMU TCG guest of
each kernel, 2 vCPUs, 2 GiB, virtio swap, zstd, KASAN and lockdep, held a
32 MiB anonymous mapping in a cgroup. `memory.max` was lowered until
zswap `stored_pages` was 6240, then `memory.max` and `memory.swap.max`
were set to that cgroup's current usage, and the zswap shrinker scanned
the cgroup. Without this patch `oom_kill` in `memory.events` went from 0
to 1 and the process was killed. `reject_reclaim_fail` went from 0 to 16,
`written_back_pages` from 0 to 2941, and `stored_pages` from 6240 to 1.
With the patch `oom_kill` stayed 0 and the process stayed alive.
`written_back_pages` went from 0 to 396, `reject_reclaim_fail` from 0 to
1, and `stored_pages` from 6240 to 5844, which is 6240 minus the 396 pages
written back. Neither guest reported a KASAN fault or a lockdep warning.
`drop_caches` can start the same writeback, and this guest does not call
it. `ci/zswap-writeback` runs that guest.

`0113` counts a gapped discard as more than one segment on a queue that
takes a single range. Only `block/blk-merge.c` changes. A request merged
on dm-multipath, whose origin was nvme, was cloned onto virtio-blk after
a table reload. Without the patch the 65536-byte gap between two
65536-byte discards came back as zeros, and the second range stayed
`0x5A`. With the patch the clone was rejected (`2 > 1` segments) and all
196608 bytes stayed `0x5A`. Both discards returned 0 without the patch
and 5 with it. `BLKDISCARD` holds the inode lock until it returns, so
this guest submits both bios under one plug. That submitter is not part
of the package. One QEMU TCG boot of each kernel, 2 vCPUs, 2 GiB, generic
KASAN and lockdep, reported no KASAN fault and no lockdep warning.
`block/blk-merge.o` has no warning with `W=1`. `ci/discard-gap` runs
that guest.

`0114` does not quiesce the queue when `elevator_set_default()` attaches
`mq-deadline`. Only `block/elevator.c` and `block/elevator.h` change. A
later change of the scheduler still quiesces. One QEMU TCG boot of each
kernel, `qemu64`, 4 vCPUs, 2 GiB, generic KASAN and lockdep, loaded
`scsi_debug` with 8 LUNs. `sda` through `sdh` each read
`none [mq-deadline]`. The function-graph trace recorded one
`blk_mq_quiesce_queue` inside each of the 8 `elevator_set_default` calls
without the patch, and 0 with it. No call of that function sat outside
`elevator_set_default`. The nested quiesce took 8.3 ms to 16.4 ms. The
whole call took 123.0 ms to 147.1 ms without the patch and 113.9 ms to
143.6 ms with it, so this guest does not show a shorter registration.
`block/elevator.c` has no warning with `W=1` for GCC and Clang.
`ci/elevator-default` runs the guest.

`0115` keeps a congested readahead going when a cached page has split
the window. Page 10 of a 21-page file was already cached, and the async
tail started at page 16. The daemon logged pages 0-9 without the patch.
With it, the same daemon also logged pages 11-20, which include 16-20,
after the reply to the first read. `ci/fuse-async-ra` runs that guest.

`0117` does not take the XFS IOLOCK for `POSIX_FADV_WILLNEED`, so 40 of
those calls on a 6 MiB file finish in 0.628 s (0.608 to 0.686) while a
buffered writer loops, instead of 6.839 s (6.274 to 7.209). An unaligned
direct write that fails halfway can leave stale pages that this
readahead brought in, as aligned direct writes already can.
Those five boots ran the v7.4-15 series through `0112`, one kernel with
this patch and one without it. `uname` prints 7.4.0.
`fs/xfs/xfs_file.c` has no warning with `W=1`. The harness defaults to
an 18 MiB file, because a faster host finished this 6 MiB file in 3.130 s
without the patch. A patched run must finish in under 3 s and the
unpatched sum must be at least 4 times the patched sum.

`0118` resolves the epoll instance through the registered file. The guest
closed fd 0, registered the epoll fd at fixed slot 0, and submitted the
control with the fixed-file flag. The completion was -9 without the patch
and 0 with it. `epoll_wait` saw the pipe only with the patch.
`ci/io-uring-epoll-fixed` runs that guest.

`0119` reports a short writeback reply and refuses a store into a bad
inode. Mainline merged `7eb8743b0639`, then `2bb86348b073`, then
`2e8bc2927fa5`. The hunks do not depend on one another. The daemon
answered one writeback `FUSE_WRITE` of `short` at offset 0, length
4096, with size 2048, and did not see the tail.
`pwrite` returned 4096 on both kernels. `fsync` returned 0 without the
patch and 5 with it. A forced `statx` of `bad` returned 5 on both, and
the following store completed without the patch and raised `SIGBUS`
with it. `fs/fuse/file.o` has no warning with `W=1` for GCC or Clang.
`ci/fuse-writeback` runs that guest.

`0120` returns the `2*HZ` cap from `calculate_high_delay()` when the
64-bit product of `max_overage` and `HZ` wraps. Only `mm/memcontrol.c`
changes. It applies on top of `0075`, `0085`, `0087` and `0097`.
`memory.high` has no lower bound. At HZ 1000 the product wraps once a
cgroup is about 130 times over its limit, and the wrapped value can be
0. With `memory.high` at one page and usage at 2049 pages,
`max_overage` is 2^31, the product is 0, and the caller takes the
`penalty_jiffies <= HZ / 100` exit. That skips the sleep and the
reclaim retry. One QEMU TCG boot of each kernel, `qemu64` with
`thread=multi` and no KVM, 2 vCPUs, 2 GiB, generic KASAN and lockdep.
A user task touched one more page. Without the patch
`schedule_timeout_killable` was not entered (`calls=0`, `timeout=none`).
With the patch it was entered once, with `timeout=2000`, which is
`2*HZ` at HZ 1000. Usage was 2049 pages and `memory.high` was 4096
bytes on both. Neither guest reported a KASAN fault or a lockdep
warning. `mm/memcontrol.o` has no warning with `W=1` for GCC or Clang.
`ci/memcg-high-overflow` runs that guest.

`0121` returns 0 from a `WAIT_FOR_ONE` subvolume sync once the cleaner
drops the deleted subvolume, and writes the NUL at the end of the label.
One QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no
KVM, 2 vCPUs, 2 GiB, virtio-blk, crc32c, generic KASAN and lockdep.
Subvolume 256 was queued (the dead-root count went from 0 to 1) and the
wait was the only attempt. It returned -1 with errno 2 after 61424145 us
without the patch, and 0 after 60400155 us with it. The label `rg121`
came back as `7267313231585858` without the patch and
`7267313231005858` with it: byte 5 is 88, then 0, and byte 6 stays 88.
Id 999999 returned errno 2 in 111 us and 122 us. Neither guest reported
a KASAN fault or a lockdep warning. `fs/btrfs/ioctl.o` has no warning
with `W=1` under GCC. `ci/btrfs-subvol-wait` runs that guest.

`0122` clears the full flag and refreshes per-profile space after a
shrink that fails with `-ENOSPC`. The guest resized a 2 GiB device to
268435456. Both kernels returned errno 28 and restored the size to
2147483648. Unallocated space was 1472200704 before the write. The
following 33554432-byte write stored 25100288 bytes and returned errno
28 without the patch, and the data chunks stayed 444596224. With the
patch the write stored 33554432 bytes and returned 0, and the data
chunks grew to 662700032. Those boots ran the v7.4-16 series through
`0118`, one kernel with this patch and one without it. `uname` prints
7.4.0. The log prints `BORE CPU Scheduler modification 7.0.6`.
`ci/btrfs-shrink-enospc` runs that guest.

`0123` skips a slot that writeback has already queued. The guest wrote
one page at index 7 and stored `page_index=7` twice. The backing device
held 2 copies of that page without the patch and 1 copy with it. `stat`
reported 16 sectors without the patch and 8 with it. `bd_writes` was 2
and then 1. `bd_count` stayed 1 on both kernels, because the second
completion drops the block it reserved. `ci/zram-writeback` runs that
guest.

`0124` restores the IPv6 operations when a socket reconnects after an
IPv4-mapped connection. The guest connects to `::ffff:127.0.0.1`,
disconnects with `AF_UNSPEC`, connects to `::1`, and injects 24 segments
with a 384-byte destination options header. Without the patch the native
connect stayed in state 2 and the log reported a KASAN write of size 47
in `__ip_options_echo` at `ffff8880030af958`. With the patch each of four
attempts reached state 1, then state 8, with `tcp_v4_do_rcv` at 0 and
`tcp_v6_send_reset` at 24. The guest leaves MPTCP off, and `w1.sh`
builds with MPTCP off, so that build does not compile the MPTCP branch.
MPTCP-on builds compiled with 0 warnings. `ci/tcp-v6-reconnect` runs
that guest.

`0125` keeps the HTB scan start in the active row when a leaf drops its
last packet during dequeue. Class 1:10 is netem with a 500 ms delay and
an inner blackhole qdisc. Class 1:20 is plug. A helper on the sender's
CPU releases that plug 1500 ms after the two sends. One QEMU TCG boot of
each kernel, `qemu64` with `thread=multi` and no KVM, 2 vCPUs, 2 GiB,
generic KASAN and lockdep. Without this patch the result was
`magic=0 peer=0 drop_seen=0 other=0 early=13897693 late=0 magic_ms=none stack=0`.
With it the result was
`magic=1 peer=1 drop_seen=0 other=0 early=19879628 late=75028108 magic_ms=2154 stack=0`.
Neither guest reported a KASAN fault or a lockdep warning, and
`debug_locks` stayed 1. `net/sched/sch_htb.o` has no warning with `W=1`
for GCC or Clang.
`ci/htb-dequeue-spin` runs that guest.

`0126` rejects a coalesced MMIO zone whose size does not fit in an `int`.
`zone->size` is a `u32` and `kvm_io_bus_register_dev()` takes an `int`, so
`0x80000000` becomes negative. `coalesced_mmio_in_range()` returns 0 for a
negative length, and unregister then returns 0 without removing the device.
Both ioctls now return `-EINVAL` when `size` is greater than `INT_MAX` or
when `pio` is not 0 or 1. One QEMU TCG boot of each kernel, 2 vCPUs and
2 GiB, generic KASAN and lockdep. `uname` prints 7.4.0. The log prints
`BORE CPU Scheduler modification 7.0.6`. Without the patch the result was
`huge_reg=0 huge_unreg=0`. With it the result was `huge_reg=-22 huge_unreg=-22`.
A 4-byte zone stayed `small_reg=0 small_unreg=0` on both, and both results
had `kasan=0 lockdep=0`. `debug_locks` stayed 1.
`virt/kvm/coalesced_mmio.o` has no warning with `W=1` for GCC or Clang.
Only `virt/kvm/coalesced_mmio.c`
changes. `ci/kvm-coalesced-mmio` runs the guest.

`0127` lets a shut down XFS filesystem remount read-only. `xfs_remount_ro()`
no longer fails the remount when `sync_filesystem()` returns `EIO` after
the shutdown, and `xfs_remount_rw()` returns `EIO` while the filesystem
is shut down. Only `fs/xfs/xfs_super.c` changes. `0117` still owns
`fs/xfs/xfs_file.c`. One QEMU TCG
boot of each kernel, `qemu64` with `thread=multi` and no KVM, 2 vCPUs,
2 GiB, virtio-blk, generic KASAN and lockdep. Both guests reported
`write_errno=5`. Without the patch `remount,ro` returned -1 with errno 5
and the mount stayed `rw`. The following `remount,rw` returned 0 because
the mount was still read-write, so that call did not run
`xfs_remount_rw()`. With the patch `remount,ro` returned 0 and the
mount was `ro`, and `remount,rw` returned -1 with errno 5 while the mount
stayed `ro`. The patched log does not contain `reserving per-AG metadata`.
Neither guest reported a KASAN fault or a lockdep warning, and
`debug_locks` stayed 1. `fs/xfs/xfs_super.o` has no warning with
`W=1` for GCC or Clang. `ci/xfs-shutdown-remount` runs that guest.

`0128` arms an absolute deadline on a BPF event loop. The patched
`loop_step` sets `timeout_ns` 100000000 ns ahead and submits nothing, so
no completion is pending. The unpatched program sets no deadline
(`armed=0`, `timeout_ns=0`) and waits for a completion that never
arrives, until the 3 s alarm. One QEMU TCG boot of each kernel, `qemu64`
with `thread=multi` and no KVM, 2 vCPUs, 2 GiB, generic KASAN and
lockdep. Without the patch the enter returned on that alarm:
`steps=1 wait_res_n=0 wake=none etime=0 enter=-4 elapsed_ns=3005626392
bpf_elapsed_ns=0 delta_ns=0 armed=0 timeout_ns=0 cq_tail=0 sq_tail=0`.
With the patch the enter returned on the deadline and the next step
ran: `steps=2 wait_res_n=-62 wake=ETIME etime=1 enter=0
elapsed_ns=101259992 bpf_elapsed_ns=100526315 delta_ns=100000000
armed=1 timeout_ns=13686840456 cq_tail=0 sq_tail=0`. Neither guest
reported a KASAN fault or a lockdep warning, and `debug_locks` stayed
1. `io_uring/loop.o` and `io_uring/bpf-ops.o` have no warning with
`W=1` for GCC or Clang.
`ci/io-uring-bpf-loop-timeout` runs that guest.

`0129` frees a qgroup from `qgroup_release()` when the last kobject
reference drops. The guest delays that release by 1 to 4 seconds.
Delayed kobject release is enough to trigger the use-after-free when
quota is turned off. The concurrent read of `qgroups/0_<id>/referenced`
exercises that race for the whole window.
Without the patch the result was `cycles=4 reads=421 span=421 ms=2994
id=5 referenced=0 paths=3`, `debug_locks` was 0, and the log had 564
`BUG: KASAN:` lines. The first of those was a write of size 8 in
`enqueue_timer` at `ffff888071f46d70`. 12 were
`BUG: KASAN: slab-use-after-free in qgroup_release+0x10/0x20`. The
first of those was a write of size 232 at `ffff888071d5e4e0`. With the patch
the result was `cycles=4 reads=250 span=247 ms=2379 id=5 referenced=0
paths=3`, `debug_locks` stayed 1, and the log had no KASAN report.
`ci/btrfs-qgroup-sysfs` runs
that guest.

`0130` bounds a backward QFQ slot rotation. The guest puts TBF over QFQ
and sends 512-byte frames. Without the patch the log reports
`KASAN: slab-out-of-bounds in qfq_choose_next_agg` and the trace includes
`tbf_dequeue` and `packet_sendmsg`. With the patch the same guest prints
`done pre=62 gap=6 final=80 tx=150`, `debug_locks=1`, and no KASAN or
lockdep report. `net/sched/sch_qfq.o` has no warning with `W=1` for GCC
or Clang.
`ci/qfq-slot-rotation` runs that guest.
`0131` packs the CHOKe ring before an admit that would step `tail` onto
`head`. An interior match clears a slot and leaves the span in place.
With `limit` 4 the unpatched ring has mask 7. One QEMU TCG boot of each
kernel, `qemu64` with `thread=multi` and no KVM, 2 vCPUs, 2 GiB, generic
KASAN with stack instrumentation and lockdep. The guest stopped the
single transmit queue and matched a flow that was not at the head until
the span reached the mask. Without this patch the result was
`kernel=old head=0 tail=0 qlen=4 span=0 mask=7 limit=4 matched=4 live=4 delivered=0 wrapped=1 compress=0 anchor=0 steps=13`.
Dequeue delivered nothing. With this patch the ring is mask 15. The
result was
`kernel=new head=0 tail=4 qlen=4 span=4 mask=15 limit=4 matched=12 live=4 delivered=4 wrapped=0 compress=1 anchor=1 steps=49`.
All 4 queued packets were delivered, including the anchor. Neither guest
reported a KASAN fault or a lockdep warning, and `debug_locks` stayed 1.
`net/sched/sch_choke.o` has no warning with `W=1` for GCC or Clang.
`ci/choke-ring-wrap` runs that guest.

`0132` retries a short write to a loop backing file. The backing file is
FUSE. `OPEN` answers with `FOPEN_DIRECT_IO`, and `INIT` leaves writeback
off. The loop direct-io flag stays off, so the driver uses the buffered
completion path. The guest submits one 8192-byte `O_DIRECT` write of the
loop device. One QEMU TCG boot of each kernel, `qemu64` with
`thread=multi` and no KVM, 2 vCPUs, 2 GiB, generic KASAN with stack
instrumentation and lockdep. `uname` prints 7.4.0. `queue max_sectors_kb`
was 1280 and the logical block size was 512. Without this patch the
daemon logged `offset=0 length=8192 reply=4096 cache=0` and `writes=1`.
The result was `pwrite=8192 pread=8192 match=4096 tail0=4096 dio=0 lbs=512`.
The second 4096 bytes read back as zeros. With this patch the
daemon also logged `offset=4096 length=4096 reply=4096 cache=0` and
`writes=2`. The result was
`pwrite=8192 pread=8192 match=8192 tail0=0 dio=0 lbs=512`.
Neither guest reported a KASAN fault or a lockdep
warning, and `debug_locks` stayed 1. `drivers/block/loop.o` has no
warning with `W=1` for GCC or Clang when `CONFIG_FRAME_WARN` is 3072.
Clang with the default of 2048 reports a 2456-byte frame in `lo_ioctl`,
which this patch does not edit. GCC did not report that frame. The boots
above used GCC at 2048. `ci/loop-short-write` runs that guest.

`0133` writes the virtio-blk cache mode back after a reset. The guest
stores write through on virtio-blk-pci, then writes `1` to the PCI
function `reset` file. One QEMU TCG boot of each kernel, `qemu64` with
`thread=multi` and no KVM, 2 vCPUs, 2 GiB, generic KASAN and lockdep.
The machine is `q35`. The device is modern-only on a PCIe root port,
with `config-wce=on` and `write-cache=on`. `reset_method` was
`flr pm bus`. The guest appends `no_timer_check` because the IO-APIC
timer check panics under TCG on `q35`. Both guests switched to the TSC.
The workflow uses KVM and does not pass `no_timer_check`. Without this
patch the result was
`trigger=flr initial="write back" armed="write through" after="write back" queue_before="write through" queue_after="write through" reset_ret=0`.
With this patch the result was
`trigger=flr initial="write back" armed="write through" after="write through" queue_before="write through" queue_after="write through" reset_ret=0`.
`queue/write_cache` stayed write through on both. Neither guest reported
a KASAN fault or a lockdep warning, and debug_locks stayed 1.
`drivers/block/virtio_blk.o` has no warning with `W=1` for GCC or Clang.
`ci/virtio-blk-cache-restore` runs that guest. s2idle is not measured here.
`0134` passes the `nowait` argument of `copy_one_range()` into
`prepare_one_folio()`. A buffered `RWF_NOWAIT` write of a plain COW
file returns `EAGAIN` before that function. The guest marks the empty
file `FS_NOCOW_FL` and fallocates one page, drops it with
`POSIX_FADV_DONTNEED`, and checks `mincore`. A read of that page on
btrfs over `dm-delay` holds the folio lock for a 3000 ms read delay
while `pwritev2` of the same page uses `RWF_NOWAIT`. One QEMU TCG boot
of each kernel, `qemu64` with `thread=multi` and no KVM, 2 vCPUs,
2 GiB, virtio-blk, a 256 MiB image, crc32c, generic KASAN and lockdep.
This machine has no KVM device. The read delay is 3000 ms and the write
delay is 0. Both boots printed `reader state=D wchan=folio_wait_bit_common`
before the racing write. Without this patch the result was
`btrfs-nowait-folio: result delay_ms=3000 read_ms=3140 write_ms=1779 write_ret=4096 write_errno=0 read_ret=4096 read_errno=0 read_alive=1 read_state=R read_wchan=0 data=b2 read_data=b2 follow_ret=4096 follow_errno=0 follow_ms=2`.
The write returned 4096 after 1779 ms and the page became `b2`. With
this patch the result was
`btrfs-nowait-folio: result delay_ms=3000 read_ms=3166 write_ms=14 write_ret=-1 write_errno=11 read_ret=4096 read_errno=0 read_alive=1 read_state=D read_wchan=folio_wait_bit_common data=a1 read_data=a1 follow_ret=4096 follow_errno=0 follow_ms=47`.
The write returned -1 with errno 11 after 14 ms, the page stayed `a1`,
and the read was still in disk sleep. A later nowait write returned
4096 on both kernels, in 2 ms and in 47 ms. Neither guest reported a
KASAN fault or a lockdep warning, and `debug_locks` stayed 1. A TCG
time is not a time on a machine. The guest is one 4096-byte page.
`fs/btrfs/file.o` has no warning with `W=1` for GCC or Clang.
`ci/btrfs-nowait-folio` runs that guest.

`0135` keeps inode32 when a remount names neither inode32 nor inode64.
A remount context starts as inode64, so `xfs_fs_reconfigure()` clears
`XFS_FEAT_SMALL_INUMS` on an inode32 mount. Only `fs/xfs/xfs_super.c`
changes. `0127` edits that file and does not touch `xfs_init_fs_context`.
`0117` still owns `fs/xfs/xfs_file.c`. One QEMU TCG boot of each kernel,
`qemu64` with `thread=multi` and no KVM, 2 vCPUs, 2 GiB, virtio-blk, a
512 MiB disk, generic KASAN and lockdep. The guest calls `mount(2)`
with source `/dev/vda` and data `inode32`, then again with source
`/dev/vda`, `MS_REMOUNT|MS_NOATIME`, and no filesystem data. That is
`mount -o remount,noatime /dev/vda /mnt`. Both guests reported
`before=inode32` and `noatime=1`. Without the patch the result was
`after=inode64`, and `/proc/mounts` read
`/dev/vda /mnt xfs rw,noatime,inode64,logbufs=8,logbsize=32k,noquota 0 0`.
With the patch the result was `after=inode32`, and `/proc/mounts` read
`/dev/vda /mnt xfs rw,noatime,inode32,logbufs=8,logbsize=32k,noquota 0 0`.
Before the remount both kernels read
`/dev/vda /mnt xfs rw,relatime,inode32,logbufs=8,logbsize=32k,noquota 0 0`.
A later remount that passes data `inode32` reported `named=inode32` on
both kernels, and `/proc/mounts` read
`/dev/vda /mnt xfs rw,noatime,inode32,logbufs=8,logbsize=32k,noquota 0 0`.
That named remount is not the gate. `mount(8)` given
only the mount point resends the current options and hides the bug.
Neither guest reported a KASAN fault or a lockdep warning, and
`debug_locks` stayed 1. This disk does not show an inode number above
32 bits. `fs/xfs/xfs_super.o` has no warning with `W=1` for GCC or
Clang. `ci/xfs-inode32-remount` runs that guest.

`0136` reads `mptcp_data_avail()` from a passive MPTCP Fast Open instead
of subtracting a 32-bit negated map sequence from `ack_seq`. One QEMU
TCG boot of each kernel, `qemu64` with `thread=multi` and no KVM, 2
vCPUs, 2 GiB, generic KASAN with stack instrumentation and lockdep.
The guest printed `tcp_fastopen=3`. The listener and the client set
`TCP_FASTOPEN_NO_COOKIE`, because that sysctl still asks for a cookie
and this guest has none cached. The client sends 500 bytes in the SYN.
`ioctl(FIONREAD)` runs before `read`. Without this patch the result was
`kernel=old fionread=2147483647 read=500 sent=500 mptcp=1 proto=262 passive=1 flags=2 fastopen=3 bytes=500 info_errno=0 token=4028039729`.
With this patch the result was
`kernel=new fionread=500 read=500 sent=500 mptcp=1 proto=262 passive=1 flags=2 fastopen=3 bytes=500 info_errno=0 token=137040766`.
`TCPFastOpenPassive` rose by 1 on both, the fallback flag was clear, and
the remote key was present. Neither guest reported a KASAN fault or a
lockdep warning, and `debug_locks` stayed 1. `net/mptcp/protocol.o` has
no warning with `W=1` for GCC or Clang. This guest does not call
`TCP_CM_INQ` and does not measure receive-buffer autotuning or a queued
`DATA_FIN`. `ci/mptcp-tfo-siocinq` runs that guest.

`0137-kvm-set-vcpu-events.patch` rejects `KVM_SET_VCPU_EVENTS` before it
changes vCPU state. The triple-fault check used to run after
`process_nmi()` and after the write of exception, interrupt, NMI, and
SIPI state. `CONFIG_KVM_SMM=y` here, so the SMM half of that check is
compiled out. The guest creates a VM and a vCPU and does not enable
`KVM_CAP_X86_TRIPLE_FAULT_EVENT`. `KVM_CHECK_EXTENSION` returns 1. The
set uses flags 33, `nmi.pending` 1, `triple_fault.pending` 1,
`exception.pending` 1, and exception vector 13. One QEMU TCG boot of
each kernel, `max,+svm,vendor=AuthenticAMD` with `thread=multi`, 2
vCPUs, 2 GiB, generic KASAN and lockdep. The host has no `/dev/kvm`.
The CI job requires `/dev/kvm`. `uname` prints 7.4.0. The log prints
`BORE CPU Scheduler modification 7.0.6`. Both guests printed
`kvm_amd npt Y` and `debug_locks=1`. `kvm_amd` reported nested paging.
`kvm_intel` reported `VMX not supported by CPU`, and its `ept`
parameter still read Y. Without the patch the result was
`api=12 cap=1 enabled=0 set=-22 nmi_before=0 nmi_after=1 exc_nr_before=0 exc_nr_after=13 exc_pending_before=0 exc_pending_after=0 triple_before=0 triple_after=0 flags_before=13 flags_after=13 same=0 kasan=0 lockdep=0`.
With it the result was
`api=12 cap=1 enabled=0 set=-22 nmi_before=0 nmi_after=0 exc_nr_before=0 exc_nr_after=0 exc_pending_before=0 exc_pending_after=0 triple_before=0 triple_after=0 flags_before=13 flags_after=13 same=1 kasan=0 lockdep=0`.
Both calls returned `-EINVAL`. Neither guest reported a KASAN fault or
a lockdep warning. `arch/x86/kvm/x86.o` has no warning with `W=1` for
GCC or Clang, with generic KASAN and lockdep. Only `arch/x86/kvm/x86.c` changes.
`0051` and `0062` edit other parts of that file. The hunks apply at an
offset of 9 lines, with fuzz 0. `ci/kvm-set-vcpu-events` runs the guest.

`0138` adds `SO_PASSCRED_THREAD` beside `SO_PASSCRED`. `SCM_CREDENTIALS`
still carries the thread-group leader. `SCM_CREDENTIALS_THREAD` carries
the sending thread's tid. x86 uses option number 88 from
`asm-generic/socket.h`. `0045` edits `net/core/scm.c` and `net/core/sock.c`.
`0057` edits `net/core/sock.c`. This patch does not edit `net/socket.c`.
One QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no
KVM, 2 vCPUs, 2 GiB, generic KASAN with stack instrumentation and
lockdep. An
`AF_UNIX` `SOCK_DGRAM` pair. The receiver calls
`setsockopt(SO_PASSCRED_THREAD)`. A thread that is not the group leader
is created on both kernels. The unpatched `uname -rv` was `7.4.0 #1 SMP
PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00 +0000`. Without this patch the
result was
`so-passcred-thread: result kernel=old opt=88 setsockopt=-1 errno=92 getsockopt=-1 tid=57 pid=56 leader_type=0 leader_ucred=0 thread_type=0 thread_ucred=0 trunc=0`.
`setsockopt` failed with `ENOPROTOOPT`. The patched `uname -rv` was
`7.4.0 #2 SMP PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00 +0000`. With
this patch the result was
`so-passcred-thread: result kernel=new opt=88 setsockopt=0 errno=0 getsockopt=1 tid=58 pid=57 leader_type=2 leader_ucred=57 thread_type=6 thread_ucred=58 trunc=0`.
`SCM_CREDENTIALS_THREAD` carried tid 58, and `SCM_CREDENTIALS` carried
leader pid 57. Neither guest reported a KASAN fault or a lockdep
warning, and `debug_locks` stayed 1. `net/core/scm.o`, `net/core/sock.o`,
and `net/unix/af_unix.o` have no warning with `W=1` for GCC or Clang.
The guest is `SOCK_DGRAM` only and does not call the option on a socket
that is not `AF_UNIX`. `ci/so-passcred-thread` runs that guest.

| Change | Before | After | Guest |
| --- | --- | --- | --- |
| `0138`, `setsockopt(SO_PASSCRED_THREAD)` on an `AF_UNIX` `SOCK_DGRAM` socket, then `recvmsg` from a non-leader thread | `setsockopt=-1 errno=92 tid=57 pid=56` | `setsockopt=0 thread_type=6 thread_ucred=58 tid=58 pid=57` | one QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no KVM, 2 vCPUs, 2 GiB, generic KASAN and lockdep; `ENOPROTOOPT` without the patch, sender tid in `SCM_CREDENTIALS_THREAD` with it |

`0139` keeps the full length of an odd-sized ephemeral range in
`inet_csk_find_open_port()`. `bind()` to port 0 in a three-port range
used to return `EADDRINUSE` while port 40002 was free. One QEMU TCG
boot of each kernel, `qemu64` with `thread=multi` and no KVM, 2 vCPUs,
2 GiB, generic KASAN with stack instrumentation and lockdep. The guest
sets `ip_local_port_range` to 40000 40002, holds 40000 and 40001, and
binds port 0 for IPv4 and for `IPV6_V6ONLY` IPv6. `ip_autobind_reuse`
stayed 0. The unpatched `uname -rv` was
`7.4.0 #1 SMP PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00 +0000`.
Without this patch the IPv4 result was
`tcp-bind-odd-port: result kernel=old family=4 range_lo=40000 range_hi=40002 hold0=0 hold1=0 explicit=0 explicit_errno=0 bind0=-1 bind0_errno=98 port=0`.
The IPv6 result was
`tcp-bind-odd-port: result kernel=old family=6 range_lo=40000 range_hi=40002 hold0=0 hold1=0 explicit=0 explicit_errno=0 bind0=-1 bind0_errno=98 port=0`.
The patched `uname -rv` was
`7.4.0 #2 SMP PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00 +0000`.
With this patch the IPv4 result was
`tcp-bind-odd-port: result kernel=new family=4 range_lo=40000 range_hi=40002 hold0=0 hold1=0 explicit=0 explicit_errno=0 bind0=0 bind0_errno=0 port=40002`.
The IPv6 result was
`tcp-bind-odd-port: result kernel=new family=6 range_lo=40000 range_hi=40002 hold0=0 hold1=0 explicit=0 explicit_errno=0 bind0=0 bind0_errno=0 port=40002`.
Both guests printed
`ip_local_port_range: prefer different parity for start/end values.`
Neither guest reported a KASAN fault or a lockdep warning, and
`debug_locks` stayed 1. `net/ipv4/inet_connection_sock.o` has no warning
with `W=1` for GCC or Clang, with generic KASAN and lockdep.
`51-linux-rg-net-rgam5terra.conf` sets `ip_local_port_step_width` to
100. That sysctl covers `connect()`. This patch fixes `bind()`.
`__inet_hash_connect()` still rounds a namespace-wide range, so
`connect()` can still miss a port. The guest does not exercise MPTCP.
The measured boots used TCG, not KVM. `ci/tcp-bind-odd-port` runs the
guest.

| Change | Before | After | Guest |
| --- | --- | --- | --- |
| `0139`, `bind()` to port 0 in a three-port `ip_local_port_range` | `bind0=-1 bind0_errno=98 port=0` for IPv4 and IPv6 | `bind0=0 bind0_errno=0 port=40002` for IPv4 and IPv6 | one QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no KVM, 2 vCPUs, 2 GiB, generic KASAN and lockdep; `EADDRINUSE` without the patch, port 40002 with it |

`0140` keeps the last byte of a PSI trigger write. `psi_write()` copied
at most 32 bytes and stored a NUL in the last copied byte. A write of
`some 5000000 10000000` is 21 bytes and has no newline. The last byte
became NUL, so the window parsed as 1000000. The threshold 5000000 is
larger than that window, and the write returned `-EINVAL`. The parser
now copies at most 31 bytes and stores the NUL after them. A write
returns the caller's byte count. The newline form is those 21 bytes
plus a newline, 22 bytes, on a second open. Only `kernel/sched/psi.c`
changes. The hunk is 7 lines later than upstream and applies with no
edit. `0088` edits `kernel/sched/psi.c` and does not edit `psi_write()`.
This patch does not edit `include/linux/psi_types.h`. One QEMU TCG boot
of each kernel, `qemu64` with `thread=multi` and no KVM, 2 vCPUs, 2
GiB, generic KASAN with stack instrumentation and lockdep.
`CONFIG_PSI=y` and PSI is not default-disabled. The command line sets
`sysctl.kernel.hung_task_timeout_secs=600`. This machine has no
`/dev/kvm`. `uname` prints 7.4.0. The log prints `BORE CPU Scheduler
modification 7.0.6`. The unpatched `uname -rv` was `7.4.0 #1 SMP
PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00 +0000`. Without this patch the
result was
`psi-trigger: result kernel=old bare_len=21 bare=-1 bare_errno=22 nl_len=22 nl=22 nl_errno=0`.
The patched `uname -rv` was `7.4.0 #2 SMP PREEMPT_DYNAMIC Sun, 28 Dec
2025 00:00:00 +0000`. With this patch the result was `psi-trigger: result
kernel=new bare_len=21 bare=21 bare_errno=0 nl_len=22 nl=22 nl_errno=0`.
Neither guest reported a KASAN fault or a lockdep warning, and
`debug_locks` stayed 1. `kernel/sched/psi.o` has no warning with `W=1`
for GCC or Clang, with generic KASAN and lockdep. `psi.c` is included
by `build_utility.c`, so that command sets `KASAN_SANITIZE_psi.o=y`.
The booted image instruments the same file through `build_utility.o`.
The guest does not measure a window above 10000000, a zero threshold, or a
second trigger
on the same file descriptor. It is not a timing test. The shipping
config leaves KASAN and lockdep off. `ci/psi-trigger-last-byte` runs
that guest.

| Change | Before | After | Guest |
| --- | --- | --- | --- |
| `0140`, write `some 5000000 10000000` to `/proc/pressure/cpu` with no newline | `bare=-1 bare_errno=22` | `bare=21 bare_errno=0` | one QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no KVM, 2 vCPUs, 2 GiB, generic KASAN and lockdep; `EINVAL` without the patch, and the 21-byte count with it |

`0142` rejects `KVM_SET_BOOT_CPU_ID` when the id equals `max_vcpu_ids`.
`max_vcpu_ids` and `KVM_CAP_MAX_VCPU_ID` are exclusive, so the highest
legal vCPU id is one less than that limit. `KVM_MAX_VCPU_IDS` is 4096
because `CONFIG_KVM_MAX_NR_VCPUS` is 1024 and `KVM_VCPU_ID_RATIO` is 4.
The shipping `config.x86_64` sets `CONFIG_MAXSMP=y` and keeps
`CONFIG_KVM_MAX_NR_VCPUS` at 1024, so that boundary stays 4096. A build
with a larger `CONFIG_KVM_MAX_NR_VCPUS` moves it.
The guest creates a VM and does not create a vCPU, so `max_vcpu_ids`
stays 0 and only the `KVM_MAX_VCPU_IDS` comparison runs. The
`KVM_CAP_MAX_VCPU_ID` hunk is fixed and is not what this guest measures.
One QEMU TCG boot of each kernel, `qemu64,+svm,vendor=AuthenticAMD` with
`thread=multi`, 2 vCPUs, 2 GiB, generic KASAN and lockdep. The host has
no `/dev/kvm`. The CI job requires `/dev/kvm`. `CPU=qemu64,+vmx` is
accepted, and the QEMU used here drops VMX under TCG, so the measured
boots use SVM. `qemu64` SVM leaves nested paging off. `uname` prints
7.4.0. The unpatched `uname -rv` was
`7.4.0 #1 SMP PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00 +0000`.
The patched `uname -rv` was
`7.4.0 #2 SMP PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00 +0000`.
The log prints `BORE CPU Scheduler modification 7.0.6`. Both guests
printed `kvm_amd npt N` and `debug_locks=1`. `kvm_amd` reported
`Nested Paging disabled`. `kvm_intel` reported `VMX not supported by CPU`,
and its `ept` parameter still read Y. Id 4095 returned 0 on both
kernels. Id 4097 returned -22 on both. Without the patch the result was
`api=12 cap=4096 id4095=0 id4096=0 id4097=-22 kasan=0 lockdep=0`.
With it the result was
`api=12 cap=4096 id4095=0 id4096=-22 id4097=-22 kasan=0 lockdep=0`.
Both of those lines are prefixed `kvm-max-vcpu-id: result`. Neither
guest reported a KASAN fault or a lockdep warning. `arch/x86/kvm/x86.o`
has no warning with `W=1` for GCC or Clang, with generic KASAN and
lockdep. Only `arch/x86/kvm/x86.c` changes. `0051`, `0062`, and `0137`
edit other functions in that file. The hunks apply at an offset of 24
lines, with fuzz 0. `ci/kvm-max-vcpu-id` runs the guest.

| Change | Before | After | Guest |
| --- | --- | --- | --- |
| `0142`, `KVM_SET_BOOT_CPU_ID` with id 4096, and no vCPU created | `id4096=0` | `id4096=-22` | one QEMU TCG boot of each kernel, `qemu64,+svm,vendor=AuthenticAMD` with `thread=multi`, 2 vCPUs, 2 GiB, generic KASAN and lockdep; id 4095 returns 0 and id 4097 returns -22 on both |

`0143` stops `tcp_zerocopy_receive()` from copying out of the next page
after the requested map is full. Only `net/ipv4/tcp.c` changes. The hunk
applies 8 lines later than upstream, with fuzz 0. `0003` edits
`tcp_disconnect()` and `tcp_get_info()`. `0041` edits `tcp_init_sock()`
and `tcp_disconnect()`. `0045` edits `tcp_recv_timestamp()`. None of them
edit `tcp_zerocopy_receive()`. One QEMU TCG boot of each kernel, `qemu64`
with `thread=multi` and no KVM, 2 vCPUs, 2 GiB, generic KASAN with stack
instrumentation and lockdep. This machine has no `/dev/kvm`. The sender
calls `send(MSG_ZEROCOPY)` once with 8192 bytes, `0x11` then `0x22`. A
plain `write()` uses a compound page fragment, which `can_map_frag()`
rejects. Loopback copies the pinned pages into order-0 pages.
`TCP_MAXSEG` is left alone. `tcpi_snd_mss` was 32741 and `FIONREAD` was
8192. Both calls ask for 4096 bytes and pass a 64-byte copy buffer that
starts at 0. The unpatched `uname -rv` was `7.4.0 #1 SMP PREEMPT_DYNAMIC
Sun, 28 Dec 2025 00:00:00 +0000`. Without this patch the result was
`tcp-zerocopy-leftover: result kernel=old sent=8192 inq=8192 mss=32741 rc1=0 len1=4096 b1=17 n11=4096 c1=34 clen1=64 h1=0 rc2=0 len2=0 b2=0 n22=0 c2=0 clen2=0 h2=4032`.
The first call copied 64 bytes of `0x22` (`c1=34`) and the second call
mapped nothing (`len2=0`). The patched `uname -rv` was `7.4.0 #2 SMP
PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00 +0000`. With this patch the
result was
`tcp-zerocopy-leftover: result kernel=new sent=8192 inq=8192 mss=32741 rc1=0 len1=4096 b1=17 n11=4096 c1=0 clen1=0 h1=0 rc2=0 len2=4096 b2=34 n22=4096 c2=0 clen2=0 h2=0`.
The copy buffer stayed 0 (`c1=0`) and the second call mapped 4096 bytes
of `0x22` (`len2=4096`). Neither guest reported a KASAN fault or a
lockdep warning, and `debug_locks` stayed 1. `net/ipv4/tcp.o` has no
warning with `W=1` for GCC or Clang. The shipping config leaves KASAN
and lockdep off. The guest does not measure a sub-page tail.
`ci/tcp-zerocopy-leftover` runs that guest.

| Change | Before | After | Guest |
| --- | --- | --- | --- |
| `0143`, two `TCP_ZEROCOPY_RECEIVE` calls of 4096 bytes on one 8192-byte loopback skb | `c1=34 clen1=64 len2=0` | `c1=0 clen1=0 len2=4096 b2=34 n22=4096` | one QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no KVM, 2 vCPUs, 2 GiB, generic KASAN and lockdep; the unpatched call copies `0x22` and the next map is empty |

`0144` refuses `SCHED_FLAG_KEEP_PARAMS` when the request would change
the policy or the scheduling class. Only `kernel/sched/syscalls.c` changes. Each
hunk is 30 lines
earlier than upstream and applies with no edit. `0089` deletes
`idle_task()` earlier in that file and does not edit
`__sched_setscheduler()`. `0111` edits `kernel/sched/deadline.c` and is
the bandwidth repair this check complements. This patch does not edit
`kernel/sched/deadline.c`, `kernel/sched/fair.c`, or `kernel/sched/core.c`.
One QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no
KVM, 2 vCPUs, 2 GiB, generic KASAN with stack instrumentation and
lockdep. The caller is pinned to every online CPU and starts as
`SCHED_OTHER`. The first `sched_setattr` asks for `SCHED_BATCH` with
`SCHED_FLAG_KEEP_PARAMS`. The second asks for `SCHED_DEADLINE` with the
same flag, runtime `10000000` ns and period `100000000` ns. Without this
patch the result was
`sched-keep-params: result kernel=old cpus=2 policy=0 batch=0 batch_errno=0 batch_policy=0 dl=0 dl_errno=0 dl_policy=0 runtime_ns=10000000 deadline_ns=100000000 period_ns=100000000`.
With this patch the result was
`sched-keep-params: result kernel=new cpus=2 policy=0 batch=-1 batch_errno=22 batch_policy=0 dl=-1 dl_errno=22 dl_policy=0 runtime_ns=10000000 deadline_ns=100000000 period_ns=100000000`.
`policy` stayed 0, which is `SCHED_OTHER`. Errno 22 is `EINVAL`. Neither
guest reported a KASAN fault or a lockdep warning, and `debug_locks`
stayed 1. `kernel/sched/syscalls.o` has no warning with `W=1` for GCC or
Clang. The guest does not change uclamp while keeping `SCHED_OTHER`, and
it does not read `total_bw`. The guest does not test a
scheduling-class change with the policy unchanged. Both of its
requests also change the policy. The measured boots used TCG, not KVM.
`ci/sched-keep-params` runs that guest.

| Change | Before | After | Guest |
| --- | --- | --- | --- |
| `0144`, `sched_setattr` with `SCHED_FLAG_KEEP_PARAMS` and `SCHED_BATCH`, then `SCHED_DEADLINE` at 10 ms / 100 ms | `batch=0 batch_errno=0 dl=0 dl_errno=0 policy=0` | `batch=-1 batch_errno=22 dl=-1 dl_errno=22 policy=0` | one QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no KVM, 2 vCPUs, 2 GiB, generic KASAN and lockdep; success without the patch, `EINVAL` with it, policy stays `SCHED_OTHER` |

`0145` stops `btrfs_control_ioctl()` from reading a 4096-byte
`struct btrfs_ioctl_vol_args` for `BTRFS_IOC_GET_SUPPORTED_FEATURES`.
That ioctl writes 72 bytes. `0105` edits `btrfs_resize_thread_pool()`
in `fs/btrfs/super.c` and does not edit this function. The hunks apply
with no edit. One QEMU TCG boot of each kernel, `qemu64` with
`thread=multi` and no KVM, 2 vCPUs, 2 GiB, generic KASAN with stack
instrumentation and lockdep. This machine has no `/dev/kvm`.
`CONFIG_BTRFS_EXPERIMENTAL` is off. The guest opens `/dev/btrfs-control`
and places 72 bytes at the end of a page whose next page is `PROT_NONE`.
A second buffer is page-aligned in a writable page. The unpatched
`uname -rv` was `7.4.0 #1 SMP PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00 +0000`.
Without this patch the result was
`btrfs-features-ioctl: result kernel=old feat_bytes=72 edge_off=4024 safe_off=4096 edge_ret=-1 edge_errno=14 edge_nz=0 safe_ret=0 safe_errno=0 safe_nz=1 match=0 edge_supp_compat=0 edge_supp_ro=0 edge_supp_incompat=0 edge_set_compat=0 edge_set_ro=0 edge_set_incompat=0 edge_clear_compat=0 edge_clear_ro=0 edge_clear_incompat=0 safe_supp_compat=0 safe_supp_ro=15 safe_supp_incompat=73727 safe_set_compat=0 safe_set_ro=0 safe_set_incompat=64 safe_clear_compat=0 safe_clear_ro=0 safe_clear_incompat=0`.
`edge_ret=-1` and `edge_errno=14` are `EFAULT`, and the edge words stayed 0.
The patched `uname -rv` was
`7.4.0 #2 SMP PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00 +0000`.
With this patch the result was
`btrfs-features-ioctl: result kernel=new feat_bytes=72 edge_off=4024 safe_off=4096 edge_ret=0 edge_errno=0 edge_nz=1 safe_ret=0 safe_errno=0 safe_nz=1 match=1 edge_supp_compat=0 edge_supp_ro=15 edge_supp_incompat=73727 edge_set_compat=0 edge_set_ro=0 edge_set_incompat=64 edge_clear_compat=0 edge_clear_ro=0 edge_clear_incompat=0 safe_supp_compat=0 safe_supp_ro=15 safe_supp_incompat=73727 safe_set_compat=0 safe_set_ro=0 safe_set_incompat=64 safe_clear_compat=0 safe_clear_ro=0 safe_clear_incompat=0`.
`edge_ret=0` and the edge words matched, including `safe_supp_incompat=73727`.
Neither guest reported a KASAN fault or a lockdep warning, and
`debug_locks` stayed 1. `fs/btrfs/super.o` has no warning with `W=1`
for GCC or Clang. The guest does not call the device-scan ioctls and
does not mount a filesystem. The measured boots used TCG, not KVM.
`ci/btrfs-features-ioctl` runs that guest. Drop it when the base kernel
has 9420a407be0c.

| Change | Before | After | Guest |
| --- | --- | --- | --- |
| `0145`, `BTRFS_IOC_GET_SUPPORTED_FEATURES` with 72 bytes ending at a `PROT_NONE` page | `edge_ret=-1 edge_errno=14 edge_nz=0` | `edge_ret=0 edge_nz=1 safe_supp_incompat=73727` | one QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no KVM, 2 vCPUs, 2 GiB, generic KASAN and lockdep; `EFAULT` without the patch, the same filled flags with it |

`0146` caches an `ENOSYS` reply to `FUSE_IOCTL` and returns `ENOTTY` for a
later ioctl without a second request. `fs/fuse/fuse_i.h` and
`fs/fuse/ioctl.c` change. The `fuse_i.h` hunk applies at an offset of 20
lines, with fuzz 0. `ioctl.c` applies with no offset. This patch does not
edit `fs/fuse/file.c`. `0036` and `0073` touch `fs/fuse/fuse_i.h`. `0115`
and `0119` touch `fs/fuse/file.c`. A per-command `fuse_ioctl_out.result`
of `-ENOSYS` does not set the flag. A server that answers `-ENOSYS`
instead of `-ENOTTY` for one unrecognized command disables ioctl for the
connection.

One QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no
KVM, 2 vCPUs, 2 GiB, generic KASAN with stack instrumentation and
lockdep. This machine has no `/dev/kvm`. The daemon returns `-ENOSYS` in
the reply header for `FUSE_IOCTL`. The client issues `cmd=62721` and then
`cmd=62722`. The unpatched `uname -rv` was `7.4.0 #1 SMP PREEMPT_DYNAMIC
Sun, 28 Dec 2025 00:00:00 +0000`. Without this patch the daemon logged
`fuse-ioctl-enotsys: IOCTL n=1 cmd=62721` and
`fuse-ioctl-enotsys: IOCTL n=2 cmd=62722`, and `ioctls=2`. The result was
`fuse-ioctl-enotsys: result kernel=old first_cmd=62721 first_ret=-1 first_errno=25 second_cmd=62722 second_ret=-1 second_errno=25`.
The patched `uname -rv` was `7.4.0 #2 SMP PREEMPT_DYNAMIC Sun, 28 Dec 2025
00:00:00 +0000`. With this patch the daemon logged only
`fuse-ioctl-enotsys: IOCTL n=1 cmd=62721`, and `ioctls=1`. The result was
`fuse-ioctl-enotsys: result kernel=new first_cmd=62721 first_ret=-1 first_errno=25 second_cmd=62722 second_ret=-1 second_errno=25`.
The gate printed `ok: KERNEL=new ioctls=1 second_errno=25`.

Neither guest reported a KASAN fault or a lockdep warning, and
`debug_locks` stayed 1. `fs/fuse/ioctl.o` has no warning with `W=1` for
GCC or Clang, with generic KASAN and lockdep. The shipping config leaves
KASAN and lockdep off. The guest does not exercise a per-command
`fuse_ioctl_out.result` of `-ENOSYS`, and it does not exercise the
file-attribute ioctl path in `fuse_priv_ioctl_prepare()`, including
`FS_IOC_GETFLAGS`. `ci/fuse-ioctl-enotsys` runs that
guest.

| Change | Before | After | Guest |
| --- | --- | --- | --- |
| `0146`, two ioctls after `FUSE_IOCTL` returns `ENOSYS` | `ioctls=2` `cmd=62722` `second_errno=25` | `ioctls=1` `second_errno=25` | one QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no KVM, 2 vCPUs, 2 GiB, generic KASAN and lockdep; the second request is forwarded without the patch |

`0147` clears `got_idle_tick` when a CPU enters dynticks idle, so a tick
from the previous period is not reported again. Only
`kernel/time/tick-sched.c` changes. The hunk applies at line 1243 with
no offset, on top of `0116`. Upstream's hunk header is line 1237, and
this tree refreshes it to 1243. `0116` is unchanged. Nothing else in `0000`
through `0146` edits that file. `tick_nohz_idle_exit()` does not clear
the flag. The clear is a plain store after the `TS_FLAG_INIDLE` early
return. This tree does not use `WRITE_ONCE` for the flag.

One QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no
KVM, 2 vCPUs, 2 GiB, generic KASAN with stack instrumentation and
lockdep. This machine has no `/dev/kvm`. CPU 0 stays in a busy loop so
it remains the timekeeper. CPU 1 reads `/proc/nohz-reset-got-idle-tick`.
That proc file is not part of the series. The probe calls
`tick_nohz_idle_enter()`, then `tick_sched_do_timer()`, then
`tick_nohz_idle_exit()`, then `tick_nohz_idle_enter()` again. It does
not wait for the timer IRQ. This call does not take `jiffies_lock`
unless jiffies have stalled, in which case `tick_sched_do_timer()`
can still take it through `tick_limited_update_jiffies64()`. The
unpatched `uname -rv` was `7.4.0 #2 SMP PREEMPT_DYNAMIC Sun, 28 Dec 2025
00:00:00 +0000`. Without this patch the result was `nohz-reset-got-idle-tick:
result kernel=old tick_fired=1 stale=1 before=1 after=1 reported=1 cleared=0
skipped=0 stopped=0 cpu=1 timer_cpu=0 why=0`.
The guest printed `FAIL stale got_idle_tick remains set` and
`nohz-reset-got-idle-tick test: 1 checks failed`. The patched `uname -rv`
was `7.4.0 #3 SMP PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00 +0000`. With
this patch the result was
`nohz-reset-got-idle-tick: result kernel=new tick_fired=1 stale=1 before=1 after=0 reported=0 cleared=1 skipped=0 stopped=0 cpu=1 timer_cpu=0 why=0`.
The guest printed `ok stale got_idle_tick cleared` and
`nohz-reset-got-idle-tick test: 0 checks failed`. The gate printed
`ok: KERNEL=new cleared=1 reported=0`.

Neither guest reported a KASAN fault, a lockdep warning, or a kernel
panic, and `debug_locks` stayed 1. `kernel/time/tick-sched.o` has no
warning with `W=1` for GCC or Clang, with generic KASAN and lockdep,
and that object does not include the probe. The shipping config leaves
KASAN and lockdep off. The measured boots used TCG, not KVM. The same
build directory linked `#2` and then `#3`. The probe does not exercise
the polling-broadcast path or a schedule-out race.
`ci/nohz-reset-got-idle-tick` runs that guest. Drop it when the base
kernel has beac82621024.

| Change | Before | After | Guest |
| --- | --- | --- | --- |
| `0147`, stale `got_idle_tick` on the next dynticks idle entry | `after=1` `reported=1` `cleared=0` | `after=0` `reported=0` `cleared=1` | one QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no KVM, 2 vCPUs, 2 GiB, generic KASAN and lockdep; CPU 0 stays the timekeeper |

`0148` keeps the idle handler uninstalled while cpuidle is paused. It is
Wondertan's `e70bfb144a97`. The carried commit message omits upstream's
AI-assistant attribution paragraph.
Only `drivers/cpuidle/cpuidle.c` changes. The carried hunks apply with
no offset and fuzz 0. Upstream hunks 2 to 4 apply at offset -16 before
that refresh. `0016` edits `drivers/cpuidle/Kconfig`,
`drivers/cpuidle/governors/menu.c`, and `drivers/cpuidle/governors/teo.c`.
`0017` edits `drivers/cpuidle/governors/teo.c`. This patch leaves `teo.c`
unchanged.
`cpuidle_pause()` sets `paused`, and `cpuidle_resume_and_unlock()` leaves
the handler uninstalled until `cpuidle_resume()`.

One QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no
KVM, 2 vCPUs, 2 GiB, generic KASAN with stack instrumentation and
lockdep. This machine has no `/dev/kvm`. Hibernation stays off. The
registered driver was `pause-probe` (`fallback=1`, `enabled=2`), because
this QEMU boot registered neither `intel_idle` nor `acpi_idle`. The
SystemIO C2/C3 IPI hang is hardware-specific. This guest proves the
handler-reinstall invariant. Both kernels printed `uname -rv` as
`7.4.0 #1 SMP PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00 +0000`. Without
this patch the result was
`cpuidle-keep-paused: result kernel=old driver=pause-probe fallback=1 enabled=2 after_pause=0 after_nested=1 after_repause=0 after_hotplug=0 after_resume=1 hotplug_down=0 hotplug_up=0 cpus=2`.
With this patch the result was
`cpuidle-keep-paused: result kernel=new driver=pause-probe fallback=1 enabled=2 after_pause=0 after_nested=0 after_repause=0 after_hotplug=0 after_resume=1 hotplug_down=0 hotplug_up=0 cpus=2`.
`after_nested=1` before, `after_nested=0` after, and `after_resume=1`
on both. CPU online left `after_hotplug=0` on both. That step yields
equal values on both kernels, so it does not separate them.
`after_nested` is the differentiating evidence.

Neither guest reported a KASAN fault or a lockdep warning, and
`debug_locks` stayed 1. The init check count was 0.
`drivers/cpuidle/cpuidle.o` has no warning with `W=1` for GCC or Clang,
with generic KASAN and lockdep. The shipping config leaves KASAN and
lockdep off. The measured boots used TCG, not KVM.
`ci/cpuidle-keep-paused` runs that guest. Drop it when the base kernel
has e70bfb144a97.

| Change | Before | After | Guest |
| --- | --- | --- | --- |
| `0148`, `cpuidle_resume_and_unlock` while cpuidle is paused | `after_nested=1` `after_resume=1` | `after_nested=0` `after_resume=1` | one QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no KVM, 2 vCPUs, 2 GiB, generic KASAN and lockdep; the handler is reinstalled without the patch |

`0149` keeps the S0ix residency passed to `pm_report_hw_sleep_time()`
and stops `pmc_core_lpm_latch_mode_write()` from reading an uninitialized
mode. It is HyeongJun An's `a3418c3fe52e16f25953e63524bf63df3f98809e` and
Ian Rogers's `6af355b5a0125871f0ede905c303b80bfae34d7e`. Linux 7.4 does not
contain them. Only `drivers/platform/x86/intel/pmc/core.c` changes. The
hunks apply with fuzz 0. `pm_report_hw_sleep_time()` already takes a
`u64`. The caller cast the microsecond delta to `u32`, so a suspend longer
than 71.6 minutes was reported modulo 2^32 us. Upstream recorded a Tiger
Lake suspend of 22559 s whose `last_hw_sleep` read 1085 s. The latch write
now sets `matched` only for an enabled substate. `CONFIG_INTEL_PMC_CORE`
is `m` on `rgx1gen11`, `rglat5340`, and `rgSURFLat`.
`linux-rg-s0ix-preflight` reads `slp_s0_residency_usec`, which is not
`last_hw_sleep`.

This is a compile check and a strict replay, not a residency check.
`make W=1 drivers/platform/x86/intel/pmc/core.o` with
`CONFIG_INTEL_PMC_CORE=m`.
GCC is `gcc (Ubuntu 13.3.0-6ubuntu2~24.04.1) 13.3.0`.
Clang is `Ubuntu clang version 18.1.3 (1ubuntu1)`.
The warning count is 0 for each compiler.
The series of 128 patches, `0000` through `0153`, replayed with
`patch -Np1 -F0`. No hunk was rejected and no hunk applied
with fuzz. QEMU has no Intel PCH PMC. A suspend longer than 71.6 minutes,
compared with the LPIT delta on `rgx1gen11`, `rglat5340`, or `rgSURFLat`,
is not in this record. The latch write with every substate disabled was
not run on hardware. `ci/intel-pmc-s0ix-u64/harness-selftest` checks the
record and does not boot a guest. Drop it when the base kernel has
a3418c3fe52e and 6af355b5a012.

`0152` restores Intel RAPL package power limits after hibernation. It is
Sebastien WALD's `a41dba949a2e`. Only `drivers/powercap/intel_rapl_common.c`
changes. The hunk applies at line 1878 with fuzz 0 and no offset. Nothing
else in the series edits that file. `rapl_pm_callback()` already saves the
limits on suspend and restores them afterwards. Hibernation boots through
firmware, which puts the default PL2 back, and thermald does not rewrite a
target it still considers current. `PM_HIBERNATION_PREPARE` and
`PM_POST_HIBERNATION` now take that same path. The saved values are in the
hibernation image. This patch does not include `3ffbc4daece4`.

`drivers/powercap/intel_rapl_common.o` is compile-verified with `make W=1`
for GCC and Clang. GCC 13.3.0 (`gcc (Ubuntu 13.3.0-6ubuntu2~24.04.1) 13.3.0`)
reported 0 warnings. Clang 18.1.3 (`Ubuntu clang version 18.1.3 (1ubuntu1)`)
reported 0 warnings. `CONFIG_INTEL_RAPL=m` selects `CONFIG_INTEL_RAPL_CORE=m`,
which builds that object. Linux 7.4 has no `CONFIG_INTEL_RAPL_COMMON` symbol.
The series is strict-replay verified: 128 patches, `0000` through `0153`
including `0149`, applied with `patch -Np1 -F0`, and the unique-context
check printed nothing. Live PL1/PL2 persistence across hibernation needs
physical Intel laptop hardware (`rgx1gen11`, `rglat5340`, `rgSURFLat`).
`ci/intel-rapl-hibernate-restore` checks these notes. Drop the patch when
the base kernel has a41dba949a2e.

`0153` ignores an empty ACPI `_CST` table and adds `prefer_cst`. It is
Rafael J. Wysocki's `61f0ab20b98e` and `1d7b1029b36f`. Only
`drivers/idle/intel_idle.c` and
`Documentation/admin-guide/pm/intel_idle.rst` change. The hunks apply
with no edit. `prefer_cst` defaults off. One QEMU TCG boot of each
kernel, `Skylake-Client` with `monitor=on`, 2 vCPUs, 2 GiB, generic
KASAN with stack instrumentation and lockdep. This machine has no
`/dev/kvm`. Stock QEMU 8.2.2 reports CPUID leaf 5 EDX as 0. The guest
uses QEMU 8.2.2 with that EDX set to `0x10` when it was 0, and with
MWAIT ECX bit 0 accepted. The driver is `intel_idle`. The states are
`POLL`, `C1`, and `C1E`. The unpatched `uname -rv` was `7.4.0 #1 SMP
PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00 +0000`. Without this patch the
result was
`intel-idle-cst: result kernel=old driver=intel_idle model=94 prefer_present=0 prefer_cst=missing`.
The patched `uname -rv` was `7.4.0 #2 SMP PREEMPT_DYNAMIC Sun, 28 Dec
2025 00:00:00 +0000`. With this patch the result was
`intel-idle-cst: result kernel=new driver=intel_idle model=94 prefer_present=1 prefer_cst=N`.
Neither guest reported a KASAN fault or a lockdep warning, and
`debug_locks` stayed 1. `drivers/idle/intel_idle.o` has no warning with
`W=1` for GCC 13.3.0 or Clang 18.1.3. An empty ACPI `_CST` table is not
what this guest produces. Skylake uses the native table, so this guest
checks that the parameter is present and reads `prefer_cst=N`. An empty
`_CST` and switching with `prefer_cst=1` were verified in audit boots
that supplied a custom ACPI table. The carried commit message combines
and rewrites the two upstream commit messages, `61f0ab20b98e` and
`1d7b1029b36f`. The shipping config leaves KASAN and lockdep off.
`ci/intel-idle-cst-guard` runs that guest.

| Change | Before | After | Guest |
| --- | --- | --- | --- |
| `0153`, `prefer_cst` while `intel_idle` is bound on Skylake | `prefer_present=0` `prefer_cst=missing` | `prefer_cst=N` | one QEMU TCG boot of each kernel, `Skylake-Client` with `monitor=on`, leaf 5 EDX `0x10`, 2 vCPUs, 2 GiB, generic KASAN and lockdep |

`0154` takes one RCU lookup for a non-root blkcg and stores the blkg
hint from that I/O. It is Fengnan Chang's `f35d17334448`,
`a1d4406472c2`, and `f3fa588da2a2`. Linux 7.4 does not contain them.
`block/bfq-cgroup.c`, `block/blk-cgroup-fc-appid.c`,
`block/blk-cgroup.c`, `block/blk-cgroup.h`, `block/blk-ioprio.c`,
`block/blk-throttle.c`, and `block/blk-throttle.h` change. Each hunk
applies with `patch -Np1 -F0` and no offset. `blkcg_active_key` stays
off until the first non-root blkcg, then one `rcu_read_lock()` looks
up the blkg and the I/O path stores the hint. One QEMU TCG boot of
each kernel, `qemu64` with `thread=multi` and no KVM, 2 vCPUs, 2 GiB,
virtio-blk, generic KASAN with stack instrumentation and lockdep.
This machine has no `/dev/kvm`. Both `uname -rv` lines were `7.4.0 #1
SMP PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00 +0000`. Without this
patch the result was
`blkcg-fast-path: result kernel=old fast=0 root_active=absent nonroot_root=0 hint_set=0 hint_match=0 blkg=1 online=1 active=absent hint_jiffies=absent dev=254:0 rios=32 rbytes=131072 removed=1 after_active=absent after_root=1 tries=1`.
With this patch the result was
`blkcg-fast-path: result kernel=new fast=1 root_active=0 nonroot_root=0 hint_set=1 hint_match=1 blkg=1 online=1 active=1 hint_jiffies=4294709768 dev=254:0 rios=32 rbytes=131072 removed=1 after_active=1 after_root=1 tries=1`.
`tries=1` is one `dd` of 32 reads. A failed `trylock` inside that `dd`
can be followed by a later success, so the count does not prove that
the `trylock` never retried. Neither guest reported a KASAN fault or a
lockdep warning, and `debug_locks` stayed 1. The five block objects
have no warning with `W=1` for GCC 13.3.0 or Clang 18.1.3. The IOPS
change is hardware-only. `rios=32` is the `dd` count, not a rate. The
QEMU guest leaves BFQ, blk-throttle, and UFQ unexercised. An
independent stress guest, 4 vCPUs under TCG with generic KASAN and
lockdep, exercised BFQ, UFQ, `io.max`, controller switching, and cgroup
removal under I/O. The patched boots reported no KASAN fault, no
lockdep warning, and no RCU warning, and `debug_locks` stayed 1. The
shipping config leaves KASAN and lockdep off. The measured boots used
TCG, not KVM. `ci/blk-cgroup-fast-path` runs that guest.

| Change | Before | After | Guest |
| --- | --- | --- | --- |
| `0154`, non-root cgroup read of virtio-blk | `fast=0` `hint_match=0` `active=absent` | `fast=1` `hint_match=1` `active=1` | one QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no KVM, 2 vCPUs, 2 GiB, generic KASAN and lockdep. The IOPS change is hardware-only |

`0160` puts the BFQ queue reference that a second delayed stable merge
overwrites. It is a local patch. Linux 7.4 and mainline at
`f69035c81d74` have the leak. Only `block/bfq-iosched.c` changes. A
delayed stable merge takes a reference on its target and stores the
target in `stable_merge_bfqq` of the bic. When a task changes cgroup
while its queue is shared or about to be merged, `bfq_sync_bfqq_move()`
detaches the bic from that queue and leaves the stored target in place.
The next I/O allocates a queue, and `bfq_do_or_sched_stable_merge()` can
store another target over the first one, whose reference is then never
dropped. The leaked queue pins its blkg and the blkg pins the io css, so
the removed cgroup stays dying until reboot. The patch drops the old
reference before the pointer is overwritten and after the new one is
taken, so both may be the same queue. The detach came with
`3bc5e683c67d` ("bfq: Split shared queues on move between cgroups"). The
store without a check is from `430a67f9d616` ("block, bfq: merge bursts
of newly-created queues"). That is read from the code, and no older
kernel was booted. Only BFQ is affected, and only on a disk that is
rotational or does not queue requests. On other disks BFQ merges at once
and stores no target.

One QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no
KVM, 4 vCPUs, 2 GiB, a virtio disk marked rotational, generic KASAN with
stack instrumentation and lockdep. QEMU is 8.2.2. The kernel without the
patch is the series `0000` through `0159`. No kernel hook is added. Each
of 10 rounds starts three direct readers of 1500 blocks of 4 KiB in one
cgroup, moves each of them to a second cgroup and back 10 times, waits
for them, and removes both cgroups. The guest then waits up to 60 s for
`nr_dying_subsys_io` in the root `cgroup.stat` to reach 0, and reads it
again after the disk left BFQ. Without the patch the result was
`bfq-stable-merge: result kernel=old rotational=1 removed=20 moves=600 rios=45000 start=0 peak=15 waited=60 nr_dying_subsys_io=15 after_none=15`.
15 of the 20 removed cgroups kept their io css, also after BFQ was gone.
With the patch the result was
`bfq-stable-merge: result kernel=new rotational=1 removed=20 moves=600 rios=45000 start=0 peak=0 waited=0 nr_dying_subsys_io=0 after_none=0`.
Neither guest reported a KASAN fault or a lockdep warning, and
`debug_locks` stayed 1.

Two more boots of each kernel ended with 20 and 19 dying without the
patch and 0 and 0 with it. In boots of plain 7.4 with this workload 19
and 20 of 20 stayed dying. The count depends on timing, and the harness
only asks for more than 0 without the patch. Without BFQ, or with BFQ on
a disk that is not rotational, no css stayed. `block/bfq-iosched.o` has
no warning with `W=1` for GCC 13.3.0 or Clang 18.1.3, with generic KASAN
and lockdep. The series is 135 patches, `0000` through `0160`, and
replays with `patch -Np1 -F0`, with no fuzz and no ambiguous context.

`CONFIG_MEMCG` is off in the guest. With it on, cgroup writeback can
keep up to two more dying io css after buffered writes to the block
device, until the device is written again. That is not a leak, and this
patch does not change it. The shipping config leaves KASAN and lockdep
off. The measured boots used TCG, not KVM. Hardware is unmeasured.
`ci/bfq-stable-merge-leak` runs both guests. Drop the patch when the
base kernel puts the reference itself.

| Change | Before | After | Guest |
| --- | --- | --- | --- |
| `0160`, `nr_dying_subsys_io` after 20 cgroups whose readers moved under BFQ are removed | `nr_dying_subsys_io=15` `after_none=15` | `nr_dying_subsys_io=0` `after_none=0` | one QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no KVM, 4 vCPUs, 2 GiB, a virtio disk marked rotational, generic KASAN and lockdep. Two more pairs of boots gave 20 and 19 without the patch and 0 with it. `debug_locks` stayed 1 |

`0161` caps the `wb_recent_wait()` writeback boost at `wb_normal` while
`close_io()` sees a recent read. It is Xing Ma's
`e592f40751d7928595536dbb3afb7af13b9f3596`, which Linux 7.4 does not
contain. Only `block/blk-wbt.c` changes. `REQ_HIPRIO` still gets
`max_depth`. A dirty-throttled write with no recent read still gets
`max_depth`.

Five alternating QEMU TCG boots of each kernel, `qemu64` with
`thread=multi` and no KVM, 2 vCPUs, 3 GiB. QEMU is 8.2.2. This machine
has no KVM device, so the accelerator is TCG. KASAN and lockdep are off.
The disk is memory-backed `null_blk` at 4 MiB/s, with inline completion,
4 KiB requests, and the none scheduler, so a direct read waits behind
queued writeback. The filesystem is ext2 mounted by the ext4 driver, so
the writeback is not a journal commit. The WBT target is 200000 us. A
buffered writer runs while 4 KiB direct reads are timed for 8 seconds.
`wb_normal` stayed 24 on every boot. The median mean read latency was
23717 us without the patch (22975 to 26865) and 15079 us with it (13773
to 15235). The median drop is larger than either range. Peak background
inflight was 48 on every boot without the patch and 24, 31, 24, 24, 24
with it. The p95 drop is smaller than the range without the patch, so
it is not a shown gain. This is not the upstream author's KVM fio, and
hardware is unmeasured. `block/blk-wbt.o` has no warning with `W=1` for
GCC 13.3.0 or Clang 18.1.3. `ci/wbt-close-io` boots one pair. The five
pairs are the comparison. The before and after are in `CHANGELOG.md`.

| Change | Before | After | Guest |
| --- | --- | --- | --- |
| `0161`, mean direct-read latency during writeback, five alternating boots | median 23717 us (22975 to 26865) | median 15079 us (13773 to 15235) | five alternating QEMU TCG boots of each kernel, `qemu64` with `thread=multi` and no KVM, 2 vCPUs, 3 GiB, KASAN and lockdep off, memory-backed `null_blk` at 4 MiB/s, 4 KiB requests, the none scheduler. `wb_normal` stayed 24. Peak background inflight was 48 on every boot without the patch and 24, 31, 24, 24, 24 with it. The p95 drop is smaller than the range without the patch. This is not the upstream KVM fio run |

`0163` balances scheduling groups by the tasks that can run. It is Srikar
Dronamraju's `02846e7c35c5fa7700da2a55f517d477f4a0d1d4` ("sched/fair:
Exclude delayed-dequeued tasks from sum_nr_running") and
`305ff902a21e35fcf199088dde3f4f6c7375fa7c` ("sched/fair: Use runnable task
imbalance for asymmetric groups"), which Linux 7.4 does not contain. Only
`kernel/sched/fair.c` changes. A task that sleeps before its lag is repaid
stays queued, and `update_sg_lb_stats()` counted it as running. A CPU with
one busy task and one such sleeper looked like a CPU with two tasks, and an
idle CPU pulled the busy task for no gain. The patch leaves these tasks out.
When two groups have different core counts and the domain does not prefer
siblings, `calculate_imbalance()` evened the number of idle CPUs, which
sends too much to the larger group. It now evens the tasks per core.

In this tree only NUMA domains clear `SD_PREFER_SIBLING`, and the flag is
read from the domain below. So the second change needs two NUMA levels with
groups of different core counts. `rgx1gen11`, `rglat5340`, `rgSURFLat`, and
`rgam5terra` are single-socket machines, so only the first change should act
there. That is read from the code and was not checked on the machines.

Four QEMU TCG boots of each kernel, CPU model `max` with `thread=multi` and
no KVM, 2 GiB, without KASAN and lockdep. QEMU is 8.2.2. The kernel without
the patch is the series `0000` through `0160`. No kernel hook is added. The
first guest has two sockets of two CPUs, one busy task on each socket, and
nice 19 sleepers next to the first task. In each of 40 rounds the sleepers
run one burst and block, and the busy tasks may move once every sleeper is
delayed. `moved` counts the rounds in which one moved within 250 ms.
Without the patch the last boot printed
`sched-group: delayed sleepers=1 rounds=40 window_ms=250 moved=40 first_move_ms=15 still_delayed=0 set_up_again=0`
and with it
`sched-group: delayed sleepers=1 rounds=40 window_ms=250 moved=0 first_move_ms=0 still_delayed=38 set_up_again=0`.
Over the four boots and one or two sleepers, a busy task moved in 316 of 320
rounds without the patch and in 1 of 320 with it. With no sleeper none moved
in 160 rounds on either kernel. Two earlier sets of three boots with the
same load had 239 and 233 of 240 without the patch and 30 and 21 of 240 with
it, so other balancing still moves a task at times. With both CPUs of the
first socket busy there was nothing to gain from the patch: in one boot
each, a task moved in 0 of 80 rounds without it and in 3 of 80 with it. The
harness asks for more than three quarters without the patch and fewer than
half with it.

The second guest has a group of two cores and a group of four, two threads
each, in four NUMA nodes, and six busy tasks, which fit one to a core.
`level_pct` is the share of 30 s with two tasks in the small group.
From a spread start the last boot without the patch printed
`sched-group: unequal start=spread seconds=30 samples=1500 small_avg=1.02 small_last=1 level_pct=2.0 shared_cores_avg=0.98 moves=13`
and with it
`sched-group: unequal start=spread seconds=30 samples=1500 small_avg=2.00 small_last=2 level_pct=100.0 shared_cores_avg=0.00 moves=4`.
From a spread start `level_pct` was 1.2 to 2.0 without the patch and 100.0
in all four boots with it. With all six tasks started in the small group it
was 0.6 to 1.0 and 97.8 to 98.4. Without the patch both ended with one task
in the small group. With all six started in the large group the patched
kernel reached two tasks in two boots and stayed at one in the other two.
With one and five tasks both groups have three idle CPUs, and the balancer
stops there before the changed code. The harness prints that start and does
not judge it.

One more boot of each guest and kernel with generic KASAN and lockdep
reported no fault, and `debug_locks` stayed 1. One other boot of the kernel
without the patch died at 1.8 s with `Oops: int3` in `set_next_task_fair()`,
before a load ran, and was replaced. The cause was not found.
`kernel/sched/fair.o` has no warning with `W=1` for GCC 13.3.0 or Clang
18.1.3. The series is 138 patches, `0000` through `0163`, and replays with
`patch -Np1 -F0`, with no fuzz and no ambiguous context.

TCG does not model threads that share a core, so the boots show placement
and not speed. Throughput, latency, and hardware are unmeasured. The loads
are built to reach these states and are not workloads. The measured boots
used TCG, not KVM. `ci/sched-group-runnable` runs the guests. Drop the patch
when the base kernel has 02846e7c35c5 and 305ff902a21e.

| Change | Before | After | Guest |
| --- | --- | --- | --- |
| `0163`, rounds in which a busy task left its CPU next to one or two delayed sleepers | `moved` 316 of 320 | `moved` 1 of 320 | four QEMU TCG boots of each kernel, CPU model `max` with `thread=multi` and no KVM, 2 GiB. 5 vCPUs, two sockets of two CPUs and one for the sampler. None of 160 moved with no sleeper on either kernel. Two earlier sets had 239 and 233 of 240 without the patch and 30 and 21 with it |
| `0163`, six busy tasks over groups of two and four cores, time with two in the small group from a spread start | `level_pct` 1.2 to 2.0 | `level_pct` 100.0 | four QEMU TCG boots of each kernel, CPU model `max` with `thread=multi` and no KVM, 2 GiB. 13 vCPUs in four NUMA nodes. Started in the large group, the patched kernel reached two tasks in two of four boots |

`0164` makes the swap-table allocation of reclaim work with
`vm.defrag_mode=1`. It is Joshua Hahn's
`1a76a1489a8b13b81f62b84c25c8d25f3651ea3f` ("mm/swap: make swap table
allocation more reliable for defrag_mode") and
`0547b69ed82e47248999e4b12e82d56ca6fc4953` ("mm/swap: don't retry swap
table allocation from reclaim context"). Both are on the 7.4/fixes
branch of CachyOS. Linux 7.4 does not contain them, and neither did
mainline on 2027-01-01, so they may still change. Only `mm/swapfile.c`
changes, no other patch edits it, and every hunk applies with fuzz 0 and
no offset. A swap table is one unmovable page for each 512 swap slots,
and reclaim allocates it when it takes a free cluster. Since
`4c0ed883e051`, which 7.4 has, an allocation that cannot reclaim falls
back to another migratetype under `vm.defrag_mode=1` only when it passes
`__GFP_KSWAPD_RECLAIM`. `swap_cluster_populate()` did not pass it. When
no unmovable page and no whole pageblock was free, the atomic attempt
failed even with plenty of free memory. The `GFP_KERNEL` retry cannot
reclaim under `PF_MEMALLOC`, so it failed too, and it printed allocation
warnings. The attempt now uses `GFP_ATOMIC` and keeps
`__GFP_NOMEMALLOC`, and the retry is skipped under `PF_MEMALLOC`.

The recorded pair is the first of five pairs of QEMU TCG boots of each
kernel, one boot for each value of the sysctl, `qemu64` with
`thread=multi` and no KVM, 2 vCPUs, 1 GiB, a 4 GiB virtio swap disk
without indirect descriptors, generic KASAN with stack instrumentation,
lockdep and `CONFIG_DEBUG_VM`. QEMU is 8.2.2. Both kernels are the
series `0000` through `0165`, one of them without `0164`. No kernel hook
is added. `swap-load` fills the memory with 4 KiB pages, drops every
eighth one, and uses up the free unmovable pages and whole pageblocks
with pipe pages. 48 to 73 MiB is then free, at most 16 pages of it
unmovable, and the rest in movable pageblocks that are partly in use.
`MADV_PAGEOUT` then asks for about 38500 pages to be written to swap,
spread over all pageblocks. Trace histograms count the allocations by
their GFP flags. Without the patch the result at 1 was
`swap-table: result kernel=old mode=1 free=17513 unmovable=0 whole=0 asked=38528 pswpout=9847 atomic=29003 atomic_fail=28872 wakes=0 retry=28988 retry_fail=28957 memcg=131 memcg_fail=116 memcg_retry=31 ms=30733 pswpin=2230 bad=0 warnings=3`.
28872 of 29003 atomic attempts failed, 28957 of 28988 retries failed
too, and 9847 of 38528 pages were written. With the patch the result at
1 was
`swap-table: result kernel=new mode=1 free=17417 unmovable=0 whole=0 asked=38528 pswpout=42935 atomic=84 atomic_fail=0 wakes=84 retry=0 retry_fail=0 memcg=84 memcg_fail=0 memcg_retry=0 ms=64294 pswpin=21892 bad=0 warnings=0`.
None of 84 atomic attempts failed, nothing was retried, and 42935 pages
were written. `pswpout` counts the whole guest, so it can be above
`asked`. The load took 31 s without the patch and 64 s with it, because
it wrote more than four times as many pages. The other four pairs agree.
Over the five, 28872 to 40444 attempts failed without the patch, more
than 99.5% of them in each boot, and 1023 to 9847 pages were written.
With it none of 76 to 85 attempts failed. With `vm.defrag_mode=0` no
attempt failed on either kernel. One more boot did not get to the state
and measured nothing. No boot reported a KASAN fault or a lockdep
warning, and `debug_locks` stayed 1. Two one-off kernels are the series
through `0160` with half of the patch. With only `0547b69ed82e` 37089 of
37097 attempts still failed, without a retry or a warning. With only
`1a76a1489a8b` none of 83 failed, so the guest shows the first commit in
the failures and the second in the retries. The harness fails the kernel
without the patch when that is booted as the patched one. An earlier
form of the load left up to 485 free unmovable pages and paged out half
of each pageblock. Another caller could then claim a pageblock that was
half free, which served the swap tables, and one KVM boot without the
patch failed only 1 of 153 attempts.

`mm/swapfile.o` has no warning with `W=1` for GCC 13.3.0 or Clang
18.1.3, with generic KASAN and lockdep, and also without `CONFIG_MEMCG`
and `CONFIG_THP_SWAP`. The series is 140 patches, `0000` through `0165`,
and replays with `patch -Np1 -F0`, with no fuzz and no ambiguous
context. The state is built and is not a workload. A plain load that
wrote 640 MiB in a 512 MiB guest and read it back, five boots of each
kernel, did not separate the two reliably: at 1 the kernel without the
patch failed 1 to 7850 attempts and the patched one 0 or 1, but at 0
both had boots with failures, up to 14331 without the patch and 4576
with it, because memory itself ran out. Both kernels wrote about 164600
pages to swap in it. At 0 the patch still changes the flags, so an
attempt also wakes kswapd. The cost of that, allocation latency, zswap,
and any effect on hardware are unmeasured. The sysctl still comes up 0,
and no profile sets it. The failure rates in the upstream message are
not repeated here. The shipping config leaves KASAN and lockdep off. The
measured boots used TCG, not KVM. `ci/swap-table-defrag` runs these
guests. Drop the patch when the base kernel has 1a76a1489a8b and
0547b69ed82e.

`0165` unlinks a BFQ queue from the position tree of its old cgroup when
it moves, and lets BFQ restart dispatch without `queue_lock`. It is
Weiming Shi's `fc44bb70e4e4` ("block, bfq: unlink bfqq from old group
position tree on move") and Sasha Levin's `55587c73d430` ("blk-mq: don't
skip a run without delay in blk_mq_delay_run_hw_queues()") and
`cc0210eaef31` ("block, bfq: don't take queue_lock under bfqd->lock in
bfq_schedule_dispatch()"), which Linux 7.4 does not contain.
`block/bfq-cgroup.c`, `block/bfq-iosched.c`, and `block/blk-mq.c`
change. The three commits are one patch with the upstream code, and
every hunk applies with no fuzz. `0154` and `0160` edit other functions
of the BFQ files and are unchanged. Nothing else in the series edits
`block/blk-mq.c`. `bfq_bfqq_move()` skipped the unlink when BFQ had
stopped maintaining the tree, which it can do while the disk runs. A
queue linked before that kept pointing at the old cgroup, and
`rb_erase()` wrote to its group after the group was freed.
`bfq_schedule_dispatch()` called `blk_mq_run_hw_queues()`, which takes
`queue_lock` on a quiesced queue, and `bfq_pd_offline()` calls it with
that lock held. Removing an io cgroup while a request-based dm device
under BFQ is suspended could then hang. It now calls
`blk_mq_delay_run_hw_queues()` with no delay. `55587c73d430` comes right
before that change upstream. Without it such a call skips a hardware
queue that has a delayed run pending, and the dispatch waits for that
run. That part is read from the code and was not measured. Only BFQ is
affected. The first fault needs a disk whose queueing BFQ detects after
queues are linked. The second needs a request-based dm device, such as
multipath.

One QEMU TCG boot of each kernel for each of the two cases, `qemu64`
with `thread=multi` and no KVM, 4 vCPUs, 2 GiB, generic KASAN with stack
instrumentation and lockdep. QEMU is 8.2.2. The kernel without the patch
is the series `0000` through `0162`. `0163` came later and only edits
`kernel/sched/fair.c`. No kernel hook is added. In the `tree` case BFQ
starts on a virtio disk that is marked rotational, and the mark is
removed while four direct readers have reads queued. After 35 reads have
completed, when BFQ has stopped maintaining the tree, the readers move
to another cgroup, their first cgroups are removed, and they move on
between two cgroups. The disk is limited to 50 requests a second so that
reads wait in BFQ. In the `dispatch` case four readers queue reads on a
suspended multipath device and leave their cgroups, and the cgroups are
removed before the device resumes. Each case has 10 rounds.

Without the patch the results were
`bfq-pos-tree: result kernel=old case=tree rounds=10 removed=60 moves=440 reads=8181 kasan=8 uaf=8 lockdep=0 debug_locks=0`
and
`bfq-pos-tree: result kernel=old case=dispatch rounds=0 removed=1 moves=4 reads=0 kasan=0 uaf=0 lockdep=1 debug_locks=0`.
The eight KASAN reports are `slab-use-after-free in rb_erase`. The
lockdep report is `possible recursive locking detected` on
`&q->queue_lock`. That kernel then deadlocked in the first round, in the
worker that takes the cgroup offline. With the patch the results were
`bfq-pos-tree: result kernel=new case=tree rounds=10 removed=60 moves=440 reads=7715 kasan=0 uaf=0 lockdep=0 debug_locks=1`
and
`bfq-pos-tree: result kernel=new case=dispatch rounds=10 removed=40 moves=40 reads=640 kasan=0 uaf=0 lockdep=0 debug_locks=1`.
Neither case reported a KASAN fault or a lockdep warning.

Two more boots of each kernel for each case gave 4 and 7 KASAN reports
without the patch and 0 and 0 with it, and the lockdep report in both
dispatch boots without the patch and in neither with it. The number of
KASAN reports depends on timing, and the harness only asks for more than
0 without the patch. One other boot of the patched kernel stopped with
an `int3` oops in `hrtimer_start_range_ns_common()` on the idle task, 9
seconds into boot and before the guest init started. No cgroup or BFQ
load was running. Its cause was not found, it is not in the counts
above, and it did not come back in the six later boots of that kernel.

`block/bfq-cgroup.o`, `block/bfq-iosched.o`, and `block/blk-mq.o` have
no warning with `W=1` for GCC 13.3.0 or Clang 18.1.3, with generic KASAN
and lockdep. The series is now 139 patches, `0000` through `0165`, and
replays with `patch -Np1 -F0`, with no fuzz and no ambiguous context.
The load is built to reach these states and is not a workload.
`CONFIG_MEMCG` is off in the guest. The shipping config leaves KASAN and
lockdep off. The measured boots used TCG, not KVM. Hardware is
unmeasured. `ci/bfq-pos-tree-move` runs the guests. Drop the patch when
the base kernel has `fc44bb70e4e4`, `55587c73d430`, and `cc0210eaef31`.

| Change | Before | After | Guest |
| --- | --- | --- | --- |
| `0165`, readers moved between cgroups under BFQ while the disk stops counting as rotational | `kasan=8` `uaf=8` | `kasan=0` `uaf=0` `debug_locks=1` | one QEMU TCG boot of each kernel for each case, `qemu64` with `thread=multi` and no KVM, 4 vCPUs, 2 GiB, generic KASAN and lockdep. Two more boots of each kernel gave 4 and 7 reports without the patch and 0 with it |
| `0165`, cgroups removed while a multipath device under BFQ is suspended | `lockdep=1` `debug_locks=0`, then a deadlock in the first of 10 rounds | `lockdep=0` `debug_locks=1`, 10 rounds finished | one QEMU TCG boot of each kernel for each case, `qemu64` with `thread=multi` and no KVM, 4 vCPUs, 2 GiB, generic KASAN and lockdep. Two more boots of each kernel gave the same verdict |

`0155` takes a memory cgroup offline without aging its parent. It is Chris
Mason's `9104a488e4d1` ("mm/mglru: reparent without aging the parent
memcg"), which Linux 7.4 does not contain. Only `include/linux/mmzone.h`,
`mm/memcontrol.c`, and `mm/vmscan.c` change, and the patch only removes
code. The hunks apply on top of `0097` with no offset and fuzz 0, and
`0097` is unchanged. Nothing between `0097` and `0155` edits the functions
it removes. `memcg_reparent_objcgs()` runs under `cgroup_mutex`. It called
`max_lru_gen_memcg()` to age the parent until it had every generation,
took the LRU locks, and started over when reclaim had dropped an empty old
generation in between. Nothing bounded that, so steady reclaim from the
parent kept the offlining and every other cgroup operation waiting. The
aging is not needed, because all generations are spliced, and the
evictable size counts all of them.

Upstream's hunk for `lru_gen_imbalanced()` is left out. That function came
with `495ddffaf940`, which neither Linux 7.4 nor this series has. A
backport of `495ddffaf940` needs that hunk. The removed lines differ
from upstream. The rebase onto `0097` uses `get_lruvec()`, and
`try_to_inc_max_seq_nowalk()` does not reset `mm_state->head` or
`mm_state->tail`. The Cc list of the commit message is left out.

One QEMU TCG boot of each kernel, `qemu64,-hypervisor` with `thread=multi`
and no KVM, 16 vCPUs, 2 GiB, generic KASAN with stack instrumentation and
lockdep. This machine has no `/dev/kvm`. 24 tasks write to
`memory.reclaim` of the parent without a pause while a writer keeps the
page cache of the parent dirty on a `null_blk` disk that takes 500 ms for
each request. Five children are removed one after the other, and an
offlining that takes 60 seconds counts as stalled. Both kernels print
`uname -rv` as `7.4.0 #2 SMP PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00
+0000`. Without this patch the result was
`mglru-reparent: result rounds=5 stalled=4 limit_ms=60000 max_offline_ms=60024 max_age_calls=752 age_calls=3165 max_other_cgroup_ms=59398 max_after_reclaim_stopped_ms=452 scanned_pages=4388353 other_cgroup_calls=556 file_left=0`.
Four of the five offlinings did not end before the reclaim was stopped,
and each ended within 452 ms after that. The other one took 18864 ms.
Another cgroup operation waited up to 59398 ms. The kernel printed 13
reports of a task blocked for more than 30 seconds. With this patch the
result was
`mglru-reparent: result rounds=5 stalled=0 limit_ms=60000 max_offline_ms=997 max_age_calls=0 age_calls=0 max_other_cgroup_ms=404 max_after_reclaim_stopped_ms=0 scanned_pages=245151 other_cgroup_calls=408 file_left=0`.
Each offlining ended in 780 to 997 ms under the same reclaim, and no hung
task was reported. Neither guest reported a KASAN fault or a lockdep
warning, and `debug_locks` stayed 1. `file_left=0` says that reclaim
reached the file pages of the removed cgroups in both.

The times are from TCG with KASAN and lockdep and say nothing about the
time on hardware. The shipping config leaves KASAN and lockdep off. The
guest hides the hypervisor bit, because x86 otherwise replaces its queued
spinlocks with unfair ones. How often the unpatched kernel stalls depends
on timing and may not reproduce with `highres=off`, so the load does not
stall every configuration. Under `thread=multi`, TCG can hit an early-boot
`Oops: int3` in `set_next_task_fair()` before `/init`, where the kernel
patches a jump label. `run.sh` boots again after that oops only, at most
twice, and prints that it did. Neither recorded boot needed that.

`mm/vmscan.o` and `mm/memcontrol.o` have no warning with `W=1` for GCC
13.3.0 or Clang 18.1.3, with the multi-gen LRU and without it.
`mm/vmscan.o` has none without `CONFIG_MEMCG` either. The series of 131
patches, `0000` through `0156`, replays with `patch -Np1 -F0` and unique
context. `ci/mglru-reparent` runs that guest. Drop the patch when the base
kernel has 9104a488e4d1.

| Change | Before | After | Guest |
| --- | --- | --- | --- |
| `0155`, five cgroups removed under reclaim from the parent, 60 s limit | `stalled=4`, `max_offline_ms=60024`, `max_other_cgroup_ms=59398` | `stalled=0`, `max_offline_ms=997`, `max_other_cgroup_ms=404` | one QEMU TCG boot of each kernel, `qemu64,-hypervisor`, 16 vCPUs, 2 GiB, generic KASAN and lockdep |

`0141` caps an `O_DIRECT` read at the last block of the file. It is
Zizhi Wo's `7e51399bf330`. Only `fs/iomap/direct-io.c` changes. The hunk
applies at line 749, offset 9, fuzz 0. Nothing else in the series edits
that file. btrfs calls `iomap_dio_rw()` from `btrfs_dio_read()` with
`IOMAP_DIO_PARTIAL`. XFS calls `iomap_dio_rw()` with no partial flag when
a direct read crosses `i_size`. A caller without `IOMAP_DIO_PARTIAL`
returns `EFAULT` when the zero-fill hits a page that is not writable.
This guest mounts btrfs and does not mount XFS. One QEMU TCG boot of
each kernel, `qemu64` with `thread=multi` and no KVM, 2 vCPUs, 2 GiB,
virtio-blk, crc32c, generic KASAN and lockdep. `uname -r` printed 7.4.0.
The file is 8192 bytes. `pread` at offset 4096 asks for 8192. The second
page of that buffer is `PROT_NONE`. A second `pread` uses two writable
pages, and the first byte of its second page starts as `0xee`. Without
this patch the result was
`iomap-dio-past-eof: result fault_ret=4096 fault_errno=0 fault_match=1 fault_head=90 good_ret=4096 good_errno=0 good_match=1 good_tail=0 file_size=8192 read_off=4096 read_len=8192`.
With this patch the result was
`iomap-dio-past-eof: result fault_ret=4096 fault_errno=0 fault_match=1 fault_head=90 good_ret=4096 good_errno=0 good_match=1 good_tail=238 file_size=8192 read_off=4096 read_len=8192`.
The `PROT_NONE` read returned 4096 on both kernels and those bytes
matched the file. The byte past that count was 0 without the patch and
238 with it. Neither guest reported a KASAN fault or a lockdep warning,
and `debug_locks` stayed 1. `fs/iomap/direct-io.o` has no warning with
`W=1` for GCC or Clang, with generic KASAN and lockdep. The file size
is a multiple of the block. The host has no KVM device.
`ci/iomap-dio-past-eof` runs that guest.

| Change | Before | After | Guest |
| --- | --- | --- | --- |
| `0141`, `O_DIRECT` `pread` at offset 4096 for 8192 on an 8192-byte btrfs file, first byte of the writable page past the returned count | `good_tail=0` | `good_tail=238` | one QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no KVM, 2 vCPUs, 2 GiB, generic KASAN and lockdep; `PROT_NONE` returns 4096 on both because btrfs passes `IOMAP_DIO_PARTIAL` |

## Build one profile

```sh
LINUX_RG_PROFILE=rgx1gen11 makepkg -s
```

Use `rglat5340`, `rgSURFLat`, or `rgam5terra` for the other machines.

## Clang ThinLTO and AutoFDO

The default build uses GCC and leaves `CONFIG_LTO_NONE` set. `LINUX_RG_LLVM=1`
passes `LLVM=1 LLVM_IAS=1` to prepare, build, and package. The headers package
then defaults out-of-tree modules to that toolchain, and dkms reads the same
choice, so `nvidia-open-dkms` builds with `LLVM=1`. `LINUX_RG_LTO=thin` selects
`CONFIG_LTO_CLANG_THIN` and turns `CONFIG_LTO_NONE` off. It stops unless
`LINUX_RG_LLVM=1`. `LINUX_RG_AUTOFDO_PROFILE` is a readable profile. The build
enables `CONFIG_AUTOFDO_CLANG` and passes `CLANG_AUTOFDO_PROFILE`. A missing
file stops the build. `clang`, `lld`, and `llvm` are build dependencies.

`LINUX_RG_LLVM=1` also enables `CONFIG_CFI` when Clang accepts
`-fsanitize=kcfi`. Linux 7.4 does not store the transitional
`CONFIG_CFI_CLANG` symbol. When Clang accepts `-fsanitize-kcfi-arity` as
well, the build turns in-kernel Rust off and enables `CONFIG_FINEIBT` and
`CONFIG_FINEIBT_BHI`. An out-of-tree module is built with the same kCFI
flags. `LINUX_RG_CFI=0` leaves CFI and FineIBT-BHI off so a module that
cannot take kCFI, including `nvidia-open-dkms` until it builds that way,
still loads. Typed kmalloc partitions replace the random mode when Clang
accepts `-falloc-token-max` (Clang 22 or newer). Every profile already
turns slab merging off and zeroes caller-saved registers on return.

On rgam5terra, build once with Clang ThinLTO, boot it, and record a real
workload with the hardware last-branch record. `vmlinux` is the unstripped
image from that build. Convert the record and rebuild:

```sh
perf record -b -e br_inst_retired.near_taken:k -a -o kernel.perf -- WORKLOAD
create_llvm_prof --binary=vmlinux --profile=kernel.perf \
  --format=extbinary --out=kernel.afdo
LINUX_RG_PROFILE=rgam5terra LINUX_RG_LLVM=1 LINUX_RG_LTO=thin \
  LINUX_RG_AUTOFDO_PROFILE="$PWD/kernel.afdo" makepkg -s
```

`create_llvm_prof` is the AutoFDO converter (v0.30.1 or later). The same steps
are in `docs/rgam5terra.org`.

## Install beside the distribution kernel, and go back

Keep the distribution `linux` package installed. Install the built packages
with `pacman -U`. Leave the stock boot entry in place and default until the
new entry has booted.

On rgx1gen11, `scripts/rgx1gen11-install-refind-root` does all of it:

- it installs the newest packages from the checkout or from
  `~/.local/share/rg-kernel/artifacts/linux-rg`; `LINUX_RG_ARTIFACT_DIR` names
  another directory
- it writes a linux-rg initramfs that loads `nvme` and `i915` early
- it adds an rEFInd entry after the stock one
- it caps the hibernation image at 8 GiB

The dry-run changes nothing. It stops unless the machine is set up like that
laptop, and it prints the keymap, because the disk passphrase is typed on that
layout. `docs/rgx1gen11.org` lists the checks.

```sh
scripts/rgx1gen11-install-refind-root --dry-run
sudo bash scripts/rgx1gen11-install-refind-root
```

To go back, select the stock Arch entry. Uninstalling `linux` is not how to
undo a bad linux-rg boot. The other profiles have no bootloader installer
here: add a non-default entry for the linux-rg image and keep the stock one.

## Install image profile

`scripts/linux-rg-archiso-profile` prints `profile`, `kernel_profile`,
`source`, and `detected` for an install image. `--profile NAME` selects
`generic`, `rgx1gen11`, `rglat5340`, `surf`, or `rgam5terra`. With no
argument it reads DMI and otherwise prints `generic`. `surf` is the
Latitude 7430 overlay, whose kernel profile is `rgSURFLat`.

## Taking a new kernel version

`scripts/linux-rg-upstream-check` compares `pkgver` with Arch's tags and with
kernel.org. The CI job `upstream` runs it on the weekly schedule and on a
manual dispatch, and fails when Arch has a newer tag in the packaged series
or has moved to a newer series.

Changing the version is a `PKGBUILD` edit. The CI job `replay` runs
`scripts/linux-rg-ci-replay`, which fetches the tarball, and the Arch patch if
one is named in `.SRCINFO`, and fails unless `scripts/linux-rg-reject-audit`
can replay the series with `patch -Np1` and no fuzz. The workflow `boot` builds
a small kernel from the same tree and uses what the series adds in a QEMU guest
(`scripts/linux-rg-boot-test`), once plain and once with KASAN. After the patch
list changes, refresh the table in this file with `scripts/linux-rg-patch-table`.
`scripts/linux-rg-rebase-fetch` unpacks a tarball, applies the Arch patch if
the version has one, and then the whole series with
`scripts/linux-rg-rebase-apply`.

A `pkgver` without `.archN`, such as `7.4`, is a kernel.org release that Arch
has not tagged yet. `docs/patches.org` says what to change when the tag is
there.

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

`scripts/linux-rg-cpuidle-ab` measures three idle governors by turns: menu, TEO,
and TEO with the tick fix of `0017`. It reads power, idle states and wakeup
delays, and needs a kernel with one more patch. The section "Lukose and Wysocki,
2026" of `docs/literature.org` has the commands for a laptop, and
`ci/cpuidle/run.sh` runs the same program in a virtual machine.

`rgx1gen11-damon-reclaim` turns on the X1 reclaim profile when asked.
The profile stays off at boot. `enable`, `disable`, `status`, and
`rollback` read `/sys/module/damon_reclaim/parameters/` and, when it is
there, `/sys/kernel/mm/damon/admin`. `ci/damon-reclaim/run.sh` runs the
same switch in a KVM guest: a cold anonymous buffer beside a small active
set, once with reclaim off and once with it on. The cold buffer is
anonymous. Latency samples are paced across the hold and scored from
the profile's min_age onward. The guest records reclaim counters,
active-set faults, cold refaults, and active-set latency.

`scripts/linux-rg-dmcrypt-ab` alternates the default dm-crypt write
workqueue with `no_write_workqueue` on a LUKS `aes-xts-plain64` volume
and btrfs. Beside two buffered 1 MiB writers, one thread writes 16 KiB
and calls `fsync` every 50 ms, and another reads 4 KiB directly. `kvm`
uses a virtio disk and an installed kernel. `loop` uses a file.
`--smoke` is one round of 8 seconds. The default is 12 rounds of 40
seconds. Each round prints the fsync median, the fsync 99th percentile, the
direct-read 99th percentile, how many saves finished, and the bulk
rate. A table then prints the median of those values across the rounds.

## A position for a test

`linux-rg-location-profile` describes one position: coordinates, the regulatory
country, the time zone, and a virtual access point on a channel that country
allows. The names are `iceland`, `frankfurt`, `tokyo`, and `utc-lab`.
`linux-rg-gnss-sim` prints that position as NMEA 0183, on the standard output
or on a pseudo-terminal. `--setup-hwsim` moves a mac80211_hwsim radio into a
network namespace. The country is set only when every radio is simulated.
The initial namespace is set so the channel can be chosen, and the namespace
that receives the radio is set to the same country. A physical radio is left
alone. The boot test checks the feed and that namespace.

The feed and the radio are a local test boundary. They do not hide the machine
from network geolocation, and they do not answer a scan of the air.
`--setup-hwsim` does not start an access point and does not send beacons.
After the radio moves, its interface is down.

## Runtime control

`linux-rg-ctl` reads the booted machine and changes the fences the package
installs. `status` prints the active LSMs, the radio fence, the egress pins,
the sensor fence, the boot `dmi_profile` and `dmi_warp` arguments, the TCP
timestamp slope, the network-domain upcall switch, the regulatory domain,
and the KVM parameters `hide_host_wallclock`, `hide_host_steal_time`,
`low_power_mode`, and `halt_poll_ns_low_power`. A missing parameter is
`absent`. `status --json` prints that report as one JSON object, with `null`
for a missing parameter.

`audit` reads the booted machine and does not change it. It prints the
kernel release, those four KVM parameters, `kernel.sched_bore`,
`kernel.sched_bore_vcpu_penalty_cap`, the multi-gen LRU `min_ttl_ms` and
`enabled` values, `kernel.dmi_restrict`, the mode of the thermal and IIO
files the privacy rules cover, whether `bpf` is an active LSM, the
programs pinned under `/sys/fs/bpf/linux-rg-fence`, the Landlock ABI, and
the radio and sensor fence modes. `audit --json` prints one JSON object.
A missing value is `absent` in text and `null` in JSON. When
`LINUX_RG_SYSROOT` is set, the Landlock ABI is the number in
`sys/kernel/security/landlock/abi` under that root. Otherwise it is read
from the kernel, or from `linux-rg-sandbox abi` when perl and python are
not installed.

`kvm status` prints those four parameters. `kvm wallclock-shield on`
and `off` write `hide_host_wallclock`. `kvm stealtime-shield on` and `off`
write `hide_host_steal_time`, which no profile changes. `kvm low-power on`
and `off` write `low_power_mode`. `kvm halt-poll-cap` writes
`halt_poll_ns_low_power` in
nanoseconds, from 0 through 4294967295. The kernel default for that cap
is 10000. `LINUX_RG_SYSROOT` prefixes `/proc` and `/sys` when a test has
to point the command at a fixture. The default root is `/`.

`profile apply audit` loads the radio and sensor fences in audit mode and
does not change the clock shield. `profile apply hardened` loads the fences
in enforce mode and sets `hide_host_wallclock` when that parameter exists.
`profile apply minimal` unloads both, sets `net.ipv4.tcp_ts_warp_ppm` to 0,
and clears `hide_host_wallclock` when it exists. An absent parameter does
not fail the profile. The package installs `linux-rg-fence.service`,
`linux-rg-sandbox.service`, and `linux-rg-kvm-wallclock.service`, and does
not enable them. `profile persist` writes `/etc/linux-rg/fence.conf` and
`/etc/linux-rg/sandbox.conf` and prints the `systemctl` commands. `--enable`
runs them. `audit` and `hardened` enable the fence units and reload them,
so a unit that is already active takes the new options. `hardened` also
enables and starts the clock-shield unit. `minimal` disables the fence
units, because enabling them loads the fences, and disables the clock-shield
unit. `audit` leaves that unit alone.

The clock shield stays off until the unit is enabled. The example
`80-linux-rg-privacy.preset` is what enables it. A guest keeps the value
from the moment it was created. `docs/privacy-preset.org` describes the
preset. `docs/net-fence.org` and `docs/sandbox.org` describe the programs
the fence commands call.

The laptop packages (`rglat5340`, `rgx1gen11`, `rgSURFLat`) install
`80-linux-rg-kvm-low-power.rules` and
`/usr/lib/udev/linux-rg-kvm-low-power`. An add or a change of a supply
whose type is Mains runs that helper. It writes `low_power_mode` 1 when
every mains adapter is offline and 0 when one is online. A battery update
does not match. The helper exits 0 when `kvm` is not loaded or the
parameter is absent. `generic` and `rgam5terra` do not install the rule.
`LINUX_RG_SYSFS_ROOT` overrides `/sys` for that helper.

## Workload slices

`linux-rg-seat.slice`, `linux-rg-llm.slice`, and `linux-rg-agent.slice`
keep the Wayland seat, local inference, and coding-agent swarms on
separate cgroup v2 budgets. `linux-rg-herdr.slice` is for the herdr
server alone, so that it survives when systemd-oomd kills an agent; its
panes belong in the agent slice. `linux-rg.slice` and a `linux.slice`
drop-in hold the seat, inference, and herdr memory floors, because a
child floor is clamped to zero when an ancestor is zero.
`linux-rg-agent-run` starts a command in the agent or inference slice.
`docs/ai-workload-slices.org` lists the 16 GiB, 32 GiB, and 48 GiB
drop-ins.

`linux-rg-slice-fq` attaches `rg_slice_fq` as the root queue of one
interface. A packet from the seat cgroup, including a child of it, is
the first choice once its earliest departure time has arrived, and a
bulk flood cannot take the seat packet slots. `linux-rg-uring-loop`
submits every batch from one `io_uring_enter` on a socketpair. Neither
program is a patch, and neither is loaded at boot. `docs/slice-fq.org`
has the commands. `config.x86_64` sets `CONFIG_NET_SCH_BPF`,
`CONFIG_IO_URING_BPF`, and `CONFIG_IO_URING_BPF_OPS`.

## What v7.4-11 measured

`docs/v74-11-evidence.org` records `0085`, `0088` to `0090`, `0092`,
and `0097` to `0100`, which first shipped in v7.4-11, and the pipe, UDP,
and herdr rows below.
A TCG time is software emulation and is not a time on the machines above.
KVM rows are named in that page. Instruction counts use `-icount` (one
guest second is one billion instructions).

| Change | Before | After | Guest |
| --- | --- | --- | --- |
| `0085`, 64 KiB folios swapped back in, of 8192 | 0 | 8192 | instruction-count QEMU, zswap zstd, swap partition |
| `0085`, sequential wall clock, 256 MiB in a 128 MiB cgroup | 157.4 s | 162.6 s | 8 paired QEMU TCG rounds; sequential ranges overlap and the paired range crosses zero; random ranges overlap |
| `0088`, rounds a 300 MiB omitted seat survived | 0 of 10 | 10 of 10 | 1 GiB QEMU TCG guest, no swap; KVM gave the same counts |
| `0089`, idle `sched_ext` `cpu.stat` / wall time | 4.220x | 1.046x | QEMU TCG; KVM with `no-kvmclock` is 3.951x to 1.003x |
| `0090`, foreground share at `drm.weight` 1000:10 | 1.00 | 75.49 | mock `drm_sched` GPU, QEMU TCG, fair policy |
| `0092`, foreground 4 KiB read p50 vs `mq-deadline` | 22.5 ms (22.2-26.3) | 1.5 ms (1.1-2.0) | 4 QEMU TCG runs; background write IOPS 46.8 to 19.4 |
| `0097`, buffered reads per second | 15155 | 18878 | 5 QEMU TCG rounds, 512 MiB file, 128 MiB cgroup |
| `0098`, longest `fq` dequeue | 1205258 us | 1137 us | 5 alternating QEMU TCG boots |
| `0099`, 64 MiB btrfs copy | opcode 65 returns `-EINVAL`; splice median 1024.827 ms | reflink median 7.844 ms, 241664 bytes written | QEMU TCG, 5 rounds; KVM reflink median 1.990 ms |
| `0100`, mean cgroup memory under a 244 MiB limit | 203.0 MiB with cached reads | 10.8 MiB with `RWF_DONTCACHE` | QEMU TCG; KVM agreed at 205.7 to 11.0 MiB and the same 8322 to 1154 reads |
| 1 MiB `F_SETPIPE_SZ` under a 64 MiB pipe hog | `EPERM`, size 8192 | size 1048576 | `fs.pipe-user-pages-soft=262144` |
| UDP `SO_RCVBUF` of 2 MiB | 425984 | 4194304 | `rmem_max` 4194304 on all four net profiles |
| herdr stand-in while an agent allocates | killed after the agent, when both are in the agent slice | agent killed, stand-in survives | guest with systemd-oomd |

`0089` is the kernel idle-tick fix. The userspace scheduler `scx_rg_seat`
is not part of this series. `0092` spends background write IOPS to buy the
foreground read latency. `MemoryLow=256M` on `linux-rg-herdr.slice` is best
effort above `MemoryMin=64M`, and `ManagedOOMPreference=omit` on a slice
does not apply to a child scope.

## What v7.4-13 through v7.4-21 measured

`docs/v74-15-evidence.org` is the full record of `0101` through `0112`.
v7.4-13 shipped `0101` through `0104`, v7.4-14 shipped `0105` through
`0107`, v7.4-15 shipped `0108` through `0112`, v7.4-16 shipped
`0113` through `0118`, v7.4-17 shipped `0119` through `0124`,
v7.4-18 shipped `0125` through `0131`,
v7.4-19 shipped `0132` through `0138`, and
v7.4-20 shipped `0139` through `0146`, and v7.4-21 shipped `0147`
through `0153`.
`0149` is compile-verified and strict-replay verified, and it has a
row below. `0150`, `0151`, and `0152` have rows below too. Those four
rows do not add a guest before and after. Both of those columns state
the hardware check that was not run, and the guest column repeats the
compile record. A suspend longer than 71.6 minutes needs the Intel PCH on
`rgx1gen11`, `rglat5340`, or `rgSURFLat`.
The `0121` rows are one boot of v7.4-16 without that patch and one boot
with it. `CHANGELOG.md` has the same before and after.
A TCG time is software emulation and is not a time on the machines above.

| Change | Before | After | Guest |
| --- | --- | --- | --- |
| `0101`, eight processes on a 100 ms dm-delay device | 19.628 s (18.779-19.973) | 4.684 s (3.900-5.496) | 5 alternating QEMU TCG boots, generic KASAN and lockdep, 4 vCPUs; one process 2.862 s to 2.857 s |
| `0102`, `try_grab_folio_fast()` calls for a 16 MiB `O_DIRECT` write from 64 KiB folios | 4096 | 256, and 256 calls that take 15 pages each | QEMU TCG with KASAN and lockdep; KVM gave the same counts |
| `0102`, time to pin 16 MiB of 64 KiB folios with `gup_test` | 113 us | 18 us | 5 alternating KVM boots, AMD EPYC 9V74; single pages 116 us to 120 us |
| `0103`, exits that left fair load on an isolated CPU when a `sched_ext` scheduler took over | 13 of 28 | 0 of 25 | QEMU TCG with KASAN and lockdep; KVM gave 11 of 26 and 0 of 26, and 8 of 10 and 0 of 10 on a CPU that is not isolated |
| `0103`, queued wakeups that tell `ops.enqueue()` that `ops.select_cpu()` ran | 0 of 469 | 477 of 477 | the same guest |
| `0103`, looks at a node without CPUs in 500 searches for an idle CPU | 500 | 0 | the same guest |
| `0104`, `tclassid` and `__rcuref` byte offsets in `dst_entry` | 100 and 64, both on cache line 1; struct 136 bytes | 28 on line 0, and 64 on line 1; struct 136 bytes | five alternating QEMU TCG boots, `qemu64`, 4 vCPUs, 3 GiB, generic KASAN and lockdep; every boot printed those offsets |
| `0104`, operations per second, four TCP connections echoing 32 bytes to 127.0.0.1 for 5 s | 1098 (1077 to 1127) | 1096 (1092 to 1100) | median of those five boots; the ranges overlap. A later boot printed 1116 before and 1054 after, one sample each. One KVM boot of each kernel on an Intel Xeon 6975P-C printed 33332 before and 31685 after; the patched sample is 1647 lower. The upstream memcached run was not repeated |
| `0105`, 64 MiB fio `job_runtime` median | 134394 ms (124766 to 144281) | 135063 ms (128372 to 148121) | seven alternating writes on each kernel, QEMU TCG, `thread=multi`, 4 vCPUs, 2 GiB, virtio-blk, crc32c, KASAN and lockdep, `CONFIG_BTRFS_EXPERIMENTAL` unset; the ranges overlap, so this is not a speed change |
| `0105`, `csum_one_bio_work` hits on a later 4 MiB write | 0 on every round | 2, 3, 2, 3, 2, 3, 3 | the same guest; the work ran on a kworker only with this patch. Five rounds with 1 GiB of RAM and twelve spinning processes read 4096 blocks after remount, with eio 0, stale 0 and bad 0 |
| `0106`, processes that shared a polled io_uring ring between 4 threads and did not finish their exit | hung within the first 5 of 1000, in each of 4 boots | 0 of 1000 | QEMU TCG with KASAN and lockdep, `null_blk`; KVM hung at the first process, and at none with the patch |
| `0106`, bytes of `siginfo` written into a process that cancels the `waitid` request of another one | 24 | 0 | the same guest |
| `0106`, a 1 MiB zero-copy receive area 64 KiB off its 128 KiB buffer size | not checked, `EOPNOTSUPP` from the later driver step | `ERANGE` | the same guest with an e1000, which has no zero-copy receive |
| `0107`, returns of `KVM_RUN` to the VMM for 10000 doorbells whose value a device thread gets | 10000 | 0 | 10 alternating KVM boots, AMD EPYC 7763; QEMU TCG with KASAN and lockdep gave 1000 and 0 for 1000. The guest still exits for each doorbell |
| `0108`, delay left on `lo` after a rejected `netem` change with an empty size table | 100 ms | 20 ms | one QEMU TCG boot of each kernel, generic KASAN and lockdep, 2 vCPUs; both calls returned `-EINVAL` and `lo` sent no packet |
| `0109`, size of an evicted file after a directory fsync and a reset | 0 | 65536, every byte the written value, `REPLAY bad=0` | one QEMU TCG guest, `thread=multi`, 4 vCPUs, 2 GiB, virtio-blk, crc32c, KASAN and lockdep; both `fsync` calls returned 0 on both kernels |
| `0109`, `PEEK_FIRST` and `PEEK_LAST` of deleted subvolumes 257 then 258, both still queued | 258 and 257 | 257 and 258 | the same guest; the queue still held 2. An open of a name in a deleted subvolume returned `ENOENT` on both kernels, so this guest does not show that lookup change |
| `0110`, reset of an unpushed dirty ring entry, then one logged guest page | `kvm_dirty_ring_push` warns once, harvest clears 0 | no warning, harvest clears 1 | one QEMU TCG boot of each kernel, generic KASAN and lockdep, 4 vCPUs; the page is slot 1, offset 0 |
| `0111`, a throttled deadline task switched out and back, alive 2 s after `SIGKILL` | still alive at 2 s, eight boots | exited in 10 ms to 996 ms | QEMU TCG, `qemu64`, 4 vCPUs, 2 GiB, generic KASAN and lockdep |
| `0111`, a second 3.1 s/4 s reservation after the first leaves the class | `EBUSY`, 289 us to 715 us | 0, 231 us to 649 us | the same guest, eight boots, `sched_rt_runtime_us` 300000 |
| `0112`, `oom_kill` in `memory.events` while the zswap shrinker scans a cgroup at `memory.max` | 0 to 1, and the process was killed | stayed 0, and the process stayed alive | one QEMU TCG guest of each kernel, 2 vCPUs, 2 GiB, virtio swap, zstd, KASAN and lockdep; `stored_pages` started at 6240. This guest does not call `drop_caches` |
| `0112`, `written_back_pages`, and `stored_pages` after that scan | 0 to 2941, and 6240 to 1 | 0 to 396, and 6240 to 5844 | the same guests; `reject_reclaim_fail` went from 0 to 16 without the patch and from 0 to 1 with it. 5844 is 6240 minus the 396 pages written back. Neither guest reported a KASAN fault or a lockdep warning |
| `0113`, bytes of `0x5A` left in the gap between two merged discards | 0 | 65536 | one QEMU TCG boot of each kernel, 2 vCPUs, 2 GiB, generic KASAN and lockdep |
| `0113`, errno of each of the two discards after the clone | 0 and 0 | 5 and 5 | the same guest; the first and second ranges were 0 then 65536, and 65536 then 65536, bytes of `0x5A` |
| `0114`, `blk_mq_quiesce_queue` calls under `elevator_set_default` while 8 disks register | 8, one per disk | 0 | one QEMU TCG boot of each kernel, generic KASAN and lockdep, 4 vCPUs, 2 GiB; every disk shows `[mq-deadline]` |
| `0115`, pages a congested FUSE daemon reads across a split readahead window | 0-9, async tail absent | 0-9 and 11-20, including 16-20 | one QEMU TCG boot of each kernel, `qemu64`, 2 vCPUs, 2 GiB, generic KASAN and lockdep, `max_background` 1 |
| `0116`, local-timer interrupts on CPU 1 during a 500 ms poll-idle sleep | 440 | 5 | one QEMU TCG boot of each kernel, 2 vCPUs, 2 GiB, generic KASAN and lockdep, `nohz_full=1 rcu_nocbs=1 idle=poll` |
| `0116`, the same count during the following 1 s userspace spin | 12 | 12 | the same guest |
| `0117`, sum of 40 `POSIX_FADV_WILLNEED` calls while a buffered write loops | 6.839 s (6.274-7.209) | 0.628 s (0.608-0.686) | five alternating QEMU TCG boots, `qemu64`, `thread=multi`, 2 vCPUs, 2 GiB, virtio-blk, 6 MiB XFS file, generic KASAN and lockdep |
| `0118`, `IORING_OP_EPOLL_CTL` with `IOSQE_FIXED_FILE` on registered epoll slot 0 | completion -9, `epoll_wait` sees nothing | completion 0, `epoll_wait` sees the pipe | one QEMU TCG boot of each kernel, generic KASAN and lockdep, 2 vCPUs, 2 GiB |
| `0119`, `fsync` after a writeback `FUSE_WRITE` of 4096 bytes answered with 2048 | 0 | 5 | one QEMU TCG boot of each kernel, `qemu64`, `thread=multi`, 2 vCPUs, 2 GiB, generic KASAN and lockdep |
| `0119`, store into a shared mapping of a bad inode | completed | `SIGBUS` | the same guest; `statx` returned 5 on both, and the daemon logged one write |
| `0120`, entries of `schedule_timeout_killable` when a user task reaches 2049 pages with `memory.high` of 4096 | 0, timeout none | 1, timeout 2000 | one QEMU TCG boot of each kernel, `qemu64`, `thread=multi`, 2 vCPUs, 2 GiB, generic KASAN and lockdep, HZ 1000 |
| `0121`, `WAIT_FOR_ONE` after deleting subvolume 256 | -1, errno 2, 61424145 us | 0, errno 0, 60400155 us, copied id 256 | one QEMU TCG boot of each kernel, `qemu64`, `thread=multi`, no KVM, 2 vCPUs, 2 GiB, virtio-blk, crc32c, generic KASAN and lockdep; the dead-root count went from 0 to 1 on the only attempt |
| `0121`, `FS_IOC_GETFSLABEL` of `rg121` into a buffer filled with `X` | `7267313231585858`, byte 5 and byte 6 are 88 | `7267313231005858`, byte 5 is 0 and byte 6 is 88 | the same guest |
| `0121`, `WAIT_FOR_ONE` of id 999999, which never existed | errno 2 in 111 us | errno 2 in 122 us | the same guest |
| `0122`, a 33554432-byte write after a shrink to 268435456 that returns errno 28 and restores the device | errno 28, 25100288 bytes stored, data chunks stay 444596224 | errno 0, 33554432 bytes stored, data chunks grow to 662700032 | one QEMU TCG boot of each kernel, `qemu64`, `thread=multi`, 2 vCPUs, 2 GiB, virtio-blk, generic KASAN and lockdep |
| `0123`, copies of page index 7 after `page_index=7` twice | 2 copies, 16 sectors, `bd_writes` 2 | 1 copy, 8 sectors, `bd_writes` 1 | one QEMU TCG boot of each kernel, `qemu64`, `thread=multi`, 2 vCPUs, 2 GiB, generic KASAN and lockdep; `bd_count` stayed 1 on both |
| `0124`, state after reconnecting from `::ffff:127.0.0.1` to `::1` | native 2, final 2, seq 0 ack 0 | native 1, final 8, on each of four attempts | one QEMU TCG boot of each kernel, `qemu64`, `thread=multi`, 2 vCPUs, 2 GiB, generic KASAN and lockdep; the patched boot ran four attempts and injected 24 segments |
| `0124`, `tcp_v4_do_rcv` hits, `tcp_v6_send_reset` hits, and the KASAN report | 24, 0, write of size 47 at `ffff8880030af958` | 0, 24, no report | the same boots; `sent` was 24 on both |
| `0125`, sibling delivery after a leaf drops its last packet | magic 0, peer 0, late 0, magic_ms none, early 13897693 | magic 1, peer 1, late 75028108, magic_ms 2154, early 19879628 | one QEMU TCG boot of each kernel, `qemu64`, `thread=multi`, 2 vCPUs, 2 GiB, generic KASAN and lockdep; `stack` was 0 on both |
| `0126`, `KVM_REGISTER_COALESCED_MMIO` and `KVM_UNREGISTER_COALESCED_MMIO` with size `0x80000000` | 0 and 0 | -22 and -22 | one QEMU TCG boot of each kernel, 2 vCPUs, 2 GiB, generic KASAN and lockdep; `uname` prints 7.4.0 |
| `0126`, the same calls for a 4-byte zone, and the KASAN and lockdep counts | 0 and 0, `kasan=0 lockdep=0` | 0 and 0, `kasan=0 lockdep=0` | the same boots; `debug_locks` stayed 1 and neither guest reported a fault |
| `0127`, `remount,ro` after an XFS shutdown, then `remount,rw` | `remount,ro` -1 errno 5 and the mount stays `rw`, so `remount,rw` returns 0 without running `xfs_remount_rw()` | `remount,ro` 0 and the mount is `ro`; `remount,rw` -1 errno 5 and the mount stays `ro` | one QEMU TCG boot of each kernel, `qemu64`, `thread=multi`, 2 vCPUs, 2 GiB, virtio-blk, generic KASAN and lockdep; the patched log has no `reserving per-AG metadata` line |
| `0128`, BPF loop with no completion pending | steps 1, `wait_res_n` 0, wake none, enter -4, elapsed 3005626392 ns | steps 2, `wait_res_n` -62, wake ETIME, enter 0, elapsed 101259992 ns, bpf elapsed 100526315 ns | one QEMU TCG boot of each kernel, `qemu64`, `thread=multi`, 2 vCPUs, 2 GiB, generic KASAN and lockdep; the unpatched program set no deadline and waited for the 3 s alarm; the patched program set `timeout_ns` 100000000 ns ahead; `delta_ns` was 0 then 100000000, and `cq_tail` and `sq_tail` stayed 0 |
| `0129`, `BUG: KASAN:` lines, and the write in `qgroup_release` | 564 lines; the first is a write of size 8 in `enqueue_timer` at `ffff888071f46d70`; 12 are `qgroup_release+0x10/0x20`, and the first of those is a write of size 232 at `ffff888071d5e4e0` | 0 lines, no report | one QEMU TCG boot of each kernel, `qemu64`, `thread=multi`, 2 vCPUs, 2 GiB, virtio-blk, crc32c, generic KASAN, lockdep, and delayed kobject release; quota off and on while another task reads `qgroups/0_<id>/referenced` |
| `0130`, KASAN report from TBF over QFQ | `slab-out-of-bounds in qfq_choose_next_agg+0x303/0x5b0`, read of size 8 at `ffff888006724a10` | no KASAN line | one QEMU TCG boot of each kernel, `qemu64`, `thread=multi`, 1 vCPU, 2 GiB, `nokaslr`, generic KASAN and lockdep |
| `0130`, guest completion | panic in interrupt after `drop-b` at tx 70 | `done pre=62 gap=6 final=80 tx=150`, `debug_locks=1`, 0 checks failed | the same boots |
| `0131`, CHOKe ring after interior matches, `limit` 4 | `head=0 tail=0 qlen=4 mask=7 delivered=0 wrapped=1 steps=13` | `head=0 tail=4 qlen=4 mask=15 delivered=4 anchor=1 compress=1 steps=49` | one QEMU TCG boot of each kernel, `qemu64`, `thread=multi`, 2 vCPUs, 2 GiB, generic KASAN and lockdep |
| `0132`, buffered loop write of 8192 bytes whose FUSE backing file returns 4096 | `pwrite=8192 pread=8192 match=4096 tail0=4096 dio=0`, one write `offset=0 length=8192 reply=4096` | `pwrite=8192 pread=8192 match=8192 tail0=0 dio=0`, retry `offset=4096 length=4096 reply=4096` | one QEMU TCG boot of each kernel, `qemu64`, `thread=multi`, 2 vCPUs, 2 GiB, generic KASAN and lockdep; `FOPEN_DIRECT_IO`, `dio=0` |
| `0133`, virtio-blk `cache_type` after a PCI function reset | `trigger=flr initial="write back" armed="write through" after="write back" queue_before="write through" queue_after="write through" reset_ret=0` | `trigger=flr initial="write back" armed="write through" after="write through" queue_before="write through" queue_after="write through" reset_ret=0` | one QEMU TCG boot of each kernel, `qemu64`, `thread=multi`, 2 vCPUs, 2 GiB, virtio-blk-pci, generic KASAN and lockdep; debug_locks stayed 1 |
| `0134`, `RWF_NOWAIT` `pwritev2` while a read holds the folio | `write_ms=1779 write_ret=4096 data=b2 read_ms=3140` | `write_ms=14 write_ret=-1 write_errno=11 data=a1 read_state=D read_ms=3166` | one QEMU TCG boot of each kernel, `qemu64`, `thread=multi`, no KVM, 2 vCPUs, 2 GiB, virtio-blk, crc32c, generic KASAN and lockdep, `dm-delay` read 3000 ms |
| `0135`, inode32 XFS remounted by `/dev/vda` with noatime and neither inode width named | `before=inode32`, `after=inode64`, `noatime=1`, `/dev/vda /mnt xfs rw,noatime,inode64,logbufs=8,logbsize=32k,noquota 0 0` | `before=inode32`, `after=inode32`, `noatime=1`, `/dev/vda /mnt xfs rw,noatime,inode32,logbufs=8,logbsize=32k,noquota 0 0` | one QEMU TCG boot of each kernel, `qemu64`, `thread=multi`, no KVM, 2 vCPUs, 2 GiB, virtio-blk, 512 MiB, generic KASAN and lockdep; before the remount both read `/dev/vda /mnt xfs rw,relatime,inode32,logbufs=8,logbsize=32k,noquota 0 0`; `named=inode32` on both, and that named remount is not the gate |
| `0136`, `FIONREAD` on a passive MPTCP Fast Open with 500 SYN bytes | `fionread=2147483647`, `read=500`, `token=4028039729` | `fionread=500`, `read=500`, `token=137040766` | one QEMU TCG boot of each kernel, `qemu64`, `thread=multi`, 2 vCPUs, 2 GiB, generic KASAN with stack instrumentation and lockdep, `tcp_fastopen=3`, `TCP_FASTOPEN_NO_COOKIE` |
| `0137`, `nmi.pending` after a rejected `KVM_SET_VCPU_EVENTS` with flags 33 and `triple_fault.pending` 1 | `nmi_after=1`, `exc_nr_after=13`, `same=0`, `set=-22` | `nmi_after=0`, `exc_nr_after=0`, `same=1`, `set=-22` | one QEMU TCG boot of each kernel, `max,+svm,vendor=AuthenticAMD`, `thread=multi`, 2 vCPUs, 2 GiB, generic KASAN and lockdep; the cap stays disabled; `kasan=0 lockdep=0` and `debug_locks` stayed 1 |
| `0138`, `setsockopt(SO_PASSCRED_THREAD)` on an `AF_UNIX` `SOCK_DGRAM` socket, then `recvmsg` from a non-leader thread | `setsockopt=-1 errno=92 tid=57 pid=56` | `setsockopt=0 thread_type=6 thread_ucred=58 tid=58 pid=57` | one QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no KVM, 2 vCPUs, 2 GiB, generic KASAN and lockdep; `ENOPROTOOPT` without the patch, sender tid in `SCM_CREDENTIALS_THREAD` with it |
| `0139`, `bind()` to port 0 in a three-port `ip_local_port_range` | `bind0=-1 bind0_errno=98 port=0` for IPv4 and IPv6 | `bind0=0 bind0_errno=0 port=40002` for IPv4 and IPv6 | one QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no KVM, 2 vCPUs, 2 GiB, generic KASAN and lockdep; `EADDRINUSE` without the patch, port 40002 with it |
| `0140`, write `some 5000000 10000000` to `/proc/pressure/cpu` with no newline | `bare=-1 bare_errno=22` | `bare=21 bare_errno=0` | one QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no KVM, 2 vCPUs, 2 GiB, generic KASAN and lockdep; `EINVAL` without the patch, and the 21-byte count with it |
| `0141`, `O_DIRECT` `pread` at offset 4096 for 8192 on an 8192-byte btrfs file, first byte of the writable page past the returned count | `good_tail=0` | `good_tail=238` | one QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no KVM, 2 vCPUs, 2 GiB, generic KASAN and lockdep; `PROT_NONE` returns 4096 on both because btrfs passes `IOMAP_DIO_PARTIAL` |
| `0142`, `KVM_SET_BOOT_CPU_ID` with id 4096, and no vCPU created | `id4096=0` | `id4096=-22` | one QEMU TCG boot of each kernel, `qemu64,+svm,vendor=AuthenticAMD` with `thread=multi`, 2 vCPUs, 2 GiB, generic KASAN and lockdep; id 4095 returns 0 and id 4097 returns -22 on both |
| `0143`, two `TCP_ZEROCOPY_RECEIVE` calls of 4096 bytes on one 8192-byte loopback skb | `c1=34 clen1=64 len2=0` | `c1=0 clen1=0 len2=4096 b2=34 n22=4096` | one QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no KVM, 2 vCPUs, 2 GiB, generic KASAN and lockdep; the unpatched call copies `0x22` and the next map is empty |
| `0144`, `sched_setattr` with `SCHED_FLAG_KEEP_PARAMS` and `SCHED_BATCH`, then `SCHED_DEADLINE` at 10 ms / 100 ms | `batch=0 batch_errno=0 dl=0 dl_errno=0 policy=0` | `batch=-1 batch_errno=22 dl=-1 dl_errno=22 policy=0` | one QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no KVM, 2 vCPUs, 2 GiB, generic KASAN and lockdep; success without the patch, `EINVAL` with it, policy stays `SCHED_OTHER`. The guest does not test a scheduling-class change with the policy unchanged |
| `0145`, `BTRFS_IOC_GET_SUPPORTED_FEATURES` with 72 bytes ending at a `PROT_NONE` page | `edge_ret=-1 edge_errno=14 edge_nz=0` | `edge_ret=0 edge_nz=1 safe_supp_incompat=73727` | one QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no KVM, 2 vCPUs, 2 GiB, generic KASAN and lockdep; `EFAULT` without the patch, the same filled flags with it |
| `0146`, two ioctls after `FUSE_IOCTL` returns `ENOSYS` | `ioctls=2` `cmd=62722` `second_errno=25` | `ioctls=1` `second_errno=25` | one QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no KVM, 2 vCPUs, 2 GiB, generic KASAN and lockdep; the second request is forwarded without the patch |
| `0147`, stale `got_idle_tick` on the next dynticks idle entry | `after=1` `reported=1` `cleared=0` | `after=0` `reported=0` `cleared=1` | one QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no KVM, 2 vCPUs, 2 GiB, generic KASAN and lockdep; CPU 0 stays the timekeeper |
| `0148`, `cpuidle_resume_and_unlock` while cpuidle is paused | `after_nested=1` `after_resume=1` | `after_nested=0` `after_resume=1` | one QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no KVM, 2 vCPUs, 2 GiB, generic KASAN and lockdep; the handler is reinstalled without the patch. The SystemIO C2/C3 IPI hang is hardware-specific. The driver was `pause-probe` because this QEMU boot registered neither `intel_idle` nor `acpi_idle` |
| `0149`, a suspend longer than 71.6 minutes, and the latch write with every substate disabled | A suspend longer than 71.6 minutes is not in this record. The latch write with every substate disabled was not run on hardware | A suspend longer than 71.6 minutes is not in this record. The latch write with every substate disabled was not run on hardware | `make W=1 drivers/platform/x86/intel/pmc/core.o` with `CONFIG_INTEL_PMC_CORE=m`; warning count is 0 for GCC 13.3.0 and for Clang 18.1.3; strict replay of 128 patches with `patch -Np1 -F0`. QEMU has no Intel PCH PMC. Compare `last_hw_sleep` with the LPIT delta on `rgx1gen11`, `rglat5340`, or `rgSURFLat` |
| `0150`, cable-in `power/runtime_status` and cable-out autosuspend | A live check, with the cable in, that `power/runtime_status` stays active and the link does not drop after 10 seconds, and with the cable out, that the device autosuspends, needs a physical RTL8125 and its PHY on `rgam5terra`, with `power/control` set to `auto` | A live check, with the cable in, that `power/runtime_status` stays active and the link does not drop after 10 seconds, and with the cable out, that the device autosuspends, needs a physical RTL8125 and its PHY on `rgam5terra`, with `power/control` set to `auto` | the upstream author compile-tested only. `make W=1` on `r8169_main.o` with `CONFIG_R8169=m`: GCC `gcc (Ubuntu 13.3.0-6ubuntu2~24.04.1) 13.3.0` reported 0 warnings, and Clang `Ubuntu clang version 18.1.3 (1ubuntu1)` reported 0 warnings. The series of 128 patches replays with fuzz 0. PCI leaves `power/control` at `on`. QEMU does not emulate that PHY |
| `0151`, read and write of `charge_control_end_threshold` | This record does not include that read or write | This record does not include that read or write | `GET_STOP` on the ThinkPad X1 Carbon Gen 11 (`rgx1gen11`) was not read from that EC. `thinkpad_acpi.o` with `make W=1` and `CONFIG_THINKPAD_ACPI=m`: the GCC log has 0 warnings and the Clang log has 0 warnings. GCC is `gcc (Ubuntu 13.3.0-6ubuntu2~24.04.1) 13.3.0`. Clang is `Ubuntu clang version 18.1.3 (1ubuntu1)`. The series is 128 patches, `0000` through `0153`, applied with `patch -Np1 -F0` |
| `0152`, PL1/PL2 across hibernation | Live PL1/PL2 persistence across hibernation was not measured | Live PL1/PL2 persistence across hibernation was not measured | GCC 13.3.0 reported 0 warnings. Clang 18.1.3 reported 0 warnings. `make W=1` on `drivers/powercap/intel_rapl_common.o`. Strict replay of 128 patches, `0000` through `0153`, with `patch -Np1 -F0`. Needs physical Intel laptop hardware (`rgx1gen11`, `rglat5340`, `rgSURFLat`). QEMU has no RAPL MSRs that firmware reprograms |
| `0153`, `prefer_cst` while `intel_idle` is bound on Skylake | `prefer_present=0` `prefer_cst=missing` | `prefer_cst=N` | one QEMU TCG boot of each kernel, `Skylake-Client` with `monitor=on`, leaf 5 EDX `0x10`, 2 vCPUs, 2 GiB, generic KASAN and lockdep. An empty ACPI `_CST` table is not what this guest produces. An empty `_CST` and switching with `prefer_cst=1` were verified in audit boots that supplied a custom ACPI table. The shipping config leaves KASAN and lockdep off |
| `0154`, non-root cgroup read of virtio-blk | `fast=0` `hint_match=0` `active=absent` | `fast=1` `hint_match=1` `active=1` `hint_jiffies=4294709768` | one QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no KVM, 2 vCPUs, 2 GiB, virtio-blk, generic KASAN and lockdep. `blkcg-fast-path: result` is in `CHANGELOG.md`. `debug_locks` stayed 1. The IOPS change is hardware-only. `rios=32` on both kernels. `tries=1` is one `dd` of 32 reads and does not prove the `trylock` never retried |
| `0155`, five cgroups removed under reclaim from the parent, 60 s limit | `stalled=4`, `max_offline_ms=60024`, `max_other_cgroup_ms=59398` | `stalled=0`, `max_offline_ms=997`, `max_other_cgroup_ms=404` | one QEMU TCG boot of each kernel, `qemu64,-hypervisor`, 16 vCPUs, 2 GiB, generic KASAN and lockdep |
| `0156`, bulk allocation and capture with the sysctl at 0 and at 1 | `bulk_on=0` `partial=1` `highatomic=1` `converted=0` `flags_off=0x1` | `bulk_on=1` `partial=0` `highatomic=0` `converted=1` `flags_off=0x801` `flags_on=0x901` | one QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no KVM, 2 vCPUs, 2 GiB, generic KASAN and lockdep. `bulk_off=0` on both. A 6 GiB audit with `GFP_KERNEL` measured `flags_off=0x901` and `bulk_off=1` with the patch, and `flags_off=0x1` and `bulk_off=0` without it. `debug_locks` stayed 1 |
| `0157`, 256 faults of 64 KiB with `vm.defrag_mode=1` and nearly every free block of order 4 to 8 in other migratetypes | `begins=0` `scanned=0` `no_suitable=0` `success=0` `stall=493` `alloc=10` | `begins=98` `scanned=129024` `no_suitable=408` `success=82` `stall=98` `alloc=171` | the first of five QEMU TCG boots of each kernel, `qemu64` with `thread=multi` and no KVM, 2 vCPUs, 1 GiB, generic KASAN and lockdep. Over the five `alloc` was 9 to 14 without the patch and 63 to 193 with it, and it is not judged. `alloc=256` on both with the sysctl at 0. `debug_locks` stayed 1 |
| `0158`, four threads reclaiming anonymous pages, five alternating boots | `reclaim_ms` median 19439 (17647 to 23334), hold median 783439.40 us (741362.55 to 861538.49) | `reclaim_ms` median 20603 (18290 to 23969), hold median 825687.97 us (781874.22 to 877490.31) | five alternating boots of each kernel, `qemu64,+3dnowprefetch,-hypervisor` with `thread=multi` and no KVM, 4 vCPUs, 2 GiB, generic KASAN and lockdep. Each difference is smaller than either range. This guest does not show a faster reclaim or a shorter lock hold. `debug_locks` stayed 1 |
| `0159`, NULL DAI widget in `hda_dai_hw_params_data` and `hda_dai_hw_free` | `BUG: KASAN: null-ptr-deref in hda_dai_hw_params_data+0x5f/0x380`, `RIP: 0010:hda_dai_hw_free+0x4c/0xf0`, `params_ret=1`, `debug_locks_after=0` | `sof-hda-null-ops: params ret=-22`, `sof-hda-null-ops: free ret=-22`, `params_ret=-22`, `debug_locks_after=1` | one QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no KVM, 2 vCPUs, 2 GiB, generic KASAN and lockdep. `uname -rv` is `7.4.0 #1 SMP PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00 +0000`. The old result is `sof-hda-null-ops: result kernel=old params_child=137 free_child=137 params_ret=1 free_ret=1`. The new result is `sof-hda-null-ops: result kernel=new params_child=0 free_child=0 params_ret=-22 free_ret=-22`. GCC `gcc (Ubuntu 13.3.0-6ubuntu2~24.04.2) 13.3.0` and Clang `Ubuntu clang version 18.1.3 (1ubuntu1)` each reported 0 warnings from `make W=1`. The series is 134 patches, `0000` through `0159` |
| `0160`, `nr_dying_subsys_io` after 20 cgroups whose readers moved under BFQ are removed | `nr_dying_subsys_io=15` `after_none=15` | `nr_dying_subsys_io=0` `after_none=0` | one QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no KVM, 4 vCPUs, 2 GiB, a virtio disk marked rotational, generic KASAN and lockdep. Two more pairs of boots gave 20 and 19 without the patch and 0 with it. `debug_locks` stayed 1 |
| `0161`, mean direct-read latency during writeback, five alternating boots | median 23717 us (22975 to 26865) | median 15079 us (13773 to 15235) | five alternating QEMU TCG boots of each kernel, `qemu64` with `thread=multi` and no KVM, 2 vCPUs, 3 GiB, KASAN and lockdep off, memory-backed `null_blk` at 4 MiB/s, 4 KiB requests, the none scheduler. `wb_normal` stayed 24. Peak background inflight was 48 on every boot without the patch and 24, 31, 24, 24, 24 with it. The p95 drop is smaller than the range without the patch. This is not the upstream KVM fio run |
| `0162`, 262144 direct 4K random reads on `null_blk` in cgroup `bench` | median 169161 IOPS (163220 to 170257) | median 168614 IOPS (154546 to 175039) | five alternating QEMU TCG boots, `qemu64` with `thread=single` and no KVM, 1 vCPU pinned to CPU 0, 1 GiB. The median with the patch is 547 IOPS lower, and that difference is smaller than either range. This guest does not show a higher 4K random-read rate |
| `0163`, rounds in which a busy task left its CPU next to one or two delayed sleepers | `moved` 316 of 320 | `moved` 1 of 320 | four QEMU TCG boots of each kernel, CPU model `max` with `thread=multi` and no KVM, 2 GiB. 5 vCPUs, two sockets of two CPUs and one for the sampler. None of 160 moved with no sleeper on either kernel. Two earlier sets had 239 and 233 of 240 without the patch and 30 and 21 with it |
| `0163`, six busy tasks over groups of two and four cores, time with two in the small group from a spread start | `level_pct` 1.2 to 2.0 | `level_pct` 100.0 | four QEMU TCG boots of each kernel, CPU model `max` with `thread=multi` and no KVM, 2 GiB. 13 vCPUs in four NUMA nodes. Started in the large group, the patched kernel reached two tasks in two of four boots |
| `0164`, about 38500 pages paged out with `vm.defrag_mode=1` and nearly all free pages in movable pageblocks | `atomic=29003` `atomic_fail=28872` `retry=28988` `retry_fail=28957` `pswpout=9847` | `atomic=84` `atomic_fail=0` `retry=0` `retry_fail=0` `pswpout=42935` | the first of five pairs of QEMU TCG boots of each kernel, `qemu64` with `thread=multi` and no KVM, 2 vCPUs, 1 GiB, a 4 GiB virtio swap disk, generic KASAN and lockdep. Over the five `atomic_fail` was 28872 to 40444 without the patch and 0 with it. `atomic_fail=0` on both with the sysctl at 0. The state is built and is not a workload |
| `0165`, readers moved between cgroups under BFQ while the disk stops counting as rotational | `kasan=8` `uaf=8` | `kasan=0` `uaf=0` `debug_locks=1` | one QEMU TCG boot of each kernel for each case, `qemu64` with `thread=multi` and no KVM, 4 vCPUs, 2 GiB, generic KASAN and lockdep. Two more boots of each kernel gave 4 and 7 reports without the patch and 0 with it |
| `0165`, cgroups removed while a multipath device under BFQ is suspended | `lockdep=1` `debug_locks=0`, then a deadlock in the first of 10 rounds | `lockdep=0` `debug_locks=1`, 10 rounds finished | one QEMU TCG boot of each kernel for each case, `qemu64` with `thread=multi` and no KVM, 4 vCPUs, 2 GiB, generic KASAN and lockdep. Two more boots of each kernel gave the same verdict |
| `rgx1gen11` hibernation image compressor | LZO: 13502 pages, `PM: Image size after compression: 19753 kbytes`, wrote 54008 kbytes in 0.80 seconds (67.51 MB/s), read 54008 kbytes in 0.66 seconds (81.83 MB/s) | LZ4: 13473 pages, `PM: Image size after compression: 20866 kbytes`, wrote 53892 kbytes in 0.56 seconds (96.23 MB/s), read 53892 kbytes in 0.67 seconds (80.43 MB/s) | one QEMU TCG `test_resume` of each kernel, `qemu64` with `thread=multi`, 2 vCPUs, 1 GiB, 2 GiB virtio swap, `x86_64_defconfig` plus the resolved compressor lines. Page counts differ. Both printed `hibernate-comp: state_rc=0`. Speed on the X1 is unmeasured |

`0108` parses a qdisc size table before it commits a change. The guest
above added `netem` on `lo` at 20 ms, then sent one `RTM_NEWQDISC` that
asked for 100 ms and carried an empty size table. The dump showed 100 ms
without the patch and 20 ms with it. `ci/qdisc-stab` runs that guest.

`0116` leaves the tick stopped while a `nohz_full` CPU polls in idle.
The guest in the `0116` rows pinned a thread to CPU 1, slept 500 ms,
then spun in userspace for 1 s. The local timer on CPU 1 rose by 440
during the sleep without the patch and by 5 with it. The following spin
rose by 12 on both kernels. That guest measures `9a4096ac1229` only.
`726f0bebc686` is not measured. `ci/nohz-poll-tick` runs that guest.

`0101` times a seek of the block device itself. A seek of a file on a
filesystem stays as it was, and so do `pread()` and `O_DIRECT`. The eight
processes finish in 4.684 s, beside 2.857 s for one process, because the
100 ms delays overlap. The time above one process fits CPU work under TCG
and KASAN, and this run did not time the CPU separately.

One QEMU TCG boot of each kernel,
`qemu64` with `thread=multi` and no KVM, 2 vCPUs, 2 GiB, generic KASAN
and lockdep, HZ 1000, put a user task in its own cgroup. `memory.high`
was 4096 bytes and `memory.max` was 2049 pages. The task touched one
page. Usage was 2049 pages on both kernels.
`schedule_timeout_killable` was not entered without the patch. With the
patch it was entered once, and the delay argument was 2000. That is
`2*HZ` at HZ 1000. Neither guest reported a KASAN fault or a lockdep
warning. `ci/memcg-high-overflow` runs that guest.

## Where the rest is

- `CHANGELOG.md` -- what each tagged version brings
- `docs/patches.org` -- carried, gated, and left out, with the source of each
- `docs/v74-11-evidence.org` -- before and after for `0085`, `0088` to `0090`,
  `0092`, and `0097` to `0100`, which first shipped in v7.4-11, with the guest
  and the limits
- `docs/v74-15-evidence.org` -- before and after for `0101` through `0112`,
  which shipped in v7.4-13, v7.4-14 and v7.4-15, with the guest and the limits
- `docs/literature.org` -- reference, what was measured, what this package does
- `docs/scheduler-userspace.org` -- ASA router, session drop-in, sysctl floors
- `docs/ai-workload-slices.org` -- seat, inference, agent, and herdr
  cgroup slices
- `docs/slice-fq.org` -- `rg_slice_fq` and the io_uring BPF loop
- `docs/privacy-preset.org` -- the opt-in privacy preset, the host-clock shield,
  and the supplicant hook
- `docs/net-fence.org` -- BPF fences for the radios and for egress, and what
  stays open
- `docs/agent-taint.org` -- cgroup latch after a marked file is opened
- `docs/sandbox.org` -- sensor fence, io_uring sandbox, Landlock through ABI 12,
  and `mseal`
- `docs/oomd.org` -- BPF policy that selects what dies when memory runs out
- `docs/tailscale.org` -- policy rules beside the egress fence
- `docs/warp.org` -- `warpctl`, the session plane, and secret taint
- `docs/warp-vm.org` -- the virtio-only guest

A push of any branch starts `ci.yml` and `large-files.yml`. Both also run
on a pull request. The `upstream` job of `ci.yml` runs on Mondays and when
started by hand. Each workflow in the first list runs when a push touches
a path named in that file, except `ci.yml` and `large-files.yml`, which
have no path list. Each of them except `large-files.yml` can also be
started by hand.
`cve-stable-watch.yml` also runs every day, and `eessi-client.yml` also
runs on Mondays. The second list runs only when started by hand.
`package.yml` runs on a `v*` tag and when started by hand.

- `.github/workflows/agent-taint.yml` -- the cgroup taint latch and non-loopback
  egress, in a virtual machine
- `.github/workflows/amd-pstate.yml` -- resume clamp, policy limits, and
  `amd_prefcore` with no value, in a virtual machine
- `.github/workflows/aslr-ro-after-init.yml` -- sub-page brk and stack entropy,
  and read-only init data, in a virtual machine
- `.github/workflows/bfq-pos-tree-move.yml` -- readers moved between cgroups and
  cgroups removed under BFQ, on a disk and on a suspended multipath device, with
  `0165` and without it, with KASAN and lockdep, in a virtual machine
- `.github/workflows/bfq-stable-merge-leak.yml` -- readers moved between cgroups
  under BFQ and the cgroups removed, with `0160` and without it, with KASAN and
  lockdep, in a virtual machine
- `.github/workflows/boot.yml` -- the series in a virtual machine, plain and
  with KASAN
- `.github/workflows/bore-cgroup-scale.yml` -- the BORE penalty in cgroups with
  different `cpu.bore_burst_scale`, in a virtual machine
- `.github/workflows/bpf-fault.yml` -- BPF programs and userfaultfd that handle
  page faults, in a virtual machine
- `.github/workflows/bpf-oom.yml` -- a leak beside a larger process, without an
  OOM policy and with one, in a virtual machine
- `.github/workflows/bpf-qdisc-uring.yml` -- `rg_slice_fq` against `fq`, and the
  io_uring BPF loop, in a virtual machine
- `.github/workflows/btrfs-evict-fsync.yml` -- an evicted file's fsync and the
  ends of the subvolume sync queue, with `0109` and without it, in a
  virtual machine
- `.github/workflows/btrfs-features-ioctl.yml` --
  `BTRFS_IOC_GET_SUPPORTED_FEATURES` on `/dev/btrfs-control` with a 72-byte
  buffer at the end of a page whose next page is `PROT_NONE`, with `0145` and
  without it, with KASAN and lockdep, in a virtual machine
- `.github/workflows/btrfs-nowait-folio.yml` -- a delayed btrfs read holding a
  folio while another task calls `pwritev2` with `RWF_NOWAIT`, with `0134` and
  without it, with KASAN and lockdep, in a virtual machine
- `.github/workflows/btrfs-qgroup-sysfs.yml` -- quota off and on while another
  task reads `qgroups/0_<id>/referenced`, with `0129` and without it, with
  KASAN, lockdep, and delayed kobject release, in a virtual machine
- `.github/workflows/btrfs-shrink-enospc.yml` -- a device shrink that fails
  relocation with `-ENOSPC`, then a write that needs a new chunk, with `0122`
  and without it, in a virtual machine
- `.github/workflows/btrfs-subvol-wait.yml` -- `BTRFS_IOC_SUBVOL_SYNC_WAIT`
  after a subvolume deletion, and `FS_IOC_GETFSLABEL` into a buffer filled with
  `X`, with `0121` and without it, with KASAN and lockdep, in a virtual machine
- `.github/workflows/choke-ring-wrap.yml` -- interior CHOKe drops that wrap the
  packet ring, with `0131` and without it, with KASAN and lockdep, in a
  virtual machine
- `.github/workflows/ci.yml` -- jobs `lint`, `selftests`, and `replay` on every
  push and every pull request
- `.github/workflows/cpuidle.yml` -- menu, TEO, and TEO with the tick fix of
  `0017`, in a virtual machine
- `.github/workflows/cpuidle-keep-paused.yml` -- `cpuidle_resume_and_unlock`
  while `cpuidle_pause()` is in effect, with `0148` and without it, with KASAN
  and lockdep, in a virtual machine
- `.github/workflows/ctl.yml` -- `linux-rg-ctl` in a virtual machine, against
  the v7.4-1 tree and this one
- `.github/workflows/cve-stable-watch.yml` -- daily CVE triage for this series,
  a dry-run when a newer 7.4.y tarball is published, and a run when its
  scripts change
- `.github/workflows/damon-reclaim.yml` -- DAMON reclaim off and on in a
  virtual machine
- `.github/workflows/diag-owner-only.yml` -- owner-only `inet_diag` and
  `/proc/net`, with `0084` and without it, in a virtual machine
- `.github/workflows/discard-gap.yml` -- a merged gapped discard cloned onto
  single-range virtio-blk, with `0113` and without it, with KASAN and lockdep,
  in a virtual machine
- `.github/workflows/dmcrypt-bench.yml` -- the default dm-crypt write workqueue
  against `no_write_workqueue` on a virtio disk; a push runs the short smoke on
  the runner's installed kernel
- `.github/workflows/drm-dmem-cgroup.yml` -- `drm.weight` and the size of
  device-memory regions, in a virtual machine
- `.github/workflows/dst-cacheline.yml` -- `dst_entry` cache lines and a
  multi-thread IPv4 loopback, with `0104` and without it, with KASAN and
  lockdep, in a virtual machine
- `.github/workflows/edid-scrub.yml` -- monitor EDID as a user and as root, with
  Rust and without it, in a virtual machine
- `.github/workflows/eessi-client.yml` -- the `eessi/` packages on Arch's kernel
  in a virtual machine, on a matching push and on Mondays
- `.github/workflows/elevator-default.yml` -- eight `scsi_debug` LUNs and the
  quiesce under `elevator_set_default`, with `0114` and without it, with KASAN
  and lockdep, in a virtual machine
- `.github/workflows/erofs-dontcache.yml` -- `RWF_DONTCACHE` reads of LZ4 and
  uncompressed EROFS images with a memory limit, with `0100` and without it, in
  a virtual machine
- `.github/workflows/evdev-partscan.yml` -- `evdev` close and partition scans
  with `block.no_part_scan`, in a virtual machine
- `.github/workflows/fq-deficit.yml` -- the deficit refill of `fq`, `fq_codel`,
  `fq_pie`, `drr` and `sfq`, in a virtual machine
- `.github/workflows/fuse-async-ra.yml` -- a congested FUSE read across a split
  readahead window, with `0115` and without it, with KASAN and lockdep, in a
  virtual machine
- `.github/workflows/fuse-ioctl-enotsys.yml` -- a FUSE daemon that returns
  `ENOSYS` for `FUSE_IOCTL`, with `0146` and without it, with KASAN and lockdep,
  in a virtual machine
- `.github/workflows/fuse-writeback.yml` -- a short writeback `FUSE_WRITE` and a
  store into a bad inode, with `0119` and without it, with KASAN and lockdep, in
  a virtual machine
- `.github/workflows/guest-memfd.yml` -- create, map, punch, and bind a
  `guest_memfd`, and convert one page on a software-protected VM
- `.github/workflows/gup-fast-batch.yml` -- `O_DIRECT` writes and `vmsplice`
  from 64 KiB folios, with `0102` and without it, in a virtual machine
- `.github/workflows/htb-dequeue-spin.yml` -- an HTB leaf drops its last packet
  while a plug sibling is queued, with `0125` and without it, with KASAN and
  lockdep, in a virtual machine
- `.github/workflows/hwid-boundary.yml` -- hardware serial numbers and power
  readings as root and as a user without privilege, in a virtual machine
- `.github/workflows/hybrid-eas.yml` -- `intel_pstate.hybrid_eas_smt` unset and
  set to 1 on a mocked hybrid processor, in a virtual machine
- `.github/workflows/i2c-hid-elan.yml` -- the ELAN devices of `rglat5340` in a
  virtual machine
- `.github/workflows/intel-idle-cst-guard.yml` -- `intel_idle` `prefer_cst` on
  `Skylake-Client`, with `0153` and without it, with KASAN and lockdep, in a
  virtual machine
- `.github/workflows/io-uring-bpf-loop-timeout.yml` -- a BPF loop with no
  completion pending; without `0128` the program sets no deadline and waits for
  the 3 s alarm, and with `0128` `loop_step` sets `timeout_ns`, with KASAN and
  lockdep, in a virtual machine
- `.github/workflows/io-uring-copy-file-range.yml` --
  `IORING_OP_COPY_FILE_RANGE` (patch `0099`) on btrfs reflink vs two-stage
  splice, ext4, cross-fs, fixed files, and error paths in plain and
  KASAN+lockdep virtual machines
- `.github/workflows/io-uring-epoll-fixed.yml` -- `IORING_OP_EPOLL_CTL` with
  `IOSQE_FIXED_FILE` on a registered epoll fd, with `0118` and without it, with
  KASAN and lockdep, in a virtual machine
- `.github/workflows/io-uring-queue-fixes.yml` -- reproducers for 16 of the 24
  io_uring fixes of `0106`, with it and without it, in virtual machines with
  KASAN and lockdep
- `.github/workflows/iomap-dio-past-eof.yml` -- an `O_DIRECT` pread on btrfs
  that crosses EOF, with `0141` and without it, with KASAN and lockdep, in a
  virtual machine
- `.github/workflows/irq-timing.yml` -- interrupt counts and perf counters as a
  user without privilege, in a virtual machine
- `.github/workflows/keyed-hash.yml` -- futex and POSIX timer buckets with keyed
  SipHash, in a virtual machine
- `.github/workflows/kfence-parity.yml` -- `kfence.skip_no_merge` and interval
  jitter, in a virtual machine
- `.github/workflows/kvm-coalesced-mmio.yml` -- a coalesced MMIO zone of size
  `0x80000000` and a 4-byte zone, with `0126` and without it, with KASAN and
  lockdep, in a virtual machine
- `.github/workflows/kvm-dirty-ring.yml` -- an unpushed dirty ring entry and one
  guest page, with `0110` and without it, plain and with KASAN+lockdep, in a
  virtual machine
- `.github/workflows/kvm-ioeventfd-post-write.yml` -- doorbells of a small VM
  whose value a device thread gets, with `0107` and without it, plain and with
  KASAN+lockdep, in a virtual machine
- `.github/workflows/kvm-max-vcpu-id.yml` -- `KVM_SET_BOOT_CPU_ID` for ids 4095,
  4096, and 4097 on a VM with no vCPU, with `0142` and without it, with KASAN
  and lockdep, in a virtual machine
- `.github/workflows/kvm-set-vcpu-events.yml` -- `KVM_SET_VCPU_EVENTS` with
  `KVM_VCPUEVENT_VALID_TRIPLE_FAULT` on a VM that did not
   enable `KVM_CAP_X86_TRIPLE_FAULT_EVENT`, with `0137` and without it, with
  KASAN and lockdep, in a virtual machine
- `.github/workflows/kvm.yml` -- the clocks a guest can read and the halt
  polling of KVM, in a virtual machine
- `.github/workflows/landlock-tsync.yml` -- `/proc` while threads call
  `landlock_restrict_self` with TSYNC, in a virtual machine
- `.github/workflows/large-files.yml` -- the history for a file over 1 MiB, on
  every push and every pull request
- `.github/workflows/llvm-lto.yml` -- a small kernel built with Clang ThinLTO,
  in a virtual machine
- `.github/workflows/location-surfaces.yml` -- sensors, IPv6 addresses, and
  Wi-Fi scans as a user without privilege, in a virtual machine
- `.github/workflows/loop-short-write.yml` -- a buffered loop write whose FUSE
  backing file returns a short sector-aligned count, with `0132` and without it,
  with KASAN and lockdep, in a virtual machine
- `.github/workflows/mdwe-priv-wx.yml` -- `PR_SET_MDWE` memfd `F_SEAL_WRITE` and
  `kernel.yama.mdwe_privileged`, in a virtual machine
- `.github/workflows/memcg-bpf-ops.yml` -- `linux-rg-memcg` and each callback of
  `struct memcg_bpf_ops`, in a virtual machine
- `.github/workflows/memcg-high.yml` -- `memory.high` for charges from kernel
  threads and from other cgroups, in a virtual machine
- `.github/workflows/memcg-high-overflow.yml` -- a user task 2048 pages over
  `memory.high` of one page, with `0120` and without it, with KASAN and lockdep,
  in a virtual machine
- `.github/workflows/mptcp-tfo-siocinq.yml` -- `FIONREAD` on a passive MPTCP
  Fast Open socket, with `0136` and without it, with KASAN and lockdep, in a
  virtual machine
- `.github/workflows/mglru-fg.yml` -- multi-gen LRU promotion and cgroup
  rotation, with `0097` and without it, in a virtual machine
- `.github/workflows/mglru-prefetch.yml` -- multi-threaded MGLRU reclaim,
  with `0158` and without it, with KASAN and lockdep, in a virtual machine
- `.github/workflows/mglru-reparent.yml` -- cgroups removed under reclaim from
  their parent, with `0155` and without it, with KASAN and lockdep, in a virtual
  machine
- `.github/workflows/mglru-ttl.yml` -- `min_ttl_ms` after boot, then file-cache
  reads in a 512 MiB guest
- `.github/workflows/mthp-madvise.yml` -- 16K, 32K, and 64K transparent
  hugepages after `systemd-tmpfiles --create`
- `.github/workflows/net-fence.yml` -- the radio, Bluetooth, and egress fences
  in a virtual machine
- `.github/workflows/net-fq-vsock.yml` -- `fq` on an Ethernet device and
  `/dev/vhost-vsock`, in a virtual machine
- `.github/workflows/net-secret.yml` -- ICMP Timestamp replies and the TCP
  secret of a network namespace, with `0061` and without it
- `.github/workflows/nohz-poll-tick.yml` -- the local timer after polling idle
  on a `nohz_full` CPU, with `0116` and without it, with KASAN and lockdep, in a
  virtual machine
- `.github/workflows/nohz-reset-got-idle-tick.yml` -- `got_idle_tick` across two
  dynticks idle periods, with `0147` and without it, with KASAN and lockdep, in
  a virtual machine
- `.github/workflows/pagecache-oracle.yml` -- eviction and probes of the page
  cache of a file of root, in a virtual machine
- `.github/workflows/privacy-proof.yml` -- the identifying-read boundary and a
  session plane, plain and with KASAN
- `.github/workflows/process-madvise.yml` -- `process_madvise` on a child
  without `CAP_SYS_NICE`, in a virtual machine
- `.github/workflows/psi-trigger-last-byte.yml` -- a 21-byte PSI trigger write
  with no newline, with `0140` and without it, with KASAN and lockdep, in a
  virtual machine
- `.github/workflows/qdisc-stab.yml` -- a rejected netem change that carries an
  empty size table, with `0108` and without it, with KASAN and lockdep, in a
  virtual machine
- `.github/workflows/qfq-slot-rotation.yml` -- TBF over QFQ, with `0130` and
  without it, with KASAN and lockdep, in a virtual machine
- `.github/workflows/rg-lease.yml` -- capability leases that end at a deadline
  or with the open file that minted them, in a virtual machine
- `.github/workflows/rg-shmring.yml` -- `/dev/rg_shmring`, including a
  1000000-message run and the unload, in a virtual machine
- `.github/workflows/rust-hid-guard.yml` -- HID report descriptors through
  `/dev/uhid`, with Rust and without it, in a virtual machine
- `.github/workflows/rust-lsm.yml` -- `rg_rust_lsm` socket and memfd policy, in
  a virtual machine
- `.github/workflows/sandbox.yml` -- the sensor fence, the io_uring sandbox,
  Landlock ABI 12, and `mseal`, in a virtual machine
- `.github/workflows/sched-deadline.yml` -- a throttled `SCHED_DEADLINE` task
  switched out and back, and a second 3.1 s/4 s reservation, with `0111` and
  without it, with KASAN and lockdep, in a virtual machine
- `.github/workflows/sched-group-runnable.yml` -- where the load balancer puts
  busy tasks next to delayed sleepers and across unequal groups, with `0163` and
  without it, in a virtual machine
- `.github/workflows/sched-keep-params.yml` -- `sched_setattr` with
  `SCHED_FLAG_KEEP_PARAMS` and `SCHED_BATCH`, then `SCHED_DEADLINE`, with `0144`
  and without it, with KASAN and lockdep, in a virtual machine
- `.github/workflows/scx-fair-wake-node.yml` -- fair load at the switch to
  `sched_ext`, the CPU-selected flag of queued wakeups, and idle searches past a
  node without CPUs, with `0103` and without it, with KASAN+lockdep, in a
  virtual machine
- `.github/workflows/scx-idle-accounting.yml` -- `sched_ext` idle-throttled
  cgroup `cpu.stat` and `cpu.max` accounting with `0089` and without it, plain
  and with KASAN+lockdep, in a virtual machine
- `.github/workflows/scx-rg-seat.yml` -- `cpu.weight`, `cpu.max`, and the
  longest stall of a task under `scx_rg_seat`, plain and with KASAN+lockdep, in
  a virtual machine
- `.github/workflows/slab-canary.yml` -- overflows, double frees, and bad frees
  of slab objects, with `CONFIG_SLAB_CANARY` and without it
- `.github/workflows/snapbpf.yml` -- same-uid `MADV_WILLNEED` and a recorded
  working set, in a virtual machine
- `.github/workflows/so-passcred-thread.yml` -- `setsockopt(SO_PASSCRED_THREAD)`
  on an `AF_UNIX` datagram socket, with `0138` and without it, with KASAN and
  lockdep, in a virtual machine
- `.github/workflows/swap-table-defrag.yml` -- swap tables allocated under
  `vm.defrag_mode=1`, with `0164` and without it, with KASAN and lockdep, in
  a virtual machine
- `.github/workflows/tailscale.yml` -- rule 5250 beside a tunnel and the egress
  fence, in a virtual machine
- `.github/workflows/tcp-bind-odd-port.yml` -- `bind()` to port 0 in a
  three-port `ip_local_port_range`, with `0139` and without it, with KASAN and
  lockdep, in a virtual machine
- `.github/workflows/tcp-v6-reconnect.yml` -- an IPv6 socket reconnects from
  `::ffff:127.0.0.1` through `AF_UNSPEC` to `::1` and injects 24 segments, with
  `0124` and without it, with KASAN and lockdep, in a virtual machine
- `.github/workflows/tcp-zerocopy-leftover.yml` -- two `TCP_ZEROCOPY_RECEIVE`
  calls on one 8192-byte loopback skb, with `0143` and without it, with KASAN
  and lockdep, in a virtual machine
- `.github/workflows/ufq.yml` -- `ufq` and `PFQ` (patch `0092`) saturated-disk
  regressions, multi-run benchmark against `none` and `mq-deadline`, and live
  attach/detach stress, in a virtual machine
- `.github/workflows/usb-deny.yml` -- new USB devices, a gadget, and alternate
  modes with `kernel.deny_new_usb` at 0 and at 1
- `.github/workflows/virtio-blk-cache-restore.yml` -- virtio-blk `cache_type`
  set to write through, then a PCI function reset, with `0133` and without it,
  with KASAN and lockdep, in a virtual machine
- `.github/workflows/vm-guest.yml` -- the `rgx1gen11` profile as a guest:
  virtio-net, `macvtap`, `vfio_pci`, `9pnet_virtio`, `dm_thin_pool`,
  and `binfmt_misc`
- `.github/workflows/warp-secret-taint.yml` -- Warp secret taint against a veth
  peer, in a virtual machine
- `.github/workflows/warp-userspace.yml` -- the sealed Warp session, plain and
  with KASAN
- `.github/workflows/warp-vm.yml` -- the warp guest launcher in a
  virtual machine
- `.github/workflows/xfs-inode32-remount.yml` -- remount an inode32 XFS
  filesystem by device path with noatime, with `0135` and without it, with KASAN
  and lockdep, in a virtual machine
- `.github/workflows/xfs-shutdown-remount.yml` -- shut down a mounted XFS
  filesystem, then `mount -o remount,ro` and `mount -o remount,rw`, with `0127`
  and without it, with KASAN and lockdep, in a virtual machine
- `.github/workflows/xfs-willneed.yml` -- 40 `POSIX_FADV_WILLNEED` calls on an
  XFS file while a buffered write loops, with `0117` and without it, with KASAN
  and lockdep, in a virtual machine
- `.github/workflows/yama-read-scope.yml` -- `/proc/PID` of an unrelated process
  of the same user, with `kernel.yama.read_scope` at 0 and at 1, in a
  virtual machine
- `.github/workflows/zram-streams.yml` -- zram in every configuration with GCC
  and Clang, then checked and measured with `0086` and without it, in a
  virtual machine
- `.github/workflows/zram-writeback.yml` -- the same zram `page_index` written
  back twice, with `0123` and without it, with KASAN and lockdep, in a
  virtual machine
- `.github/workflows/zswap-writeback.yml` -- zswap writeback of a cgroup at
  `memory.max`, with `0112` and without it, with KASAN and lockdep, in a
  virtual machine

Started by hand:

- `.github/workflows/compare.yml` -- Arch's kernel against the generic profile,
  with programs from EESSI
- `.github/workflows/disk.yml` -- `none`, `mq-deadline`, `kyber`, and `bfq`, and
  the dm-crypt write queues, on the disks named in `ci/disk/report.py`
- `.github/workflows/fuse-uring.yml` -- `/dev/fuse` against FUSE over io_uring,
  with libfuse `passthrough_hp`
- `.github/workflows/schedulers.yml` -- `scx_lavd`, `scx_bpfland`, `scx_p2dq`,
  and `scx_rusty` in a guest, and only from the default branch
- `.github/workflows/tcp.yml` -- `cubic`, `bbr`, `bbr3`, and `bbrrg` on the
  lines in `ci/tcp/lines.json`
- `.github/workflows/thp.yml` -- transparent hugepage modes on EESSI programs
- `.github/workflows/tmpfs-compaction.yml` -- tmpfs `huge=advise` against
  `huge=within_size`, and `vm.compaction_proactiveness` 20 (the kernel default)
  against 0

On a `v*` tag, and when started by hand:

- `.github/workflows/package.yml` -- build the Arch packages
