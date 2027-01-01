# Changelog

One section for each tagged version, newest first. `docs/patches.org` gives the
reason for each patch.

## Unreleased

## 7.4-24 - 2027-01-01

- `0161` caps the `wb_recent_wait()` writeback boost at `wb_normal` while
  `close_io()` sees a recent read. It is Xing Ma's
  `e592f40751d7928595536dbb3afb7af13b9f3596` ("blk-wbt: cap wb_recent_wait()
  boost to wb_normal under close_io()"), which Linux 7.4 does not contain.
  Only `block/blk-wbt.c` changes. The hunk applies with `patch -Np1 -F0`
  and no offset. Nothing in `0000` through `0160` edits that file. In
  `get_limit()`, a task that has slept in `balance_dirty_pages()` within
  the last second used to take `max_depth`, the same limit as
  `REQ_HIPRIO`, even while `close_io()` had seen a read in the last
  100 ms. Non-hiprio writeback now stays at `wb_normal` in that case.
  `REQ_HIPRIO` still gets `max_depth`. A dirty-throttled write with no
  recent read still gets `max_depth`. `wbt_rqw_done()` is unchanged.
  - Five alternating QEMU TCG boots of each kernel, `qemu64` with
    `thread=multi` and no KVM, 2 vCPUs, 3 GiB. QEMU is 8.2.2. This
    machine has no KVM device, so the accelerator is TCG. KASAN and
    lockdep are off. The disk is memory-backed `null_blk`, 1 GiB, 4 KiB
    blocks, a 4 MiB/s cap, inline completion, hardware queue depth 64,
    `nr_requests` 64, and `max_sectors_kb` 4. The none scheduler is
    selected, so a direct read is not moved ahead of writeback. The
    filesystem is ext2, mounted by the ext4 driver, so the writeback is
    not a journal commit and is not `REQ_HIPRIO`. The WBT target is
    200000 us. `dirty_background_bytes` is 8388608 and `dirty_bytes` is
    33554432. A buffered writer runs for the whole test. Direct reads
    are 4 KiB, paced at 40 ms, for 8 seconds. `wb_normal` stayed 24 on
    every boot, which is half of the scaled-up `max_depth`.
  - The five mean read latencies without the patch were 23717, 22975,
    26865, 23840, and 23279 us. With the patch they were 15079, 14264,
    13773, 15182, and 15235 us. The medians are 23717 us and 15079 us.
    The ranges are 22975 to 26865 and 13773 to 15235. The median drop,
    8638 us, is larger than either range, and the ranges do not overlap.
  - Peak background inflight was 48 on every boot without the patch.
    With the patch it was 24, 31, 24, 24, and 24. The medians are 48
    and 24. Samples where that inflight exceeded `wb_normal` were 171,
    164, 183, 178, and 175 without the patch, and 0, 1, 0, 0, and 0
    with it. The medians are 175 and 0.
  - The p95 medians were 40162 us (39668 to 58063) and 35670 us (34965
    to 37391). That drop is smaller than the range without the patch,
    so the p95 is not a shown gain.
  - This is not the upstream author's KVM fio on a virtual NVMe disk,
    and it is not a measurement on `rgx1gen11`, `rglat5340`,
    `rgSURFLat`, or `rgam5terra`. `block/blk-wbt.o` has no warning with
    `W=1` for GCC 13.3.0 or Clang 18.1.3 on the guest configuration,
    which leaves KASAN and lockdep off. The series is 136 patches,
    `0000` through `0161`. `ci/wbt-close-io` boots one pair and does not
    treat one boot as the comparison. Drop the patch when the base
    kernel caps the boost itself.

- `0162` checks sector adjacency in `blk_attempt_bio_merge()` before
  `blk_rq_merge_ok()`. It is Fengnan Chang's
  `5705367ccee679a30c5b85e9981766afb08f82fa` ("block: check request
  adjacency before blk_rq_merge_ok()"), which Linux 7.4 does not
  contain. Only `block/blk-merge.c` changes. `0113` edits
  `blk_recalc_rq_segments()` in that file. This hunk edits
  `blk_attempt_bio_merge()`. `blk_try_merge()` runs first. It reads
  the sector, the length, and the flags, and it has no side effects.
  `blk_rq_merge_ok()` runs only when the bio is adjacent or the
  request can merge a discard. The set of merges does not change.
  - Five alternating QEMU TCG boots, old then new, `qemu64` with
    `thread=single` and no KVM, 1 vCPU pinned to CPU 0, 1 GiB. This
    machine has no `/dev/kvm`. QEMU is 8.2.2. `null_blk` is built in.
    The scheduler is `none`, `nomerges` is 0, completion is a softirq,
    and the reader is in the non-root cgroup `bench`. Each boot warms
    up for 65536 reads and times 262144 direct 4K random reads through
    io_uring at depth 64. The same seed feeds both kernels.
    `bio-merge-adj: samples kernel=old iops=170257,163821,163220,169161,170022`
    `bio-merge-adj: samples kernel=new iops=175039,172850,154546,167752,168614`
    `bio-merge-adj: compare accel=tcg cpu=qemu64 smp=1 mem=1G runs=5 old_median=169161 old_min=163220 old_max=170257 new_median=168614 new_min=154546 new_max=175039 gain=-547 old_range=7037 new_range=20493 verdict=noise`
    The median with the patch is 547 IOPS lower. That difference is
    smaller than either range. This guest does not show a higher 4K
    random-read rate. Every boot printed `rios=327744`, merged the 32
    adjacent reads into 1 request and 31 merges, and left the 32
    gapped reads unmerged. One result from each kernel:
    `bio-merge-adj: result kernel=old iops=170257 reads=262144 elapsed_ns=1539695306 depth=64 warmup=65536 scheduler=none nomerges=0 cgroup=bench rios=327744 seq_n=32 seq_ios=1 seq_merges=31 gap_n=32 gap_ios=32 gap_merges=0`
    `bio-merge-adj: result kernel=new iops=175039 reads=262144 elapsed_ns=1497631678 depth=64 warmup=65536 scheduler=none nomerges=0 cgroup=bench rios=327744 seq_n=32 seq_ios=1 seq_merges=31 gap_n=32 gap_ios=32 gap_merges=0`
    Without the patch, `uname -rv` was
    `7.4.0 #1 SMP PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00 +0000`.
    With it, the same timestamp and `#3`, because the patched object
    was linked again. Commit 5705367ccee679 reports +1.8% to +4.1% on
    NVMe, incremental over patch 3 of that series. The low end is raw
    IRQ and the high end is ext4 polled in the root cgroup. The raw IRQ
    non-root cgroup v2 case is +2.1%. This tree did not run that
    hardware. The measured boots used TCG, not KVM. `PKGBUILD` lists
    137 patches. `0162` follows `0161`. Every one of them replays with
    `patch -Np1 -F0`, with no fuzz and with unique context.
    `block/blk-merge.o` has no warning with `W=1` for GCC
    `gcc (Ubuntu 13.3.0-6ubuntu2~24.04.2) 13.3.0` or Clang
    `Ubuntu clang version 18.1.3 (1ubuntu1)`, for the boot configuration
    and for generic KASAN with lockdep.
    `ci/bio-merge-adj` runs the guest. A pass does not require the
    patched kernel to be faster.

- `0163` balances scheduling groups by the tasks that can run. It is Srikar
  Dronamraju's `02846e7c35c5fa7700da2a55f517d477f4a0d1d4` ("sched/fair:
  Exclude delayed-dequeued tasks from sum_nr_running") and
  `305ff902a21e35fcf199088dde3f4f6c7375fa7c` ("sched/fair: Use runnable task
  imbalance for asymmetric groups"), which Linux 7.4 does not contain. Only
  `kernel/sched/fair.c` changes. A task that sleeps before its lag is repaid
  stays queued, and `update_sg_lb_stats()` counted it as running. A CPU with
  one busy task and one such sleeper looked like a CPU with two tasks, and
  an idle CPU pulled the busy task for no gain. The patch leaves these tasks
  out. When two groups have different core counts and the domain does not
  prefer siblings, `calculate_imbalance()` evened the number of idle CPUs,
  which sends too much to the larger group. It now evens the tasks per core.

  In this tree only NUMA domains clear `SD_PREFER_SIBLING`, and the flag is
  read from the domain below. So the second change needs two NUMA levels
  with groups of different core counts. `rgx1gen11`, `rglat5340`,
  `rgSURFLat`, and `rgam5terra` are single-socket machines, so only the
  first change should act there. That is read from the code and was not
  checked on the machines.

  Four QEMU TCG boots of each kernel, CPU model `max` with `thread=multi`
  and no KVM, 2 GiB, without KASAN and lockdep. QEMU is 8.2.2. The kernel
  without the patch is the series `0000` through `0160`. No kernel hook is
  added. The first guest has two sockets of two CPUs, one busy task on each
  socket, and nice 19 sleepers next to the first task. In each of 40 rounds
  the sleepers run one burst and block, and the busy tasks may move once
  every sleeper is delayed. `moved` counts the rounds in which one moved
  within 250 ms.
  Without the patch the last boot printed
  `sched-group: delayed sleepers=1 rounds=40 window_ms=250 moved=40 first_move_ms=15 still_delayed=0 set_up_again=0`
  and with it
  `sched-group: delayed sleepers=1 rounds=40 window_ms=250 moved=0 first_move_ms=0 still_delayed=38 set_up_again=0`.
  Over the four boots and one or two sleepers, a busy task moved in 316 of
  320 rounds without the patch and in 1 of 320 with it. With no sleeper none
  moved in 160 rounds on either kernel. Two earlier sets of three boots with
  the same load had 239 and 233 of 240 without the patch and 30 and 21 of
  240 with it, so other balancing still moves a task at times. With both
  CPUs of the first socket busy there was nothing to gain from the patch: in
  one boot each, a task moved in 0 of 80 rounds without it and in 3 of 80
  with it. The harness asks for more than three quarters without the patch
  and fewer than half with it.

  The second guest has a group of two cores and a group of four, two threads
  each, in four NUMA nodes, and six busy tasks, which fit one to a core.
  `level_pct` is the share of 30 s with two tasks in the small group.
  From a spread start the last boot without the patch printed
  `sched-group: unequal start=spread seconds=30 samples=1500 small_avg=1.02 small_last=1 level_pct=2.0 shared_cores_avg=0.98 moves=13`
  and with it
  `sched-group: unequal start=spread seconds=30 samples=1500 small_avg=2.00 small_last=2 level_pct=100.0 shared_cores_avg=0.00 moves=4`.
  From a spread start `level_pct` was 1.2 to 2.0 without the patch and 100.0
  in all four boots with it. With all six tasks started in the small group
  it was 0.6 to 1.0 and 97.8 to 98.4. Without the patch both ended with one
  task in the small group. With all six started in the large group the
  patched kernel reached two tasks in two boots and stayed at one in the
  other two. With one and five tasks both groups have three idle CPUs, and
  the balancer stops there before the changed code. The harness prints that
  start and does not judge it.

  One more boot of each guest and kernel with generic KASAN and lockdep
  reported no fault, and `debug_locks` stayed 1. One other boot of the
  kernel without the patch died at 1.8 s with `Oops: int3` in
  `set_next_task_fair()`, before a load ran, and was replaced. The cause was
  not found. `kernel/sched/fair.o` has no warning with `W=1` for GCC 13.3.0
  or Clang 18.1.3. The series is 138 patches, `0000` through `0163`, and
  replays with `patch -Np1 -F0`, with no fuzz and no ambiguous context.

  TCG does not model threads that share a core, so the boots show placement
  and not speed. Throughput, latency, and hardware are unmeasured. The loads
  are built to reach these states and are not workloads. The measured boots
  used TCG, not KVM. `ci/sched-group-runnable` runs the guests. Drop the
  patch when the base kernel has 02846e7c35c5 and 305ff902a21e.

- `0164` makes the swap-table allocation of reclaim work with
  `vm.defrag_mode=1`. It is Joshua Hahn's
  `1a76a1489a8b13b81f62b84c25c8d25f3651ea3f` ("mm/swap: make swap table
  allocation more reliable for defrag_mode") and
  `0547b69ed82e47248999e4b12e82d56ca6fc4953` ("mm/swap: don't retry swap
  table allocation from reclaim context"). Both are on the 7.4/fixes
  branch of CachyOS. Linux 7.4 does not contain them, and neither did
  mainline on 2027-01-01, so they may still change. Only `mm/swapfile.c`
  changes, no other patch edits it, and every hunk applies with fuzz 0
  and no offset. A swap table is one unmovable page for each 512 swap
  slots, and reclaim allocates it when it takes a free cluster. Since
  `4c0ed883e051`, which 7.4 has, an allocation that cannot reclaim falls
  back to another migratetype under `vm.defrag_mode=1` only when it
  passes `__GFP_KSWAPD_RECLAIM`. `swap_cluster_populate()` did not pass
  it. When no unmovable page and no whole pageblock was free, the atomic
  attempt failed even with plenty of free memory. The `GFP_KERNEL` retry
  cannot reclaim under `PF_MEMALLOC`, so it failed too, and it printed
  allocation warnings. The attempt now uses `GFP_ATOMIC` and keeps
  `__GFP_NOMEMALLOC`, and the retry is skipped under `PF_MEMALLOC`.
  - The recorded pair is the first of five pairs of QEMU TCG boots of
    each kernel, one boot for each value of the sysctl, `qemu64` with
    `thread=multi` and no KVM, 2 vCPUs, 1 GiB, a 4 GiB virtio swap disk
    without indirect descriptors, generic KASAN with stack
    instrumentation, lockdep and `CONFIG_DEBUG_VM`. QEMU is 8.2.2. Both
    kernels are the series `0000` through `0165`, one of them without
    `0164`. No kernel hook is added. `swap-load` fills the memory with 4
    KiB pages, drops every eighth one, and uses up the free unmovable
    pages and whole pageblocks with pipe pages. 48 to 73 MiB is then
    free, at most 16 pages of it unmovable, and the rest in movable
    pageblocks that are partly in use. `MADV_PAGEOUT` then asks for
    about 38500 pages to be written to swap, spread over all pageblocks.
    Trace histograms count the allocations by their GFP flags. Without
    the patch the result at 1 was
    `swap-table: result kernel=old mode=1 free=17513 unmovable=0 whole=0 asked=38528 pswpout=9847 atomic=29003 atomic_fail=28872 wakes=0 retry=28988 retry_fail=28957 memcg=131 memcg_fail=116 memcg_retry=31 ms=30733 pswpin=2230 bad=0 warnings=3`.
    28872 of 29003 atomic attempts failed, 28957 of 28988 retries failed
    too, and 9847 of 38528 pages were written. With the patch the result
    at 1 was
    `swap-table: result kernel=new mode=1 free=17417 unmovable=0 whole=0 asked=38528 pswpout=42935 atomic=84 atomic_fail=0 wakes=84 retry=0 retry_fail=0 memcg=84 memcg_fail=0 memcg_retry=0 ms=64294 pswpin=21892 bad=0 warnings=0`.
    None of 84 atomic attempts failed, nothing was retried, and 42935
    pages were written. `pswpout` counts the whole guest, so it can be
    above `asked`. The load took 31 s without the patch and 64 s with
    it, because it wrote more than four times as many pages. The other
    four pairs agree. Over the five, 28872 to 40444 attempts failed
    without the patch, more than 99.5% of them in each boot, and 1023 to
    9847 pages were written. With it none of 76 to 85 attempts failed.
    With `vm.defrag_mode=0` no attempt failed on either kernel. One more
    boot did not get to the state and measured nothing. No boot reported
    a KASAN fault or a lockdep warning, and `debug_locks` stayed 1. Two
    one-off kernels are the series through `0160` with half of the
    patch. With only `0547b69ed82e` 37089 of 37097 attempts still
    failed, without a retry or a warning. With only `1a76a1489a8b` none
    of 83 failed, so the guest shows the first commit in the failures
    and the second in the retries. The harness fails the kernel without
    the patch when that is booted as the patched one. An earlier form of
    the load left up to 485 free unmovable pages and paged out half of
    each pageblock. Another caller could then claim a pageblock that was
    half free, which served the swap tables, and one KVM boot without
    the patch failed only 1 of 153 attempts.
  - `mm/swapfile.o` has no warning with `W=1` for GCC 13.3.0 or Clang
    18.1.3, with generic KASAN and lockdep, and also without
    `CONFIG_MEMCG` and `CONFIG_THP_SWAP`. The series is 140 patches,
    `0000` through `0165`, and replays with `patch -Np1 -F0`, with no
    fuzz and no ambiguous context. The state is built and is not a
    workload. A plain load that wrote 640 MiB in a 512 MiB guest and
    read it back, five boots of each kernel, did not separate the two
    reliably: at 1 the kernel without the patch failed 1 to 7850
    attempts and the patched one 0 or 1, but at 0 both had boots with
    failures, up to 14331 without the patch and 4576 with it, because
    memory itself ran out. Both kernels wrote about 164600 pages to swap
    in it. At 0 the patch still changes the flags, so an attempt also
    wakes kswapd. The cost of that, allocation latency, zswap, and any
    effect on hardware are unmeasured. The sysctl still comes up 0, and
    no profile sets it. The failure rates in the upstream message are
    not repeated here. The shipping config leaves KASAN and lockdep off.
    The measured boots used TCG, not KVM. `ci/swap-table-defrag` runs
    these guests. Drop the patch when the base kernel has 1a76a1489a8b
    and 0547b69ed82e.

- `0165` unlinks a BFQ queue from the position tree of its old cgroup
  when it moves, and lets BFQ restart dispatch without `queue_lock`. It
  is Weiming Shi's `fc44bb70e4e4` ("block, bfq: unlink bfqq from old
  group position tree on move") and Sasha Levin's `55587c73d430`
  ("blk-mq: don't skip a run without delay in
  blk_mq_delay_run_hw_queues()") and `cc0210eaef31` ("block, bfq: don't
  take queue_lock under bfqd->lock in bfq_schedule_dispatch()"), which
  Linux 7.4 does not contain. `block/bfq-cgroup.c`,
  `block/bfq-iosched.c`, and `block/blk-mq.c` change. The three commits
  are one patch with the upstream code, and every hunk applies with no
  fuzz. `0154` and `0160` edit other functions of the BFQ files and are
  unchanged. Nothing else in the series edits `block/blk-mq.c`.
  `bfq_bfqq_move()` skipped the unlink when BFQ had stopped maintaining
  the tree, which it can do while the disk runs. A queue linked before
  that kept pointing at the old cgroup, and `rb_erase()` wrote to its
  group after the group was freed. `bfq_schedule_dispatch()` called
  `blk_mq_run_hw_queues()`, which takes `queue_lock` on a quiesced
  queue, and `bfq_pd_offline()` calls it with that lock held. Removing
  an io cgroup while a request-based dm device under BFQ is suspended
  could then hang. It now calls `blk_mq_delay_run_hw_queues()` with no
  delay. `55587c73d430` comes right before that change upstream. Without
  it such a call skips a hardware queue that has a delayed run pending,
  and the dispatch waits for that run. That part is read from the code
  and was not measured. Only BFQ is affected. The first fault needs a
  disk whose queueing BFQ detects after queues are linked. The second
  needs a request-based dm device, such as multipath.
  - One QEMU TCG boot of each kernel for each of the two cases, `qemu64`
    with `thread=multi` and no KVM, 4 vCPUs, 2 GiB, generic KASAN with
    stack instrumentation and lockdep. QEMU is 8.2.2. The kernel without
    the patch is the series `0000` through `0162`. `0163` came later and
    only edits `kernel/sched/fair.c`. No kernel hook is added. In the
    `tree` case BFQ starts on a virtio disk that is marked rotational,
    and the mark is removed while four direct readers have reads queued.
    After 35 reads have completed, when BFQ has stopped maintaining the
    tree, the readers move to another cgroup, their first cgroups are
    removed, and they move on between two cgroups. The disk is limited
    to 50 requests a second so that reads wait in BFQ. In the `dispatch`
    case four readers queue reads on a suspended multipath device and
    leave their cgroups, and the cgroups are removed before the device
    resumes. Each case has 10 rounds. Without the patch the results were
    `bfq-pos-tree: result kernel=old case=tree rounds=10 removed=60 moves=440 reads=8181 kasan=8 uaf=8 lockdep=0 debug_locks=0`
    and
    `bfq-pos-tree: result kernel=old case=dispatch rounds=0 removed=1 moves=4 reads=0 kasan=0 uaf=0 lockdep=1 debug_locks=0`.
    The eight KASAN reports are `slab-use-after-free in rb_erase`. The
    lockdep report is `possible recursive locking detected` on
    `&q->queue_lock`. That kernel then deadlocked in the first round, in
    the worker that takes the cgroup offline. With the patch the results
    were
    `bfq-pos-tree: result kernel=new case=tree rounds=10 removed=60 moves=440 reads=7715 kasan=0 uaf=0 lockdep=0 debug_locks=1`
    and
    `bfq-pos-tree: result kernel=new case=dispatch rounds=10 removed=40 moves=40 reads=640 kasan=0 uaf=0 lockdep=0 debug_locks=1`.
    Neither case reported a KASAN fault or a lockdep warning.
  - Two more boots of each kernel for each case gave 4 and 7 KASAN
    reports without the patch and 0 and 0 with it, and the lockdep
    report in both dispatch boots without the patch and in neither with
    it. The number of KASAN reports depends on timing, and the harness
    only asks for more than 0 without the patch. One other boot of the
    patched kernel stopped with an `int3` oops in
    `hrtimer_start_range_ns_common()` on the idle task, 9 seconds into
    boot and before the guest init started. No cgroup or BFQ load was
    running. Its cause was not found, it is not in the counts above, and
    it did not come back in the six later boots of that kernel.
  - `block/bfq-cgroup.o`, `block/bfq-iosched.o`, and `block/blk-mq.o`
    have no warning with `W=1` for GCC 13.3.0 or Clang 18.1.3, with
    generic KASAN and lockdep. The series is now 139 patches, `0000`
    through `0165`, and replays with `patch -Np1 -F0`, with no fuzz and
    no ambiguous context. The load is built to reach these states and is
    not a workload. `CONFIG_MEMCG` is off in the guest. The shipping
    config leaves KASAN and lockdep off. The measured boots used TCG,
    not KVM. Hardware is unmeasured. `ci/bfq-pos-tree-move` runs the
    guests. Drop the patch when the base kernel has `fc44bb70e4e4`,
    `55587c73d430`, and `cc0210eaef31`.

## 7.4-23 - 2026-12-31

- `0157` makes the high-order watermark check and `__compact_finished()`
  honour `ALLOC_NOFRAGMENT`, which completes `0156` for direct
  compaction. It is Kiryl Shutsemau's
  `bfbc73f7588a5605c028c0f132e4b800a10839c4` ("mm: page_alloc: add a
  watermark check that knows the migratetype") and
  `c0b1c272333dafa5a947b1762f326f0871136ffa` ("mm: page_alloc: make the
  high-order watermark check honour ALLOC_NOFRAGMENT"), which Linux 7.4
  does not contain. `include/linux/mmzone.h`, `mm/compaction.c`,
  `mm/page_alloc.c`, and `mm/page_alloc.h` change. With
  `vm.defrag_mode=1` the slow path sets `ALLOC_NOFRAGMENT`, so a request
  below `pageblock_order` may take a free page of its own migratetype or
  claim a whole pageblock, and nothing else. The high-order watermark
  check counted the free blocks of every migratetype. When only
  unmovable and reclaimable pageblocks had a block of the order, direct
  compaction returned success before it scanned a page, and the
  allocation still failed. `__zone_watermark_ok_mt()` takes the
  migratetype of the request and skips the blocks it may not take.
  `__compact_finished()` skips them too, so compaction goes on until
  there is a block the request can take. `should_reclaim_retry()` drops
  the flag for its check, because compaction can free a whole pageblock.
  Both commits are one patch, and every hunk applies with fuzz 0, some
  with an offset. `0156` left out the hunks of `5ae57815ad6b` for the
  code added here, so this patch calls `no_partial_pageblock_steal()` in
  those three places. `mm/compaction.c` and `mm/page_alloc.h` are then
  the same files as in `5ae57815ad6b`. `0083` edits `mm/page_alloc.c`
  only in `__free_pages_prepare()`, and no hunk is near it. `0083` and
  `0156` are unchanged.
  - The recorded pair is the first of five QEMU TCG boots of each
    kernel, `qemu64` with `thread=multi` and no KVM, 2 vCPUs, 1 GiB,
    generic KASAN with stack instrumentation, lockdep and
    `CONFIG_DEBUG_VM`. QEMU is 8.2.2. The kernel without the patch is
    the series `0000` through `0156`. No kernel hook is added.
    `wmark-load` pins unmovable pageblocks with 192 pipes, fills the
    movable free lists with 4 KiB pages, drops every second page of 96
    MiB, and faults 256 folios of 64 KiB with `MADV_HUGEPAGE`. When the
    faults of the recorded pair start, 48 pages without the patch and 32
    with it are free in movable blocks of order 4 to 8, and no whole
    pageblock is free. The counts are those of these faults, from the
    mTHP counters, `/proc/vmstat`, and the compaction trace events of
    the process. The program runs as `SCHED_FIFO` on CPU 0, where
    `kswapd0` and `kcompactd0` are pinned, so background compaction does
    not make the folios.
  - Without this patch the result at 1 was
    `compaction-watermark: result kernel=old mode=1 faults=256 alloc=10 fallback=246 stall=493 fail=493 success=0 scanned=0 tries=493 begins=0 finished=0 no_suitable=0 fin_success=0 foreign=45872 whole=0 bad=0`.
    `begins=0` and `scanned=0`. None of the 493 calls into direct
    compaction went past the watermark check, and 10 of 256 folios were
    allocated, while 45872 pages were free in unmovable and reclaimable
    blocks of order 4 to 8.
  - With this patch the result at 1 was
    `compaction-watermark: result kernel=new mode=1 faults=256 alloc=171 fallback=85 stall=98 fail=16 success=82 scanned=129024 tries=256 begins=98 finished=510 no_suitable=408 fin_success=0 foreign=46176 whole=0 bad=0`.
    98 compactions began and scanned 129024 pages, 82 of them gave a
    folio, and 171 of 256 folios were allocated. `no_suitable=408`
    counts the times `__compact_finished()` found no block the request
    may take and went on, while the blocks of other migratetypes were
    free.
  - All five boots of each kernel gave the same verdict. Without the
    patch `begins` and `scanned` were 0 in all five and 9 to 14 folios
    were allocated. With it `begins` was 40 to 99, `scanned` 66631 to
    144943, `no_suitable` 202 to 428, and 63 to 193 folios were
    allocated. The folio count moves from boot to boot and is not
    judged. With `vm.defrag_mode=0` both kernels allocated 256 of 256 in
    each boot and did not compact.
  - A one-off kernel with the watermark change and without the one in
    `__compact_finished()` had `begins=487`, `fin_success=487`,
    `scanned=0`, and 13 folios, so both are needed. The harness fails
    that kernel, and it fails the kernel without the patch when that is
    booted as the patched one. No boot reported a KASAN fault or a
    lockdep warning, and `debug_locks` stayed 1.
  - `mm/page_alloc.o`, `mm/compaction.o`, and `mm/vmscan.o` have no
    warning with `W=1` for GCC 13.3.0 or Clang 18.1.3, with generic
    KASAN and lockdep. The series is 132 patches, `0000` through `0157`,
    and replays with `patch -Np1 -F0`, with no fuzz and no ambiguous
    context. The sysctl still comes up 0, and nothing in the patch
    assigns it. At 0 the slow path does not set `ALLOC_NOFRAGMENT`. The
    first pass over the freelists sets it for a `ZONE_NORMAL` request
    when DMA32 is populated below it, which is RAM above 4 GiB, so the
    high-order check can refuse there, and the allocator then tries
    again without the flag. That is read from the code. The guest has 1
    GiB and an empty `ZONE_NORMAL`, so it is not measured. The load is
    built to reach this state and is not a workload. Allocation latency,
    and any effect on hardware, are unmeasured. The numbers in the
    upstream messages are not repeated here. The shipping config leaves
    KASAN and lockdep off. The measured boots used TCG, not KVM.
    `ci/compaction-watermark` runs both guests. Drop the patch when the
    base kernel has bfbc73f7588a and c0b1c272333d.
- `0158` prefetches the previous folio in `scan_folios()`. It is Ridong
  Chen's `95f73c733d6c` ("mm/mglru: prefetch the previous folio in
  scan_folios()"), which Linux 7.4 does not contain. The hunk adds
  `prefetchw_prev_lru_folio(folio, head);` and a blank line. `0047`,
  `0048`, `0097`, and `0155` do not edit `scan_folios()`. In Linux 7.4
  the context starts at line 4929. After that series it starts at line
  5127, 19 lines earlier than the upstream hunk at 5146.
  `prefetchw_prev_lru_folio()` is already in 7.4, including the empty
  stub compiled without `ARCH_HAS_PREFETCHW`. `0156` does not edit
  `mm/vmscan.c`. `ea7406582bed` is not included. It changes drained
  aging in `try_to_shrink_lruvec()`.
  The i7-13700HX figures are from commit `95f73c733d6c`. On that CPU
  the commit reports 24-thread throughput +15.5% and average
  lruvec-lock wait 116.4 us to 87.9 us. The arm64 tablet in that
  commit reports 8-thread reads per second per thread +6.1%.
  This tree did not run that hardware. `ci/mglru-prefetch` boots a QEMU
  guest with generic KASAN and lockdep. A pass does not require the
  patched kernel to be faster.
  Five alternating boots of each kernel, `qemu64,+3dnowprefetch,-hypervisor`
  with `thread=multi` and no KVM, 4 vCPUs, 2 GiB, generic KASAN with
  stack instrumentation and lockdep. This machine has no `/dev/kvm`.
  QEMU is 8.2.2. The unpatched `uname -rv` was `7.4.0 #1 SMP
  PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00 +0000`. The patched one was
  `7.4.0 #2` with the same timestamp. GCC inlined `scan_folios()` into
  `isolate_folios.constprop.0`. The guest kprobe is on that symbol.
  `scan_hits` counts `isolate_folios()` entries, because GCC inlines
  `scan_folios()`. Upstream measured file reads. This TCG guest
  reclaims anonymous pages. `prefetchw` did
  not raise SIGILL. `hold_us` is the summed `lock_stat` hold time of
  every `lru_lock` line, in microseconds, with the kprobe and
  `lock_stat` on for both kernels. It is not the average wait from
  commit `95f73c733d6c`.
  The `reclaim_ms` median was 19439 without the patch (17647 to 23334)
  and 20603 with it (18290 to 23969). The summed hold median was
  783439.40 us without the patch (741362.55 to 861538.49) and
  825687.97 us with it (781874.22 to 877490.31). Each of those
  differences is smaller than either range.
  This guest does not show a faster reclaim or a shorter lock hold.
  `pgscan` median was 24814 without the patch (24226 to 26807) and
  26073 with it (23617 to 26462). `scan_hits` median was 1950 (1764
  to 2253) and 1958 (1837 to 2301). Every boot printed `debug_locks=1`
  and `init 0 checks failed`. Neither kernel reported a KASAN fault
  or a lockdep warning. Both printed `KernelAddressSanitizer
  initialized (generic)`.
  `mm/vmscan.o` has no warning with `W=1` for GCC
  `gcc (Ubuntu 13.3.0-6ubuntu2~24.04.2) 13.3.0` or Clang
  `Ubuntu clang version 18.1.3 (1ubuntu1)`, with the multi-gen LRU,
  without it, and without `CONFIG_MEMCG`. The series of 134 patches,
  `0000` through `0159`, replays with `patch -Np1 -F0`
  and unique context. The shipping config leaves KASAN and lockdep
  off. The measured boots used TCG, not KVM.
- `0159` returns `-EINVAL` from `hda_dai_hw_params_data()` and
  `hda_dai_hw_free()` when the DAI widget is missing, instead of
  dereferencing it while reading `sdev`. It is Chen Yuxi's
  `4c30a6661e53` ("ASoC: SOF: Intel: hda: Fix NULL deref in hw_params
  and hw_free"), which Linux 7.4 does not contain. Only
  `sound/soc/sof/intel/hda-dai.c` changes. The error path in
  `hda_dai_hw_params_data()` uses `dai->dev`. `fb79f7e11a77` is not
  included. The series is 134 patches,
  `0000` through `0159`. The SOF driver on `rgx1gen11`, `rglat5340`,
  and `rgSURFLat` is the one this change guards.
  - One QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and
    no KVM, 2 vCPUs, 2 GiB, generic KASAN with stack instrumentation
    and lockdep. QEMU is `QEMU emulator version 8.2.2 (Debian 1:8.2.2+ds-0ubuntu1.20)`.
    This machine has no `/dev/kvm`. `uname -rv` prints
    `7.4.0 #1 SMP PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00 +0000`.
    The guest is built by `gcc (Ubuntu 13.3.0-6ubuntu2~24.04.2) 13.3.0`.
    The command line sets `panic=0` and
    `sysctl.kernel.hung_task_timeout_secs=600`. A proc write in a child
    calls the real functions with a NULL playback widget, so
    `hda_dai_get_ops()` returns NULL. The probe is not part of the
    series. The shipping configs leave KASAN and lockdep off, and this
    guest has no SOF PCI device. Both boots printed `No soundcards found.`
    `make W=1` of `sound/soc/sof/intel/hda-dai.o`, without the probe,
    reported 0 warnings from GCC `gcc (Ubuntu 13.3.0-6ubuntu2~24.04.2) 13.3.0`
    and from Clang `Ubuntu clang version 18.1.3 (1ubuntu1)`.
    The series of 134 patches replays with `patch -Np1 -F0` and unique
    context, with 0 rejects and 0 fuzz.
  - Without the patch each child is killed. The log has
    `BUG: KASAN: null-ptr-deref in hda_dai_hw_params_data+0x5f/0x380`
    and `BUG: kernel NULL pointer dereference, address: 00000000000000d0`,
    then `RIP: 0010:hda_dai_hw_free+0x4c/0xf0` at the same address.
    Generic KASAN reports once, so the second fault has no second
    `BUG: KASAN:` line. The result is
    `sof-hda-null-ops: result kernel=old params_child=137 free_child=137 params_ret=1 free_ret=1`
    and `sof-hda-null-ops: debug_locks_after=0`.
  - With the patch both calls return. The log has
    `sof-hda-null-ops: params ret=-22` and
    `sof-hda-null-ops: free ret=-22`, each after
    `DAI widget ops not set`. The result is
    `sof-hda-null-ops: result kernel=new params_child=0 free_child=0 params_ret=-22 free_ret=-22`
    and `sof-hda-null-ops: debug_locks_after=1`. That log has no
    `KASAN:`, `Oops:`, or `BUG:` line. Both kernels print
    `widget is NULL` from `hda_dai_get_ops()` before the ops check.
    A live HDA link mismatch on the three laptops is not what this
    guest measures.
- `0037`, which read program text in 16K folios on Zen, is removed. It was
  never in `_patches`. Nested guests spent less time in the kernel while
  user time stayed the same. Random calls over 8 MiB of text were 6 to
  7 percent slower. That slowdown came from one hosted Zen 5 guest
  machine. No measurement was made on a 9950X. The comparison harness
  and its hand-started workflow are removed with the patch.
- `0160` puts the BFQ queue reference that a second delayed stable merge
  overwrites. It is a local patch. Linux 7.4 and mainline at
  `f69035c81d74` have the leak. Only `block/bfq-iosched.c` changes. A
  delayed stable merge takes a reference on its target and stores the
  target in `stable_merge_bfqq` of the bic. When a task changes cgroup
  while its queue is shared or about to be merged,
  `bfq_sync_bfqq_move()` detaches the bic from that queue and leaves the
  stored target in place. The next I/O allocates a queue, and
  `bfq_do_or_sched_stable_merge()` can store another target over the
  first one, whose reference is then never dropped. The leaked queue
  pins its blkg and the blkg pins the io css, so the removed cgroup
  stays dying until reboot. The patch drops the old reference before the
  pointer is overwritten and after the new one is taken, so both may be
  the same queue. The detach came with `3bc5e683c67d` ("bfq: Split
  shared queues on move between cgroups"). The store without a check is
  from `430a67f9d616` ("block, bfq: merge bursts of newly-created
  queues"). That is read from the code, and no older kernel was booted.
  Only BFQ is affected, and only on a disk that is rotational or does
  not queue requests. On other disks BFQ merges at once and stores no
  target.
  - One QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and
    no KVM, 4 vCPUs, 2 GiB, a virtio disk marked rotational, generic
    KASAN with stack instrumentation and lockdep. QEMU is 8.2.2. The
    kernel without the patch is the series `0000` through `0159`. No
    kernel hook is added. Each of 10 rounds starts three direct readers
    of 1500 blocks of 4 KiB in one cgroup, moves each of them to a
    second cgroup and back 10 times, waits for them, and removes both
    cgroups. The guest then waits up to 60 s for `nr_dying_subsys_io` in
    the root `cgroup.stat` to reach 0, and reads it again after the disk
    left BFQ. Without the patch the result was
    `bfq-stable-merge: result kernel=old rotational=1 removed=20 moves=600 rios=45000 start=0 peak=15 waited=60 nr_dying_subsys_io=15 after_none=15`.
    15 of the 20 removed cgroups kept their io css, also after BFQ was
    gone. With the patch the result was
    `bfq-stable-merge: result kernel=new rotational=1 removed=20 moves=600 rios=45000 start=0 peak=0 waited=0 nr_dying_subsys_io=0 after_none=0`.
    Neither guest reported a KASAN fault or a lockdep warning, and
    `debug_locks` stayed 1.
  - Two more boots of each kernel ended with 20 and 19 dying without the
    patch and 0 and 0 with it. In boots of plain 7.4 with this workload
    19 and 20 of 20 stayed dying. The count depends on timing, and the
    harness only asks for more than 0 without the patch. Without BFQ, or
    with BFQ on a disk that is not rotational, no css stayed.
  - `block/bfq-iosched.o` has no warning with `W=1` for GCC 13.3.0 or
    Clang 18.1.3, with generic KASAN and lockdep. The series is 135
    patches, `0000` through `0160`, and replays with `patch -Np1 -F0`,
    with no fuzz and no ambiguous context. `CONFIG_MEMCG` is off in the
    guest. With it on, cgroup writeback can keep up to two more dying io
    css after buffered writes to the block device, until the device is
    written again. That is not a leak, and this patch does not change
    it. The shipping config leaves KASAN and lockdep off. The measured
    boots used TCG, not KVM. Hardware is unmeasured.
    `ci/bfq-stable-merge-leak` runs both guests. Drop the patch when the
    base kernel puts the reference itself.
  - The dying io css noted under `0154` in 7.4-22 are this leak. `0154`
    neither causes it nor changes it. The records of `0154` now say so.

## 7.4-22 - 2026-12-31

- `0154` takes one RCU lookup for a non-root blkcg and stores the blkg
  hint from the I/O path. It is Fengnan Chang's `f35d17334448`
  ("blk-cgroup: skip bio association until a non-root blkcg is created"),
  `a1d4406472c2` ("blk-cgroup: unify bio blkg lookup into a single RCU
  path"), and `f3fa588da2a2` ("blk-cgroup: update the blkg lookup hint
  from the I/O path"), which Linux 7.4 does not contain. The seven files
  are `block/bfq-cgroup.c`, `block/blk-cgroup-fc-appid.c`,
  `block/blk-cgroup.c`, `block/blk-cgroup.h`, `block/blk-ioprio.c`,
  `block/blk-throttle.c`, and `block/blk-throttle.h`. Each hunk of
  `0154` applies with `patch -Np1 -F0` and no offset. Nothing else in
  `0000` through `0153` edits those files. `0092` names `bfq-cgroup.o`
  in a Makefile context line and includes `linux/blk-cgroup.h` from its
  own scheduler. `blkcg_active_key` starts off and is enabled once, in
  `blkcg_css_online()`, when the parent is not NULL. It is not disabled.
  Until then `bio_associate_blkg()` returns and `bi_blkg` stays NULL,
  which stands for root. One `rcu_read_lock()` then looks up the blkg.
  `blkg_tryget_closest()` is `__always_inline` and uses
  `percpu_ref_tryget_live_rcu()`. `blkg_lookup_create()` is `noinline`
  and takes `queue_lock`. A dying non-root css falls back to
  `&blkcg_root`. The first I/O creates the blkg and does not store the
  hint. The next I/O finds it and calls `blkg_update_hint()`, which
  `trylock`s `queue_lock` and, if the blkg is online, stores the hint
  and `blkg_hint_jiffies`. The root blkcg does not update the hint.
  Without the patch the second I/O takes the old RCU fast path and the
  hint stays NULL.
  - One QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and
    no KVM, 2 vCPUs, 2 GiB, virtio-blk, generic KASAN with stack
    instrumentation and lockdep. This machine has no `/dev/kvm`. The
    command line sets `cgroup_no_v1=io` and
    `sysctl.kernel.hung_task_timeout_secs=600`. The guest reads
    `/dev/vda` with `dd` `iflag=direct` before any non-root blkcg
    exists, then again from a child cgroup after `echo '+io'` into
    `cgroup.subtree_control`. `/proc/blkcg-fast-path` is added by
    `ci/blk-cgroup-fast-path/probe-old.hook.patch` or
    `probe-new.hook.patch` and is not part of the series. The proc
    file opens `/dev/vda` and reads the hint. It does not call
    `submit_bio()`. `io.stat` on the child cgroup is the charge.
    Both images are the first link of their own build directory.
    Both `uname -rv` lines were
    `7.4.0 #1 SMP PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00 +0000`.
    Both logs printed `KernelAddressSanitizer initialized (generic)`
    and `blkcg-fast-path: debug_locks=1`. The init check count was 0.
    Both logs have the QEMU ACPI method abort
    `ACPI Error: Aborting method \_SB.PCI0._PRT due to previous error (AE_AML_LOOP_TIMEOUT)`.
  - Without this patch the result was
    `blkcg-fast-path: result kernel=old fast=0 root_active=absent nonroot_root=0 hint_set=0 hint_match=0 blkg=1 online=1 active=absent hint_jiffies=absent dev=254:0 rios=32 rbytes=131072 removed=1 after_active=absent after_root=1 tries=1`.
    The hint stayed clear. `active` and `hint_jiffies` are absent.
    `io.stat` was `254:0 rbytes=131072 wbytes=0 rios=32 wios=0 dbytes=0 dios=0`.
  - With this patch the root read, before the child cgroup existed,
    was `root=1 hint_set=0 hint_match=0 blkg=0 online=0 active=0 hint_jiffies=0 dev=254:0`.
    The key was off. The result was
    `blkcg-fast-path: result kernel=new fast=1 root_active=0 nonroot_root=0 hint_set=1 hint_match=1 blkg=1 online=1 active=1 hint_jiffies=4294709768 dev=254:0 rios=32 rbytes=131072 removed=1 after_active=1 after_root=1 tries=1`.
    The hint matched the blkg, `hint_jiffies` was 4294709768, and the
    key stayed on after `rmdir` (`after_active=1`). `tries=1` is one
    `dd` of 32 reads. A failed `trylock` inside that `dd` can be
    followed by a later success, so this count does not prove that
    the `trylock` never retried. `io.stat` was the same 32 reads
    and 131072 bytes. Neither guest reported a KASAN fault, a lockdep
    warning, or a kernel panic.
  - Removing the empty cgroup does not show the dying-css fallback.
    The after read is from the root cgroup. `css_is_dying()` was not
    what this guest measured.
  - `block/blk-cgroup.o`, `block/blk-cgroup-fc-appid.o`,
    `block/blk-ioprio.o`, `block/blk-throttle.o`, and
    `block/bfq-cgroup.o` have no warning with `W=1` for GCC 13.3.0
    (`gcc (Ubuntu 13.3.0-6ubuntu2~24.04.2) 13.3.0`) or Clang 18.1.3
    (`Ubuntu clang version 18.1.3 (1ubuntu1)`), with generic KASAN and
    lockdep. The warning count is 0 for each compiler.
  - The series is 131 patches, `0000` through `0156`, including `0154`. Each applied
    with `patch -Np1 -F0`. No hunk was rejected and no hunk applied
    with fuzz. The unique-context check printed nothing.
  - The author's single-CPU `t/io_uring` 4K random reads on NVMe are
    not this guest. The IOPS change is hardware-only. `rios=32` is the
    `dd` count on both kernels, not a rate. This guest leaves BFQ,
    blk-throttle, and UFQ unexercised. An independent stress guest,
    4 vCPUs under TCG with generic KASAN and lockdep, exercised BFQ,
    UFQ, `io.max`, controller switching, and cgroup removal under I/O.
    The patched boots reported no KASAN fault, no lockdep warning, and
    no RCU warning, and `debug_locks` stayed 1. After that stress, some
    io cgroup states were still dying 43 s later: 6 without this patch
    and 2 with it. Another boot with this patch still had 6 after 3 s.
    That is a BFQ reference leak that plain 7.4 also has: the same
    stress left 5 there. This patch neither causes nor changes it, and
    `0160`, which shipped in 7.4-23, fixes it. The shipping
    config leaves KASAN and lockdep off. The measured boots used TCG,
    not KVM. `ci/blk-cgroup-fast-path` runs that guest. The carried
    commit message shortens the three upstream commit messages into one.
    Drop `0154` when the base kernel has f35d17334448, a1d4406472c2,
    and f3fa588da2a2.

- `0155` takes a memory cgroup offline without aging its parent. It is
  Chris Mason's `9104a488e4d1` ("mm/mglru: reparent without aging the
  parent memcg"), which Linux 7.4 does not contain. Only
  `include/linux/mmzone.h`, `mm/memcontrol.c`, and `mm/vmscan.c` change,
  and the patch only removes code. The hunks apply on top of `0097` with
  no offset and fuzz 0, and `0097` is unchanged. Nothing between `0097`
  and `0155` edits the functions it removes. `memcg_reparent_objcgs()`
  runs under `cgroup_mutex`. It called `max_lru_gen_memcg()` to age the
  parent until it had every generation, took the LRU locks, and started
  over when reclaim had dropped an empty old generation in between.
  Nothing bounded that, so steady reclaim from the parent kept the
  offlining and every other cgroup operation waiting. The aging is not
  needed, because all generations are spliced, and the evictable size
  counts all of them.
  - Upstream's hunk for `lru_gen_imbalanced()` is left out. That function
    came with `495ddffaf940`, which neither Linux 7.4 nor this series has.
    A backport of `495ddffaf940` needs that hunk. The removed lines differ
    from upstream. The rebase onto `0097` uses `get_lruvec()`, and
    `try_to_inc_max_seq_nowalk()` does not reset `mm_state->head` or
    `mm_state->tail`. The Cc list of the commit message is left out.
  - One QEMU TCG boot of each kernel, `qemu64,-hypervisor` with
    `thread=multi` and no KVM, 16 vCPUs, 2 GiB, generic KASAN with stack
    instrumentation and lockdep. This machine has no `/dev/kvm`. 24 tasks
    write to `memory.reclaim` of the parent without a pause while a writer
    keeps the page cache of the parent dirty on a `null_blk` disk that
    takes 500 ms for each request. Five children are removed one after the
    other, and an offlining that takes 60 seconds counts as stalled. Both
    kernels print `uname -rv` as `7.4.0 #2 SMP PREEMPT_DYNAMIC Sun, 28 Dec
    2025 00:00:00 +0000`.
  - Without this patch the result was
    `mglru-reparent: result rounds=5 stalled=4 limit_ms=60000 max_offline_ms=60024 max_age_calls=752 age_calls=3165 max_other_cgroup_ms=59398 max_after_reclaim_stopped_ms=452 scanned_pages=4388353 other_cgroup_calls=556 file_left=0`.
    Four of the five offlinings did not end before the reclaim was
    stopped, and each ended within 452 ms after that. The other one took
    18864 ms. Another cgroup operation waited up to 59398 ms. The kernel
    printed 13 reports of a task blocked for more than 30 seconds.
  - With this patch the result was
    `mglru-reparent: result rounds=5 stalled=0 limit_ms=60000 max_offline_ms=997 max_age_calls=0 age_calls=0 max_other_cgroup_ms=404 max_after_reclaim_stopped_ms=0 scanned_pages=245151 other_cgroup_calls=408 file_left=0`.
    Each offlining ended in 780 to 997 ms under the same reclaim, and no
    hung task was reported. Neither guest reported a KASAN fault or a
    lockdep warning, and `debug_locks` stayed 1. `file_left=0` says that
    reclaim reached the file pages of the removed cgroups in both.
  - The times are from TCG with KASAN and lockdep and say nothing about
    the time on hardware. The shipping config leaves KASAN and lockdep
    off. The guest hides the hypervisor bit, because x86 otherwise
    replaces its queued spinlocks with unfair ones. How often the
    unpatched kernel stalls depends on timing and may not reproduce
    with `highres=off`, so the load does not stall every configuration.
    Under `thread=multi`, TCG can hit an early-boot `Oops: int3` in
    `set_next_task_fair()` before `/init`, where the kernel patches a
    jump label. `run.sh` boots again after that oops only, at most
    twice, and prints that it did. Neither recorded boot needed that.
  - `mm/vmscan.o` and `mm/memcontrol.o` have no warning with `W=1` for GCC
    13.3.0 or Clang 18.1.3, with the multi-gen LRU and without it.
    `mm/vmscan.o` has none without `CONFIG_MEMCG` either. The series of
    131 patches, `0000` through `0156`, replays with `patch -Np1 -F0` and
    unique context. `ci/mglru-reparent` runs that guest. Drop the patch
    when the base kernel has 9104a488e4d1.

- `0156` makes bulk allocation and compaction capture honour
  `vm.defrag_mode`. It is Kiryl Shutsemau's
  `5ae57815ad6ba24d5d58cbfafa5ddafbd3a95f97` ("mm: page_alloc: add
  no_partial_pageblock_steal()"), Vlastimil Babka's
  `b8513191ac65f05a2057e225d8752b462a131a4e` ("mm, page_alloc: honour
  defrag_mode in the bulk allocation"), Kiryl Shutsemau's
  `b26df3e3a1eef1d5309e4eaa0fcc67e5e3ba4ec2` ("mm: page_alloc: make
  compaction_capture() honour ALLOC_NOFRAGMENT"), Qi Wu's
  `bc809e1ce98cfd7c7f6108118d5e5c515d3fd406` ("mm: page_alloc: do not
  capture HIGHATOMIC pages"), and Kiryl Shutsemau's
  `8bfa2f344e0bb4567eab4d5fe0496d5f10f73d6a` ("mm: page_alloc: convert
  a whole block taken by compaction_capture()"). Linux 7.4 contains
  none of them. `mm/internal.h`, `mm/page_alloc.c`, and
  `mm/page_alloc.h` change. `mm/compaction.c` does not.
  `int defrag_mode` stays uninitialized, so the sysctl still comes up
  0, and nothing in the patch assigns it. At 0 the patch still changes
  four things. `alloc_pages_bulk_noprof()` calls
  `alloc_flags_nofragment()`. A bulk request whose preferred zone is
  `ZONE_NORMAL` gets `ALLOC_NOFRAGMENT` when DMA32 is populated below
  it. On one node DMA32 is assumed populated, so a `GFP_KERNEL` bulk
  allocation gets the flag once RAM is above 4 GiB. A bulk request
  that may wake kswapd gets `ALLOC_KSWAPD`. `compaction_capture()`
  refuses `MIGRATE_HIGHATOMIC` and converts a whole block it takes
  from another migratetype. Those two are not gated on the sysctl. It
  also refuses a partial foreign pageblock when
  `no_partial_pageblock_steal()` is true, and that refusal is gated:
  the slow path sets `ALLOC_NOFRAGMENT` under `defrag_mode`. A DMA32
  request does not get `ALLOC_NOFRAGMENT` from the Normal-zone
  heuristic while the sysctl is 0. `__rmqueue_claim()` uses the same
  helper. Two hunks of `5ae57815ad6b` do not apply:
  `__zone_watermark_ok_mt()` and the `ALLOC_NOFRAGMENT` continue in
  `__compact_finished()` are not in 7.4. 7.4 also lacks `bfbc73f7588a`
  and `c0b1c272333d`, the migratetype-aware watermark work behind
  those hunks, so `__compact_finished()` can still report success on
  a partial foreign block that capture and the freelists refuse. The
  mismatch predates this patch and is an efficiency matter.
  `change_pageblock_range()` is static and defined below
  `compaction_capture()`, so the patch forward-declares it. `0083`
  edits `__free_pages_prepare()` only in `mm/page_alloc.c` and is left
  as it is.
  - One QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and
    no KVM, 2 vCPUs, 2 GiB, generic KASAN with stack instrumentation
    and lockdep. QEMU is 8.2.2. This machine has no `/dev/kvm`. The
    guest has no memory above 4 GiB, so the populated zone is DMA32
    and `ZONE_NORMAL` is empty. `pageblock_order` was 9.
    `/proc/defrag-mode-probe` is added by
    `ci/defrag-mode/probe.hook.patch` and is not part of the series.
    The probe asks `alloc_pages_bulk_noprof()` for 4 pages with
    `GFP_KERNEL|__GFP_DMA32`, once with the sysctl at 0 and once at 1.
    It then calls `compaction_capture()` for an order-0 reclaimable
    page, an order-0 HIGHATOMIC page, and a whole pageblock that it
    first marks unmovable and asks to capture as movable. On the
    patched kernel the probe passes `ALLOC_NOFRAGMENT` into
    `capture_control`. The unpatched `uname -rv` was
    `7.4.0 #1 SMP PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00 +0000`.
  - Without this patch the result was
    `defrag-mode: result kernel=old sysctl_default=0 sysctl_on=1 sysctl_off=0 sysctl_reject=1 restored=0 initial=0 seen_off=1 flags_off=0x1 bulk_off=0 seen_on=1 flags_on=0x1 bulk_on=0 partial=1 highatomic=1 block_alloc=1 block_capture=1 converted=0 block_order=9 grouped=1 nof_mask=0x100 enabled=1`.
    The bulk path never called `alloc_flags_nofragment()`, so the
    flags stayed `0x1` with the sysctl at 0 and at 1. `bulk_on=0`.
    Capture took the partial foreign page (`partial=1`), took the
    HIGHATOMIC page (`highatomic=1`), and did not convert the block
    (`converted=0`).
  - With this patch the `uname -rv` was
    `7.4.0 #2 SMP PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00 +0000`.
    The result was
    `defrag-mode: result kernel=new sysctl_default=0 sysctl_on=1 sysctl_off=0 sysctl_reject=1 restored=0 initial=0 seen_off=1 flags_off=0x801 bulk_off=0 seen_on=1 flags_on=0x901 bulk_on=1 partial=0 highatomic=0 block_alloc=1 block_capture=1 converted=1 block_order=9 grouped=1 nof_mask=0x100 enabled=1`.
    `0x800` is `ALLOC_KSWAPD`, which the helper copies from
    `GFP_KERNEL` even while the sysctl is 0, so `flags_off` is
    `0x801` instead of `0x1`. This guest has 2 GiB and an empty
    `ZONE_NORMAL`, so `bulk_off=0` and `ALLOC_NOFRAGMENT` stays clear
    on the DMA32 request. With the sysctl at 1 the flags are `0x901`
    and `bulk_on=1`. Above 4 GiB a `GFP_KERNEL` bulk allocation gets
    `ALLOC_NOFRAGMENT` while the sysctl is still 0. An audit of this
    harness on a 6 GiB guest, with the probe asking for `GFP_KERNEL`
    instead of `GFP_KERNEL|__GFP_DMA32`, measured `flags_off=0x901`
    and `bulk_off=1` with the patch, and `flags_off=0x1` and
    `bulk_off=0` without it. That audit measured `flags_on=0x901` and
    `bulk_on=1` with the patch, and `flags_on=0x1` and `bulk_on=0`
    without it. Capture refused the partial page (`partial=0`),
    refused HIGHATOMIC (`highatomic=0`), and converted the whole
    block (`converted=1`). `grouped=1`, so mobility grouping was on.
  - Both guests booted with the sysctl at 0, accepted a write of 1
    and a write of 0, rejected a write of 2 and left the value at 0,
    and restored 0 after the probe. Neither guest reported a KASAN
    fault or a lockdep warning. `debug_locks` stayed 1, and the init
    check count was 0. Both logs printed
    `KernelAddressSanitizer initialized (generic)`.
    `mm/page_alloc.o` and `mm/compaction.o` have no warning with
    `W=1` for GCC 13.3.0 (`gcc (Ubuntu 13.3.0-6ubuntu2~24.04.2) 13.3.0`)
    or Clang 18.1.3 (`Ubuntu clang version 18.1.3 (1ubuntu1)`), with
    generic KASAN and lockdep. The series is 131 patches and replays
    with `patch -Np1 -F0`, with no fuzz and no ambiguous context.
    The shipping config leaves KASAN and lockdep off. The measured
    boots used TCG, not KVM, and 2 GiB of RAM, so they do not show the
    Normal-zone flag. The guest did not exhaust the per-cpu lists, and
    did not call `compaction_capture()` while the sysctl stayed 0. The
    HIGHATOMIC refusal and the whole-block conversion do not read the
    sysctl. Drop the patch when the base kernel has all five commits.

- `rgx1gen11.config` selects LZ4 for the hibernation image. The base
  `config.x86_64` keeps `CONFIG_HIBERNATION_COMP_LZO=y`,
  `# CONFIG_HIBERNATION_COMP_LZ4 is not set`, and
  `CONFIG_HIBERNATION_DEF_COMP="lzo"`. The X1 overlay sets
  `CONFIG_HIBERNATION_COMP_LZ4=y`, clears the LZO choice, and sets
  `CONFIG_HIBERNATION_DEF_COMP="lz4"`. `CONFIG_CRYPTO_LZ4=y` is already
  set in the base, and `CONFIG_CRYPTO_LZO=y` stays set because
  hibernation selects it. The compressor string has no Kconfig prompt,
  so `olddefconfig` follows the choice and rewrites a stale `lzo`
  string. `rglat5340`, `rgSURFLat`, `rgam5terra`, `generic`, and
  `warp-guest` do not mention the choice, so they stay on LZO.
  There is no new patch. Nothing in the series edits `kernel/power`.
  `rgx1gen11-hibernate-image-size` still writes 8 GiB. An image that
  does not fit fails hibernation.
  `ci/hibernate-comp-lz4` checks the resolved choice and boots
  `test_resume`.

- One QEMU TCG boot of each kernel, `qemu64` with `thread=multi`,
  2 vCPUs, 1 GiB, and a 2 GiB virtio swap. The guest is
  `x86_64_defconfig` plus the compressor lines the profile resolves
  to, not the full laptop image. The initrd runs `mkswap`, `swapon`,
  and `test_resume`. It does not write the compressor parameter.
  Both images printed
  `7.4.0 #1 SMP PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00 +0000`.

- With LZO the guest printed `hibernate-comp: parameter lzo`,
  `PM: Using 1 thread(s) for lzo compression`, and
  `PM: Using 1 thread(s) for lzo decompression`.
  The image was 13502 pages. The kernel printed
  `PM: hibernation: Wrote 54008 kbytes in 0.80 seconds (67.51 MB/s)`,
  `PM: Image size after compression: 19753 kbytes`, and
  `PM: hibernation: Read 54008 kbytes in 0.66 seconds (81.83 MB/s)`.

- With LZ4 the guest printed `hibernate-comp: parameter lz4`,
  `PM: Using 1 thread(s) for lz4 compression`, and
  `PM: Using 1 thread(s) for lz4 decompression`.
  The image was 13473 pages. The kernel printed
  `PM: hibernation: Wrote 53892 kbytes in 0.56 seconds (96.23 MB/s)`,
  `PM: Image size after compression: 20866 kbytes`, and
  `PM: hibernation: Read 53892 kbytes in 0.67 seconds (80.43 MB/s)`.

- Both guests printed `hibernate-comp: state_rc=0` and
  `hibernate-comp: init 0 checks failed`. Neither log has an Oops,
  a BUG, or a panic. The page counts differ, so these times stay
  with this pair. Repeated boots of the same guests did not keep
  the write or read direction. One TCG boot does not measure resume
  on the X1 disk or firmware. Speed on the X1 is unmeasured. The
  compressed image was larger with LZ4.

## 7.4-21 - 2026-12-30

- `0147` clears `got_idle_tick` when `tick_nohz_idle_enter()` starts a
  dynticks idle period. It is Marco Crivellari's `beac82621024`
  ("tick/nohz: Reset got_idle_tick when entering dynticks idle"), which
  Linux 7.4 does not contain. Only `kernel/time/tick-sched.c` changes.
  The hunk applies at line 1243 with no offset, on top of `0116`.
  Upstream's hunk header is line 1237, and this tree refreshes it to
  1243. `0116` is unchanged. Nothing else in `0000` through `0146` edits
  `tick-sched.c`. A tick after the last `tick_nohz_idle_got_tick()` and
  before `tick_nohz_idle_exit()` leaves the flag set, so the next
  dynticks period looks already ended. `tick_nohz_idle_exit()` does not
  clear the flag. The clear now runs on entry, after the `TS_FLAG_INIDLE`
  early return, and it is a plain store. This tree does not use
  `WRITE_ONCE` for the flag.
  - One QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and
    no KVM, 2 vCPUs, 2 GiB, generic KASAN with stack instrumentation
    and lockdep. This machine has no `/dev/kvm`. The guest keeps CPU 0
    in a busy loop so that CPU remains the timekeeper, and reads
    `/proc/nohz-reset-got-idle-tick` on CPU 1. That file is added by
    `ci/nohz-reset-got-idle-tick/probe.hook.patch` and is not part of
    the series. The probe calls `tick_nohz_idle_enter()`, then
    `tick_sched_do_timer()` so the idle tick sets the flag, then
    `tick_nohz_idle_exit()`, then `tick_nohz_idle_enter()` again. It
    does not wait for the timer IRQ, and it does not run on the
    timekeeper, so this call does not take `jiffies_lock` unless
    jiffies have stalled. `tick_sched_do_timer()` can still take it
    through `tick_limited_update_jiffies64()` in that case. `why=0`,
    `stopped=0`, `skipped=0`, `cpu=1`, and `timer_cpu=0`. The unpatched
    `uname -rv` was
    `7.4.0 #2 SMP PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00 +0000`.
  - Without this patch the result was
    `nohz-reset-got-idle-tick: result kernel=old tick_fired=1 stale=1 before=1 after=1 reported=1 cleared=0 skipped=0 stopped=0 cpu=1 timer_cpu=0 why=0`.
    The guest printed `FAIL stale got_idle_tick remains set` and
    `nohz-reset-got-idle-tick test: 1 checks failed`.
  - With this patch the `uname -rv` was
    `7.4.0 #3 SMP PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00 +0000`.
    The result was
    `nohz-reset-got-idle-tick: result kernel=new tick_fired=1 stale=1 before=1 after=0 reported=0 cleared=1 skipped=0 stopped=0 cpu=1 timer_cpu=0 why=0`.
    The guest printed `ok stale got_idle_tick cleared` and
    `nohz-reset-got-idle-tick test: 0 checks failed`.
    The gate printed `ok: KERNEL=new cleared=1 reported=0`.
  - Both guests printed `KernelAddressSanitizer initialized (generic)`
    and `BORE CPU Scheduler modification 7.0.6 by Masahito Suzuki`.
    Neither guest reported a KASAN fault, a lockdep warning, or a
    kernel panic. `debug_locks` stayed 1. `kernel/time/tick-sched.o`
    has no warning with `W=1` for GCC or Clang, with generic KASAN and
    lockdep, and that object does not include the probe. The shipping
    config leaves KASAN and lockdep off. The measured boots used TCG,
    not KVM. The probe does not exercise the polling-broadcast path or
    a schedule-out race. The same build directory linked the unpatched
    image as `#2` and the patched image as `#3`. The command line was
    `nohzreset.kernel=old` and `nohzreset.kernel=new`.

- `0148` keeps the idle handler uninstalled while cpuidle is paused. It is
  Wondertan's `e70bfb144a97` ("cpuidle: Do not reinstall the idle handler
  while paused"), which Linux 7.4 does not contain. The patch file keeps
  the description of the hang, the Fixes trailer, the Link, and both
  Signed-off-by lines. The carried commit message omits upstream's
  AI-assistant attribution paragraph. Only `drivers/cpuidle/cpuidle.c`
  changes. The carried hunks apply with no offset and fuzz 0.
  Upstream hunks 2 to 4 apply at offset -16 before
  that refresh. Nothing else in the series edits that file. `0016`
  edits `drivers/cpuidle/Kconfig`, `drivers/cpuidle/governors/menu.c`,
  and `drivers/cpuidle/governors/teo.c`. `0017` edits
  `drivers/cpuidle/governors/teo.c`. This patch leaves `teo.c` and the
  cpuidle Kconfig unchanged.
  `cpuidle_pause()` sets `paused` under `cpuidle_lock` before it
  uninstalls the handler. `cpuidle_install_idle_handler()` leaves
  `initialized` clear while that flag is set, so
  `cpuidle_resume_and_unlock()` leaves the handler uninstalled.
  `cpuidle_resume()` clears the flag and installs the handler.
  - One QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and
    no KVM, 2 vCPUs, 2 GiB, generic KASAN with stack instrumentation
    and lockdep. This machine has no `/dev/kvm`. Hibernation stays off.
    The probe calls `cpuidle_pause()`, then `cpuidle_pause_and_lock()`
    and `cpuidle_resume_and_unlock()`, then `cpuidle_pause()` again. The
    guest offlines and onlines CPU 1, then calls `cpuidle_resume()`.
    This QEMU boot registered neither `intel_idle` nor `acpi_idle`, so
    the probe registered a one-state halt driver named `pause-probe`.
    `enabled` was 2 and `fallback` was 1. The SystemIO C2/C3 IPI hang
    is hardware-specific. This guest proves the handler-reinstall
    invariant. The series patch does not add the probe.
  - Both kernels printed `uname -rv` as
    `7.4.0 #1 SMP PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00 +0000`.
    Each image is the first link of its own build directory, so both
    version strings are `#1`. The result line's `kernel=` field is old
    or new. Both logs printed `BORE CPU Scheduler modification 7.0.6`
    and `cpuidle: using governor teo`.
  - Without this patch the result was
    `cpuidle-keep-paused: result kernel=old driver=pause-probe fallback=1 enabled=2 after_pause=0 after_nested=1 after_repause=0 after_hotplug=0 after_resume=1 hotplug_down=0 hotplug_up=0 cpus=2`.
    `after_nested=1` means `cpuidle_resume_and_unlock()` reinstalled the
    handler while cpuidle was still paused.
  - With this patch the result was
    `cpuidle-keep-paused: result kernel=new driver=pause-probe fallback=1 enabled=2 after_pause=0 after_nested=0 after_repause=0 after_hotplug=0 after_resume=1 hotplug_down=0 hotplug_up=0 cpus=2`.
    `after_nested=0` means the handler stayed uninstalled.
    `after_resume=1` means `cpuidle_resume()` installed it.
    `after_pause=0`, `after_repause=0`, and `after_hotplug=0` on both
    kernels. CPU online left the handler uninstalled in this guest.
    The CPU 1 offline and online step yields equal values on both
    kernels, so it does not separate them. `after_nested` is the
    differentiating evidence.
  - Neither guest reported a KASAN fault or a lockdep warning.
    `debug_locks` stayed 1, and the init check count was 0. Both logs
    printed `KernelAddressSanitizer initialized (generic)`.
  - `drivers/cpuidle/cpuidle.o` has no warning with `W=1` for GCC 13.3.0
    or Clang 18.1.3, with generic KASAN and lockdep. The shipping config
    leaves KASAN and lockdep off. The measured boots used TCG, not KVM.
    Drop the patch when the base kernel has e70bfb144a97.

- `0149` keeps the S0ix residency passed to `pm_report_hw_sleep_time()`
  and stops `pmc_core_lpm_latch_mode_write()` from reading an
  uninitialized mode. It is HyeongJun An's
  `a3418c3fe52e16f25953e63524bf63df3f98809e` ("platform/x86/intel/pmc:
  Don't truncate HW sleep time to 32 bits") and Ian Rogers's
  `6af355b5a0125871f0ede905c303b80bfae34d7e` ("platform/x86/intel/pmc:
  Fix mode check in pmc_core_lpm_latch_mode_write()"). Linux 7.4 does
  not contain them. Only `drivers/platform/x86/intel/pmc/core.c`
  changes. The hunks apply with fuzz 0. Nothing else in the series
  edits that file. `pm_report_hw_sleep_time()` already takes a `u64`.
  The caller cast the microsecond delta to `u32`, so a suspend longer
  than 71.6 minutes was reported modulo 2^32 us. Upstream recorded a
  Tiger Lake suspend of 22559 s whose `last_hw_sleep` read 1085 s.
  The LPIT value modulo 2^32 us is 1084 s. The cast is gone. A wrapped
  32-bit counter adds one scaled period. The latch write compared
  `mode` with `m` after `pmc_for_each_mode()`, which leaves `m`
  unassigned when every LPM substate is disabled. It now sets
  `matched` only for an enabled substate. `CONFIG_INTEL_PMC_CORE` is
  `m` on `rgx1gen11`, `rglat5340`, and `rgSURFLat`.
  `linux-rg-s0ix-preflight` reads `slp_s0_residency_usec`. That file
  is not `last_hw_sleep`.
  - Compile check, not a residency check.
    `make W=1 drivers/platform/x86/intel/pmc/core.o` with
    `CONFIG_INTEL_PMC_CORE=m`.
    GCC is `gcc (Ubuntu 13.3.0-6ubuntu2~24.04.1) 13.3.0`.
    Clang is `Ubuntu clang version 18.1.3 (1ubuntu1)`.
    The warning count is 0 for each compiler.
  - Strict replay of 128 patches, `0000` through `0153`, with
    `patch -Np1 -F0`. Each hunk's context is unique. No hunk was
    rejected and no hunk applied with fuzz.
  - A suspend longer than 71.6 minutes is not in this record. QEMU has
    no Intel PCH PMC. Compare `last_hw_sleep` with the LPIT delta on
    `rgx1gen11`, `rglat5340`, or `rgSURFLat`. The latch write with
    every substate disabled was not run on hardware. Drop the patch
    when the base kernel has a3418c3fe52e and 6af355b5a012.

- `0150` holds a runtime PM reference while the link is up. It is Brian
  Norris's `4b1a661697a3` ("r8169: hold runtime PM reference while link
  is up") and `b297340771f7` ("r8169: convert to runtime PM autosuspend
  and drop runtime_idle"), which Linux 7.4 does not contain. The commits
  are `4b1a661697a3255123ab3ab4eea882131c8b1515` and
  `b297340771f71d758b5106dddfdcf7e19a21e6a0`. Only
  `drivers/net/ethernet/realtek/r8169_main.c` changes. That file matches
  the parent of `4b1a661697a3`, so each hunk applies with no offset and
  fuzz 0. Nothing else in the series edits that file. `9d71a9bfd9cb` is
  already in v7.4 and is not in this patch.
  Phylink calls `.mac_link_up()` before `netif_carrier_on()`.
  `rtl8169_runtime_idle()` then saw the carrier down and scheduled a
  suspend for 10 seconds later, which could suspend a live link.
  Upstream found that race by inspection.
  `rtl_mac_link_up()` now calls `pm_runtime_get()`, and
  `rtl_mac_link_down()` calls `pm_runtime_put_autosuspend()`. Phylink
  pairs those calls, including from `phylink_stop()` on close. The get
  and the put are asynchronous, so `rtl8169_runtime_suspend()` does not
  take `rtnl_lock()` on the link path.
  `local_pci_probe()` takes a usage reference before `rtl_init_one()`.
  While DASH is enabled that reference stays, so the device does not
  runtime-suspend. When DASH is off and `pci_dev_run_wake()` is true,
  probe sets a 10 second autosuspend delay and drops the reference with
  `pm_runtime_put_autosuspend()`. `rtl_remove_one()` takes it back with
  `pm_runtime_get_noresume()` and disables autosuspend.
  `pci_device_remove()` drops the probe reference after `remove`.
  Open and close each call `pm_runtime_get_sync()` and
  `pm_runtime_put_autosuspend()`, including the open error paths that
  jump to `out`. The four LED helpers still use
  `pm_runtime_resume_and_get()`, which leaves the counter unchanged on
  failure, and now drop the reference with `pm_runtime_put_autosuspend()`.
  `rtl8169_get_stats64()` still pairs `pm_runtime_get_noresume()` with
  `pm_runtime_put_noidle()`. `rtl8169_runtime_idle()` is removed.
  - The upstream author compile-tested only. Verified here by
    `make W=1 drivers/net/ethernet/realtek/r8169_main.o` with
    `CONFIG_R8169=m`. GCC was `gcc (Ubuntu 13.3.0-6ubuntu2~24.04.1) 13.3.0`
    and reported 0 warnings. Clang was `Ubuntu clang version 18.1.3 (1ubuntu1)`
    and reported 0 warnings. The series of 128 patches replays with
    `patch -Np1 -F0` and `scripts/linux-rg-reject-audit.py --unique`.
  - A live check, with the cable in, that `power/runtime_status` stays
    active and the link does not drop after 10 seconds, and with the
    cable out, that the device autosuspends, needs a physical RTL8125
    and its PHY on `rgam5terra`, with `power/control` set to `auto`.
    PCI leaves `power/control` at `on`. QEMU does not emulate that PHY.
  - Drop the patch when the base kernel has 4b1a661697a3 and b297340771f7.

- `0151` updates the ThinkPad `charge_stop` cache only after the EC
  accepts the write, and defaults that cache to 100 when `GET_STOP` is
  missing. It is Tom Hu's `9922b7609948781556189d6494508823de6b0fb2`
  ("platform/x86: thinkpad_acpi: Update charge_stop only after it was
  applied") and `8ccaa116651bd33e0ec9a80cf41ad753e39dfa04`
  ("platform/x86: thinkpad_acpi: Default charge_stop to 100 when
  unsupported"), which Linux 7.4 does not contain. Only
  `drivers/platform/x86/lenovo/thinkpad_acpi.c` changes. The probe hunk
  applies at line 9698 and the store hunk at line 9847, with fuzz 0.
  Nothing else in the series edits that file. The procfs and hotkey-lock
  rewrite is not included. The store used to set `charge_stop` before
  `tpacpi_battery_set()` and return `-EINVAL` on failure, so a failed
  EC write left the cache ahead of the hardware. A later `charge_start`
  write was checked against a stop the EC had not accepted. The cache
  is now written after a successful call, and failure returns `-ENODEV`.
  A requested stop of 100 is still sent to the EC as 0. A missing
  `GET_STOP` left the cached stop at 0 after the probe memset, which
  rejects every `charge_start` above 0. The probe now sets the cached
  stop to 100 first. A successful `GET_STOP` overwrites that default.
  `GET_STOP` on the ThinkPad X1 Carbon Gen 11 (`rgx1gen11`) was not
  read from that EC. When the firmware provides `GET_STOP`, the probe
  overwrites the default, and the cache-after-success change is the
  one that changes that machine.
  `charge_control_end_threshold` is the sysfs name of the stop threshold.
  - The series is 128 patches, `0000` through `0153`,
    including `0149` and `0151`. Each applies with `patch -Np1 -F0`.
    On the tree after `0146`,
    `scripts/linux-rg-reject-audit.py --unique` reports no ambiguous
    hunk in this patch.
  - `drivers/platform/x86/lenovo/thinkpad_acpi.o` was built with
    `make W=1` and `CONFIG_THINKPAD_ACPI=m` on the patched Linux 7.4
    tree. The base config is x86 defconfig, which sets
    `CONFIG_WERROR=y`.
    GCC is `gcc (Ubuntu 13.3.0-6ubuntu2~24.04.1) 13.3.0`.
    Clang is `Ubuntu clang version 18.1.3 (1ubuntu1)`.
    The GCC log has 0 warnings. The Clang log has 0 warnings.
  - A live read and write of `charge_control_end_threshold` needs the
    ThinkPad EC HKEY firmware (`rgx1gen11`). This record does not
    include that read or write. Drop the patch when the base kernel
    has 9922b7609948 and 8ccaa116651b.

- `0152` restores Intel RAPL package power limits after hibernation. It is
  Sebastien WALD's `a41dba949a2e` ("powercap: intel_rapl: Restore power
  limits after hibernation"), which Linux 7.4 does not contain. The patch
  file keeps that commit's message and its Fixes, Acked-by, Link, and
  Signed-off-by trailers. Only `drivers/powercap/intel_rapl_common.c`
  changes. The hunk applies at line 1878 with fuzz 0 and no offset.
  Nothing else in the series edits that file. `rapl_pm_callback()` saves
  the limits on `PM_SUSPEND_PREPARE` and restores them on
  `PM_POST_SUSPEND`. Hibernation boots through firmware again, which puts
  the default PL2 back. thermald does not rewrite a target it still
  considers current. `PM_HIBERNATION_PREPARE` and `PM_POST_HIBERNATION`
  now save and restore the same way. The saved values are in the
  hibernation image. This patch does not include `3ffbc4daece4`.
  - `drivers/powercap/intel_rapl_common.o` is compile-verified with
    `make W=1` on the patched Linux 7.4 tree. `CONFIG_INTEL_RAPL=m`
    selects `CONFIG_INTEL_RAPL_CORE=m`, and that symbol builds the
    object. Linux 7.4 has no `CONFIG_INTEL_RAPL_COMMON` symbol, so that
    name does not remain in `.config`. The measured lines were
    `CONFIG_POWERCAP=y`, `CONFIG_INTEL_RAPL_CORE=m`, and
    `CONFIG_INTEL_RAPL=m`. `CONFIG_WERROR=y` came from defconfig.
  - GCC 13.3.0 (`gcc (Ubuntu 13.3.0-6ubuntu2~24.04.1) 13.3.0`) reported
    0 warnings. Clang 18.1.3 (`Ubuntu clang version 18.1.3 (1ubuntu1)`)
    reported 0 warnings. Both compiler commands defined
    `KBUILD_EXTRA_WARN1`. Each `W=1` log was 18 lines and contained no
    `warning:` line and no `error:` line. The build exited 0.
  - The series is strict-replay verified. It is 128 patches, `0000`
    through `0153`, including `0149`. Each patch applied with
    `patch -Np1 -F0`, and `scripts/linux-rg-reject-audit.py --unique`
    printed nothing. `scripts/linux-rg-reject-audit` also printed nothing.
  - Live PL1/PL2 persistence across hibernation was not measured. It
    needs physical Intel laptop hardware (`rgx1gen11`, `rglat5340`,
    `rgSURFLat`). QEMU has no RAPL MSRs that firmware reprograms. Drop
    the patch when the base kernel has a41dba949a2e.

- `0153` ignores an empty ACPI `_CST` table and adds `prefer_cst`, which
  tries `_CST` before `_LPI`. It is Rafael J. Wysocki's `61f0ab20b98e`
  ("intel_idle: Disregard ACPI _CST evaluation returning no states") and
  `1d7b1029b36f` ("intel_idle: Allow ACPI _CST to be preferred to ACPI
  _LPI"). Linux 7.4 contains neither. Only `drivers/idle/intel_idle.c`
  and `Documentation/admin-guide/pm/intel_idle.rst` change. The hunks
  apply with no edit. Nothing else in the series edits those files.
  `prefer_cst` is a static bool and defaults off.
  `acpi_processor_evaluate_cst()` can return success with a count of 0.
  That count is ignored. The boot order stays `_LPI` and then `_CST`
  unless the parameter is set. One QEMU TCG boot of each kernel,
  `Skylake-Client` with `monitor=on`, 2 vCPUs, 2 GiB, generic KASAN with
  stack instrumentation and lockdep. This machine has no `/dev/kvm`.
  Stock QEMU 8.2.2 reports CPUID leaf 5 EDX as 0, and `intel_idle` then
  returns `-ENODEV`. The guest uses QEMU 8.2.2 with leaf 5 EDX set to
  `0x10` when it was 0, one substate in the C1 nibble, and with MWAIT
  ECX bit 0 accepted. Family 6 model 94. The cpuidle driver is
  `intel_idle`. The idle states are `POLL`, `C1`, and `C1E`. The
  unpatched `uname -rv` was `7.4.0 #1 SMP PREEMPT_DYNAMIC Sun, 28 Dec
  2025 00:00:00 +0000`. Without this patch the result was
  `intel-idle-cst: result kernel=old driver=intel_idle model=94 prefer_present=0 prefer_cst=missing`.
  The `prefer_cst` file was absent. The patched `uname -rv` was
  `7.4.0 #2 SMP PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00 +0000`. With
  this patch the result was
  `intel-idle-cst: result kernel=new driver=intel_idle model=94 prefer_present=1 prefer_cst=N`.
  The file read `N`. Neither guest reported a KASAN fault or a lockdep
  warning, and `debug_locks` stayed 1. The init check count was 0.
  `drivers/idle/intel_idle.o` has no warning with `W=1` for GCC 13.3.0
  or Clang 18.1.3, with generic KASAN and lockdep. An empty ACPI `_CST`
  table is not what this guest produces. Skylake uses the native table,
  so the empty-count path is not called. The measured boots used TCG,
  not KVM. The shipping config leaves KASAN and lockdep off. The
  carried commit message combines and rewrites the two upstream commit
  messages, `61f0ab20b98e` and `1d7b1029b36f`. The Skylake guest checks
  that the parameter is present and reads `prefer_cst=N`. An empty
  `_CST` and switching with `prefer_cst=1` were verified in audit boots
  that supplied a custom ACPI table. Drop the patch when the base
  kernel has `61f0ab20b98e` and `1d7b1029b36f`.

## 7.4-20 - 2026-12-30

- `0139` stops `inet_csk_find_open_port()` from rounding an odd-sized
  port range down to an even length. It is Florin Badita-Nistor's
  `c7d11f97e8a2` ("tcp: avoid false bind exhaustion with odd-sized port
  ranges"), which Linux 7.4 does not contain. Only
  `net/ipv4/inet_connection_sock.c` changes. The hunk applies at line
  343 with no edit. Nothing else in the series edits that file. A
  `bind()` to port 0 used to miss a free port in a three-port
  `ip_local_port_range` and return `EADDRINUSE`. The scan now keeps the
  full length. `__inet_hash_connect()` still rounds a namespace-wide
  range, so `connect()` can still miss a port.
  `51-linux-rg-net-rgam5terra.conf` sets `ip_local_port_step_width` to
  100. That sysctl covers `connect()`. This patch fixes `bind()`.
  - One QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and
    no KVM, 2 vCPUs, 2 GiB, generic KASAN with stack instrumentation
    and lockdep. The guest sets `ip_local_port_range` to 40000 40002,
    holds 40000 and 40001, checks that an explicit bind to 40002
    succeeds, then binds a third TCP socket to port 0. The same
    sequence runs for IPv4 and for an `IPV6_V6ONLY` IPv6 socket.
    `ip_autobind_reuse` stayed 0. The unpatched `uname -rv` was
    `7.4.0 #1 SMP PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00 +0000`.
  - Without this patch the IPv4 result was
    `tcp-bind-odd-port: result kernel=old family=4 range_lo=40000 range_hi=40002 hold0=0 hold1=0 explicit=0 explicit_errno=0 bind0=-1 bind0_errno=98 port=0`.
    The IPv6 result was
    `tcp-bind-odd-port: result kernel=old family=6 range_lo=40000 range_hi=40002 hold0=0 hold1=0 explicit=0 explicit_errno=0 bind0=-1 bind0_errno=98 port=0`.
    `bind()` to port 0 returned `EADDRINUSE` (errno 98). The explicit
    bind to 40002 returned 0 on both families.
  - With this patch the `uname -rv` was
    `7.4.0 #2 SMP PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00 +0000`.
    The IPv4 result was
    `tcp-bind-odd-port: result kernel=new family=4 range_lo=40000 range_hi=40002 hold0=0 hold1=0 explicit=0 explicit_errno=0 bind0=0 bind0_errno=0 port=40002`.
    The IPv6 result was
    `tcp-bind-odd-port: result kernel=new family=6 range_lo=40000 range_hi=40002 hold0=0 hold1=0 explicit=0 explicit_errno=0 bind0=0 bind0_errno=0 port=40002`.
    The port 0 bind took 40002 on both families.
  - Both guests printed
    `ip_local_port_range: prefer different parity for start/end values.`
    40000 and 40002 are both even, and that line is the sysctl note for
    same-parity endpoints. Neither guest reported a KASAN fault or a
    lockdep warning. `debug_locks` stayed 1, and the init check count
    was 0. Both logs printed `KernelAddressSanitizer initialized (generic)`.
  - `net/ipv4/inet_connection_sock.o` has no warning with `W=1` for GCC
    or Clang, with generic KASAN and lockdep. The guest is the initial
    network namespace and `SOCK_STREAM` only. `CONFIG_MPTCP` is off, so
    MPTCP is not measured. The shipping config leaves KASAN and lockdep
    off. The measured boots used TCG, not KVM. Drop the patch when the
    base kernel has c7d11f97e8a2.

- `0140` keeps the last byte of a PSI trigger write. It is Christian
  Brauner's `62be324b54e4` ("sched/psi: don't drop the last byte of a
  trigger write"), which Linux 7.4 does not contain. Only
  `kernel/sched/psi.c` changes. The hunk is 7 lines later than upstream
  and applies with no edit. `0088` edits `kernel/sched/psi.c`, adding a
  tracepoint include, a trace in `psi_avgs_work`, and
  `cgroup->psi->cgroup_id = cgroup_id(cgroup)` in `psi_cgroup_alloc()`.
  It does not edit `psi_write()`. This patch does not edit
  `include/linux/psi_types.h`.
  `psi_write()` copied at most 32 bytes and stored a NUL in the last
  copied byte. A write of `some 5000000 10000000` is 21 bytes and has
  no newline. The last byte became NUL, so the window parsed as
  1000000. The threshold 5000000 is larger than that window, and the
  write returned `-EINVAL`. The parser now copies at most 31 bytes and
  stores the NUL after them. A write returns the caller's byte count.
  The newline form is those 21 bytes plus a newline, 22 bytes, on a
  second open.
  - One QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and
    no KVM, 2 vCPUs, 2 GiB, generic KASAN with stack instrumentation
    and lockdep. `CONFIG_PSI=y` and PSI is not default-disabled. The
    command line sets `sysctl.kernel.hung_task_timeout_secs=600`. This
    machine has no `/dev/kvm`. `uname` prints 7.4.0. The log prints
    `BORE CPU Scheduler modification 7.0.6`.
  - The unpatched `uname -rv` was `7.4.0 #1 SMP PREEMPT_DYNAMIC Sun, 28
    Dec 2025 00:00:00 +0000`. Without this patch the result was
    `psi-trigger: result kernel=old bare_len=21 bare=-1 bare_errno=22 nl_len=22 nl=22 nl_errno=0`.
  - The patched `uname -rv` was `7.4.0 #2 SMP PREEMPT_DYNAMIC Sun, 28
    Dec 2025 00:00:00 +0000`. With this patch the result was
    `psi-trigger: result kernel=new bare_len=21 bare=21 bare_errno=0 nl_len=22 nl=22 nl_errno=0`.
  - Neither guest reported a KASAN fault or a lockdep warning.
    `debug_locks` stayed 1, and the init check count was 0.
    `kernel/sched/psi.o` has no warning with `W=1` for GCC or Clang,
    with generic KASAN and lockdep. `psi.c` is included by
    `build_utility.c`, so that `W=1` command sets
    `KASAN_SANITIZE_psi.o=y`. The booted image instruments the same file
    through `build_utility.o`.
  - The guest does not measure a window above 10000000, a zero
    threshold, or a second trigger on the same file descriptor. It is
    not a timing test. The shipping config leaves KASAN and lockdep
    off. Drop the patch when the base kernel has 62be324b54e4.

- `0141` caps a direct read at the last block of the file. It is Zizhi Wo's
  `7e51399bf330` ("iomap: cap DIO reads at the last block of the file"),
  which Linux 7.4 does not contain. Only `fs/iomap/direct-io.c` changes.
  The hunk applies at line 749, 9 lines later than upstream, with fuzz 0.
  Nothing else in the series edits that file. `__iomap_dio_rw()` rejects a
  read that starts at or past EOF and then keeps the caller's full length,
  so a hole past the last block is zero-filled into the caller buffer with
  `iov_iter_zero()` and the iterator is reverted afterwards. Those bytes
  are not part of the returned count. If that page is not writable, a
  caller that does not pass `IOMAP_DIO_PARTIAL` gets `-EFAULT` and loses
  the short read. The length is now
  `round_up(i_size, i_blocksize) - pos`. btrfs calls `iomap_dio_rw()` from
  `btrfs_dio_read()` with `IOMAP_DIO_PARTIAL | IOMAP_DIO_FSBLOCK_ALIGNED`.
  XFS calls `iomap_dio_rw()` with no partial flag when a direct read
  crosses `i_size`, after `iomap_dio_read_simple()` returns `-ENOTBLK`.
  This guest mounts btrfs and does not mount XFS.
  - One QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no
    KVM, 2 vCPUs, 2 GiB, virtio-blk, crc32c, generic KASAN and lockdep.
    `uname -r` printed 7.4.0. The unpatched version line was
    `#1 SMP PREEMPT_DYNAMIC Wed Dec 30 04:53:40 UTC 2026`. The patched
    version line was `#2 SMP PREEMPT_DYNAMIC Wed Dec 30 04:55:53 UTC 2026`.
    The file is 8192 bytes. `pread` at offset 4096 asks for 8192. The
    second page of that buffer is `PROT_NONE`. A second `pread` uses two
    writable pages. The first byte of its second page is filled with
    `0xee` (238) before the read.
  - Without this patch the result was
    `iomap-dio-past-eof: result fault_ret=4096 fault_errno=0 fault_match=1 fault_head=90 good_ret=4096 good_errno=0 good_match=1 good_tail=0 file_size=8192 read_off=4096 read_len=8192`.
    The first byte of the page past the returned count was 0.
  - With this patch the result was
    `iomap-dio-past-eof: result fault_ret=4096 fault_errno=0 fault_match=1 fault_head=90 good_ret=4096 good_errno=0 good_match=1 good_tail=238 file_size=8192 read_off=4096 read_len=8192`.
    That byte stayed 238.
  - The `PROT_NONE` read returned 4096 on both kernels, and those bytes
    matched the file. `fault_head=90` is file byte `0x5a` at offset 4096.
    btrfs passes `IOMAP_DIO_PARTIAL`, so that read does not return
    `EFAULT` on either kernel. On a filesystem that calls `iomap_dio_rw()`
    without `IOMAP_DIO_PARTIAL`, the same zero-fill returns `EFAULT` and
    the short read is lost. XFS takes that path when a direct read
    crosses `i_size`. This guest does not mount XFS.
  - Neither guest reported a KASAN fault or a lockdep warning.
    `debug_locks` stayed 1, and the init check count was 0. The file size
    is a multiple of the 4096-byte block. One boot of each kernel. The
    host has no KVM device, so both boots used TCG. A TCG time is not a
    time on a machine. The probe records the first byte of the page past
    the returned count. `fs/iomap/direct-io.o` has no warning with `W=1`
    for GCC or Clang, with generic KASAN and lockdep. Drop `0141` when
    the base kernel has 7e51399bf330.

- `0142` rejects `KVM_SET_BOOT_CPU_ID` when the id is `max_vcpu_ids`.
  It is Dmytro Maluka's `c36d436e7335` ("KVM: x86: Fix off-by-one in
  max_vcpu_ids bounds checks"), which Linux 7.4 does not contain. Only
  `arch/x86/kvm/x86.c` changes. Both hunks apply at an offset of 24
  lines, with fuzz 0, on top of `0051`, `0062`, and `0137`. Those three
  edit other functions in `arch/x86/kvm/x86.c`. `0051` hides the host
  wall clock. `0062` hides steal time. `0137` validates
  `KVM_SET_VCPU_EVENTS`. This patch does not edit `virt/kvm/kvm_main.c`
  or `arch/x86/kvm/regs.c`.
  - `max_vcpu_ids` and `KVM_CAP_MAX_VCPU_ID` are exclusive. The highest
    legal vCPU id is `max_vcpu_ids` minus one. `KVM_SET_BOOT_CPU_ID`
    compared the id with `>` against `KVM_MAX_VCPU_IDS` and against
    `kvm->arch.max_vcpu_ids`. `KVM_CAP_MAX_VCPU_ID` compared
    `bsp_vcpu_id` with `>`. Both comparisons are now `>=`.
  - `KVM_MAX_VCPUS` is `CONFIG_KVM_MAX_NR_VCPUS`. `KVM_VCPU_ID_RATIO` is
    4, so `KVM_MAX_VCPU_IDS` is 4096 when that config is 1024. The
    Kconfig range is 1024 to 4096. The default is 4096 when `MAXSMP`
    is set and 1024 otherwise. The shipping `config.x86_64` sets
    `CONFIG_MAXSMP=y` and `CONFIG_KVM_MAX_NR_VCPUS=1024`, so the
    boundary stays 4096. This guest forces 1024. A build with a larger
    `CONFIG_KVM_MAX_NR_VCPUS` moves the boundary.
  - `kvm_arch_init_vm()` does not set `max_vcpu_ids`. It stays 0 until
    `kvm_arch_vcpu_precreate()` or `KVM_CAP_MAX_VCPU_ID`. The guest
    creates a VM and does not create a vCPU, because
    `KVM_SET_BOOT_CPU_ID` returns `-EBUSY` once a vCPU exists. With
    `max_vcpu_ids` still 0, only the `KVM_MAX_VCPU_IDS` half of the
    check runs. The `KVM_CAP_MAX_VCPU_ID` hunk is in the patch and is
    not what this guest measures.
  - `ci/kvm-max-vcpu-id` boots one QEMU guest of each kernel, 2 vCPUs,
    2 GiB, generic KASAN and lockdep, `debug_locks=1`. The guest
    kernel's own KVM serves the ioctl. This measurement has no
    `/dev/kvm` on the host, so the boot uses TCG with
    `qemu64,+svm,vendor=AuthenticAMD` and `thread=multi`. The CI job
    requires `/dev/kvm`. `CPU=qemu64,+vmx` is accepted. The QEMU used
    here warns that TCG does not emulate VMX and drops that feature, so
    the measured boots use SVM. `qemu64` SVM leaves nested paging off.
  - The unpatched `uname -rv` was
    `7.4.0 #1 SMP PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00 +0000`.
    The patched `uname -rv` was
    `7.4.0 #2 SMP PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00 +0000`.
    The log prints `BORE CPU Scheduler modification 7.0.6`. Both guests
    printed `kvm-max-vcpu-id: kvm_amd npt N`,
    `kvm-max-vcpu-id: kvm_intel ept Y`, and `debug_locks=1`. `kvm_amd`
    reported nested virtualization and `Nested Paging disabled`.
    `kvm_intel` reported `VMX not supported by CPU 0` on both kernels. Generic
    KASAN initialized
    on both. Neither guest reported a KASAN fault, a lockdep warning, or
    a kernel panic. The init check count was 0.
  - `KVM_CHECK_EXTENSION(KVM_CAP_MAX_VCPU_ID)` returned 4096.
    `KVM_GET_API_VERSION` returned 12. Id 4095 returned 0 on both
    kernels. Id 4097 returned -22 on both.
  - Without this patch the result was
    `kvm-max-vcpu-id: result api=12 cap=4096 id4095=0 id4096=0 id4097=-22 kasan=0 lockdep=0`.
    The line was `id 4096 ret=0`.
  - With this patch the result was
    `kvm-max-vcpu-id: result api=12 cap=4096 id4095=0 id4096=-22 id4097=-22 kasan=0 lockdep=0`.
    The line was `id 4096 ret=-22`. That is `-EINVAL`.
  - `arch/x86/kvm/x86.o` has no warning with `W=1` for GCC or Clang,
    with generic KASAN and lockdep. Drop the patch when the base kernel
    has `c36d436e7335`.

- `0143` stops `tcp_zerocopy_receive()` from copying a leftover out of the
  next page after a full mapping. It is Octavian Purdila's `0c4c1066d3ed`
  ("tcp: avoid spurious leftover copy in tcp_zerocopy_receive()"), which
  Linux 7.4 does not contain. Only `net/ipv4/tcp.c` changes. The hunk
  applies 8 lines later than upstream, with fuzz 0. `0003` edits
  `tcp_disconnect()` and `tcp_get_info()`. `0041` edits `tcp_init_sock()`
  and `tcp_disconnect()`. `0045` edits `tcp_recv_timestamp()`. None of
  them edit `tcp_zerocopy_receive()`.
  - When the map fills the requested length and at least a page remains
    in the skb, the old condition was only `if (!ret)`, so
    `tcp_zc_handle_leftover()` still ran. It copies
    `min(copybuf_len, recv_skip_hint)` bytes from the next page and
    advances `copied_seq` off a page boundary. The next
    `TCP_ZEROCOPY_RECEIVE` then maps nothing. The leftover copy is now
    skipped when the request was filled and `recv_skip_hint` is still at
    least a page. A short tail still copies.
  - One QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and
    no KVM, 2 vCPUs, 2 GiB, generic KASAN with stack instrumentation
    and lockdep. This machine has no `/dev/kvm`. The sender calls
    `send(MSG_ZEROCOPY)` once with 8192 bytes, `0x11` for 4096 then
    `0x22` for 4096, after `SO_ZEROCOPY` and `TCP_NODELAY`. A plain
    `write()` lands in a compound page fragment, and `can_map_frag()`
    rejects that. Loopback runs `skb_copy_ubufs()`, which replaces the
    pinned pages with order-0 pages. `TCP_MAXSEG` is left alone.
    `tcpi_snd_mss` was 32741 and `FIONREAD` was 8192, so the bytes are
    one skb. Both calls ask for 4096 bytes and pass a 64-byte copy
    buffer that starts at 0. The socket VMA is `mmap(PROT_READ,
    MAP_SHARED)` of the accepted socket. The second call uses the next
    page of that VMA. `uname` prints 7.4.0. The log prints `BORE CPU
    Scheduler modification 7.0.6`. The unpatched `uname -rv` was
    `7.4.0 #1 SMP PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00 +0000`.
    The patched `uname -rv` was `7.4.0 #2 SMP PREEMPT_DYNAMIC Sun, 28
    Dec 2025 00:00:00 +0000`.
  - Without this patch the result was
    `tcp-zerocopy-leftover: result kernel=old sent=8192 inq=8192 mss=32741 rc1=0 len1=4096 b1=17 n11=4096 c1=34 clen1=64 h1=0 rc2=0 len2=0 b2=0 n22=0 c2=0 clen2=0 h2=4032`.
    The first call mapped 4096 bytes of `0x11` and copied 64 bytes of
    `0x22` (`c1=34`, `clen1=64`). The second call mapped 0 bytes
    (`len2=0`). `h2` was 4032, which is 8192 minus 4096 minus 64.
  - With this patch the result was
    `tcp-zerocopy-leftover: result kernel=new sent=8192 inq=8192 mss=32741 rc1=0 len1=4096 b1=17 n11=4096 c1=0 clen1=0 h1=0 rc2=0 len2=4096 b2=34 n22=4096 c2=0 clen2=0 h2=0`.
    The copy buffer stayed 0 (`c1=0`) and the second call mapped 4096
    bytes of `0x22` (`len2=4096`, `b2=34`, `n22=4096`).
  - Neither guest reported a KASAN fault or a lockdep warning.
    `debug_locks` stayed 1, and the init check count was 0.
    `net/ipv4/tcp.o` has no warning with `W=1` for GCC or Clang, with
    generic KASAN and lockdep. The shipping config leaves KASAN and
    lockdep off. The guest does not set
    `TCP_RECEIVE_ZEROCOPY_FLAG_TLB_CLEAN_HINT` and does not measure a
    sub-page tail. After the unpatched leftover copy, 4032 bytes
    remain. That is below a page and above the 64-byte buffer, so the
    second call returns length 0 without writing the copy buffer.
    Drop the patch when the base kernel has 0c4c1066d3ed.

- `0144` refuses `SCHED_FLAG_KEEP_PARAMS` when the request would change
  the policy or the class. It is Mathieu Desnoyers's `9e86bd0f478d`
  ("sched/core: Refuse SCHED_FLAG_KEEP_PARAMS that would change the
  policy or the class"), which Linux 7.4 does not contain. Only
  `kernel/sched/syscalls.c` changes. Each hunk is 30 lines earlier than
  upstream and applies with no edit. `0089` deletes `idle_task()` earlier
  in this file and does not edit `__sched_setscheduler()`. `0111` edits
  `kernel/sched/deadline.c`. That is the bandwidth repair this check
  complements. This patch does not edit `kernel/sched/deadline.c`,
  `kernel/sched/fair.c`, or `kernel/sched/core.c`. A request with the
  flag can name another policy. The old path reserves deadline bandwidth
  in `sched_dl_overflow()` and then skips the policy update, so
  `SCHED_OTHER` to `SCHED_BATCH` returns 0 and the policy stays, and
  `SCHED_DEADLINE` on a normal task returns 0 with nothing left to
  release that bandwidth. The request is now rejected with `EINVAL`
  before that reservation.
  - One QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no
    KVM, 2 vCPUs, 2 GiB, generic KASAN with stack instrumentation and
    lockdep. The caller is pinned to every online CPU. The thread starts
    as `SCHED_OTHER`. The first `sched_setattr` asks for `SCHED_BATCH`
    with `SCHED_FLAG_KEEP_PARAMS`. The second asks for `SCHED_DEADLINE`
    with the same flag, a runtime of 10 ms (`10000000` ns) and a period
    of 100 ms (`100000000` ns).
  - Without this patch the result was
    `sched-keep-params: result kernel=old cpus=2 policy=0 batch=0 batch_errno=0 batch_policy=0 dl=0 dl_errno=0 dl_policy=0 runtime_ns=10000000 deadline_ns=100000000 period_ns=100000000`.
  - With this patch the result was
    `sched-keep-params: result kernel=new cpus=2 policy=0 batch=-1 batch_errno=22 batch_policy=0 dl=-1 dl_errno=22 dl_policy=0 runtime_ns=10000000 deadline_ns=100000000 period_ns=100000000`.
  - `policy` 0 is `SCHED_OTHER` on both kernels. Errno 22 is `EINVAL`.
    Neither guest reported a KASAN fault or a lockdep warning.
    `debug_locks` stayed 1, and the init check count was 0.
    `kernel/sched/syscalls.o` has no warning with `W=1` for GCC or Clang,
    with generic KASAN and lockdep. The guest does not change uclamp
    while keeping `SCHED_OTHER`, and it does not read `total_bw`. The
    guest does not test a scheduling-class change with the policy
    unchanged. Both of its requests also change the policy. The
    measured boots used TCG, not KVM. `ci/sched-keep-params` runs the
    guest. Drop this patch when the base kernel has 9e86bd0f478d.

- `0145` reads a volume argument only for the control ioctls that use
  one. It is Filipe Manana's `9420a407be0c` ("btrfs: fix incorrect
  memory copying in BTRFS_IOC_GET_SUPPORTED_FEATURES"), which Linux 7.4
  does not contain. Only `fs/btrfs/super.c` changes. The hunks apply
  with no edit. `0105` edits `btrfs_resize_thread_pool()` in that file,
  where `fs_info->workers` uses `workqueue_set_max_active()`, and does
  not edit `btrfs_control_ioctl()`. This patch does not edit
  `fs/btrfs/file.c`, `fs/btrfs/inode.c`, `fs/btrfs/ioctl.c`, or
  `fs/btrfs/volumes.c`. The control ioctl used to `memdup_user()` a
  `struct btrfs_ioctl_vol_args`, 4096 bytes, before it looked at the
  command. `BTRFS_IOC_GET_SUPPORTED_FEATURES` writes 72 bytes, three
  `struct btrfs_ioctl_feature_flags`. A 72-byte buffer that ends on a
  page boundary made that read return `EFAULT`. The copy now runs only
  for `BTRFS_IOC_SCAN_DEV`, `BTRFS_IOC_FORGET_DEV`, and
  `BTRFS_IOC_DEVICES_READY`.
  - One QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and
    no KVM, 2 vCPUs, 2 GiB, generic KASAN with stack instrumentation
    and lockdep. This machine has no `/dev/kvm`. `CONFIG_BTRFS_FS=y`,
    so `/dev/btrfs-control` exists with no mount.
    `CONFIG_BTRFS_EXPERIMENTAL` is off. The guest opens that device.
    One buffer is 72 bytes at offset 4024, and the next page is
    `PROT_NONE`. The other buffer is page-aligned at offset 4096 in a
    writable page. Supported compat-ro flags are bits 0-3, which is
    15. Supported incompat flags are bits 0-12 and 16, which is 73727.
    The safe-set incompat flag is `EXTENDED_IREF`, which is 64. The
    other six words are 0.
  - The unpatched `uname -rv` was
    `7.4.0 #1 SMP PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00 +0000`.
    Without this patch the result was
    `btrfs-features-ioctl: result kernel=old feat_bytes=72 edge_off=4024 safe_off=4096 edge_ret=-1 edge_errno=14 edge_nz=0 safe_ret=0 safe_errno=0 safe_nz=1 match=0 edge_supp_compat=0 edge_supp_ro=0 edge_supp_incompat=0 edge_set_compat=0 edge_set_ro=0 edge_set_incompat=0 edge_clear_compat=0 edge_clear_ro=0 edge_clear_incompat=0 safe_supp_compat=0 safe_supp_ro=15 safe_supp_incompat=73727 safe_set_compat=0 safe_set_ro=0 safe_set_incompat=64 safe_clear_compat=0 safe_clear_ro=0 safe_clear_incompat=0`.
    `edge_ret=-1` and `edge_errno=14`. The edge words stayed 0. The
    page-aligned call returned 0.
  - The patched `uname -rv` was
    `7.4.0 #2 SMP PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00 +0000`.
    With this patch the result was
    `btrfs-features-ioctl: result kernel=new feat_bytes=72 edge_off=4024 safe_off=4096 edge_ret=0 edge_errno=0 edge_nz=1 safe_ret=0 safe_errno=0 safe_nz=1 match=1 edge_supp_compat=0 edge_supp_ro=15 edge_supp_incompat=73727 edge_set_compat=0 edge_set_ro=0 edge_set_incompat=64 edge_clear_compat=0 edge_clear_ro=0 edge_clear_incompat=0 safe_supp_compat=0 safe_supp_ro=15 safe_supp_incompat=73727 safe_set_compat=0 safe_set_ro=0 safe_set_incompat=64 safe_clear_compat=0 safe_clear_ro=0 safe_clear_incompat=0`.
    `edge_ret=0`. The edge words matched the page-aligned words,
    including `safe_supp_incompat=73727`.
  - Neither guest reported a KASAN fault or a lockdep warning.
    `debug_locks` stayed 1, and the init check count was 0.
    `fs/btrfs/super.o` has no warning with `W=1` for GCC or Clang,
    with generic KASAN and lockdep. The guest does not call
    `BTRFS_IOC_SCAN_DEV`, `BTRFS_IOC_FORGET_DEV`, or
    `BTRFS_IOC_DEVICES_READY`, and it does not mount a filesystem.
    The shipping config leaves KASAN and lockdep off. The measured
    boots used TCG, not KVM. Drop this patch when the base kernel
    has 9420a407be0c.

- `0146` caches an `ENOSYS` reply to `FUSE_IOCTL`. It is Stanislav
  Kinsburskii's `3ad2a1439bb8` ("fuse: cache unsupported ioctl requests"),
  which Linux 7.4 does not contain. `fs/fuse/fuse_i.h` and `fs/fuse/ioctl.c`
  change. The `fuse_i.h` hunk applies at an offset of 20 lines, at line
  788, with fuzz 0. `ioctl.c` applies with no offset. This patch does not
  edit `fs/fuse/file.c`. `0036` and `0073` touch `fs/fuse/fuse_i.h`. `0115`
  and `0119` touch `fs/fuse/file.c`. A header error of `-ENOSYS` on
  `FUSE_IOCTL` sets `no_ioctl` and is returned to userspace as `-ENOTTY`.
  Later ioctls return `-ENOTTY` and never reach the daemon. A per-command
  `fuse_ioctl_out.result` of `-ENOSYS` is still translated to `ENOTTY` and
  does not set the flag. A server that answers `-ENOSYS` instead of the
  conventional `-ENOTTY` for one unrecognized command disables ioctl for
  the connection.
  - One QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no
    KVM, 2 vCPUs, 2 GiB, generic KASAN with stack instrumentation, and
    lockdep. This machine has no `/dev/kvm`. `CONFIG_FUSE_FS=y`. The
    daemon replies with `fuse_out_header.error` set to `-ENOSYS` and does
    not put `-ENOSYS` in `fuse_ioctl_out.result`. The client issues
    `_IO(0xF5, 1)` (`cmd=62721`) and then `_IO(0xF5, 2)` (`cmd=62722`).
    The unpatched `uname -rv` was `7.4.0 #1 SMP PREEMPT_DYNAMIC Sun, 28
    Dec 2025 00:00:00 +0000`. The patched `uname -rv` was `7.4.0 #2 SMP
    PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00 +0000`. Both logs printed
    `BORE CPU Scheduler modification 7.0.6` and `KernelAddressSanitizer
    initialized (generic)`.
  - Without this patch the daemon logged
    `fuse-ioctl-enotsys: IOCTL n=1 cmd=62721` and
    `fuse-ioctl-enotsys: IOCTL n=2 cmd=62722`, and `ioctls=2`.
    The result was
    `fuse-ioctl-enotsys: result kernel=old first_cmd=62721 first_ret=-1 first_errno=25 second_cmd=62722 second_ret=-1 second_errno=25`.
    The gate printed `ok: KERNEL=old ioctls=2 second_errno=25`.
  - With this patch the daemon logged only
    `fuse-ioctl-enotsys: IOCTL n=1 cmd=62721`, and `ioctls=1`.
    The result was
    `fuse-ioctl-enotsys: result kernel=new first_cmd=62721 first_ret=-1 first_errno=25 second_cmd=62722 second_ret=-1 second_errno=25`.
    The second ioctl returned `ENOTTY` (errno 25) and the daemon did not
    see `cmd=62722`. The gate printed `ok: KERNEL=new ioctls=1 second_errno=25`.
  - Neither guest reported a KASAN fault or a lockdep warning.
    `debug_locks` stayed 1, and the init check count was 0.
    `hung_task_timeout_secs` was 600. `fs/fuse/ioctl.o` has no warning
    with `W=1` for GCC or Clang, with generic KASAN and lockdep.
    `ci/fuse-ioctl-enotsys` runs the guest. The shipping `config.x86_64`
    leaves `CONFIG_KASAN` and `CONFIG_PROVE_LOCKING` unset; this guest
    turns both on. The guest does not exercise a per-command
    `fuse_ioctl_out.result` of `-ENOSYS`, and it does not exercise the
    file-attribute ioctl path in `fuse_priv_ioctl_prepare()`, including
    `FS_IOC_GETFLAGS`. Drop it when the base kernel
    has 3ad2a1439bb8.

## 7.4-19 - 2026-12-30

- `0132` retries a short write to a loop backing file. It is Ville Baillie's
  `59c18a860a42` ("loop: retry short writes"), which Linux 7.4 does not
  contain. Only `drivers/block/loop.c` changes. The hunk is 67 lines
  earlier than upstream and applies with no edit. Nothing else in the
  series edits that file. `0128` edits `io_uring/loop.c` and does not edit
  `drivers/block/loop.c`. A short write used to complete the whole block
  request successfully, so the bytes the backing file did not store were
  still reported as written. The driver now advances a sector-aligned
  short read or write and retries the remainder. A zero-length, oversized,
  or non-sector-aligned completion ends the request with `BLK_STS_IOERR`.
  A short read that cannot be retried still zeros the remaining data.
  - One QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no
    KVM, 2 vCPUs, 2 GiB, generic KASAN with stack instrumentation and
    lockdep. `uname` prints 7.4.0. The backing file is FUSE. `OPEN`
    answers with `FOPEN_DIRECT_IO`, so the short count is what
    `write_iter` returns and the later read comes from the daemon. `INIT`
    leaves writeback off, with `max_write` 65536 and `max_pages` 32. The
    loop direct-io flag stays off. The guest submits one 8192-byte
    `O_DIRECT` write of the loop device and reads those bytes back the
    same way. `O_DIRECT` on the loop device keeps the read out of the
    loop page cache and submits one request. `queue max_sectors_kb` was
    1280 and the logical block size was 512.
  - Without this patch the daemon logged one write,
    `offset=0 length=8192 reply=4096 cache=0`, and `writes=1`. The result
    was `pwrite=8192 pread=8192 match=4096 tail0=4096 dio=0 lbs=512`.
    The second 4096 bytes read back as zeros.
  - With this patch the daemon logged that same first write and a retry,
    `offset=4096 length=4096 reply=4096 cache=0`, and `writes=2`. The
    result was `pwrite=8192 pread=8192 match=8192 tail0=0 dio=0 lbs=512`.
  - Neither guest reported a KASAN fault or a lockdep warning.
    `debug_locks` stayed 1, and the init check count was 0. Both logs
    printed `fuse closed errno=19` when the mount went away. That is
    `ENODEV` from unmount, and it is not a failed check.
    `drivers/block/loop.o` has no warning with `W=1` for GCC or Clang,
    with generic KASAN and lockdep. Clang with the default
    `CONFIG_FRAME_WARN` of 2048 reports a 2456-byte stack frame in
    `lo_ioctl`, which this patch does not edit, so the guest configuration
    sets `CONFIG_FRAME_WARN=3072`. GCC did not report that frame. The
    boots above were built with GCC at the default of 2048. The short
    write does not depend on that limit. `ci/loop-short-write` runs the
    guest.
    This guest does not measure a zero-length or non-sector-aligned
    completion. Those end the request with an I/O error. It is not a
    timing test. The measured boots used TCG, not KVM. Drop this patch
    when the base kernel has 59c18a860a42.

- `0133` writes the virtio-blk cache mode back to the device after a
  reset. It is Haishuang Yan's `fe225321b902` ("virtio_blk: restore the
  cache mode after a device reset"), which Linux 7.4 does not contain.
  Only `drivers/block/virtio_blk.c` changes. The hunk applies with no
  edit. Nothing else in the series edits that file. A store to
  `cache_type` updates the device `wce` field and the queue limits.
  Suspend and a PCI function reset both reset the device and then run
  `virtblk_restore_priv()`. The reset returns `wce` to the default
  while the queue limits keep the mode that was stored. The restore path writes
  that mode from `BLK_FEAT_WRITE_CACHE` before the queue restarts.
  - One QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and
    no KVM, 2 vCPUs, 2 GiB, virtio-blk-pci on a `q35` PCIe root port,
    `disable-legacy=on`, `config-wce=on`, `write-cache=on`, generic
    KASAN and lockdep. The guest appends `no_timer_check` because the
    IO-APIC timer check panics under TCG on `q35`. Both guests switched
    to the TSC clocksource. The workflow uses KVM and does not pass
    `no_timer_check`.
  - The disk starts as write back. The guest stores write through, then
    writes `1` to the PCI function `reset` file. `reset_method` was
    `flr pm bus`.
  - Without this patch the result was
    `trigger=flr initial="write back" armed="write through" after="write back" queue_before="write through" queue_after="write through" reset_ret=0`.
  - With this patch the result was
    `trigger=flr initial="write back" armed="write through" after="write through" queue_before="write through" queue_after="write through" reset_ret=0`.
  - `queue/write_cache` stayed write through on both kernels. The
    device attribute `cache_type` is what reverted without the patch.
  - Neither guest reported a KASAN fault or a lockdep warning, and
    debug_locks stayed 1. The probe and init check counts were 0.
    `drivers/block/virtio_blk.o` has no warning with `W=1` for GCC or
    Clang, with generic KASAN and lockdep.
    `ci/virtio-blk-cache-restore` runs the guest. A conventional
    virtio-blk device on the root bus does not expose `reset`, so the
    device is modern-only on a root port. s2idle is not measured here.
    The numbers above are the PCI function reset. Drop it when
    the base kernel has fe225321b902.
- `0134` passes the `nowait` argument of `copy_one_range()` into
  `prepare_one_folio()`. It is Filipe Manana's `31ac0b8de66b`
  ("btrfs: fix folio preparation for nowait buffered writes"), which
  Linux 7.4 does not contain. Only `fs/btrfs/file.c` changes. The hunk
  applies at line 1231, 11 lines earlier than upstream, and the call
  that changes is the one that passed `false`. Nothing else in the
  series edits that line. `0105` edits other parts of `file.c`. This
  patch does not edit `fs/btrfs/extent_io.c`, `fs/btrfs/inode.c`,
  `fs/btrfs/ioctl.c`, or `fs/btrfs/volumes.c`. A buffered
  `RWF_NOWAIT` write of a plain COW file returns `EAGAIN` from
  `btrfs_write_check()` before `copy_one_range()`. The guest marks the
  empty file `FS_NOCOW_FL` (`flags=0x800000`) and fallocates the page,
  which leaves the prealloc inode flag set, so the nowait write reaches
  folio preparation. The page is then dropped with `POSIX_FADV_DONTNEED`
  and checked with `mincore`. A read of that page on btrfs over
  `dm-delay` holds the folio lock until a 3000 ms read delay completes.
  `pwritev2` of the same page uses `RWF_NOWAIT`. One QEMU TCG boot of
  each kernel, `qemu64` with `thread=multi` and no KVM, 2 vCPUs, 2 GiB,
  virtio-blk, a 256 MiB image, crc32c, generic KASAN and lockdep. This
  machine has no KVM device. The read delay is 3000 ms and the write
  delay is 0. Both boots printed
  `reader state=D wchan=folio_wait_bit_common` before the racing write.
  Without this patch the result was
  `btrfs-nowait-folio: result delay_ms=3000 read_ms=3140 write_ms=1779 write_ret=4096 write_errno=0 read_ret=4096 read_errno=0 read_alive=1 read_state=R read_wchan=0 data=b2 read_data=b2 follow_ret=4096 follow_errno=0 follow_ms=2`.
  The write returned 4096 after 1779 ms and the page became `b2`. The
  read was still alive and finished at 3140 ms. With this patch the
  result was
  `btrfs-nowait-folio: result delay_ms=3000 read_ms=3166 write_ms=14 write_ret=-1 write_errno=11 read_ret=4096 read_errno=0 read_alive=1 read_state=D read_wchan=folio_wait_bit_common data=a1 read_data=a1 follow_ret=4096 follow_errno=0 follow_ms=47`.
  The write returned -1 with errno 11 after 14 ms, the page stayed
  `a1`, and the read was still in disk sleep. The read finished at
  3166 ms. A later nowait write, after the read, returned 4096 on both
  kernels, in 2 ms without the patch and in 47 ms with it. Neither
  guest reported a KASAN fault or a lockdep warning, and `debug_locks`
  stayed 1. The log has the QEMU ACPI method abort. A TCG time is not a
  time on a machine. The guest is one 4096-byte page. `fs/btrfs/file.o`
  has no warning with `W=1` for GCC or Clang. `ci/btrfs-nowait-folio`
  runs the guest. Drop it when the base kernel has 31ac0b8de66b.

- `0135` keeps inode32 across a remount that names neither inode32 nor
  inode64. It is Yifan Feng's `20aad2c2cca73c7fcc87d586f6d76dbdfa955856`
  ("xfs: don't drop inode32 on a remount without inode32 or inode64"),
  which Linux 7.4 does not contain. Only `fs/xfs/xfs_super.c` changes.
  The hunk applies at an offset of 7 lines with fuzz 0. `0127` also
  edits this file and does not touch `xfs_init_fs_context`. `0117`
  edits `fs/xfs/xfs_file.c` and is not touched. A remount context starts
  as inode64. `xfs_fs_reconfigure()` then sees inode32 mounted and
  inode64 requested, and clears `XFS_FEAT_SMALL_INUMS`. `mount(8)` hides
  this when it is given only the mount point, because it passes the
  current options again. The code copies `XFS_FEAT_SMALL_INUMS` on
  every remount, before option parsing, and an explicit `inode64`
  overrides that copy afterward. develop had already published
  `0131`, so this backport is `0135`.
  - One QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and
    no KVM, 2 vCPUs, 2 GiB, virtio-blk, a 512 MiB disk, generic KASAN
    and lockdep. The guest calls `mount(2)` with source `/dev/vda`,
    filesystem `xfs`, and data `inode32`. It then calls `mount(2)`
    again with source `/dev/vda`, flags `MS_REMOUNT|MS_NOATIME`, and no
    filesystem data. That is the request
    `mount -o remount,noatime /dev/vda /mnt` makes when the device path
    is given. On `MS_REMOUNT` the kernel ignores the source. The device
    path is what `mount(8)` uses when it chooses not to send the
    current options again. A third call, after a fresh mount, passes
    data `inode32` on that same remount. That third call names the
    option and is not the gate.
  - Both kernels reported
    `mount_ret=0 mount_errno=0 before=inode32 remount_ret=0 remount_errno=0 noatime=1 named_ret=0 named_errno=0 named=inode32`.
  - Without this patch the result was `after=inode64`.
    `/proc/mounts` read
    `/dev/vda /mnt xfs rw,noatime,inode64,logbufs=8,logbsize=32k,noquota 0 0`.
  - With this patch the result was `after=inode32`.
    `/proc/mounts` read
    `/dev/vda /mnt xfs rw,noatime,inode32,logbufs=8,logbsize=32k,noquota 0 0`.
  - Before the remount both kernels read
    `/dev/vda /mnt xfs rw,relatime,inode32,logbufs=8,logbsize=32k,noquota 0 0`.
  - The named remount on both kernels read
    `/dev/vda /mnt xfs rw,noatime,inode32,logbufs=8,logbsize=32k,noquota 0 0`.
  - The 512 MiB disk does not show an inode number above 32 bits. The
    gate is the `inode32` or `inode64` token in `/proc/mounts`.
  - Neither guest reported a KASAN fault or a lockdep warning, and
    `debug_locks` stayed 1. `fs/xfs/xfs_super.o` has no warning with
    `W=1` for GCC or Clang, with generic KASAN and lockdep.
    `ci/xfs-inode32-remount` runs the guest. Drop the patch when the
    base kernel has `20aad2c2cca73c7fcc87d586f6d76dbdfa955856`.
- `0136` reports the bytes queued by a passive MPTCP Fast Open instead of
  `INT_MAX`. It is Geliang Tang's `4d7816260f9e` ("mptcp: fix TFO
  SIOCINQ overflow in mptcp_inq_hint"), developed with Matthieu Baerts.
  Linux 7.4 does not contain it. Only `net/mptcp/protocol.c` changes.
  The hunk applies 13 lines earlier than upstream and needs no edit.
  Nothing else in the series edits that file. On a passive Fast Open
  the map sequence of the skb that carries the SYN data is set to
  `-skb->len`, computed in 32 bits. `mptcp_inq_hint()` subtracted that
  map sequence from `ack_seq`. The difference is above `INT_MAX` while
  the skb is still queued, so `SIOCINQ`, `FIONREAD`, and `TCP_CM_INQ`
  returned 2147483647. The hint is now `mptcp_data_avail()`, which is
  `bytes_received` minus `bytes_consumed`. v7.4-18 shipped through
  `0131`. This backport is `0136`.
  - One QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and
    no KVM, 2 vCPUs, 2 GiB, generic KASAN with stack instrumentation
    and lockdep. The guest printed `tcp_fastopen=3`. That sysctl still
    asks for a cookie, and this guest has none cached, so the listener
    and the client set `TCP_FASTOPEN_NO_COOKIE`. The client sends 500
    bytes with `MSG_FASTOPEN`. The accept waits until `MPTCP_INFO`
    shows the remote key, then calls `ioctl(FIONREAD)` before `read`.
    `TCPFastOpenPassive` rose by 1. `TCP_IS_MPTCP` was 1,
    `SO_PROTOCOL` was 262, `bytes_received` was 500, the fallback flag
    was clear, and the token was not 0. `uname` printed 7.4.0. The log
    printed `BORE CPU Scheduler modification 7.0.6`.
  - Without this patch the result was
    `kernel=old fionread=2147483647 read=500 sent=500 mptcp=1 proto=262 passive=1 flags=2 fastopen=3 bytes=500 info_errno=0 token=4028039729`.
  - With this patch the result was
    `kernel=new fionread=500 read=500 sent=500 mptcp=1 proto=262 passive=1 flags=2 fastopen=3 bytes=500 info_errno=0 token=137040766`.
  - Neither guest reported a KASAN fault or a lockdep warning.
    `debug_locks` stayed 1, and the init check count was 0.
    `net/mptcp/protocol.o` has no warning with `W=1` for GCC or Clang,
    with generic KASAN and lockdep. `ci/mptcp-tfo-siocinq` runs the
    guest. This guest does not call `TCP_CM_INQ` and does not measure
    `mptcp_rcv_space_adjust()` or a queued `DATA_FIN`. The hint no
    longer counts a `DATA_FIN` while data are still queued. Drop the
    patch when the base kernel has `4d7816260f9e`.

- `0137-kvm-set-vcpu-events.patch` backports 6aadc7e0642e
  ("KVM: x86: Validate all KVM_SET_VCPU_EVENTS inputs before mutating
  state"). Linux 7.4 does not contain it. Only `arch/x86/kvm/x86.c`
  changes. Each hunk applies at an offset of 9 lines, with fuzz 0, on
  top of `0051` and `0062`. Those two edit other parts of
  `arch/x86/kvm/x86.c`. Neither edits
  `kvm_vcpu_ioctl_x86_set_vcpu_events()`. This patch does not edit
  `virt/kvm/kvm_main.c`.
  - `kvm_vcpu_ioctl_x86_set_vcpu_events()` checked
    `KVM_VCPUEVENT_VALID_SMM` when `CONFIG_KVM_SMM` is off, and
    `KVM_VCPUEVENT_VALID_TRIPLE_FAULT` when
    `KVM_CAP_X86_TRIPLE_FAULT_EVENT` is not enabled, after
    `process_nmi()` and after writing exception, interrupt, NMI, and
    SIPI state. A rejected call returned `-EINVAL` with that state
    already changed. Both checks now run before `process_nmi()`.
  - This tree builds `CONFIG_KVM_SMM=y`, so the SMM check is compiled
    out. The guest leaves the triple-fault cap disabled and sets
    `KVM_VCPUEVENT_VALID_TRIPLE_FAULT`.
  - `ci/kvm-set-vcpu-events` boots one QEMU guest of each kernel, 2
    vCPUs, 2 GiB, generic KASAN and lockdep. The guest kernel's own
    KVM serves the ioctl. This measurement has no `/dev/kvm` on the
    host, so the boot uses TCG with `max,+svm,vendor=AuthenticAMD` and
    `thread=multi`. The CI job requires `/dev/kvm`.
  - The guest creates a VM and a vCPU and does not enable
    `KVM_CAP_X86_TRIPLE_FAULT_EVENT`. `KVM_CHECK_EXTENSION` returns 1.
    `KVM_SET_VCPU_EVENTS` uses flags 33
    (`KVM_VCPUEVENT_VALID_NMI_PENDING` and
    `KVM_VCPUEVENT_VALID_TRIPLE_FAULT`), `nmi.pending` 1,
    `triple_fault.pending` 1, `exception.pending` 1, and exception
    vector 13.
  - `uname` prints 7.4.0. The log prints
    `BORE CPU Scheduler modification 7.0.6`. Both guests printed
    `kvm-set-vcpu-events: kvm_amd npt Y`,
    `kvm-set-vcpu-events: kvm_intel ept Y`, and `debug_locks=1`.
    `kvm_amd` reported nested paging. `kvm_intel` reported
    `VMX not supported by CPU`. Generic KASAN initialized on both.
    Neither guest reported a KASAN fault or a lockdep warning. The
    init check count was 0.
  - Without this patch the result was
    `api=12 cap=1 enabled=0 set=-22 nmi_before=0 nmi_after=1 exc_nr_before=0 exc_nr_after=13 exc_pending_before=0 exc_pending_after=0 triple_before=0 triple_after=0 flags_before=13 flags_after=13 same=0 kasan=0 lockdep=0`.
    The line was `nmi.pending before=0 after=1`. `set ret=-22`.
  - With this patch the result was
    `api=12 cap=1 enabled=0 set=-22 nmi_before=0 nmi_after=0 exc_nr_before=0 exc_nr_after=0 exc_pending_before=0 exc_pending_after=0 triple_before=0 triple_after=0 flags_before=13 flags_after=13 same=1 kasan=0 lockdep=0`.
    The line was `nmi.pending before=0 after=0`. `set ret=-22`.
    `triple fault event enabled=0` on both kernels.
  - `arch/x86/kvm/x86.o` has no warning with `W=1` for GCC or Clang,
    with generic KASAN and lockdep.

- `0138` adds `SO_PASSCRED_THREAD`. It is Andrew Halaney's `d006eac7b099`
  ("net: add SO_PASSCRED_THREAD to get a thread-specific SCM_CREDENTIALS"),
  which Linux 7.4 does not contain. The hunks apply with no edit. x86 takes
  the number 88 from `include/uapi/asm-generic/socket.h`. `0045` edits
  `net/core/scm.c` and `net/core/sock.c`. `0057` edits `net/core/sock.c`.
  This patch does not edit `net/socket.c`. `SO_PASSCRED` still reports the
  thread-group leader in `SCM_CREDENTIALS`. `SO_PASSCRED_THREAD` is a
  separate option. `recvmsg` adds `SCM_CREDENTIALS_THREAD`, and
  `ucred.pid` is the sending thread's tid. On `SOCK_STREAM`, `recvmsg`
  also stops merging data at a thread boundary once the option is set.
  This guest does not exercise that stream boundary.
  - One QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and
    no KVM, 2 vCPUs, 2 GiB, generic KASAN with stack instrumentation,
    and lockdep. `CONFIG_UNIX=y`. An `AF_UNIX` `SOCK_DGRAM` pair. The
    receiver calls `setsockopt(SO_PASSCRED_THREAD)` with the asm-generic
    value 88, then `getsockopt` of the same option. A thread that is
    not the group leader (`gettid() != getpid()`) is created on both
    kernels. Only the patched kernel sends one datagram, with
    `SO_PASSCRED` set as well, and `recvmsg` reads both cmsgs. The
    unpatched `uname -rv` was `7.4.0 #1 SMP PREEMPT_DYNAMIC Sun, 28 Dec
    2025 00:00:00 +0000`. The patched `uname -rv` was `7.4.0 #2 SMP
    PREEMPT_DYNAMIC Sun, 28 Dec 2025 00:00:00 +0000`.
  - Without this patch the result was
    `so-passcred-thread: result kernel=old opt=88 setsockopt=-1 errno=92 getsockopt=-1 tid=57 pid=56 leader_type=0 leader_ucred=0 thread_type=0 thread_ucred=0 trunc=0`.
    `setsockopt` failed with `ENOPROTOOPT` (errno 92). No cmsg was read.
    The sender tid was 57 and the leader pid was 56.
  - With this patch the result was
    `so-passcred-thread: result kernel=new opt=88 setsockopt=0 errno=0 getsockopt=1 tid=58 pid=57 leader_type=2 leader_ucred=57 thread_type=6 thread_ucred=58 trunc=0`.
    `setsockopt` returned 0. `SCM_CREDENTIALS` (cmsg type 2) carried
    the leader pid 57. `SCM_CREDENTIALS_THREAD` (cmsg type 6) carried
    the sender tid 58, and that tid was not the leader. The cmsg lines
    were `level=1 type=2 pid=57 uid=0 gid=0` and `level=1 type=6 pid=58
    uid=0 gid=0`.
  - Neither guest reported a KASAN fault or a lockdep warning.
    `debug_locks` stayed 1, and the init check count was 0.
    `net/core/scm.o`, `net/core/sock.o`, and `net/unix/af_unix.o` have no
    warning with `W=1` for GCC or Clang, with generic KASAN and lockdep.
    `ci/so-passcred-thread` runs the guest. The shipping `config.x86_64`
    leaves `CONFIG_KASAN` and `CONFIG_PROVE_LOCKING` unset; this guest
    turns both on. The guest is `SOCK_DGRAM` only, one boot of each
    kernel, x86 option number 88, and it does not try the option on a
    socket that is not `AF_UNIX`. Drop it when the base kernel has
    d006eac7b099.

## 7.4-18 - 2026-12-29

- `0125` keeps the HTB dequeue scan start in the active row when a leaf
  drops its last packet from dequeue. It is Dickson Wu's `23f91f156659`
  ("net/sched: htb: keep dequeue start in the active row"), which Linux
  7.4 does not contain. Only `net/sched/sch_htb.c` changes. The hunk
  applies with no edit. Nothing else in the series edits that file.
  This patch does not edit `net/sched/sch_fq.c`, `net/sched/sch_fq_codel.c`,
  or `net/sched/sch_api.c`. `htb_dequeue_tree()` repairs `start` when the
  class is empty before dequeue. It did not repair `start` when dequeue
  itself emptied the class. The backlog notification deactivates the
  class while the scan still holds it as `start`. If another class in
  the row is not ready, the walk never returns to the removed start and
  spins with the root qdisc lock held. When the child returns NULL after
  the class has lost `prio_activity`, the scan looks up the next active
  leaf and moves `start` when the removed class was the start. v7.4-17
  shipped through `0124`. This backport is `0125`.
  - One QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and
    no KVM, 2 vCPUs, 2 GiB, generic KASAN and lockdep. Class 1:10 is
    netem with a 500 ms delay and an inner blackhole qdisc. Class 1:20
    is plug. The guest sends one packet to each class. A helper pinned
    to the sender's CPU releases the plug 1500 ms later. The receiver
    waits 6000 ms, then samples the sender for 300 ms.
  - Without this patch the result was
    `magic=0 peer=0 drop_seen=0 other=0 early=13897693 late=0 magic_ms=none stack=0`.
  - With this patch the result was
    `magic=1 peer=1 drop_seen=0 other=0 early=19879628 late=75028108 magic_ms=2154 stack=0`.
  - Both guests printed `htb: too many events!` and the non-work-conserving
    notes for qdisc 10 and qdisc 20. Neither guest reported a KASAN fault
    or a lockdep warning. `debug_locks` stayed 1, and the init check
    count was 0. `net/sched/sch_htb.o` has no warning with `W=1` for GCC
    or Clang, with generic KASAN and lockdep. `ci/htb-dequeue-spin` runs
    the guest. Drop it when the
    base kernel has 23f91f156659.

- `0126-kvm-coalesced-mmio-reject-zone-size.patch` backports 9afe49408a4e
  ("KVM: coalesced_mmio: reject zone sizes that don't fit in an int").
  Linux 7.4 does not contain it. Only `virt/kvm/coalesced_mmio.c` changes,
  and the hunks apply with no edit. `0107` edits `virt/kvm/eventfd.c` and
  `virt/kvm/kvm_main.c`. `0110` edits `virt/kvm/dirty_ring.c`. This patch
  does not.
  - `zone->size` is a `u32`. `kvm_io_bus_register_dev()` stores that value
    as an `int`. A size of `0x80000000` or more becomes negative.
    `coalesced_mmio_in_range()` returns 0 for a negative length, so the
    zone never matches its own range. `KVM_UNREGISTER_COALESCED_MMIO`
    still returned 0 and left the device on the bus.
  - `kvm_is_valid_io_zone()` rejects a size that does not fit in an `int`,
    and a `pio` value other than 0 or 1. Register and unregister both use
    it, and both return `-EINVAL`.
  - `ci/kvm-coalesced-mmio` boots one QEMU guest of each kernel, 2 vCPUs,
    2 GiB, generic KASAN and lockdep. The guest kernel's own KVM serves
    the ioctls. One VM registers and unregisters a 4-byte zone at
    `0x1000`. A second VM does the same for size `0x80000000` at
    `0xf0000000`.
  - `uname` prints 7.4.0. The log prints
    `BORE CPU Scheduler modification 7.0.6`. Both guests printed
    `kvm-coalesced-mmio: kvm_amd npt Y` and `debug_locks=1`. Generic
    KASAN initialized on both. Neither guest reported a KASAN fault or
    a lockdep warning.
  - Without this patch the result was
    `api=12 small_reg=0 small_unreg=0 huge_reg=0 huge_unreg=0 kasan=0 lockdep=0`.
    The lines were `huge register ret=0` and `huge unregister ret=0`.
  - With this patch the result was
    `api=12 small_reg=0 small_unreg=0 huge_reg=-22 huge_unreg=-22 kasan=0 lockdep=0`.
    The lines were `huge register ret=-22` and `huge unregister ret=-22`.
    The 4-byte zone stayed `small register ret=0` and
    `small unregister ret=0` on both kernels.
  - `virt/kvm/coalesced_mmio.o` has no warning with `W=1` for GCC or
    Clang, with generic KASAN and lockdep.
- `0127` lets a shut down XFS filesystem remount read-only, and refuses
  the return to read-write with `EIO`. It is Christian Brauner's
  `6a985960bac7` ("xfs: allow remounting read-only after a shutdown"),
  which mainline merged for Linux 7.5 and which Linux 7.4 does not
  contain. The hunks apply with no edit. Only `fs/xfs/xfs_super.c`
  changes. `0117` edits `fs/xfs/xfs_file.c` and is not touched.
  `xfs_remount_ro()` starts with `sync_filesystem()`, which returns
  `EIO` after a shutdown, so the remount failed and an emergency remount
  warned in `reconfigure_super()`. Going read-only does not need to
  write. The flush error and the error from freeing COW and post-EOF
  blocks are ignored once the filesystem is shut down, including when
  the flush itself shut it down. `xfs_remount_rw()` returns `EIO` when
  the filesystem is shut down. v7.4-17 shipped through `0124`. `0125`
  is the HTB dequeue backport and `0126` is the coalesced MMIO
  backport, so this backport is `0127`.
  - One QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no
    KVM, 2 vCPUs, 2 GiB, virtio-blk, generic KASAN and lockdep. The guest
    writes one dirty page, shuts the filesystem down with
    `XFS_IOC_GOINGDOWN` and `XFS_FSOP_GOING_FLAGS_LOGFLUSH`, checks that a
    later write returns `EIO`, then remounts read-only and read-write
    through `mount(2)`, the same flags as `mount -o remount,ro` and
    `mount -o remount,rw`.
  - Both kernels reported
    `shutdown_ret=0 shutdown_errno=0 write_ret=-1 write_errno=5`.
    Without this patch the result was
    `remount_ro_ret=-1 remount_ro_errno=5 remount_ro_flag=rw remount_rw_ret=0 remount_rw_errno=0 remount_rw_flag=rw`.
    That `remount,rw` return of 0 is a no-op: `remount,ro` had failed, so
    the mount was still read-write and `xfs_remount_rw()` did not run.
    With this patch the result was
    `remount_ro_ret=0 remount_ro_errno=0 remount_ro_flag=ro remount_rw_ret=-1 remount_rw_errno=5 remount_rw_flag=ro`.
    The patched log does not contain `reserving per-AG metadata`.
    Neither guest reported a KASAN fault or a lockdep warning, and
    `debug_locks` stayed 1. `fs/xfs/xfs_super.o` has no warning with
    `W=1` for GCC or Clang, with generic KASAN and lockdep.
    `ci/xfs-shutdown-remount` runs the guest. Drop the patch when the
    base kernel has `6a985960bac7`.

- `0128` lets a BPF event loop sleep until an absolute deadline. It is
  Artem Andreenko's `96eacb802b8515b38c6c958e3f60e9520f7e6829`
  ("io_uring/loop: add timeout support for BPF event loops"), which Linux
  7.4 does not contain. The hunks apply with no edit. Only `io_uring/loop.c`,
  `io_uring/loop.h`, and `io_uring/bpf-ops.c` change. `0106` does not edit
  those files, and `0118` does not either. develop had already published
  `0124`, so this backport is `0128`. `flags` must be 0. `timeout_ns` is an
  absolute deadline on the ring clock, and 0 leaves the wait unchanged. The
  kernel writes `wait_res`: 0 when the wait does not expire, and -ETIME when
  it does. The sleep uses `schedule_hrtimeout_range_clock()` on the ring
  clockid.
  - One QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no
    KVM, 2 vCPUs, 2 GiB, generic KASAN and lockdep. The patched `loop_step`
    sets `timeout_ns` 100000000 ns ahead and submits nothing. The unpatched
    program sets no deadline (`armed=0`, `timeout_ns=0`) and waits for a
    completion that never arrives, until the 3 s alarm. `cq_tail` and
    `sq_tail` stayed 0.
  - Without this patch the enter returned on that alarm:
    `steps=1 wait_res_n=0 wake=none etime=0 enter=-4
    elapsed_ns=3005626392 bpf_elapsed_ns=0 delta_ns=0 armed=0 timeout_ns=0
    cq_tail=0 sq_tail=0`.
  - With this patch the enter returned on the deadline and the next step
    ran: `steps=2 wait_res_n=-62 wake=ETIME etime=1 enter=0
    elapsed_ns=101259992 bpf_elapsed_ns=100526315 delta_ns=100000000
    armed=1 timeout_ns=13686840456 cq_tail=0 sq_tail=0`.
  - Neither guest reported a KASAN fault or a lockdep warning, and
    `debug_locks` stayed 1. `io_uring/loop.o` and `io_uring/bpf-ops.o` have
    no warning with `W=1` for GCC or Clang. `ci/io-uring-bpf-loop-timeout`
    runs the guest. Drop the patch when the base kernel has
    96eacb802b8515b38c6c958e3f60e9520f7e6829.

- `0129` frees a qgroup from `qgroup_release()` instead of calling
  `kfree()` after the sysfs entry is removed. It is Filipe Manana's
  `b64271a138d6` ("btrfs: fix race between removing a qgroup and sysfs
  access"), which Linux 7.4 does not contain. `fs/btrfs/qgroup.c`,
  `fs/btrfs/sysfs.c` and `fs/btrfs/sysfs.h` change. The `qgroup.c` hunks
  match the upstream lines. `sysfs.c` is 22 lines earlier and `sysfs.h`
  is 2 lines earlier. This patch does not edit `fs/btrfs/volumes.c`,
  `fs/btrfs/ioctl.c`, `fs/btrfs/inode.c` or `fs/btrfs/bio.c`. `0122`
  edits `fs/btrfs/volumes.c` and this patch does not.
  `btrfs_free_qgroup_config()` and
  `btrfs_remove_qgroup()` removed the sysfs entry and then freed the
  qgroup. `qgroup_release()` only cleared the embedded kobject. The
  qgroup is now freed when the last reference drops.
  `kobject_release()` in this guest waits 1 to 4 seconds
  (`CONFIG_DEBUG_KOBJECT_RELEASE`), so the free and the release overlap.
  Delayed kobject release is enough to trigger the use-after-free when
  quota is turned off. The concurrent read of `qgroups/0_<id>/referenced`
  exercises that race for the whole window.
  - One QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and
    no KVM, 2 vCPUs, 2 GiB, virtio-blk, crc32c, generic KASAN and
    lockdep. The guest enables quota, creates two subvolumes, and turns
    quota off and on four times while another task reads
    `qgroups/0_<id>/referenced`.
  - Without this patch the result was `cycles=4 reads=421 span=421
    ms=2994 id=5 referenced=0 paths=3`. `debug_locks` was 0. The log had
    564 `BUG: KASAN:` lines. The first was a write of size 8 in
    `enqueue_timer` at `ffff888071f46d70` by task `probe/85`. 12 were
    `BUG: KASAN: slab-use-after-free in qgroup_release+0x10/0x20`. The
    first of those was a write of size 232 at `ffff888071d5e4e0` by task
    `kworker/1:0/26`. The call chain was
    `__asan_memset`, `qgroup_release`, `kobject_delayed_cleanup`,
    `process_one_work`, `worker_thread`. The object was allocated by
    `btrfs_quota_enable+0x5ac/0xff0` and freed by `kfree` from
    `btrfs_free_qgroup_config+0x7e/0xb0` and
    `btrfs_quota_disable+0x2ac/0x7a0`. The log printed
    `kobject: '0_257' ((____ptrval____)): kobject_release, parent 0000000000000000 (delayed 2000)`.
  - With this patch the result was `cycles=4 reads=250 span=247 ms=2379
    id=5 referenced=0 paths=3`. `debug_locks` stayed 1. The log had no
    KASAN report and no lockdep warning. It printed
    `kobject: '0_257' ((____ptrval____)): kobject_release, parent 0000000000000000 (delayed 3000)`.
  - `fs/btrfs/qgroup.o` and `fs/btrfs/sysfs.o` have no warning with
    `W=1` for GCC or Clang, with generic KASAN and lockdep.
    `ci/btrfs-qgroup-sysfs` runs the guest.
    Drop it when the base kernel has b64271a138d6.

- `0130` bounds a backward QFQ slot rotation. It is Lin Jiapeng's
  `00f3452069c904` ("net/sched: sch_qfq: bound backward slot rotation"),
  which Linux 7.4 does not contain. Only `net/sched/sch_qfq.c` changes.
  The hunks apply with no edit. Nothing else in the series edits that
  file. This patch does not edit `sch_htb.c`, `sch_choke.c`, `sch_fq.c`,
  `sch_fq_codel.c`, or `sch_api.c`. An unserviced group can keep an old
  finish time while `q->V` advances. Reactivating an aggregate in a
  nonempty group can then rotate the slot bitmap by more than the slots
  that are in use. A later class change clears a bit past `full_slots`
  and damages the following slot-list pointer. The next dequeue reads
  that pointer in `qfq_choose_next_agg()`. The backward step is now
  limited by the highest occupied slot. develop had already published
  `0125`. This backport is `0130`. Drop it
  when the base kernel has `00f3452069c904`.
  - One QEMU TCG boot of each kernel, `qemu64` with `thread=multi`, 1
    vCPU, 2 GiB, `nokaslr`, generic KASAN and lockdep. The guest puts
    TBF over QFQ on a veth and sends 512-byte frames. The dequeue counts
    are `pre=62`, `gap=6`, and `final=80`.
  - Without this patch the guest reached `phase drop-b tx=70 sent=171`
    and then reported
    `BUG: KASAN: slab-out-of-bounds in qfq_choose_next_agg+0x303/0x5b0`
    and `Read of size 8 at addr ffff888006724a10 by task qfq-rotate/50`.
    The trace includes `qfq_dequeue`, `tbf_dequeue`, `__dev_queue_xmit`,
    and `packet_sendmsg`. The kernel then printed
    `Kernel panic - not syncing: Fatal exception in interrupt`.
  - With this patch the guest printed
    `done pre=62 gap=6 final=80 tx=150`, `debug_locks=1`, and
    `qfq-slot-rotation test: 0 checks failed`. That log has no KASAN
    line, no oops, and no lockdep warning.
  - `net/sched/sch_qfq.o` has no warning with `W=1` for GCC or Clang,
    with generic KASAN and lockdep. `ci/qfq-slot-rotation` runs the guest.

- `0131` packs the CHOKe ring before an admit that would step `tail` onto
  `head`. It is Junyoung Jang's `e6e7752ec141` ("net/sched: sch_choke: fix
  skb leak on packet ring wrap"), which Linux 7.4 does not contain. Only
  `net/sched/sch_choke.c` changes. The hunks apply with no edit. Nothing
  else in the series edits that file. `0098` edits the dequeue loops of
  `fq`, `fq_codel`, `fq_pie`, `sfq` and `drr`. `0108` edits
  `net/sched/sch_api.c`. This patch does not. CHOKe treats an empty ring
  as `head == tail`. An interior match clears that slot and decrements
  `qlen` without shrinking the span. With `limit` 4 the unpatched mask is
  7. Enough holes let the span reach the mask while `qlen` is still below
  the limit, and the next admit steps `tail` onto `head`. Dequeue then
  returns nothing, so the queued packet is not delivered. The ring is now
  sized to at least `2 * limit + 1` slots. When the span reaches the mask,
  the live packets are packed in order before the packet is admitted.
  develop had already published `0124`, so this backport is `0131`.
  - One QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no
    KVM, 2 vCPUs, 2 GiB, generic KASAN with stack instrumentation and
    lockdep. The guest stopped the single transmit queue and matched a
    flow that was not at the head until the span reached the mask.
  - Without this patch the result was
    `kernel=old head=0 tail=0 qlen=4 span=0 mask=7 limit=4 matched=4 live=4 delivered=0 wrapped=1 compress=0 anchor=0 steps=13`.
    Dequeue delivered nothing.
  - With this patch the result was
    `kernel=new head=0 tail=4 qlen=4 span=4 mask=15 limit=4 matched=12 live=4 delivered=4 wrapped=0 compress=1 anchor=1 steps=49`.
    All 4 queued packets were delivered, including the anchor. Neither
    guest reported a KASAN fault or a lockdep warning, and `debug_locks`
    stayed 1.
  - `net/sched/sch_choke.o` has no warning with `W=1` for GCC or Clang.
    `ci/choke-ring-wrap` runs the guest. Drop the patch when the base
    kernel has e6e7752ec141.

## 7.4-17 - 2026-12-29

- `0119` reports a short writeback `FUSE_WRITE` and refuses a store into a
  bad inode. It is Miklos Szeredi's `7eb8743b0639` ("fuse: report
  short FUSE_WRITE replies from the writeback path"), `2bb86348b073`
  ("fuse: torn read of i_size in __fuse_copy_file_range()"), and
  `2e8bc2927fa5` ("fuse: check for bad inode in fuse_page_mkwrite()").
  Mainline merged them for Linux 7.5 in that order. Linux 7.4 does not
  contain them. The hunks do not depend on one another. Only
  `fs/fuse/file.c` changes. `0115` edits readahead in the same file and
  is not touched. This backport is `0119`.
  - One QEMU TCG boot of each kernel, `qemu64` with `thread=multi`, 2
    vCPUs, 2 GiB, generic KASAN and lockdep. The daemon answered one
    writeback `FUSE_WRITE` of `short` at offset 0, length 4096, with
    reply size 2048. `pwrite` returned 4096 and `pread` of `bad` returned
    4096 on both kernels. The forced `statx` returned errno 5 on both.
    Neither kernel sent the tail: one write, `tail=0`.
  - Without this patch `fsync` returned 0 and the store into the bad
    inode completed (`sigbus=0`).
  - With this patch `fsync` returned 5 and the store raised `SIGBUS`
    (`sigbus=1`). Neither guest reported a KASAN fault or a lockdep
    warning. `fs/fuse/file.o` has no warning with `W=1` for GCC or Clang.

- `0120` returns the `2*HZ` cap from `calculate_high_delay()` when
  `max_overage * max_overage * HZ` wraps. It is Hui Zhu's `8c39188733b1`
  ("mm: memcg: fix memory.high throttle lost to u64 overflow"), which
  Linux 7.4 does not contain. The diff is that commit with no edit. It
  applies on top of `0075`, `0085`, `0087` and `0097`. Only
  `mm/memcontrol.c` changes. `memory.high` has no lower bound. At HZ
  1000 the product wraps once a cgroup is about 130 times over its
  limit, and the wrapped value can be 0. With `memory.high` of one page
  and usage of 2049 pages, `max_overage` is 2^31, the product is 0, and
  the caller takes the `penalty_jiffies <= HZ / 100` exit. That skips
  the sleep and the reclaim retry. `check_mul_overflow()` returns
  `MEMCG_MAX_HIGH_DELAY_JIFFIES` (`2*HZ`) when the product wraps.
  - One QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and
    no KVM, 2 vCPUs, 2 GiB, generic KASAN and lockdep, HZ 1000. The
    guest put a user task in a cgroup, set `memory.high` to 4096 bytes
    and `memory.max` to 2049 pages, and touched one page so usage became
    2049.
  - Without this patch `schedule_timeout_killable` was not entered:
    calls 0, timeout none.
  - With this patch it was entered once, with timeout 2000.
  - Usage was 2049 pages and `memory.high` was 4096 bytes on both.
    Neither guest reported a KASAN fault or a lockdep warning.
    `mm/memcontrol.o` has no warning with `W=1` for GCC or Clang.

- `0121` returns 0 from `BTRFS_IOC_SUBVOL_SYNC_WAIT` with
  `BTRFS_SUBVOL_SYNC_WAIT_FOR_ONE` once the cleaner has dropped the deleted
  subvolume, and `FS_IOC_GETFSLABEL` writes the terminating NUL. It is
  Shao Mingyin's `aa897643068d` ("btrfs: return success when the waited
  subvolume is gone") and `871e7cab39fc` ("btrfs: return a NUL-terminated
  label from FS_IOC_GETFSLABEL"), which mainline merged for Linux 7.5 and
  which Linux 7.4 does not contain. Only `fs/btrfs/ioctl.c` changes, on
  top of `0109`. The hunks apply with no edit. Nothing else in the series
  edits that file. `fs/btrfs/inode.c` and `fs/btrfs/bio.c` are not touched.
  `CONFIG_BTRFS_EXPERIMENTAL` stays off. The old success check is
  `refs == -1`, which never happens: `refs` starts at -1 and is set only
  when the root is found, and a missing root returned `-ENOENT` before
  that check. A subvolume queued for cleaning has `refs == 0`. Once the
  cleaner drops it, the ioctl returned `-ENOENT`, the same error as an id
  that never existed. A missing root after the wait has started is now
  success, and the waited id is copied back. An id that was never there
  still returns `-ENOENT`. `FS_IOC_GETFSLABEL` copied `strnlen()` bytes
  and left out the NUL. The copy is now `len + 1` bytes. A label that
  fills the superblock is terminated at the last byte before that copy.
  This backport is `0121`.
  - One QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no
    KVM, 2 vCPUs, 2 GiB, virtio-blk, crc32c, generic KASAN and lockdep.
    The guest set the label `rg121` and filled an `FSLABEL_MAX` buffer
    with `X` before `FS_IOC_GETFSLABEL`. It created subvolume 256, deleted
    it, and called `WAIT_FOR_ONE`. The dead-root count went from 0 to 1,
    and that was the only attempt.
  - Without this patch the wait returned -1 with errno 2 after 61424145
    us. The first eight label bytes were `7267313231585858`. Byte 5 and
    byte 6 were both 88.
  - With this patch the wait returned 0 with errno 0 after 60400155 us,
    and the copied id was 256. The first eight label bytes were
    `7267313231005858`. Byte 5 was 0 and byte 6 stayed 88.
  - Id 999999, which never existed, returned -1 with errno 2 in 111 us
    without the patch and in 122 us with it.
  - Neither guest reported a KASAN fault. `debug_locks` stayed 1.
    `fs/btrfs/ioctl.o` has no warning with `W=1` under GCC in that
    configuration. The w1 job checks GCC and Clang.
    `ci/btrfs-subvol-wait` runs the guest.
- `0122` refreshes space info after a shrink undoes a failed relocation.
  It is Qu Wenruo's `b6064073f5e3` ("btrfs: refresh space info after
  undoing a failed device shrink"), which Linux 7.4 does not contain.
  Only `fs/btrfs/volumes.c` changes, and the hunk applies with no edit.
  Nothing else in the series edits that file. `0105` and `0109` do not
  edit `volumes.c`. `btrfs_shrink_device()` updates the per-profile
  available space when it shrinks the in-memory device size. If
  relocation then fails with `-ENOSPC`, the undo path restores
  `total_bytes`, `total_rw_bytes` and `free_chunk_space`, and leaves
  the per-profile numbers and `space_info->full` set for the smaller
  size. The next chunk allocation returns `-ENOSPC` until something
  else clears the flag, even though the bytes came back. The undo path
  now calls `btrfs_clear_space_info_full()` and
  `btrfs_update_per_profile_avail()`, as `btrfs_grow_device()` already
  does. This backport is `0122`.
  - `ci/btrfs-shrink-enospc` fills a 2 GiB single-profile filesystem
    until the data chunks are full and the device can still hold
    another chunk, then resizes the device to 268435456. The following
    write asks for 33554432 bytes. That is more than the 25165824 bytes
    free in the data chunks.
  - One QEMU TCG boot of each kernel, `qemu64` with `thread=multi`,
    2 vCPUs, 2 GiB, virtio-blk, generic KASAN and lockdep. Those boots
    ran the v7.4-16 series through `0118`, one kernel with this patch
    and one without it. `uname` prints 7.4.0. The log prints
    `BORE CPU Scheduler modification 7.0.6`. Both boots returned errno 28
    from the resize and
    restored the device size to 2147483648. Unallocated
    space was 1472200704. Data chunks were 444596224 bytes, with
    419430400 used and 25165824 free. The chunk size was 218103808.
    `fsync` returned 0. `debug_locks` stayed 1. Neither guest reported
    a KASAN fault or a lockdep warning.
  - Without this patch the write returned errno 28 after storing
    25100288 bytes, and the data chunks stayed 444596224.
  - With this patch the write returned 0 after storing 33554432 bytes,
    and the data chunks grew from 444596224 to 662700032. That is one
    more chunk of 218103808 bytes.
  - `fs/btrfs/volumes.o` has no warning with `W=1` for GCC or Clang,
    under generic KASAN and lockdep.
- `0123` does not queue a zram slot that writeback has already queued. It is
  Xu Rao's `a8869aa1c361` ("zram: avoid duplicate slots in batched
  writeback"), which mainline merged for Linux 7.5 and which Linux 7.4 does
  not contain. The hunk applies on top of `0086` with no edit. Only
  `drivers/block/zram/zram_drv.c` changes. Besides `0086`, nothing else
  in the series edits that file. This patch does not edit
  `drivers/block/zram/zcomp.c`.
  `writeback_store()` calls `scan_slots_for_writeback()` once for each
  `page_index` or `page_indexes` argument and keeps going. The first range
  sets `ZRAM_PP_SLOT` and queues the slot. A later range that covers that
  slot did not look at the flag, so the slot was queued again. Each queued
  entry reserves its own block of the backing device, and for the tested
  request both writes are submitted before the first completion clears
  the flag. The second completion then drops its block from the bitmap,
  so `bd_count` can read 1 while the page was written twice. The scan now
  skips a slot that already has `ZRAM_PP_SLOT`, while the slot lock is
  held. This backport is `0123`. Drop it when the base kernel is 7.5.
  - `ci/zram-writeback` writes one page at index 7, marks every slot idle,
    and stores `page_index=7` twice. The backing device is a 1 MiB file on
    tmpfs, attached with `losetup` before `disksize` is set to 4 MiB. The
    guest counts copies of that page on the loop device and the 512-byte
    blocks `stat` reports for the file.
  - One QEMU TCG boot of each kernel, `qemu64` with `thread=multi`, 2 vCPUs,
    2 GiB, generic KASAN and lockdep. Without this patch the result was
    `copies=2 nonzero=2 bd_count=1 bd_reads=1 bd_writes=2 store=0 readback=0
    sectors=16`. With it the result was `copies=1 nonzero=1 bd_count=1
    bd_reads=1 bd_writes=1 store=0 readback=0 sectors=8`. The store and the
    readback returned 0 on both kernels. Neither guest reported a KASAN
    fault or a lockdep warning, and `debug_locks` stayed 1.
    `drivers/block/zram/zram_drv.o` has no warning with `W=1` for GCC or
    Clang.
- `0124` restores the native IPv6 operations when a dual-stack socket
  reconnects after an IPv4-mapped connection. It is Eric Dumazet's
  `a970e67a3d50` ("tcp: restore IPv6 operations when reconnecting a reused
  dual-stack socket"), which Linux 7.4 does not contain. Only
  `net/ipv6/tcp_ipv6.c` changes. The hunk applies with no edit, and nothing
  else in the series edits that file. `0003` and `0041` edit `net/ipv4/tcp.c`,
  `net/ipv4/tcp_input.c` and `net/ipv4/tcp_output.c`. `0045` also edits
  `net/ipv4/tcp.c`. This patch does not.
  `tcp_v6_connect()` to an IPv4-mapped address switches the socket to
  `ipv6_mapped`, `tcp_v4_do_rcv` and `tcp_sock_ipv6_mapped_specific`. Those
  are restored on the `tcp_v4_connect()` error path only. `tcp_disconnect()`
  leaves them in place. A later `connect()` to a native IPv6 address now puts
  them back. Without that, an IPv6 segment queued while the socket lock is
  held is processed by `tcp_v4_do_rcv()`. A reset from that path calls
  `tcp_v4_send_reset()`, and `__ip_options_echo()` reads the IPv6 destination
  options as IPv4 options. A 384-byte destination options header makes that
  copy 47 bytes into the 40-byte reply buffer.
  - One QEMU TCG boot of each kernel, `qemu64` with `thread=multi` and no
    KVM, 2 vCPUs, 2 GiB, generic KASAN with stack instrumentation and
    lockdep. The guest connects an IPv6 socket to `::ffff:127.0.0.1`,
    disconnects with `AF_UNSPEC`, connects to `::1`, and injects 24 TCP
    segments that carry a 384-byte destination options header. The patched
    guest repeats that four times and does not stop at the first one.
    The guest leaves MPTCP off. `ci/tcp-v6-reconnect/w1.sh` builds with
    MPTCP off, so that build does not compile the MPTCP branch.
    MPTCP-on builds compiled with 0 warnings.
  - Without this patch the native connect stayed in SYN_SENT (state 2)
    on port 47854. The injected segment was sport 46063, dport 47854,
    seq 0 and ack 0. The attempt reported
    `kasan=1 v4_reset=28 v4_do_rcv=24 v6_do_rcv=0 v6_send_reset=0 ipe=26 sent=24 native=2 state=2`.
    The result was
    `kasan=1 v4_reset=28 v4_do_rcv=24 v6_do_rcv=0 v6_send_reset=0 ipe=26 sent=24 native=2 state=2 attempts=1`.
    The log said
    `BUG: KASAN: stack-out-of-bounds in __ip_options_echo+0x4b8/0x650` and
    `Write of size 47 at addr ffff8880030af958 by task reconnect/62`. The
    call chain was `__ip_options_echo`, `ip_send_unicast_reply`,
    `tcp_v4_send_reset`, `tcp_v4_do_rcv`, `__release_sock`, `release_sock`,
    `do_tcp_setsockopt`. The trace lines were
    `v4rst: (tcp_v4_send_reset+0x4/0x1640)` and
    `v4do: (tcp_v4_do_rcv+0x4/0x5d0)`.
  - With this patch each of the four attempts reached ESTABLISHED
    (native state 1) and the peer FIN moved the socket to CLOSE_WAIT
    (state 8). The first injected segment was sport 44955, dport 52426,
    seq 683708953 and ack 3167195635. Each attempt reported
    `kasan=0 v4_reset=0 v4_do_rcv=0 v6_do_rcv=29 v6_send_reset=24 ipe=0 sent=24 native=1 state=8`.
    The result was
    `kasan=0 v4_reset=0 v4_do_rcv=0 v6_do_rcv=29 v6_send_reset=24 ipe=0 sent=24 native=1 state=8 attempts=4`.
    The trace lines were `v6do: (tcp_v6_do_rcv+0x4/0xaa0)` and
    `v6rst: (tcp_v6_send_reset+0x4/0xa20)`. The log had no KASAN report
    and no lockdep warning.
  - `net/ipv6/tcp_ipv6.o` has no warning with `W=1` for GCC or Clang, with
    generic KASAN and lockdep. `ci/tcp-v6-reconnect` runs the guest. Drop
    the patch when the base kernel has a970e67a3d50.

## 7.4-16 - 2026-12-29

- `0113` counts a discard bio that does not continue the previous one as its
  own segment when the queue takes a single range. It is Alexander Ivanov's
  `2b61605ba140` ("block: fix segment count of a gapped discard on a
  single-range queue"), which mainline merged for Linux 7.5 and which Linux
  7.4 does not contain. Only `block/blk-merge.c` changes. The hunk applies
  with no edit, and nothing else in the series edits that file.
  `blk_recalc_rq_segments()` counted one segment for every discard on a
  single-range queue. A request merged on dm-multipath while the origin still
  allowed a gap kept that gap when it was cloned onto virtio-blk. The clone
  was counted as one segment, so virtio-blk discarded the contiguous span from
  the first sector through the sum of the bio lengths. The blocks in the gap
  were discarded, and the requested blocks past that sum were kept. A bio that
  does not start where the previous one ended is now its own segment, and
  `blk_insert_cloned_request()` rejects the clone. develop had already
  published `0112` for the zswap writeback fix, so this backport is `0113`.
  - One QEMU TCG boot of each kernel, 2 vCPUs, 2 GiB, virtio-blk and nvme,
    generic KASAN and lockdep. The virtio-blk queue reported 1 discard
    segment and the nvme queue reported 256. dm-multipath inherited 256, and
    after the table reload it reported 1. The guest wrote `0x5A` across
    196608 bytes, then suspended the dm queue and submitted two 65536-byte
    discards with a 65536-byte gap. `BLKDISCARD` holds the inode lock until
    it returns, so the guest submits both bios under one plug. That submitter
    is built only into this guest, not into the package. Both bios merged:
    inflight was 1 and discard merges were 1, on both kernels.
  - Without this patch both discards returned 0. The first range and the gap
    were 65536 zeros each, and the second range stayed 65536 bytes of `0x5A`.
    The first eight bytes of the gap were `0000000000000000`.
  - With this patch the clone was rejected: the log said
    `over max segments limit. (2 > 1)`, multipath failed path `253:0`, and
    both discards returned 5. The first range, the gap, and the second range
    each stayed 65536 bytes of `0x5A`. The first eight bytes of the gap were
    `5a5a5a5a5a5a5a5a`.
  - Neither guest reported a KASAN fault or a lockdep warning.
    `block/blk-merge.o` has no warning with `W=1`. `ci/discard-gap` runs
    that guest.

- `0114` skips the queue quiesce when the default elevator is attached.
  It is Qiliang Yuan's 335fb7c7b897 ("block: skip quiescing the queue for
  the default elevator"), which mainline merged for Linux 7.5 and which
  Linux 7.4 does not contain. The diff is that commit with no edit. It
  stays in `block/elevator.c` and `block/elevator.h`. Nothing else in the
  series edits those files. `0101` stays in `block/fops.c`, and this patch
  does not edit `block/blk-merge.c` or `block/fops.c`.
  `elevator_set_default()` attaches `mq-deadline` from
  `blk_register_queue()`, before the disk is openable, so only passthrough
  requests can reach the queue. The queue is frozen and dispatch work is
  cancelled. `elevator_switch()` still quiesced every switch, and each
  default elevator waited for an RCU grace period. The switch now skips
  that quiesce when `elevator_set_default()` asks it to. A later change
  of the scheduler still quiesces.
  - One QEMU TCG guest of each kernel, `qemu64`, 4 vCPUs, 2 GiB, generic
    KASAN and lockdep. `scsi_debug` was loaded with 8 LUNs while the
    function-graph tracer recorded `elevator_set_default` and
    `blk_mq_quiesce_queue`. Both kernels registered `sda` through `sdh`,
    and each scheduler read `none [mq-deadline]`. Without this patch each
    of the 8 calls contained one `blk_mq_quiesce_queue`, 8.3 ms to 16.4 ms.
    With it each call was a leaf, and `blk_mq_quiesce_queue` ran 0 times.
    No call of that function sat outside `elevator_set_default` on either
    kernel. The whole call took 123.0 ms to 147.1 ms without the patch and
    113.9 ms to 143.6 ms with it, so this guest does not show a shorter
    registration. The trace buffer dropped nothing. Neither guest reported
    a KASAN fault or a lockdep warning. `block/elevator.c` has no warning
    with `W=1` for GCC and Clang, with generic KASAN, lockdep, and
    `CONFIG_MQ_IOSCHED_DEADLINE=y`. `ci/elevator-default` runs that guest.

- `0115` fixes the async readahead check while a FUSE connection is
  congested, from Luis Henriques's `7a44c4abe110` ("fuse: fix async
  readahead check during congestion"). Linux 7.4 does not contain it.
  The hunk is that commit with no edit, and it stays in `fs/fuse/file.c`.
  Nothing else in the series edits that file. `fs/fuse/fuse_i.h` and
  `fs/fuse/sysctl.c` are not touched.
  - One readahead window is a synchronous part and an async tail. A page
    that is already cached splits the window, and `readahead_count()` is
    then the size of that fragment while `ra->async_size` is still the
    whole window. The old check drops a fragment shorter than the async
    tail even when the fragment starts in the synchronous part, so the
    async pages after the cached page are not requested by this readahead.
    The index of the fragment is what decides.
  - A QEMU TCG guest, `qemu64`, 2 vCPUs, 2 GiB, generic KASAN and lockdep,
    and `CONFIG_FUSE_FS=y`. The daemon answers `FUSE_INIT` with
    `max_background` 1 and `congestion_threshold` 1. The file is 21 pages
    and the window is 32 pages, so the async tail starts at page 16.
    Page 10 is read first and stays cached. A sequential fault of page 0
    then reads. Without this patch the daemon logs
    `READ offset=40960 length=4096` and `READ offset=0 length=40960`,
    and does not log pages 11-20. With it the daemon also logs
    `READ offset=45056 length=40960` after the reply to the first read.
    That is pages 11-20, including pages 16-20. One background slot holds
    the second read until the first reply. Page 10 is not read again.
    Neither guest reported a KASAN fault or a lockdep warning.
    `fs/fuse/file.o` has no warning with `W=1` on that configuration.
    `ci/fuse-async-ra` runs that guest.

- `0116` stops a tick that is still due before a `nohz_full` CPU returns
  to user space, and does not treat polling idle as dynticks idle. Two
  commits that mainline merged for Linux 7.5: `726f0bebc686` ("tick/nohz:
  Re-evaluate the tick on return to user space") and `9a4096ac1229`
  ("sched/idle: Don't handle polling idle as dynticks idle"). Linux 7.4
  has neither. Only `include/linux/tick.h`, `kernel/context_tracking.c`,
  `kernel/time/tick-sched.c` and `kernel/sched/idle.c` change.
  `kernel/sched/fair.c`, `kernel/sched/core.c`, `kernel/sched/deadline.c`
  and `kernel/sched/bore.c` are not touched. develop had already
  published `0112`, so this backport is `0116`.
  - On a `nohz_full` CPU the tick is re-evaluated on IRQ exit and on
    idle exit. A tick left running in the kernel, because a dependency
    was cleared without a kick or because a timer was cancelled, fires
    once in userspace before the next IRQ exit stops it. Context
    tracking now stops it before userspace resumes. When the tick is
    already stopped, this is a few flag tests.
  - `TS_FLAG_INIDLE` tells nohz that the idle loop owns the tick.
    `idle=poll` set that flag while polling, and `cpu_idle_poll()` does
    not return to the idle loop when an interrupt arrives, so a
    restarted tick kept running until `TIF_NEED_RESCHED`. Dynticks idle
    is now entered only from `cpuidle_idle_call()`, and left before
    `cpu_idle_poll()`. While polling, the tick is managed on IRQ exit
    as for a running task. On a `nohz_full` CPU it stays stopped.
  - One QEMU TCG boot of each kernel, `thread=multi` and no KVM,
    `qemu64`, 2 vCPUs, 2 GiB, generic KASAN and lockdep, booted with
    `nohz_full=1 rcu_nocbs=1 idle=poll`. A thread pinned to CPU 1 slept
    500 ms so that CPU entered poll idle, then spun in userspace for
    1 s. The parent, pinned to CPU 0, read CPU 1's local-timer count in
    `/proc/interrupts` when the sleep started, when the thread was back
    in userspace, and when the spin ended. It did not read `/proc`
    during the spin. CPU 1 idle time rose on both kernels, from 994 to
    1041 without the patch and from 814 to 863 with it. Those are
    `USER_HZ` ticks of 10 ms: 47 ticks and 49 ticks, about 0.5 s. The
    kernel runs at `HZ` 1000. During the sleep the local timer rose by
    440 without the patch and by 5 with it. During the spin it rose by
    12 on both kernels. This guest measures `9a4096ac1229` only. It does
    not measure `726f0bebc686`. The spin does not keep a tick of about
    1000 Hz on either kernel: the first IRQ exit after idle exit stops a
    tick that polling idle had restarted.
    Neither guest reported a KASAN fault or a lockdep warning.
    `ci/nohz-poll-tick` runs that guest. `tick-sched.c`,
    `context_tracking.c` and `idle.c` have no warning with `W=1` under
    GCC in that configuration. Drop the patch when the base kernel is
    7.5.

- `0117` does not take the XFS IOLOCK for `POSIX_FADV_WILLNEED`. It is
  Josef Bacik's `4544bb18ff1c` ("xfs: don't take the IOLOCK for
  POSIX_FADV_WILLNEED"), which mainline merged for Linux 7.5 and which
  Linux 7.4 does not contain. Only `fs/xfs/xfs_file.c` changes. The hunks
  apply with no edit. Nothing else in the series edits that file.
  `0060` ignores `POSIX_FADV_DONTNEED` and `POSIX_FADV_RANDOM` for a file
  the caller could not write, and it leaves `POSIX_FADV_WILLNEED` alone.
  - `xfs_file_fadvise()` took `XFS_IOLOCK_SHARED` for
    `POSIX_FADV_WILLNEED` and then called `generic_fadvise()`. A buffered
    write holds `XFS_IOLOCK_EXCL` for the copy, so `posix_fadvise` and
    `readahead(2)` waited behind that writer. Commit `40144e49ff84` added
    the lock so readahead would not race a hole punch. Since
    `2433480a7e1d`, readahead and hole punch take the invalidate lock, so
    the IOLOCK is not what closes that race. The file operations no
    longer set `.fadvise`, and the advice goes through `generic_fadvise()`.
  - An unaligned direct write that fails halfway can leave stale pages
    that this readahead brought in. Aligned direct writes already do that.
  - The last patch in 7.4-15 is `0112`. 7.4-16 also has `0113`
    through `0116` and `0118`. This backport is `0117`. Drop it when the base
    kernel is 7.5.
  - Five alternating QEMU TCG boots of each kernel, `qemu64` with
    `thread=multi`, 2 vCPUs, 2 GiB, virtio-blk, a 6 MiB file, generic
    KASAN and lockdep. One process looped buffered `pwrite`. Its buffer
    was dropped before each write, so the copy faulted those pages while
    the IOLOCK was held. Another process issued 40
    `posix_fadvise(..., POSIX_FADV_WILLNEED)` calls covering that file
    and summed their times. Without this patch the sum was 6.274 s to
    7.209 s, median 6.839 s. With it the sum was 0.608 s to 0.686 s,
    median 0.628 s. Every call returned 0. No boot reported a KASAN fault
    or a lockdep warning. Those boots ran the v7.4-15 series through
    `0112`, one kernel with this patch and one without it. `uname` prints
    7.4.0. `fs/xfs/xfs_file.c` has no warning with `W=1` under generic
    KASAN and lockdep. The harness defaults to an 18 MiB file, because a
    faster host finished this 6 MiB file in 3.130 s without the patch.
    A patched run must finish in under 3 s, an unpatched run must take
    over 5 s, and the unpatched sum must be at least 4 times the patched
    sum.

- `0118` supports a registered file for `IORING_OP_EPOLL_CTL`. It is Dominik
  Maier's `2fead013c623` ("io_uring/epoll: support fixed files for
  IORING_OP_EPOLL_CTL"), which Linux 7.4 does not contain. The diff is that
  commit with no edit. It applies on top of `0099`. `0099` adds
  `IORING_OP_COPY_FILE_RANGE` at the end of `io_uring/opdef.c` and does not
  change the `IORING_OP_EPOLL_CTL` entry. `0106` edits neither
  `io_uring/epoll.c` nor `io_uring/opdef.c`. Only those two files change.
  `EPOLL_CTL` stored `sqe->fd` and looked that number up in the normal
  descriptor table, so `IOSQE_FIXED_FILE` was ignored. `EPOLL_WAIT` already
  uses `.needs_file` and `req->file`. `EPOLL_CTL` now does the same and
  passes `req->file` to `do_epoll_ctl_file()`. The descriptor added to the
  set is still `sqe->off`, and it is still a normal fd. develop had already
  published `0114`, and this backport is `0118`.
  - `ci/io-uring-epoll-fixed` creates an epoll fd and a pipe, closes fd 0,
    and registers the epoll fd at fixed slot 0. fd 0 is not open and is not
    the epoll fd. The guest submits `IORING_OP_EPOLL_CTL` with
    `IOSQE_FIXED_FILE` and `sqe->fd` 0 to add the read end of the pipe, writes
    one byte, and calls `epoll_wait`.
  - One QEMU TCG boot of each kernel, `qemu64`, 2 vCPUs, 2 GiB, generic KASAN
    and lockdep. The completion was -9 without this patch and 0 with it.
    `epoll_wait` returned 0 events without it and one event for the pipe
    with it. Neither guest reported a KASAN fault or a lockdep warning.
    `io_uring/epoll.o` and `io_uring/opdef.o` have no warning with `W=1`
    for GCC or Clang.

- `docs/v74-15-evidence.org` records the guest and the limits for
  `0101` through `0112`. v7.4-13 shipped `0101` through `0104`,
  v7.4-14 shipped `0105` through `0107`, and v7.4-15 shipped `0108`
  through `0112`. The start page names `0104`, `0105`, `0109`, and
  `0112` with the counts already in those sections, and it records
  the zswap writeback result. The dirty-ring note says the guest did
  not preempt the push, so the preemption race from `8edb2a45c382`
  was not shown. The patch index points at that page. The nine
  patches that first shipped in 7.4-11 are `0085`, `0088` to `0090`,
  `0092`, and `0097` to `0100`.

- The gup-fast harness drains the console before poweroff, so the
  summary line stays whole. The amd-pstate harness copies its results
  out of the ring buffer before it prints them, and it drops the
  early console once the real one is up. The memcg-high guest stops
  khugepaged after one huge page once `memory.high` is crossed.
  `high_work` reclaims one batch and does not throttle that kernel
  thread, so the check allows the same 4 MiB overshoot a remote
  charge already allows. The unpatched guest drops `0075` in place,
  because a later patch makes reversing `0075` reject. The unpatched
  selftest reading is 42496 KiB, inside that allowance, so the event
  and queue counts are what reject it.

- The discard-gap harness quiets the serial console while the guest
  prints the discard results, then dumps the kernel log before the
  init sentinel. It raises the console again before that line, so a
  later warning still reaches the serial log. The run fails on a
  QEMU timeout, on a compiler diagnostic from `W=1`, and unless a
  kept gap was rejected with errno 5 on a one-segment queue.

## 7.4-15 - 2026-12-28

- `0108` validates a qdisc size table before `->change()`, from Jamal Hadi
  Salim's `9a03520119de` ("net/sched: validate the size table before a qdisc
  change"). Linux 7.4 does not contain it. The hunk is that commit with no
  edit, and it stays in `net/sched/sch_api.c`. `0098` edits the dequeue loops
  of `fq`, `fq_codel`, `fq_pie`, `sfq` and `drr`, and does not edit this file.
  `qdisc_change()` ran `->change()` and only then parsed `TCA_STAB`. A request
  with valid options and an empty size table returned `-EINVAL` after the new
  options were committed. `qdisc_create()` already checks the table before
  `->init()`. The change path now parses the table first, and drops the new
  table when the callback rejects the request.
  - A QEMU TCG guest, 2 vCPUs, 2 GiB, generic KASAN and lockdep, and `sch_netem`
    built in, entered a user and network namespace and added `netem` on `lo`
    with a delay of 20 ms. One `RTM_NEWQDISC` then set the delay to 100 ms and
    carried an empty `TCA_STAB`. The call returned `-EINVAL` on both kernels
    (`errno` -22). A dump showed 100000000 ns without this patch and 20000000
    ns with it. `lo` transmitted no packet (`tx_delta` 0). The guest reported
    no KASAN fault and no lockdep warning. `ci/qdisc-stab` runs that guest.

- `0109` fixes an fsync of a file logged only as existing, lookups in a
  deleted subvolume, and the two ends of the subvolume sync queue. The
  commits are `cdf31e7ac250` ("btrfs: fix fsync of an evicted file logged
  only as existing"), `e535c6124aa3` ("btrfs: refuse lookups in a deleted
  subvolume") and `41d31684b01d` ("btrfs: fix swapped PEEK_FIRST and
  PEEK_LAST of subvolume sync wait"). Linux 7.4 has none of them. Only
  `fs/btrfs/inode.c` and `fs/btrfs/ioctl.c` change. The files owned by
  `0105` are not touched, and neither is the include added by `0097` in
  `fs/btrfs/compression.c`. `CONFIG_BTRFS_EXPERIMENTAL` stays off.
  - A directory fsync logs a new file with `LOG_INODE_EXISTS`. That sets
    `logged_trans` and leaves `last_log_commit` alone. An inode that was
    evicted and loaded again starts with `last_sub_trans` and
    `last_log_commit` both 0, so it looks already logged. `fsync` returns
    0 and the data is not in the log. After a reset the file size is 0.
    `last_log_commit` now starts at -1, so the inode counts as logged only
    after `LOG_INODE_ALL`.
  - A lookup in a subvolume whose root reference count is already 0
    returns `ENOENT` and does not make a negative dentry.
  - The dead-root list is in deletion order. `PEEK_FIRST` returns the
    oldest queued id, the one the cleaner takes next, and `PEEK_LAST`
    returns the newest. Waiting for that id waits for every deletion
    already queued.
  - One QEMU TCG guest, with `thread=multi` and no KVM, 4 vCPUs, 2 GiB,
    virtio-blk, crc32c, KASAN and lockdep, and `CONFIG_BTRFS_EXPERIMENTAL`
    unset. Two subvolumes were deleted one after the other, and both stayed
    queued. A 64 KiB direct write, then `drop_caches` of 2 with the directory
    held open, then a directory `fsync` and a file `fsync`, then a reset without
    unmount. Without this patch the file came back at size 0. With it the
    size was 65536 and every byte was the written value (`REPLAY bad=0`).
    Both `fsync` calls returned 0 on both kernels. The deleted ids were
    257 then 258, and the queue still held 2. Without this patch
    `PEEK_FIRST` was 258 and `PEEK_LAST` was 257. With it `PEEK_FIRST` was
    257 and `PEEK_LAST` was 258. An open of a name in a deleted subvolume,
    while a directory fd there was still open, returned `ENOENT` on both
    kernels, so this guest does not show that lookup change. No KASAN
    report and no lockdep warning.

- `0110` stops KVM from resetting a dirty ring entry it has not pushed, and
  disables preemption for the push. Two commits of Linux 7.5: `2f64289f7ced`
  (James Houghton) and `8edb2a45c382` (Siddharth Mishra). Only
  `virt/kvm/dirty_ring.c` changes. The pre-fault stop when the ring is full
  is not included, because it edits `virt/kvm/kvm_main.c`.
  - The ring is mapped writable. Userspace can set `KVM_DIRTY_GFN_F_RESET` on
    an entry KVM never pushed. Reset then walks `reset_index` past
    `dirty_index`, `kvm_dirty_ring_used()` underflows, and the next push hits
    `WARN_ON_ONCE()` in `kvm_dirty_ring_push()`. The entry is written where a
    later harvest does not look, so `KVM_RESET_DIRTY_RINGS` does not collect
    it. Reset now stops when the ring has no pushed entry, and `dirty_index`
    is published before the DIRTY flag. Preemption is off for the push, so a
    preempted vCPU cannot push into the same slot and leave a hole.
  - One QEMU TCG boot of each kernel, 4 vCPUs, 2 GiB, generic KASAN and
    lockdep. The emulated processor is AMD with SVM. VMX is not supported on
    that CPU. The guest loads `kvm_amd` (`npt Y`) and runs `KVM_CREATE_VM`
    and `KVM_RUN` on `/dev/kvm` inside the guest. Userspace marked entry 0
    RESET with slot `0xffff` before any push. A guest then wrote `0x12345678`
    to one logged page.
  - Without `0110` the first reset cleared 1 entry, `kvm_dirty_ring_push`
    warned once, and the harvest cleared 0. With `0110` the first reset
    cleared 0, there was no warning, and the harvest cleared 1. The dirty
    entry was slot 1, offset 0, and the stored word was `0x12345678`, on both.
    KASAN and lockdep reported nothing. This run did not preempt the push, so
    the hole from the second commit was not shown.
  - `virt/kvm/dirty_ring.c` has no warning with `W=1`. The `w1` job checks
    that build. Drop `0110` when the base kernel is 7.5.

- `0111` backports six `sched/deadline` fixes that mainline merged for
  Linux 7.5. The commits change only `kernel/sched/deadline.c`, and each
  hunk applies with no change to a line. `a1c968bb8079` skips the
  bandwidth update when a root domain has no active CPU.
  `78bb39f82062` replenishes a throttled task when its timer fires while
  the task is out of the class, so a switch back before the 0-lag time
  leaves a task that can run. `630bfd48a4a8` does not refill a boost from
  parameters a donor has already cleared. `dbb46475fc1e` resets the
  deadline and the runtime when those parameters are cleared, so a later
  entry into the class starts a new period. `5582a6d907c9` needs
  `630bfd48a4a8` first: a task that leaves the class asleep gives its
  bandwidth back. Clearing that donor's parameters exposes an rtmutex
  chain-walk bug. The walk can stop before the end of a chain, and the
  owner keeps a deadline waiter that has left the class. Until the owner
  unlocks, each refill gives the owner no runtime and a deadline of about
  now. Other deadline tasks keep their bandwidth but run late, and
  real-time and fair tasks on that CPU can starve. Two later rtmutex
  fixes cure it. The newest commit in `kernel/locking/rtmutex.c` is
  `9cd2f4e304d9` from 2026-09-19, which is older than this series, so
  those fixes are not in that file to backport. `155b9a1bced5` computes
  the 0-lag time without an overflow, so a task of 3.1s every 4s that
  leaves the class at once does not keep the bandwidth for about 6s.
  develop had already published `0108` for the qdisc size table,
  `0109` for the btrfs evict fsync, and `0110` for the KVM dirty-ring
  reset, so this backport is `0111`. Drop
  this patch when the base kernel is 7.5.
  - A QEMU TCG guest, `qemu64`, 4 vCPUs, 2 GiB, generic KASAN and
    lockdep. The throttled task is 10 ms every 500 ms. One millisecond
    of runtime never reaches the spinner on this kernel. The period is
    500 ms so a `SIGKILL` that lands at the next replenishment is inside
    2 s. The switch back uses a lower bound of the deadline, and the
    clock is read again after the switch. A late switch is retried.
    Eight boots without the patch left the task alive 2 s after
    `SIGKILL`. Eight boots with the patch exited in 10 ms to 996 ms,
    each under 2 s. `sched_rt_runtime_us` is 300000, so one reservation
    of 3.1 s every 4 s fits beside the fair servers and two do not. The
    second `sched_setattr` returned `EBUSY` without the patch, in 289 us
    to 715 us, and 0 with it, in 231 us to 649 us. On the unpatched
    kernel the same call returned 0 after another 8 s. No boot reported
    a KASAN fault or a lockdep warning. `ci/sched-deadline` runs that
    guest.

- `0112` avoids OOM kills during zswap writeback. It is Yosry Ahmed's
  78d2f14c6b12, which mainline merged for Linux 7.5 and which Linux 7.4 does
  not contain. The hunks apply on top of `0085` with no edit. Nothing else in
  the series edits `mm/zswap.c`. Writeback allocates the swap-cache folio with
  `GFP_KERNEL` and charges it to the cgroup that owned the page. That charge
  is not forced when the shrinker runs it, because that path does not have
  `PF_MEMALLOC`. `drop_caches` can start the same writeback, and this guest
  does not call it. A cgroup that is already at `memory.max` can be chosen
  by the OOM killer. The folio is now allocated with `__GFP_NORETRY` and
  `__GFP_NOWARN`, and the shrinker returns `LRU_STOP` when the allocation
  returns `-ENOMEM`. An entry that was already invalidated returns `-ENOENT`,
  so one stale entry does not stop the walk. The later zsmalloc handle
  rewrite and the shrinker `NONSLAB` commits are not included. develop had
  already published `0111` for the deadline admission fixes, so this backport
  is `0112`.
  - One QEMU TCG guest of each kernel, 2 vCPUs, 2 GiB, virtio swap, zstd,
    KASAN and lockdep. A cgroup held a 32 MiB anonymous mapping. `memory.max`
    was lowered until zswap `stored_pages` was 6240, then `memory.max` and
    `memory.swap.max` were set to that cgroup's current usage, and the zswap
    shrinker scanned the cgroup. Without this patch `oom_kill` in
    `memory.events` went from 0 to 1 and the process was killed.
    `reject_reclaim_fail` went from 0 to 16, `written_back_pages` from 0 to
    2941, and `stored_pages` from 6240 to 1. With the patch `oom_kill` stayed
    0 and the process stayed alive. `written_back_pages` went from 0 to 396,
    `reject_reclaim_fail` from 0 to 1, and `stored_pages` from 6240 to 5844,
    which is 6240 minus the 396 pages written back. Neither guest reported a
    KASAN fault or a lockdep warning.

## 7.4-14 - 2026-12-28

- `0105` calculates data checksums off `CONFIG_BTRFS_EXPERIMENTAL`, from Qu
  Wenruo's series of 2026-11-27, and waits for ordered IO in a fast fsync,
  from Josef Bacik. The option stays off in `config.x86_64`. The checksum
  commits are `b3f57bcc14f2` ("btrfs: fix an ASSERT() race with async csum
  generation"), `13060f8ae64c` ("btrfs: make btrfs_fs_info::workers to be a
  regular workqueue") and `4ed238823296` ("btrfs: move async data csum
  generation out of experimental features"). `e8e6ad5eda8c` ("btrfs: make
  fsync wait for all incomplete COW writes") records a failed or truncated
  COW write before `BTRFS_ORDERED_IO_DONE` is set, and `79541ad4ad86`
  ("btrfs: wait for ordered extent IO in fast fsync") waits for that bit
  before the log copies the sums. `end_bbio_data_write()` clears writeback
  before it sets the bit, so a buffered fsync can sleep in the wait. An
  asynchronous direct write has no writeback for the fsync to wait on. The
  barrier before the bit is `smp_mb__before_atomic()`, as in `79541ad4ad86`.
  Zone placement and the rest of the 7.5 btrfs pull are not included. The
  include added by `0097` in `fs/btrfs/compression.c` is not touched.
  develop had already published `0104` for the dst tclassid backport in
  7.4-13, so this backport is `0105`.
  - A QEMU TCG guest, with `thread=multi` and no KVM, 4 vCPUs, 2 GiB,
    virtio-blk, crc32c, KASAN and lockdep, and `CONFIG_BTRFS_EXPERIMENTAL`
    unset, wrote 64 MiB seven times on each kernel, alternating. fio
    `job_runtime` median was 134394 ms without this patch (range 124766 to
    144281) and 135063 ms with it (range 128372 to 148121). The ranges
    overlap, so that is not a measured speed change. A later 4 MiB write
    entered `csum_one_bio_work` on a kworker only with this patch: work hits
    were 0 on every round without it and 2, 3, 2, 3, 2, 3, 3 with it. The
    guest reported no KASAN or lockdep fault. The published percents for the
    series are for SHA256 and BLAKE2b metadata, not this crc32c run.
  - The same kernel, with 1 GiB of RAM and twelve processes spinning,
    overwrote 16 MiB by asynchronous `O_DIRECT` while a fast fsync ran,
    fsynced again after the writes completed, and reset without unmounting.
    Five rounds each read 4096 blocks after remount, with eio 0, stale 0 and
    bad 0. Each fsync during the writes returned 0, and all 16 writes had
    finished by the time it returned. No checksum failure was reported.

- `0106` takes the 24 io_uring fixes that are queued for Linux 7.4 stable, from
  `queue-7.4` at `e82fed8294d1`. They apply without a change to a line.
  - A process whose threads share a polled ring could stay in its exit for
    ever, when one thread reaped the last read of another. With 4 threads and
    `null_blk`, one of the first 5 processes hung in each of 4 boots. After the
    patch all 1000 exited. Nothing was added to the kernel to widen the race.
  - Canceling a `waitid` request that another process had submitted wrote 24
    bytes of `siginfo` into the process that canceled. Now it writes none.
  - A zero-copy receive area that is not aligned to its buffer size gives
    `ERANGE`. Before, the check was missing and the registration went on to the
    driver. The guest's e1000 has no zero-copy receive, so it ended there with
    `EOPNOTSUPP`. No card that has it was tested.
  - `O_DIRECT` writes that a program queued to io-wq before it exited are done.
    Before, 2 of 512 reached the file, and now all do. Buffered writes still get
    lost, 0 of 512 in the worst round with the patch and without it, because the
    page cache gives up when the exit's `SIGKILL` is pending.
  - A device that kept failing a read got it again until it stopped failing, 20
    times in the test. Now the request fails after 2 attempts.
  - A multishot receive with a limit of 100 bytes took 4096, and one with a cap
    of 1024 bytes took 33792 in a row from one socket. Both now keep to it.
    `MSG_WAITALL` joined two `SOCK_SEQPACKET` records, and no longer does.
  - Eight more bugs show without the patch and not with it: a wait for more
    than `INT_MAX` events that returns at once, one 2 GiB ring buffer that is
    handed out twice, fixed files that a failed `IORING_OP_PIPE` removes, a
    request that `fdinfo` leaves out, a 32-bit `sendmsg` that fails when it is
    retried, workers that leave their CPUs after a CPU hotplug, a bundled send
    that stops early, and a zero-copy receive that runs out of buffers that
    were given back.
  - Three of the 24 change nothing on x86_64. `ffec39621f40` (`min_wait_usec`)
    and `2428ce599707` (napi busy polling) fix an overflow of a 32-bit `long`,
    and `cf36347b2896` is for data caches that alias.
  - Four have no reproducer here: `0ec58253028f`, `90101b16b003`,
    `67597874f250` and `ebb178754d2d`. For `d245d78696c9`, 1300 `waitid`
    requests reported the right child on both kernels. It should make many such
    requests cheaper, and no gain was measured.
  - All numbers are from QEMU TCG guests with 4 vCPUs, KASAN and lockdep, which
    reported no fault. A KVM guest showed the same 16 bugs without the patch
    and none with it. There 3 of 512 writes were done before, and 512 after.
    `0099` passes its own checks on such a kernel with `0106`.
  - `IORING_WAITID_MULTISHOT` is not part of this.
  - `ci/io-uring-queue-fixes` has the checks. Drop `0106` when the base kernel
    is a 7.4 stable release that has these commits, or 7.5.

- `0107` lets KVM hand the value of a doorbell to a device outside the VMM,
  from two commits of Linux 7.5: `a23295c68eab` and `c1962eaba76c` (Thanos
  Makatos). With `KVM_IOEVENTFD_FLAG_POST_WRITE`, KVM copies the value to an
  address of the process and then signals the eventfd. An ioeventfd without
  the flag drops the value. Nothing changes until a VMM sets the flag.
  - For 10000 doorbells whose value a device thread gets, `KVM_RUN` returned to
    the VMM 10000 times before and 0 times after. The device got all 10000
    values both times. Writes of 1, 2, 4 and 8 bytes to memory and of 4 bytes to
    a port gave the same, in ten KVM boots of each kernel in turn on an AMD EPYC
    7763, and with KASAN and lockdep on a Xeon 6975P-C. A QEMU TCG guest with
    KASAN and lockdep gave 1000 and 0 for 1000.
  - Each doorbell still leaves the guest: 10202 to 10481 exits before and 10119
    to 10544 after, over the ten boots.
  - A doorbell took the guest 160.6 us (146.7 to 174.4) before and 136.6 us
    (119.2 to 150.9) after, as the median and range of the ten boots. It was
    shorter in each of the ten pairs, and the ranges overlap. An ioeventfd
    without the flag, which `0107` does not change, took 134.5 us (117.5 to
    150.6) and 148.7 us (118.6 to 162.7) there, so boots alone differ by more
    than half of that. The test VM is a guest in a guest of a cloud host, where
    the exit itself is slow. Nothing was timed on the four machines.
  - If KVM cannot write the address, it does not signal, and the doorbell
    returns to the VMM. A second doorbell before the device reads the
    value overwrites the first.
  - While one thread added and removed the ioeventfd and another replaced the
    page, each of 698590 doorbells was one signal or one return. KASAN and
    lockdep reported nothing.
  - `0051`, `0052` and `0062` are as they were. `ci/kvm` passes with `0107`: a
    guest still gets no wall clock and no steal time when they are hidden.
  - `ci/kvm-ioeventfd-post-write` checks this in a KVM guest. Drop `0107` when
    the base kernel is 7.5.

## 7.4-13 - 2026-12-28

### Kernel

- `0101` stops `blkdev_llseek()` from taking the block-device inode lock.
  Buffered reads and writes hold that lock shared for the whole I/O. The
  seek took it exclusive, so a seek waited for buffered reads already in
  flight, and a read that arrived during the seek waited for the seek.
  `fixed_size_llseek()` only needs `i_size_read()`, and the size of a block
  device is updated under `bd_size_lock`. `pread()` and `O_DIRECT` use other
  paths. A seek of a regular file stays as it was. `SEEK_CUR` on one shared
  file description stays serialized by `f_lock`.
  - Five alternating QEMU TCG boots (`qemu64`, 4 vCPUs, 1536 MiB) with
    generic KASAN and lockdep. A 128 MiB ramdisk sits behind dm-delay of
    100 ms (`0 262144 delay` on `/dev/ram0`). Each process opens the raw
    delay device, with no filesystem mounted, and does 20 buffered `lseek`
    plus 100 KiB `read` calls. The blocks are eight apart, so a later read
    misses the page cache. One process: 2.862 s (2.674 to 2.945) before,
    2.857 s (2.693 to 3.218) after, and those ranges overlap. Four
    processes: 10.298 s (9.763 to 11.567) before, 3.446 s (3.376 to 4.564)
    after. Eight processes: 19.628 s (18.779 to 19.973) before, 4.684 s
    (3.900 to 5.496) after. Eight processes finish near one process. With
    the lock they took 6.9 times one process. The gap that remains, 4.684 s
    against 2.857 s, is what the wall clock still shows once the 100 ms
    delays overlap. That remainder fits CPU work under TCG and KASAN on
    four vCPUs, and this run did not time the CPU separately. Each boot
    reported no KASAN fault and no lockdep warning. These wall times are
    QEMU TCG.

- `0102` lets GUP-fast take a large folio that is mapped by PTEs in one step,
  from five commits of Linux 7.5. `O_DIRECT`, `vmsplice`, registered io_uring
  buffers and RDMA get their pages this way. `process_vm_readv` does not.
  - A 16 MiB `O_DIRECT` write from 64 KiB folios called
    `try_grab_folio_fast()` 4096 times before, once for each page. Now it calls
    it 256 times, once for each folio, and 256 calls of `try_grab_folio()` take
    the other 15 pages of each. `vmsplice` has the same counts. Single pages
    need 4096 calls, as before.
  - All 256 folios are marked referenced after the write, before and after.
    `0097` marks a folio once for each run of pages now, not once for each page.
  - While two threads called `MADV_DONTNEED` on a shared mapping, an `O_DIRECT`
    write stored no wrong byte: 347 MiB and 3230 `MADV_DONTNEED` calls in a QEMU
    TCG guest, and 33193 MiB and 3623089 calls in a KVM guest, both with KASAN
    and lockdep. Anonymous memory gave no wrong byte either, with `fork`,
    `MADV_COLLAPSE` and khugepaged in addition. All pins were released, and
    KASAN and lockdep reported nothing.
  - The time to take 16 MiB with `gup_test`, as the median of five KVM boots of
    each kernel in turn. Each cell is without a pin, then with one.

    | Guest and pages | Before | After |
    | --- | --- | --- |
    | AMD EPYC 9V74, 64 KiB folios | 76 us, 113 us | 13 us, 18 us |
    | AMD EPYC 9V74, single pages | 77 us, 116 us | 79 us, 120 us |
    | Xeon Platinum 8573C, 64 KiB folios | 52 us, 84 us | 10 us, 15 us |
    | Xeon Platinum 8573C, single pages | 53 us, 94 us | 55 us, 99 us |

  - Single pages take 2 to 5% longer. The ranges with a pin overlap.
  - This is the time to take the pages and not the speed of a disk. Nothing was
    timed on the four machines.
  - If a page is missing, or khugepaged works on that memory, the rest of the
    request takes the slow path, as before.
  - `ci/gup-fast-batch` checks this in a KVM guest. Drop `0102` when the base
    kernel is 7.5.

- `0103` takes three fixes for `sched_ext` from the branch `for-7.5` of
  `tj/sched_ext`: `822f7ebbcd14` (Peng Huang), `77a227669756` (Kuba Piecuch)
  and `18a5b2b1cd44` (Cheng-Yang Chou). They change nothing until a
  `sched_ext` scheduler is loaded.
  - A fair task that exits just before the scheduler takes over leaves no load
    behind. Its CPU kept a `util_avg` of 1023 or 1024 while the scheduler ran,
    in 13 of 28 such exits. After the patch it was 0 of 25.
  - With that load, the PELT clock of the CPU falls behind once real-time work
    runs there. It advanced 2382 to 2417 ms in 3.0 s and lost 596 to 623 ms.
    After the patch it lost nothing.
  - `ops.enqueue()` sees `SCX_ENQ_CPU_SELECTED` for a wakeup that the target CPU
    enqueues. It was set in 0 of 469 before and in 477 of 477 after. If
    `ops.select_cpu()` did not run, the flag stays clear. Only a scheduler with
    `SCX_OPS_ALLOW_QUEUED_WAKEUP` gets such wakeups.
  - With `SCX_OPS_BUILTIN_IDLE_PER_NODE`, 500 searches for an idle CPU looked at
    a node that has only memory 500 times before and 0 times after. None of the
    four machines has such a node.
  - These numbers are from one QEMU TCG boot of each kernel with KASAN and
    lockdep, 4 vCPUs and 3 nodes. Neither reported a fault.
  - A KVM guest with the same checks agreed, on a Xeon 6973P-C and against 7.4
    without this series. Exits that left load went from 11 of 26 to 0 of 26 on
    an isolated CPU and from 8 of 10 to 0 of 10 on a CPU in the scheduling
    domains, and the clock lost 599 ms of 3.0 s before and nothing after. The
    flag went from 0 of 490 to 496 of 496, and the looks at the empty node from
    500 to 0.
  - The 28 and 25 exits under TCG are on a CPU in an isolated cpuset partition.
    On a CPU in the scheduling domains, TCG gave 0 of 7 before and 0 of 9 after.
    The switch is so slow there that idle balancing removes the load first.
  - A guest always reports full CPU speed, and then the clock cannot fall
    behind. For the clock, a test module set the speed to half.
  - One earlier TCG boot of a kernel without `0103` stopped with an unhandled
    `int3` in `__schedule()` while the scheduler was loaded and unloaded. The
    cause is not known. The KVM guests did not show it.
  - BORE is not touched. Its compiled functions are the same with the patch and
    without it.
  - `ci/scx-fair-wake-node` has the checks. Drop `0103` when the base kernel is
    7.5.

- `0104` moves `tclassid` off the cache line of `__rcuref` in
  `struct dst_entry`. It is mainline commit 24f23927ee6d, which Linux 7.4
  does not contain. The edit is `include/net/dst.h` only. `net/ipv4/route.c`
  stays as `0038` left it.
  On x86-64, `__rcuref` is at byte 64 and `tclassid` sat further along that
  same 64-byte line. With `CONFIG_IP_ROUTE_CLASSID=y`, which `config.x86_64`
  sets, `ip_rcv_finish_core()` reads `tclassid` while another CPU updates
  the reference count. Swapping `expires` with `error`, `__pad` and
  `tclassid` puts `tclassid` on the first line and leaves `__rcuref` at
  byte 64. The struct does not grow.
  - Five alternating QEMU TCG boots (`qemu64`, 4 vCPUs, 3 GiB) with generic
    KASAN and lockdep. The guest has `CONFIG_IP_ROUTE_CLASSID=y`, as
    `config.x86_64` does. The running kernel prints the field offsets.
    Before, `tclassid` is at byte 100 and `__rcuref` at byte 64, both on
    cache line 1, and the struct is 136 bytes. After, `tclassid` is at byte
    28 on line 0 and `__rcuref` stays at byte 64 on line 1. The struct stays
    136 bytes. Every boot printed those offsets.
  - Four TCP connections to 127.0.0.1 echo a 32-byte payload for 5 seconds.
    Operations per second, median of the five boots: 1098 (1077 to 1127)
    before and 1096 (1092 to 1100) after. The ranges overlap. A later boot
    of the same images printed 1116 before and 1054 after, one sample each.
    Each of these boots finished with no KASAN fault, no lockdep warning,
    and no BUG or WARNING. These rates are QEMU TCG.
  - One KVM boot of each kernel, on an Intel Xeon 6975P-C, ran the same
    5 second load. It printed 33332 operations per second before and
    31685 after. The patched sample is 1647 lower. Both boots printed
    the same offsets as the QEMU TCG boots, and neither reported a KASAN
    fault, a lockdep warning, a BUG, or a WARNING. That is one sample of
    each kernel.
  - The upstream message describes a memcached run on another machine. This
    package did not repeat that run, and these notes do not repeat its rate.
  - `net/core/dst.o` and `net/ipv4/route.o` build with `W=1` and no warning
    under `config.x86_64`, and again with generic KASAN and lockdep.
  - `ci/dst-cacheline` checks the lines and the loopback load. Drop `0104`
    when the base kernel has 24f23927ee6d.

## 7.4-12 - 2026-12-27

### Tools

- `scx_rg_seat` is a sched_ext scheduler that follows `cpu.weight` and
  `cpu.max` of cgroups. The `scx` schedulers that the package recommends ignore
  the weights. Nothing starts it. `docs/scheduler-userspace.org` has the use,
  the measurements and the limits.
  - Each CPU has its own queue and its own virtual clock, so what a cgroup runs
    on one CPU does not delay its threads on another.
  - 150 busy threads in a group of weight 5 beside four of weight 100 get their
    twentieth of the CPUs, and none waits for more than a second.
  - The watchdog of sched_ext unloads a scheduler that leaves a thread waiting
    for 30 s. A thread here waits for at most 4.3 s and one short turn of each
    thread before it, also with a weight ratio of 100 million to 1.
  - `ci/scx-rg-seat` checks weights, quotas and the longest wait of any thread
    in a KVM guest.

## 7.4-11 - 2026-12-26

`docs/v74-11-evidence.org` records the before and after for each change
below, including the guest and the limits of the run. A QEMU TCG wall-clock
time is software emulation. It is not a time on the four machines.

### Kernel

- `0085` updates zswap to the state of Linux 7.5 and reads large folios back
  from it.
  - A 64 KiB folio that was swapped out to zswap comes back as one folio.
    Linux 7.4 reads single pages once zswap is on. This needs a swap
    partition; with a swap file the pages come back one by one, as before.
  - If writeback moved a part of the folio to the disk, the fault reads page
    by page. `swpin_fallback` in
    `/sys/kernel/mm/transparent_hugepage/hugepages-64kB/stats/` counts it, and
    `swpin` there now counts folios from zswap as well.
  - A page in zswap is read without swap readahead. A 256 MiB swap file in a
    128 MiB cgroup did 172196 readahead pages in sequential order before and 0
    after, and 13222 to 0 in random order.
  - On an instruction-count guest, 0 of 8192 swapped-out 64 KiB folios came
    back whole before and all 8192 after. A 512 MiB swap-in used 4.865 billion
    instructions before and 4.355 billion after. The swap-out stayed at 21.737
    billion to 21.742 billion. Reading one page of each folio used 0.038
    billion before and 0.543 billion after, because all 16 pages are
    decompressed. `never` in `hugepages-64kB/enabled` turns that off.
  - Wall clock is QEMU TCG, eight paired rounds of that 256 MiB workload:
    157.4 s to 162.6 s sequential (paired median +2.7%). Random order was
    169.1 s (153.1 s to 274.8 s) before and 164.3 s (149.6 s to 271.1 s)
    after. The paired median is -2.4%, and the ranges overlap, so that is not
    a demonstrated speedup. On a series without `0097`, fifteen rounds (one
    boot crash left out) were +4.0% sequential and +3.8% random. This is not
    timed on real hardware.
  - Races of `madvise`, `fork` and `swapoff` dropped 2017 large folios before
    they were mapped. A debug kernel with failing allocations dropped 1289
    more. No page was lost. `zswap_load_commit()` marks the folio dirty only
    after it is mapped.
  - `zswap_store()` handles a large folio four pages at a time, and writeback
    from zswap merges adjacent pages into one IO.
  - A zero-filled page no longer leaves an old copy of itself in zswap, which
    writeback could bring back.

- `0088` lets a BPF program that is attached to a cgroup decide what dies when
  memory runs out (`bpf_oom_ops`, from version 6 of "mm: BPF OOM"). Without
  one, or when it returns 0, the kernel selects a task as before.
  - `linux-rg-oomd load` attaches a policy that kills the cgroup with the
    highest priority. `user.oomd_omit`, `user.oomd_avoid` and
    `user.oomd_priority` on a cgroup set it.
  - `--psi PERCENT` also acts on memory pressure before an allocation fails.
  - `linux-rg-oomd.service` is installed and not enabled. `docs/oomd.org` has
    the rules.
  - In a 1 GiB QEMU TCG guest with no swap, a 300 MiB seat with
    `user.oomd_omit=1` survived 0 of 10 rounds before the policy and
    10 of 10 after. The agent
    (`user.oomd_priority=100`) was terminated 0 of 10 before and 10 of 10
    after. On the pressure path the agent died with 658 MiB still available.
    A KVM run gave the same round counts and 656 MiB available.
    Pressure outside the attached cgroup, and at the root, killed nothing.

- `0089` ports Radu Toader's `softirq: Treat an interrupted idle task as idle
  in tick_irq_exit()` (CachyOS `2d64c33370f8`, upstream `b251360cb2e6`).
  `tick_irq_exit()` now checks `is_idle_task(current)` instead of
  `sched_core_idle_cpu(cpu)` and removes `sched_core_idle_cpu()`, fixing
  `sched_ext` cgroup `cpu.stat` idle over-accounting on unstable
  `sched_clock` systems when a BPF scheduler holds a runnable task back while
  its CPU idles. Touches only `include/linux/sched.h`,
  `kernel/sched/syscalls.c`, and `kernel/softirq.c` (zero `fair.c` edits).
  - `ci/scx-idle-accounting` boots 4 vCPUs and 1 GiB with `clocksource=hpet
    tsc=unstable no-kvmclock`, and loads a BPF `sched_ext` throttle probe
    that is not installed by the package. The userspace scheduler
    `scx_rg_seat` is not part of this series. Idle `cpu.stat` / wall time
    went from 4.220x to 1.046x on QEMU TCG and from 3.951x to 1.003x on KVM.
    A 200% `cpu.max` quota went from 322.5% to 205.4% on TCG and from 319.7%
    to 205.5% on KVM. With no `sched_ext` scheduler the TCG ratio stayed
    1.102x to 1.112x. KVM needs `no-kvmclock` or kvmclock hides the
    over-count. The KASAN+lockdep KVM guest read 1.044x with the probe and
    1.041x without it, and 204.9% of the 200% quota, with no kernel fault.

- `0090` adds `drm.weight` to cgroup v2 (`CONFIG_CGROUP_DRM`), from 1 to 10000
  and 100 by default. It divides the time of a GPU among the clients of
  different cgroups. It takes `+drm` in `cgroup.subtree_control`.
  - On amdgpu it also takes `gpu_sched.sched_policy=2` on the kernel command
    line. That is the fair policy of the GPU scheduler, which Linux 7.4 calls
    experimental. The default is still FIFO, which knows no weights.
  - xe follows the weights in three steps, with each policy. Other drivers
    ignore them.
  - The fair policy no longer makes a client wait for the time that it had the
    GPU alone, or for long after its weight was low for a short time.
- `0090` also adds a read-only `dmem.max` to the root cgroup. It has the size of
  each region of device memory whose driver cannot evict. There an allocation
  that exceeds this or the `dmem.max` of a cgroup fails with `ENOMEM`, and the
  root no longer counts more than there is. amdgpu, nouveau and xe evict. They
  behave as before, and the root has `max` for them.
  - The times are from the mock GPU of the `drm_sched` tests, not from a real
    GPU. QEMU TCG, fair policy (`gpu_sched.sched_policy=2`): foreground share
    at weights 1000:10 went from 1.00 to 75.49, median job wait from 60.55 ms
    to 14.68 ms, and frames in 8 s from 60 to 173. Two allocations of 192 MiB
    used 384 MiB at the root before; after, the root stopped at 192 MiB and
    the second returned `ENOMEM`. The synthetic 256 MiB region reads
    `dmem.max` 268435456. The default boot stays FIFO (`sched_policy=1`).
    Under FIFO the foreground/background ratio was 2.11 at weights 100:100
    and 2.05 at 1000:10 on TCG, and 1.61 at both on KVM, so the weight has
    no effect until the fair policy is selected. On KVM, on the patched
    kernel, moving the weights from 100:100 to 1000:10 took the median frame
    time from 42.41 ms to 17.49 ms and the median wait from 34.99 ms to
    11.42 ms. The same comparison on TCG is 84.12 to 29.92 ms and 45.23 to
    14.68 ms.

- `0092` adds `UFQ` (`CONFIG_MQ_IOSCHED_UFQ=m`, `block/ufq-iosched.c`), a
  BPF-extensible `blk-mq` I/O scheduler exposing `ufq_ops` `struct_ops`
  (`init`, `exit`, `insert`, `dispatch`, `finish`, `merge`) over kernel-owned
  FIFO and virtual-time dispatch queues with a built-in queue-wide FIFO
  fallback on detach or BPF insert failure and oldest-request safety
  watchdogs across all queues, `UFQ_ENQ_HEAD` insertions, fallback traffic,
  and `queue/iostats=0` queues. The default elevator stays unchanged unless
  `ufq` is selected via `/sys/block/<dev>/queue/scheduler`. Pairs with the
  shipped CO-RE `PFQ` (Priority Fair Queue) BPF scheduler and `linux-rg-ufq`
  loader (`ufq/`) to prioritize foreground interactive 4 KiB reads (`seat`
  and nested child cgroups) over background write floods (`agent`), classify
  unlisted `REQ_SYNC` writes (including `O_DIRECT` writes) in the `sync` tier
  with bounded virtual-time lead and oldest-request anti-starvation floors,
  and survive live attach/detach without hung I/O; tested in `ci/ufq/` on
  both `virtio-blk` and saturated multi-queue `scsi_debug` disks.
  - Four QEMU TCG iterations, 4 vCPUs, 2 GiB, virtio-blk IOPS cap, 4 KiB
    foreground reads against a 128 KiB write flood. Against `mq-deadline`,
    read p50 went from 22.5 ms (22.2 to 26.3) to 1.5 ms (1.1 to 2.0), read
    IOPS from 37.2 (25.6 to 41.4) to 235.9 (176.0 to 325.2), and background
    write IOPS from 46.8 (46.5 to 48.0) to 19.4 (17.5 to 20.9). The foreground
    gain is paid for in background write throughput. A KVM run of the same
    harness reported 22.2 ms to 2.1 ms, 38.8 to 338.6 read IOPS, and 46.8 to
    18.5 write IOPS. On a depth-4 `scsi_debug` disk, live detach drained 6 of
    6 queued writes in 290 ms. A KASAN guest finished the faulty-policy cases
    with no kernel fault.

- `0097` brings two series from Linux 7.5 for the multi-gen LRU. A cached page
  that is read again moves to a younger generation before it is evicted
  (MGLRU-FG, Kairui Song). Reclaim that goes through many cgroups no longer
  walks a list for each of them (Max Kellermann). `Active` and `Inactive` in
  `/proc/meminfo` and `memory.stat` now follow how often a page was used.
  - `ci/mglru-fg` boots 4 vCPUs and 2 GiB. The file is 512 MiB, the cgroup is
    128 MiB, and disk readahead is 0. Five QEMU TCG rounds: buffered reads per
    second 15155 to 18878, buffered refaults 249809 to 197734, disk wait
    57.536 s to 45.600 s, mapped reads per second 15673 to 17109, mapped major
    faults 255301 to 233914, and reclaim of 1500 cgroups 3.1 to 17.3 writes
    per second. Three KVM rounds of the same harness: buffered reads 15145 to
    18824, refaults 249823 to 198205, mapped reads 16034 to 17082, major
    faults 249496 to 234187, reclaim 17.5 to 63.4 writes per second. The KVM
    reclaim rate is not the TCG rate. A KASAN and lockdep guest reported no
    fault.

- `0098` stops `fq` and `fq_codel` from walking every backlogged flow once
  per quantum when a size table inflates a packet. The quanta still owed
  are added in one pass. `fq_pie`, `drr` and `sfq` get the same bound. A
  normal drain keeps its service order. In 109 random cases, 17 changed
  order, all with packets arriving during the drain. `ci/fq-deficit` checks this
  in a
  KVM guest. Five alternating QEMU TCG boots, with a size table that inflates
  a packet toward 1 MiB and a 256-byte quantum: the longest `fq` dequeue went
  from 1205258 us to 1137 us, and `fq_codel` from 551548 us to 2504 us. Drops
  stayed 0. A separate three-run TCG trace of the same size table measured
  `fq_pie` 494-505 ms to 0.5-0.7 ms, `sfq` 333-521 ms to 0.3-0.5 ms, and
  `drr` (1024 classes, one run) 163 ms to 1.1 ms. That second trace is not
  the five-boot sample. A normal drain reordered 0 packets (longest run 6).
  The KASAN and lockdep guest finished with no warning.

- `0099` backports `IORING_OP_COPY_FILE_RANGE` (opcode 65) from Jens Axboe's
  Linux 7.5 `io_uring` pull (`00ec376dcd65`), routing `vfs_copy_file_range()`
  through `io-wq` so `io_uring` users can perform btrfs/XFS reflink copies and
  same-filesystem copies without a worker thread pool or two-stage pipe splice.
  - `ci/io-uring-copy-file-range` boots 2 vCPUs and 2 GiB. Base 7.4 rejects
    opcode 65 with `-EINVAL`. On QEMU TCG, five rounds of a 64 MiB btrfs file:
    base splice median 1024.827 ms and 67743744 bytes written; after the
    patch, reflink median 7.844 ms (range 6.983 to 17.502) and 241664 bytes
    written, beside a patched splice median of 1018.964 ms. The guest's
    129.91 times is 7.844 ms against that patched splice, not against
    1024.827 ms. A KVM run recorded reflink 1.990 ms and patched splice
    297.241 ms, with the same byte counts. The same guests check ext4,
    cross-fs, fixed files, SQE128, SQE_MIXED, IOPOLL, invalid flags and error
    paths, plain and with KASAN+lockdep. XFS was not timed.

- `0100` lets `preadv2` with `RWF_DONTCACHE` read a file on EROFS, which gave
  `EOPNOTSUPP` before. The pages that the read brings into the page cache are
  dropped once they are copied, so an image that is read once does not push
  other pages out. It saves memory and not time. With a 244 MiB limit the
  mean cgroup memory of a compressed read went from 203.0 MiB with cached
  reads to 10.8 MiB with `RWF_DONTCACHE`, and the file data left cached went
  from 242.0 MiB to 0. Cached reads stayed at 203.1 MiB. On KVM, LZ4
  `RWF_DONTCACHE` was -34% on an AMD EPYC host (3397.7 to 2230.9 MiB/s) and
  -5% on an Intel Xeon host (2581.8 to 2453.6 MiB/s). Uncompressed was -59%
  (13023.0 to 5308.1 MiB/s) and -13% (5611.6 to 4891.3 MiB/s) on those hosts.
  On those two hosts, cached reads without the flag did not get slower
  (EPYC LZ4 3397.7 to 3503.1 MiB/s). The largest LZ4 loss in the wider KVM
  matrix was 3600.9 to 2195.2 MiB/s (-39%). A separate QEMU TCG log of
  uncompressed cached reads was 1996.7 MiB/s before and 1792.6 MiB/s after
  (about -10%, ranges 1632.4 to 2047.6 and 1712.1 to 2104.3 overlap). The
  author's 2.5x speedup did not
  show up. LZ4 file-backed backing reads at 1 MiB readahead went from 8322 to
  1154. Reads without the flag are unchanged. A mount of
  an image file without a loop device now reads up to 256 segments in one
  request and not 16. Both are commits of Linux 7.5, by Wenjie Qi and Daejun
  Park.
  - `ci/erofs-dontcache` compares it in a KVM guest with the kernel without it.

### Tools

- Every package installs `linux-rg-herdr.slice` for the system and the user
  manager. It is for the herdr server alone, which holds the terminals of the
  agents: outside `linux-rg-agent.slice`, systemd-oomd does not kill it with
  them. It has `MemoryMin=64M`, `MemoryLow=256M` and no limit. The floors of
  `linux-rg.slice` and `linux.slice` grow by the same amounts. Nothing puts
  the server there yet; `docs/ai-workload-slices.org` says why.
  `ManagedOOMPreference=omit` on the slice does not apply to a child scope.
  Under a watched `linux.slice` (kill at 10%), a scope without `omit` was
  killed at 26.63% pressure and a scope with `omit` set on itself was left
  alone at 30.19% (0 cgroups considered). `MemoryLow=256M` is best effort
  above `MemoryMin=64M`: in a guest with 3930 MiB of RAM, a server that slept
  on 200 MiB was reclaimed to 67092480 bytes while `low` fired 16683 times.
  With a stand-in server in `linux-rg-herdr.slice`, systemd-oomd killed the
  agent and the stand-in survived. With that stand-in moved into
  `linux-rg-agent.slice`, oomd killed the stand-in after the agent.
- `linux-rg-memcg` has a role for that slice (`--herdr`). It keeps
  `memory.low` for as long as a process runs in it, also when the server only
  waits, and the reclaim from the agents leaves it alone. A sleeping server
  had `memory.low` withdrawn in 0 checks. In that run the agent role did 30
  reclaim passes over 4050168 pages, and an idle seat was withdrawn in 3468
  checks. A later KVM run kept a 902 MiB server cache (withdrawn in 0 checks)
  and reclaimed 784941 pages from the agent.

### Packaging

- `50-linux-rg-grokos.conf` sets `fs.pipe-user-pages-soft` to 262144
  pages (1 GiB). The kernel default of 16384 pages is 64 MiB for one
  user. Past that, `F_SETPIPE_SZ` returns EPERM and a new pipe is 8192
  bytes. Two 1 MiB `F_SETPIPE_SZ` calls under a 64 MiB pipe hog returned
  `EPERM` and left the pipes at 8192 bytes at the default soft cap, and
  succeeded at 1048576 bytes with 262144. `CAP_SYS_RESOURCE` and
  `CAP_SYS_ADMIN` are exempt from that `EPERM`. The hard cap and
  `fs.pipe-max-size` stay at the kernel default.
- Each `51-linux-rg-net-*.conf` profile sets `net.core.rmem_max` and
  `net.core.wmem_max` to 4194304. An unprivileged socket buffer request
  is capped there and then doubled, so a 2 MiB request is stored as 4
  MiB. A UDP `SO_RCVBUF` of 2 MiB read back 425984 at the kernel default and
  4194304 with this cap. `SO_SNDBUF` read back the same pair, and an 8 MiB
  request read back 8388608. `rmem_default` and `wmem_default` stay at the
  kernel default.

### Tools

- `ci/zswap-mthp` swaps 64 KiB folios out to zswap and back in, in a KVM
  guest. `madvise`, `fork` and `swapoff` race with the faults there.

## 7.4-10 - 2026-12-26

### Kernel

- `0086` takes the zram work that Linux 7.5 merged. Each CPU had one stream
  for both directions, so a read waited while a preempted write held it.
  Compression and decompression now have streams of their own.
  - lz4, lz4hc, lzo, lzo-rle and 842 decompress without a lock against other
    readers. zstd and deflate borrow an idle stream of another CPU before they
    wait.
  - Writeback looks for a free block after the last one it used. It searched
    from the start of the backing device for each page.
  - zstd and deflate use more memory for a device: they have a decompression
    context for each CPU beside the compression context.
  - lz4 and lz4hc accept a dictionary of more than 64 KiB, and use its last
    64 KiB.
  - A writer of low priority gets less of a busy CPU than before, because
    readers no longer wait for it.

- `0087` lets a BPF program decide about the memory of a cgroup. A
  `struct memcg_bpf_ops` that is attached to a cgroup can take `memory.low`
  and `memory.min` away or give them, sees the charges, and can delay the task
  that charges. The kfunc `bpf_try_to_free_mem_cgroup_pages` reclaims from a
  `bpf_wq`, before the cgroup reaches its limit. Nothing changes until a
  program is attached. It is adapted from an RFC series by Hui Zhu that is not
  merged.
  - `linux-rg-memcg` is a policy for `linux-rg-seat.slice`,
    `linux-rg-llm.slice` and `linux-rg-agent.slice`. An idle seat or model
    loses its `memory.low` until it is used again, and the agents are reclaimed
    in the background from 85% of their limit down to 75%.
    `linux-rg-memcg.service` starts it, and is installed but not enabled.
  - `ci/memcg-bpf-ops` checks both in a KVM guest.
- `0096` lets a BPF program handle the page faults of a memory range
  (`CONFIG_BPF_FAULT`, on in `config.x86_64`), in place of a thread that reads
  from a userfaultfd. It fills a missing page, or reads a write-protected page
  before the first write to it, while the thread is still in the fault.
  - The programs are the struct_ops type `fault_ops`. `BPF_LINK_CREATE` with
    `BPF_FAULT_OPS` attaches them to private anonymous memory, or for missing
    pages to a private mapping of a regular file. `BPF_LINK_FAULT_OPS_CMD`
    protects a range.
  - A program can put each page into a BPF ring buffer before it is written.
    When the buffer is full, it returns `-EAGAIN` and the write waits.
  - `userfaultfd` works as before, and other memory has no program to run.
  - `Documentation/admin-guide/mm/bpf_fault.rst` in the kernel tree has the
    interface and its limits, and `ci/bpf-fault` compares it with userfaultfd
    in a virtual machine.

### Tools

- `linux-rg-sandbox enter` negotiates Landlock from ABI 6 through 12.
  ABI 6 and newer still scope abstract Unix sockets and signals.
  `--allow-abstract-unix` and `--allow-signal-escape` each leave one of
  those open. On ABI 12 the same domain handles namespace use and refuses
  `unshare(CLONE_NEWUSER)` with `EPERM` unless `--allow-userns` is set.
  That opt-out allows `CLONE_NEWUSER` and no other namespace type. ABI 6
  through 11 still scope IPC and print a notice that user namespaces stay
  open. Device ioctl, UDP and pathname Unix sockets are not restricted.
- `linux-rg-sandbox abi` prints the Landlock ABI. `linux-rg-sandbox
  resident` seals its file-backed read-only and executable mappings and
  waits. `enter` execs the command, so a seal there would not cover it.
  `mprotect` of the sealed text returns `EPERM`, and `smaps` shows `sl`.
  A kernel without `mseal` prints `ENOSYS`. `warp-portal`,
  `linux-rg-fence`, `sensor`, `status` and `unload` seal themselves
  the same way. The `warpctl` session supervisor seals before it
  forks, so the session pid namespace cannot hide `/proc/self/maps`.
  It writes its sealed `VmFlags` line before the session seal,
  which hides that `smaps` from the underlay.
- `linux-rg-ctl sandbox run` forwards `--allow-userns`. `audit` still
  reports `landlock_abi`. Without perl or python it reads that number
  from `linux-rg-sandbox abi`. The sandbox guest starts that program
  with bash, and links `/dev/fd` so audit can sort.

## 7.4-9 - 2026-12-26

### Kernel

- `0094` lets a program without `CAP_SYS_NICE` use `MADV_WILLNEED` of
  `process_madvise` on a process of the same user and group, when it could
  already read that process (`PTRACE_MODE_READ_FSCREDS`). Each segment of
  the hint counts as the pages it covers, not its raw length. That sum may
  not exceed `RLIMIT_AS` or `memory.max` of the caller or the target, walking
  parent cgroups. `swap.max` is not added. `MADV_COLD` and `MADV_PAGEOUT` are
  unchanged. `MADV_COLLAPSE` still needs the capability.
  `vm.process_madvise_same_uid=0` restores Linux 7.4.
- `0095` adds `intel_pstate.hybrid_eas_smt`, off by default. With
  `intel_pstate.hybrid_eas_smt=1` on the kernel command line, a hybrid Intel
  processor gets energy-aware scheduling with SMT as well, and in the active
  mode of `intel_pstate` without schedutil.
  - A task that wakes up then takes an idle CPU in place of a busy one when that
    costs up to a half more energy by the Energy Model, first in the same
    cluster.
  - A task with a `uclamp_max` below 1024 goes to E-cores instead while they
    have the room.
  - This is tested in a guest with a mocked hybrid processor. The power it saves
    on a real one is not measured.

### Tools

- `linux-rg-slice-fq` loads `rg_slice_fq`, a `Qdisc_ops` struct_ops program.
  A task in the configured seat cgroup, or in a child of it, is dequeued
  ahead of agent uploads. Bulk packets cannot take the seat packet slots.
  EDT fairness stays for the rest. `CONFIG_NET_SCH_BPF` is already enabled.
- `linux-rg-uring-loop` runs an `io_uring_bpf_ops` loop. One `io_uring_enter`
  submits every batch of a socketpair ping-pong through
  `IOU_LOOP_CONTINUE`. `CONFIG_IO_URING_BPF` and `CONFIG_IO_URING_BPF_OPS`
  are already enabled.
- `ci/bpf-qdisc-uring` boots a guest. It compares seat RTT under HTB with
  stock `fq` at 50 Mbit against `rg_slice_fq`, including a child cgroup and
  a bulk UDP flood, and it runs the io_uring loop. No kernel patch is added.
- `snapbpf` records the file pages a command pulls into the cache
  (`filemap_add_folio`), including the whole large folio, and, on the next
  launch, prefetches that working set with `posix_fadvise` and
  `process_madvise(MADV_WILLNEED)`. The pages stay in the shared page cache.
  A refused batch cannot run past the end of the queue, and a working set of
  many files closes the descriptors it is done with. `ci/snapbpf` checks this
  in a guest.
- `net-fence/agent-taint.bpf.c` and `linux-rg-agent-taint` attach non-sleepable
  `lsm_cgroup/{file_open,file_receive}` and global
  `lsm/{socket_connect,socket_sendmsg}`
  hooks keyed on the calling task's cgroup to enforce in-kernel
  anti-exfiltration taint tracking. Opening a marked sensitive file
  or a file under a marked sensitive directory latches
  `AGENT_TAINT_SECRET_READ` in
  `BPF_MAP_TYPE_CGRP_STORAGE` and denies non-loopback `AF_INET`/`AF_INET6`
  `connect()`, `sendmsg()` (including established TCP with spoofed `msg_name`
  and pre-taint inherited or `SCM_RIGHTS`-imported socket FDs), and post-taint
  `SCM_RIGHTS` external socket FD receipt with `EPERM` while keeping `AF_UNIX`
  and loopback (`127.0.0.0/8`, `::1`) open.
- `ci/guest-memfd` boots this kernel and creates a guest_memfd on its KVM.
  A normal VM maps the file, punches a hole, and binds it. A
  software-protected VM moves one page between shared and private memory.
- `linux-rg-dmcrypt-ab` measures a LUKS `aes-xts-plain64` volume on btrfs.
  It alternates the default write workqueue with `no_write_workqueue`.
  Beside two buffered 1 MiB writers, one thread writes 16 KiB and calls
  `fsync` every 50 ms, and another reads 4 KiB directly. The report gives
  the median and the 99th of those saves, the 99th of the reads, how many
  saves finished, and the bulk rate. `--smoke` is the short run used in KVM.

## 7.4-8 - 2026-12-26

### Kernel

- `0058` leaves hardware serial numbers and power readings to root. Mode
  `0400` now applies to `serial`, `subsysnqn`, `hostnqn`, `hostid`, `wwid`,
  `nguid`, `uuid` and `eui` of NVMe, to `serial`, `wwid`, `vpd_pg80`,
  `vpd_pg83` and `vpd_pg89` of SCSI, to `serial` of USB, to `serial_number`
  of a power supply, to `power_uw` of powercap, and to `unique_id`,
  `power1_average` and `power1_input` of amdgpu.
  `kernel.dmi_restrict` also covers `board_asset_tag`. The uevent of a
  battery leaves out the serial number, also for root.
  `/proc/bus/input/devices` prints an empty `Uniq` to a reader without
  `CAP_SYS_ADMIN` in the initial user namespace, and all its other lines.
- A monitor that runs without privilege, such as MangoHud or `sensors`, no
  longer sees the power of an amdgpu card, and a program such as `adb` no
  longer reads the serial number of a USB device from sysfs. `chmod` or a
  udev rule opens a file again.
- `0058` does not close every copy of these numbers. The udev database in
  `/run/udev/data` and the names in `/dev/disk/by-id` still have them, so
  `lsblk -o SERIAL` works for everyone. So do `uniq` and the uevent of an
  input device, `HID_UNIQ`, `id` of an ATA device, `/proc/scsi/usb-storage`,
  and `serial_number`, `gpu_metrics` and the KFD topology of amdgpu.

- `0059` adds `kernel.irq_restrict`, default 1. For a user that is neither
  root nor has `CAP_SYS_ADMIN`, `/proc/interrupts`, `/proc/irq/IRQ/spurious`,
  `/proc/schedstat` and `/sys/kernel/irq/IRQ/per_cpu_count` return `EACCES`,
  and the `intr` line of `/proc/stat` has only zeroes. Their counts tell when
  a key is pressed. `top`, `ps` and `htop` work as before. `vmstat` shows 0
  interrupts to such a user.
- `0059` also adds level 3 to `kernel.perf_event_paranoid`:
  `perf_event_open` returns `EACCES` without `CAP_PERFMON`. The default
  stays 2.

- `0060` adds `vm.pagecache_sidechannel_restrict`, 1 by default. A process
  that neither owns a file nor could write it can no longer evict its pages
  or ask which are cached. `POSIX_FADV_DONTNEED` and `POSIX_FADV_RANDOM`
  return 0 and do nothing on it, and a read with `RWF_NOWAIT` waits for the
  data instead of returning `EAGAIN`, also through io_uring. Nothing changes
  on files the process owns or could write. 0 restores the behavior of
  mainline. The time that a read takes still tells whether a page was cached.

- `0061` adds `net.ipv4.icmp_timestamp_ignore_all`, per network namespace and
  0 by default. While it is 1 an ICMP Timestamp request gets no reply, so it
  does not tell the wall clock of the host. An IP timestamp option is still
  answered.
- `0061` also gives each network namespace its own key for TCP sequence
  numbers, TCP timestamp offsets and the ephemeral port search. Two namespaces
  with the same addresses and ports had the same timestamp offset.

- `0062` adds `kvm.hide_host_steal_time`, off by default. A VM that is
  created while it is on does not learn how long its vCPUs waited for a CPU
  of the host: `KVM_FEATURE_STEAL_TIME` is left out of CPUID, and
  `MSR_KVM_STEAL_TIME` raises `#GP`.
- `0062` also makes `KVM_HC_VAPIC_POLL_IRQ` return `-KVM_ENOSYS` when the
  VMM enabled `KVM_CAP_ENFORCE_PV_FEATURE_CPUID` and the guest has no
  `KVM_FEATURE_PV_UNHALT`. It returned 0 to every guest before.

- `0065` adds secret taint to the Warp LSM. A process arms it on itself with
  `prctl(PR_WARP_SET_TAINT_ENFORCE, 1)` and needs no privilege for that. Once
  it opens a file that has the `user.rg.secret` or `security.rg.secret` xattr,
  it and its later children can connect and send only to loopback addresses,
  Unix sockets and netlink. Everything else fails with `EPERM`, and nothing
  clears that state. Label a file with
  `setfattr -n user.rg.secret -v 1 FILE`. `docs/warp.org` has the limits. A
  process that does not arm it is not affected.

- `0067` lets a security module be written in Rust, and adds the module
  `rg_rust_lsm` (`CONFIG_SECURITY_RG_RUST_LSM`), last in `CONFIG_LSM`. It
  denies nothing until root writes to
  `/sys/kernel/security/rg_rust_lsm/policy`.
  - `deny_socket_family N` refuses sockets of an address family to a task
    without `CAP_NET_ADMIN`, and `allow_socket_family N` takes that back.
  - `deny_memfd_exec 1` refuses to run a program from `memfd_create()`, for
    root as well. A container runtime that runs itself from a memfd needs it
    off.
  - `lock 1` keeps the policy as it is until the machine restarts.
  - A build with `CONFIG_RUST` off, such as `LINUX_RG_LLVM=1` with a Clang
    that accepts `-fsanitize-kcfi-arity`, has no such module.
- `0068` replaces unkeyed `jhash2` in global and private futex bucket hashing
  (`kernel/futex/core.c`) with per-boot `__ro_after_init` keyed SipHash-2-4
  (HalfSipHash on 32-bit), and replaces raw `struct signal_struct *` hashing
  in POSIX timer buckets (`kernel/time/posix-timers.c`) with pointer-free keyed
  `siphash_2u64` over the TGID pidfs inode number and timer ID. Controlled at
  boot via `rg_keyed_kernel_hash=` (default `1`; `0` restores upstream
  `jhash2`) and exposed as the read-only sysctl `kernel.rg_keyed_kernel_hash`.

- `0069` adds `kfence.skip_no_merge` (`0..2`, default `1`) and
  `kfence.interval_jitter_pct` (`0..50`, default `25`) under
  `/sys/module/kfence/parameters/` to exclude configured slab caches from the
  shared KFENCE pool and jitter the sampling timer (motivated by the USENIX
  Security 2026 Fence2Pwn paper). At `skip_no_merge=1`, KFENCE skips
  `SLAB_NO_MERGE` caches before advancing the allocation gate; mode `2` also
  skips `SLAB_ACCOUNT` caches, and `0` restores upstream behavior. With
  `CONFIG_MEMCG=y` (unless `cgroup.memory=nokmem`), Linux 7.4 sets
  `SLAB_NO_MERGE` on ordinary `KMALLOC_NORMAL` (`kmalloc-*`) caches in addition
  to dedicated caches (`cred_jar`, `key_jar`, `SLAB_BUCKETS`,
  `CONFIG_KMALLOC_PARTITION_CACHES`, `sheaf_capacity`, and separate
  `KMALLOC_NO_OBJ_EXT`), so mode `1` removes ordinary `kmalloc()` from KFENCE
  bug-detection coverage and the KFENCE KUnit suite requires
  `kfence.skip_no_merge=0` (24 of 27 KFENCE KUnit cases fail at mode `1` vs 25
  pass / 2 skip at mode `0`). Remaining eligible caches without the excluded
  flags (such as `kmalloc-cg-*`, `kmalloc-rcl-*`, `inode_cache`, and `filp` at
  mode `1`, and caches carrying neither flag at mode `2`) still share the
  KFENCE pool. `interval_jitter_pct` applies uniform random +/- percentage
  jitter in jiffies around `kfence.sample_interval` when re-arming the gate
  timer (`0` keeps a fixed period). Out-of-range writes return `EINVAL`.

- `0070` adds `fs.inotify.restrict_unreadable`. With 1, an inotify watch on a
  directory reports the use of a regular file in it only if whoever added the
  watch can read that file. The kernel default is 0. Profiles with
  `config.seat` set it to 1 in `50-linux-rg-grokos.conf`. dnotify and fanotify
  are not changed.
- `0071` removes what identifies a monitor from `/sys/class/drm/card*-*/edid`
  when the reader has no `CAP_SYS_ADMIN`. A scrubber in safe Rust
  (`CONFIG_DRM_RG_EDID_SCRUB`) blanks the serial numbers, the free text and the
  container IDs, sets the date of manufacture to week 0 of 2020, and computes
  the checksums again. Timings, colorimetry, audio and the model stay.
  - `drm.edid_privacy_scrub` is 1 by default. With 2 the name of the model goes
    too, for every reader, and 0 turns it off. It can be changed at
    `/sys/module/drm/parameters/edid_privacy_scrub`.
  - A program without privilege that reads the EDID over I2C and looks for the
    same bytes in sysfs does not find them.
  - A program that can open `/dev/dri/card*` still gets the whole EDID with
    `DRM_IOCTL_MODE_GETPROPBLOB`.
  - A `LINUX_RG_LLVM=1` build that turns Rust off does not scrub, and has no
    such parameter.
- `0072` adds `/dev/rg_lease`, a Rust driver for capability leases. A lease
  lets one cgroup hold one capability bit until a deadline, and it ends at
  once when the process that minted it closes the device, exits or is killed.
  Opening the device and each ioctl need `CAP_SYS_ADMIN` in the initial user
  namespace, also through a file that another process opened.
  `rg_lease.max_ttl_ms` caps the lifetime at 5 minutes. Kernel code asks
  `rg_lease_active()`. No patch calls it yet, so a lease changes nothing by
  itself. `config.x86_64` sets `CONFIG_RG_AGENT_LEASE=y`. A build with
  `LINUX_RG_LLVM=1` that turns Rust off has no driver, and the function
  returns false there.
- `0073` adds `fs.fuse.userns_mounts_disabled`, from Christian Brauner's
  series of 7 December 2026. At 1 a FUSE mount and an open of `/dev/cuse` from
  a user namespace other than the initial one get `EPERM`. At 2 the value also
  stays until reboot. The default is 0, which allows both as before, because
  rootless containers that mount FUSE need it. `generic.config` pins
  `CONFIG_FUSE_USERNS_MOUNTS_DEFAULT_OFF` off. Mounts from the initial user
  namespace, with `fusermount3` among them, work in every state.

- `0074` takes four commits from after Linux 7.4 for
  `landlock_restrict_self()` with `LANDLOCK_RESTRICT_SELF_TSYNC`. A program
  without privilege could hold `exec_update_lock` for as long as one of its
  threads slept in `vfork()`, and `ps` and `top` of root waited for it in
  `/proc/PID/stat`. The call does not take that lock any more.

- `0075` makes `memory.high` hold for memory that a kernel thread or a task of
  another cgroup charges, for example khugepaged or `process_vm_writev()`. The
  kernel worker `high_work` reclaims the charged cgroup, and the thread or the
  caller does not wait. A write through a loop device from a cgroup over its
  limit no longer sleeps for up to two seconds at a time. These are five
  commits from the mm pull for 7.5.

- `0076` adds `kernel.deny_new_usb`, 0 by default. While it is 1, a USB
  device that is plugged in gets no address and no driver, a USB gadget of
  this machine does not connect to a host, and `tcpm` enters no alternate
  mode of a USB-C dock. What is connected already keeps working. A refused
  device has to be plugged in again after the switch is back at 0. Writing it
  takes `CAP_SYS_ADMIN` in the initial user namespace.
  `tcpm.ignore_alt_modes=1` refuses alternate modes alone. Neither stops the
  alternate modes that UCSI firmware negotiates.

- `0077` adds `fs.device_sidechannel_restrict`, default 1. `stat` on a
  character or block device returns the ctime in place of the atime and the
  mtime, unless the caller has `CAP_MKNOD` or `CAP_SYS_TTY_CONFIG`. A
  device that everyone may read or write sends no inotify or fanotify event
  for a read or a write. Before, every user could see, in steps of 8
  seconds, when another user typed into a tty. `w` without privilege shows
  no usable idle time while the switch is 1.
- `0078` hardens userspace ASLR and moves init-only kernel metadata and sysctl
  bounds into read-only kernel memory. `arch_randomize_brk()` adds sub-page
  randomization to `mm->brk` while preserving the `>= PAGE_SIZE` gap after
  `.bss` (stock 7.4 already inserts a page before unmoved randomized `brk`),
  `SYSCALL_DEFINE1(brk)` treats an unaligned `min_brk` as an empty heap,
  `bprm_mm_init()` in `fs/exec.c` randomizes the lower sub-page bits of the
  initial argument block, `arch/Kconfig` defaults `ARCH_MMAP_RND_BITS` and
  `ARCH_MMAP_RND_COMPAT_BITS` to their `_MAX` values (32 and 16 bits on
  x86_64), and x86 `STACK_RND_MASK` derives stack entropy from
  `mmap_rnd_bits` / `mmap_rnd_compat_bits` with 22-bit / 11-bit floors so
  runtime sysctl lowering cannot regress below stock 7.4, while respecting
  `kernel.randomize_va_space` and `ADDR_NO_RANDOMIZE`. `softirq_vec` (with
  `open_softirq()` marked `__init`), `slab_state`, `kmem_cache`,
  `slab_nomerge`, `slub_debug`, `disable_higher_order_debug`,
  `slub_min_order`, `slub_max_order`, `slub_min_objects`,
  `__supported_pte_mask`, `__default_kernel_pte_mask`, and `pid_max_min` move
  to `__ro_after_init`, and `pid_max_max`, `ue_zero`, and `ue_int_max` become
  `const` in `.rodata`. `vm.mmap_rnd_bits=28` restores gcc-13
  ThreadSanitizer, and `vm.mmap_rnd_compat_bits=8` restores the full
  32-bit contiguous address window while keeping the 8 MiB stack floor.

- `0079` frees an `evdev` client with `call_rcu()`, so `close()` of an event
  device that another program keeps open no longer waits for an RCU grace
  period. The last close of a device waits for one instead of two.
- `0079` also adds `block.no_part_scan`, off by default. While
  `/sys/module/block/parameters/no_part_scan` is 1, the kernel reads no
  partition table from any disk, so a disk or an image from outside does not
  reach its parsers. `partx -a` still adds partitions. Do not set it on the
  command line when the root file system is on a partition.

- `0080` adds `CONFIG_SLAB_CANARY`, off by default. It puts a random word
  behind every slab object and stops with a BUG when an overflow, a second
  free or a free to the wrong cache changed it or left it in the wrong state.
  It comes from linux-hardened, with the fixes of GrapheneOS for
  `kfree_rcu()`, NUMA, KASAN and bulk allocation. The objects of power-of-two
  kmalloc caches take twice the memory with it.

- `0081` closes the writable-memfd bypass of `PR_SET_MDWE` (kernel bug 219227)
  via shmem and hugetlbfs sealing and adds the opt-in
  `kernel.yama.mdwe_privileged` sysctl (default 0). Under MDWE,
  `mmap(PROT_READ|PROT_EXEC)` on an anonymous `memfd_create(2)` file without
  `F_SEAL_WRITE` returns `EACCES` (including through `/proc/self/fd` `O_RDONLY`
  reopens), while an `F_SEAL_WRITE`-sealed memfd stays allowed and preserves
  `EPERM` on writes; regular files on mounted filesystems are untouched. When
  `kernel.yama.mdwe_privileged=1`, `execve(2)` sets `MMF_HAS_MDWE`
  automatically for root, initial-userns capabilities, setuid, setgid, and
  file-capability binaries while keeping unprivileged seat JITs clear.

- `0083` adds `madvise(MADV_WIPEONRELEASE)`, number 26, for private anonymous
  memory on 64-bit kernels. The kernel zeroes the pages of the range when it
  frees them, after `munmap()`, exit, a fatal signal or `MADV_DONTNEED`, also
  with `init_on_free=0`. `MADV_KEEPONRELEASE`, 27, takes the advice back.
  `smaps` shows `wl` in `VmFlags`, and `pgwipeonrelease` in `/proc/vmstat`
  counts the pages. Swap is not covered, so a program with keys also needs
  `mlock()`. Mainline may give both numbers to something else.

- `0084` adds an opt-in per-netns sysctl `net.ipv4.diag_owner_only`
  (default `0`) for owner-only socket visibility across `inet_diag`
  (TCP, UDP, RAW, MPTCP dumps and exact lookups, IPv4 and IPv6) and
  `/proc/net/{tcp,tcp6,udp,udp6,raw,raw6}`. When set to `1`, readers
  without `CAP_NET_ADMIN` in that network namespace see only sockets
  owned by their effective UID (same-UID processes still see each
  other's sockets), unprivileged `SOCK_DESTROY` returns `EPERM` before
  socket lookup to avoid an existence oracle, and `CAP_NET_ADMIN`
  continues to see all sockets. With the default `0`, `ss(8)` and
  `/proc/net` behave unchanged.

- `0091` carries the amd-pstate series from Mario Limonciello's tag
  `amd-pstate-v7.5-2026-12-04` (tip `320d3b0a3b950c87c555333965895bb368b0bc06`).
  Linux 7.4 does not have it.
  - A minimum performance request above the policy maximum is cut down to
    that maximum. It used to raise the maximum to the request, so a
    realtime task could leave the cap written by `rg-terra-power` in passive
    or guided mode.
  - On resume, the desired performance restored from the current frequency
    is clamped to the cached limits. Rounding the frequency back to a
    performance value used to write one step above the maximum.
  - `amd_prefcore` with no value on the command line returns `-EINVAL`.
    It used to pass NULL to `strcmp()` and panic during early boot.
  - A frequency quirk is converted to kHz before `freq_to_perf()`. The
    shared-memory EPP read returns the low byte. A mode name has to match
    in full. The unit test writes the original EPP string back. Policy min
    and max are read once, so the programmed performance and the cached
    frequencies stay paired. Named EPP values that share a number, which
    Zen 6 does, keep the name that was written. That alias change is in
    the same three files.

- `0093` backports Andreas Hindborg's `RingBuffer` v5
  (`rust/kernel/alloc/ringbuffer.rs`,
  re-exported as `kernel::ringbuffer`, with KUnit suite
  `CONFIG_RUST_RINGBUFFER_KUNIT_TEST`) and adds `/dev/rg_shmring`
  (`CONFIG_RG_SHMRING=m`, strictly `depends on RUST`, zero `unsafe` in driver
  policy), a safe Rust zero-copy shared-memory ring-buffer IPC and telemetry
  bus.
  - Supports `mmap()`-backed SPSC and MPSC rings over zeroed
    `GFP_KERNEL_ACCOUNT` pages (`RG_SHMRING_IOC_{CREATE,ATTACH,INFO,NOTIFY}`,
    ioctl magic `0xE6`), `poll()`/`epoll()` wakeups with `POLLHUP` on peer
    disconnect, same-UID peer isolation (`EACCES` across UIDs), bounded ring
    and page quotas, `/proc/PID/fdinfo` metadata, and live
    `/sys/kernel/debug/rg_shmring/{stats,rings,events}` throughput, overrun,
    and page-accounting telemetry.
  - Builds with zero warnings under `W=1` and `CLIPPY=1` when `CONFIG_RUST=y`,
    and degrades cleanly with zero warnings when `CONFIG_RUST=n` (including
    `LINUX_RG_LLVM=1` FineIBT-BHI builds).

### Machines

- The files `51-linux-rg-net-*.conf` set `net.ipv4.icmp_timestamp_ignore_all`
  to 1 and `net.ipv4.ip_local_port_step_width` to 100. The kernel default of
  both is 0. The step is random, up to that width, and applies when the search
  for an ephemeral port passes a port in use. `net.ipv4.tcp_timestamps` stays
  1. `generic` has no such file and keeps the defaults.

### Tools

- `ci/rg-shmring` boots a QEMU/KVM Linux 7.4 guest with `rg_shmring.ko`,
  verifies the `rust_kernel_ringbuffer` KUnit suite, runs validation/mmap/
  epoll/UID-isolation/MPSC tests and a 1,000,000-message two-process IPC
  benchmark (64 B and 4 KiB) against `AF_UNIX` `SOCK_SEQPACKET` and `pipe()`,
  checks `debugfs` telemetry and clean zero-leak unload, and validates
  `CONFIG_RUST=n` builds under GCC and Clang (`LLVM=1`).

- `/usr/share/linux-rg/examples/50-linux-rg-privacy-perf.conf` sets
  `kernel.perf_event_paranoid` to 3 for a machine that copies it to
  `/etc/sysctl.d/`.
- `ci/rg-lease` boots the patched kernel with lock debugging and checks when a
  lease ends and who is refused.

- `ci/rust-lsm` checks `rg_rust_lsm` in a KVM guest, with the oldest `rustc`
  and `bindgen` that Linux 7.4 accepts and with those of `config.x86_64`, and
  builds the kernel without Rust.

- `linux-rg-ctl kvm stealtime-shield on` and `off` write
  `hide_host_steal_time`. `kvm status`, `status`, and `audit` print it, also
  with `--json`. No profile changes it.
- `ci/kvm/run.sh` tests `0062`. The workflow also boots a kernel without
  that patch and checks that the tests tell the two apart.
- `linux-rg-ai-slices-selftest` decides the changelog check in `awk`.
  A match can no longer fail the test with `SIGPIPE` under `pipefail`.
  Notes from `7.4-7` downward stay byte-identical.
- `linux-rg-grokos-sessiond-check-selftest` removes its temporary directory
  with `rm`, so the check passes on a machine that has no `rtrash`.
  `linux-rg-profile-selftest` calls that check.
- The `selftests` job of `ci.yml` installs `dwarves` (`pahole`), so
  `linux-rg-heap-cfi-selftest` keeps `CONFIG_DEBUG_INFO_BTF` through
  `olddefconfig`. Each job of `ci.yml` stops after 45 minutes.
- The nested guest in `ci/kvm` runs QEMU under `timeout -s KILL`. BusyBox
  `timeout` sends `SIGTERM` by default, and QEMU exits 0 on that signal,
  so a timed-out guest looked successful. `SIGKILL` exits 137. The guest
  prints that status with the end of its serial log, and the outer run
  fails on that line. The boot without kvmclock has 300 seconds. The
  other nested boots have 120 seconds.
- Selftests that matched command output with `rg -q` or `grep -q` on a
  pipe now match a here-string. A hit can no longer fail the test with
  `SIGPIPE` under `pipefail`.
- `boot.yml` runs when a patch the boot guest checks changes, including
  `0070`, `0073`, `0077`, and `0083`, and when `ci/fuse-userns-test.c`
  or `ci/wipeonrelease-test.c` changes.
  It does not run for every patch. `diag-owner-only` runs for `0084`
  and its harness.
- The Rust jobs of `ci.yml`, `edid-scrub`, and `rust-hid-guard` install
  `rustfmt` with `rust-src`, so bindgen does not report that `rustfmt`
  is missing.
- `linux-rg-warp-guest` sets the console log level to 1 before it prints
  `warp-*` lines. A kernel warning cannot split a value on the serial log.
  `finish()` prints `dmesg` before it reboots, so the host still sees
  `WARNING:`, `BUG:` and `KASAN:` lines.
- A workflow for one patch or harness runs when that patch or harness
  changes, on `main`, `develop`, and every other branch. An unrelated
  patch does not start it. `llvm-lto` and `net-fq-vsock` keep a `ccache`
  of the kernel objects. The `vm-guest` cache key includes the patch
  series. `mglru-ttl` and the large-file audit run on `ubuntu-24.04`.

- `ci/hwid-boundary` boots the kernel under KVM with an NVMe, a SCSI, a SATA
  and a USB disk, a USB keyboard and a board that have serial numbers. It
  reads each file of `0058` but those of amdgpu and `eui` as root and as a
  user without privilege, and then runs udevd, `lsblk` and `libinput`.

- `linux-rg-cve-sync` reads the packaged version and kernel.org's latest
  `7.4.y` release. It reads published CVE 5.x records from the Linux kernel
  CNA and keeps the ones that affect this package. A fix that is in a newer
  `7.4.y` names that release and the upstream commit from the ledger `.dyad`
  pair. A fix that is in a later mainline, with no `7.4.y` tarball yet, is
  pending. A fix is `stable-only` only when every published fix version
  is strictly older than the package; a fix on a newer branch stays
  pending. A closed affected range ending at
  a released version counts as fixed in that version. `programFiles` paths
  are matched to `config.x86_64` as built-in, module, disabled, or unknown.
  Always-built files such as `fs/namespace.c` stay visible with
  `--only-enabled`.
- `linux-rg-stable-bump` checks `sha256sums.asc` for a `7.4.y` release. The
  signature counts only when a `[GNUPG:] VALIDSIG` status record names a
  kernel.org release key. Hashes are taken from
  the signed body. The tarball or `patch-7.4.y.xz` hash is checked either
  way. The default is `--dry-run`. `--apply` writes `pkgver`, `pkgrel`, the
  checksums, and `.SRCINFO` together, and only after
  `linux-rg-srcinfo-check` accepts both. It refuses the write when a carried
  patch collides or is already upstream, unless `--drop-merged` removes the
  upstream ones. A collision is never written. The series is replayed with
  `patch -Np1 -F0`. `--fetch-cve-commit` fetches one upstream fix and prints
  a candidate diff.
- `.github/workflows/cve-stable-watch.yml` runs that triage every day and
  uploads the report. When a newer `7.4.y` tarball is published, it dry-runs
  the bump so a collision in the series shows up before the package moves.

### Packaging

- `linux-rg-configure` runs `syncconfig` after `olddefconfig`.
  `localmodconfig` leaves `include/config/auto.conf` at the options from
  before the overlay. With `SOURCE_DATE_EPOCH`, the build gives every
  source file one mtime, so the image keeps `cubic`, `fq_codel`, and no
  WARP, while `/proc/config.gz` still reports the overlay.
- `generic.config` builds `CONFIG_NF_LOG_SYSLOG`,
  `CONFIG_NETFILTER_NETLINK_LOG`, and `CONFIG_NET_SCH_INGRESS` as
  modules. A module list drops them, and then `nft log` and the
  `ingress` and `clsact` qdiscs are missing.
- Headers depend on clang, lld, and llvm when `LINUX_RG_LLVM=1`.
  `.SRCINFO` is the GCC build. `linux-rg-srcinfo-check` compares it
  with the file `makepkg --printsrcinfo` writes.

## 7.4-7 - 2026-12-25

### Kernel

- `0063` adds the sysctl `vm.process_madvise_same_uid`, which is 1 by
  default. A program without `CAP_SYS_NICE` can use `MADV_COLD` and
  `MADV_PAGEOUT` of `process_madvise` on a process that it could attach to
  with ptrace. With `kernel.yama.ptrace_scope=1` these are its own
  descendants. Every other hint is refused as before. Set the sysctl to 0
  for the behavior of Linux 7.4.
- `0044` gives the profile of `dmi_profile=` and `dmi_warp=` to userspace
  only. It used to replace the DMI strings that the kernel itself matches, so
  such a boot lost the touchscreen and touchpad fix of `0055`,
  `dell-laptop`, `dell-pc`, `dell-smm-hwmon`, `thinkpad_acpi` and every
  other DMI quirk. These now match the real machine, and the BIOS year
  cutoffs follow the firmware again.
- With a profile, the name of an ASoC sound card, `/proc/i8k`, the OEM name
  in the `iwlwifi` debugfs and the `Hardware name:` line of a stack dump
  show the profile, as `/sys/class/dmi/id` and `/sys/firmware/dmi` do. PCI
  devices have no SMBIOS `label` and `index`, DIMM slots have no names, and
  SPD EEPROMs are not registered.
- udev reads the modalias of the profile and so does not load a module that
  has only a DMI alias on such a boot. `dell-laptop` and `dell-pc` need an
  entry in `modules-load.d`.
- `0066` checks the report descriptor of each HID device in safe Rust before
  the C parser reads it (`CONFIG_RG_RUST_HID_GUARD`).
  - Malformed descriptors are refused with `-EINVAL`. Linux 7.4 refuses most of
    them by itself. New are a Push without a Pop and collections nested deeper
    than 16. `hid.rg_hid_reject_malformed=0` lets a device with one of these
    attach again.
  - `echo 1 > /sys/module/hid/parameters/rg_hid_lock_new_keyboards` refuses
    every newly attached HID device that can type. Keyboards that are attached
    already keep working, and mice, touchpads and game controllers still
    attach. It is off by default. A receiver for a mouse and a keyboard counts
    as a keyboard.
  - `rg_hid_descriptors_validated`, `rg_hid_malformed_rejected` and
    `rg_hid_keyboards_blocked` in the same directory count the results.
  - A `LINUX_RG_LLVM=1` build that turns Rust off does not have the check.
- `0082` adds the sysctl `kernel.yama.read_scope`, which is 0 by default and
  then changes nothing. With 1, reads of another process follow
  `kernel.yama.ptrace_scope`. With `ptrace_scope=1` a program can no longer
  open `/proc/PID/maps`, `environ`, `exe` or `fd` of a process of the same
  user that is not its descendant, and gets `EACCES`. `CAP_SYS_PTRACE` and
  `PR_SET_PTRACER` still give access. `ps` still lists every process, but
  `lsof` and `nsenter` need root for unrelated processes.
- `0064` adds `cpu.bore_burst_scale` to the cpu controller of cgroup v2, the
  BORE penalty of the threads in a cgroup in percent, from 0 to 400. The
  default 100 changes nothing.
  - At 0 the threads have no penalty, for example those of a local language
    model. Above 100 the penalty grows faster, up to the same maximum.
  - Above 100 the workers of `io_uring` and vhost have a penalty too. `0050`
    exempts them everywhere else.
  - A new cgroup starts with the value of its parent.
  - The penalty counts between the threads of one cgroup. To give a cgroup more
    of the CPU than its siblings, set `cpu.weight`.

### Machines

- `80-linux-rg-ethernet-fq.rules` sets the root queue of an Ethernet
  device, including a USB-C dock, to `fq`. A Wi-Fi interface stays
  `noqueue`. Loopback and other virtual devices are left alone.
  `rglat5340` stays on cubic.
- `rgam5terra.config` builds `vhost_vsock` and `vsock` as modules, the
  same host side of virtio-vsock as the laptops.

### Tools

- `linux-rg-net-fq-vsock-test` boots a KVM guest built with
  `rgam5terra.config`. udev applies the Ethernet rule, and
  `vhost_vsock` creates `/dev/vhost-vsock`.
- `ci/kvm` no longer depends on the speed of the runner. `0052` is unchanged.
  - A vCPU polls for longer than every limit before a limit of `0052` is
    measured. It started from 0 before, and KVM leaves 0 only after a halt
    that is shorter than the limit. A nested guest seldom sleeps and wakes up
    within 10 us, so `halt_poll_ns` was sometimes 0 and not 10000.
  - The Linux guest without kvmclock gets the frequency of the TSC on its
    command line. It gave up the TSC before, and on slow runners its boot did
    not finish in the 120 seconds that it has.
- `ci/bore-cgroup-scale` compares the scores of the same loop and of a busy
  `io_uring` worker in cgroups with different scales, in a KVM guest.

## 7.4-6 - 2026-12-25

### Kernel

- `generic.config` pins `CONFIG_NET_SCH_DUALPI2=m`, `CONFIG_FUSE_IO_URING=y`,
  and `CONFIG_SECRETMEM=y`. A module snapshot does not drop DualPI2, the
  FUSE io-uring channel, or `memfd_secret(2)`.
- `0057` closes four more ways for a program without privilege to leave the
  device or the VRF that its socket is bound to. The scope of a link-local
  address in `sendmsg()` and `bind()` has to be in the binding, or the call
  gives `EINVAL`. `connect()` with `AF_UNSPEC` keeps a binding from
  `SO_BINDTODEVICE`. IPv4 multicast from a socket in a VRF stays in the VRF
  when `IP_MULTICAST_IF` names no device of it. A program that uses
  `AF_UNSPEC` to undo `SO_BINDTODEVICE` has to open a new socket.

### Machines

- Every package installs `linux-rg-seat.slice`, `linux-rg-llm.slice`,
  and `linux-rg-agent.slice` for the system manager and the user
  manager. The seat weight is 200, the inference weight is 150, and
  the agent weight is 50. The agent slice caps tasks at 512 and sets
  a 400% CPU quota over 100 ms, with `MemoryHigh=3G`. That quota is
  `cpu.max`. It still charges `PF_USER_WORKER` threads, which `0050`
  does not score under BORE.
- `rglat5340` and `rgSURFLat` (16 GiB) install a drop-in that keeps
  the agent quota at 400%, lowers the agent weight to 40, and sets
  `MemoryHigh=3G` on the agent slice and `MemoryHigh=4G` on the
  inference slice.
- `rgx1gen11` (32 GiB) installs the same 400% quota and weight 40,
  with `MemoryHigh=8G` on the agent slice and `MemoryHigh=10G` on
  the inference slice.
- `rgam5terra` (48 GiB) raises the agent quota to 600% and the agent
  high-water mark to 12G, and sets the inference high-water mark to
  20G. A second drop-in pins inference to CPUs 0-7 and 16-23 and
  agents to CPUs 8-15 and 24-31, so the two CCDs do not share an L3.
  `generic` and `warp-guest` do not install a per-machine drop-in.
- `linux-rg.slice` and a drop-in on `linux.slice` set `MemoryMin=256M`
  and `MemoryLow` to the sum of the seat and inference floors: 1536M
  on the base units and the 16 GiB packages, 2G on 32 GiB, and 3G on
  48 GiB. The agent slice sets both to 0. A child floor is clamped
  to 0 when an ancestor stays at 0.

- The four seat sysctls set `net.ipv4.tcp_ecn` to 3. Linux 7.4 accepts
  0 through 5. The handshake keeps the highest variant both peers
  support, and `tcp_ecn_fallback` stays at the kernel default.
- Seat and Terra profiles install `linux-rg-fuse.conf` and
  `50-linux-rg-fuse-uring.conf`, which set `fuse.enable_uring` to 1.
  `generic` and `warp-guest` do not.

### Tools

- `net-fence/bluetooth.bpf.c` adds an opt-in BPF LSM Bluetooth privacy fence
  (`linux-rg-fence bluetooth [--audit] [--allow-bt-bin PATH]...` and
  `linux-rg-ctl fence bluetooth`). It refuses `AF_BLUETOOTH` socket creation
  (`BTPROTO_HCI`, `BTPROTO_L2CAP`, `BTPROTO_SCO`, `BTPROTO_RFCOMM`, and
  other protocols) with `EPERM` unless the caller runs in the initial user
  namespace from an allowlisted executable inode
  (`/usr/lib/bluetooth/bluetoothd`,
  `/usr/libexec/bluetooth/bluetoothd`, or `--allow-bt-bin`). The allowlist
  map is frozen after population. `linux-rg-fence-bluetooth.service` is
  installed and left disabled; `80-linux-rg-privacy.preset` enables it, and
  `90-linux-rg-fence-reload.hook` reloads it when active after `bluetoothd`
  changes.
- `linux-rg-agent-run` starts a command in `linux-rg-agent.slice` or
  `linux-rg-llm.slice` with `systemd-run`, `--slice=`, and
  `--same-dir`. The transient service sets `OOMPolicy=kill`. A slice
  has no `OOMPolicy=` key. The agent slice sets `ManagedOOMSwap=kill`
  and `ManagedOOMMemoryPressure=kill`, and the helper writes
  `memory.oom.group` and `cpu.max.burst` (200000 us). `--status`
  prints `cpu.weight`, `cpu.max`, `memory.high`, and the PSI files.
  `LINUX_RG_CGROUP_ROOT` selects the cgroup tree. `--dry-run` prints
  the actions and does not run them. The cgroup directory is
  `systemctl show -p ControlGroup`, or
  `linux.slice/linux-rg.slice/<name>` when that property is empty.
  The flat slice name is not a path.

- `warpctl` keeps ephemeral session and seed keys in `memfd_secret(2)`
  memory. If the call returns `ENOSYS`, `EPERM`, `ENFILE`, or `ENOMEM`,
  it uses anonymous memory and still wipes it.
- `linux-rg-fence netlink` refuses unprivileged `NETLINK_KOBJECT_UEVENT`
  sockets and `RTM_GETNEIGH` in one cgroup. Root, NetworkManager,
  systemd-networkd, and tailscaled stay allowed.

## 7.4-5 - 2026-12-25

### Kernel

- `0056` closes three ways in which a program without privilege can find out
  where the machine is.
  - Only root can read the acceleration, angular velocity, magnetic field,
    pressure, illuminance and intensity channels of IIO. A daemon that reads
    them and is not root needs a `chmod` from a udev rule.
  - A new network interface gets a random IPv6 identifier in place of one
    made from its MAC address, so its addresses change with each boot. Set
    `net.ipv6.conf.default.addr_gen_mode=0`, or `ip link set DEVICE
    addrgenmode eui64`, where an address has to stay. A network manager that
    sets the mode itself is not affected.
  - The cached results of a Wi-Fi scan need `CAP_NET_ADMIN`, through nl80211
    and through the wireless extensions. `iw dev DEVICE scan dump`,
    `iw dev DEVICE link` and `iwlist DEVICE scanning last` now need root.
- `config.x86_64` turns slab merging off, enables
  `CONFIG_KMALLOC_PARTITION_CACHES` in random mode
  (`CONFIG_KMALLOC_PARTITION_RANDOM`), and zeroes caller-saved registers
  on function return (`CONFIG_ZERO_CALL_USED_REGS`). GCC 11 and every
  supported Clang accept that register flag. `LINUX_RG_LLVM=1` turns on
  `CONFIG_CFI` when Clang accepts `-fsanitize=kcfi`. Linux 7.4 keeps
  `CONFIG_CFI_CLANG` only as a transitional alias, so it is not stored
  in `.config`. When Clang also accepts `-fsanitize-kcfi-arity`, that
  build turns in-kernel Rust off and enables `CONFIG_FINEIBT` and
  `CONFIG_FINEIBT_BHI`, because the arity option depends on Rust being
  off. Typed kmalloc partitions replace the random mode when Clang
  accepts `-falloc-token-max` (Clang 22 or newer). `LINUX_RG_CFI=0`
  leaves CFI and FineIBT-BHI off so an out-of-tree module that cannot
  be built with kCFI still loads. The headers package still follows
  Clang.

### Machines

- The `rglat5340`, `rgSURFLat`, and `rgx1gen11` overlays pin
  `CONFIG_SND_SOC_SOF_ALDERLAKE=m`. Without it,
  `localmodconfig` keeps the Tiger Lake SOF symbol and the DSP selector
  leaves Alder Lake and Raptor Lake on the legacy HDA driver.
  `rgx1gen11-sof-check`, `rglat5340-machine-check`, and
  `rgSURFLat-machine-check` require the symbol.
- Those three packages install
  `options intel_pmc_core warn_on_s0ix_failures=1`. A missed S0ix
  package C-state is logged. Suspend behavior is unchanged. `generic`
  and `rgam5terra` do not install the option.
- `rgx1gen11-gpu-check` no longer requires `i915.force_probe=!9a49` or
  `xe.force_probe=9a49`. That id is Tiger Lake. This GPU is `a7a1`,
  which i915 binds without a force probe.
- The laptop iwlwifi drop-ins no longer set `bt_coex_active`. That
  value is already the default, and iwlmvm will not turn it off. The
  overlays no longer pin `CONFIG_IWLDVM`, `CONFIG_IWLMLD`,
  `CONFIG_BT_HCIUART`, `CONFIG_INTEL_SKL_INT3472`, or
  `CONFIG_IPU_BRIDGE`. They turn `CONFIG_SND_SOC_SOF_AMD_TOPLEVEL`
  off. These Intel machines have no AMD audio DSP, and a snapshot
  that never loaded the module still kept it.
- `rgam5terra.config` sets `CONFIG_IOMMU_DEFAULT_PASSTHROUGH=y`,
  `CONFIG_PCI_REALLOC_ENABLE_AUTO=y`, and
  `CONFIG_SND_HDA_POWER_SAVE_DEFAULT=0`. It pins the Terra sensors and
  device modules (`k10temp`, `prom21-xhci`, `spd5118`, `nct6775`,
  `nct6683`, `i2c-piix4`, `ahci`, the Realtek HDA codec, `r8169`,
  `mt7921e`). `CONFIG_VHOST_NET=m` sits beside `CONFIG_VHOST_VSOCK=m`.
- `rg-terra-power` writes `scaling_governor=powersave` before a
  non-performance EPP, and `performance` only when the EPP is
  `performance`. On AMD, a missing RAPL package limit is reported and
  the note names a BIOS PPT cap for the 65 W NH-L9a. Quiet sets
  `boost=0` and a 50 percent frequency cap. Daily and gaming keep
  boost and cap the frequency at 65 and 75 percent. Build and stress
  keep full boost and `cpuinfo_max_freq`.
- `rgam5terra-boot-check` and `rgam5terra-thermal-check` accept
  `amd-pstate-epp` with `powersave` or `performance`. They do not require
  `schedutil` on that driver. The boot check warns when Zen 5 stepping 0
  or 1 microcode is older than `0x0b404035` or `0x0b404108`. The thermal
  check reads `prom21_xhci` and `spd5118` when those sensors are present.
  A DIMM above 50 C fails. `rgam5terra-nvidia.conf` sets
  `nvidia_drm fbdev=1`. `rgam5terra-nvme.rules` sets `rq_affinity=2` on
  PCI `15b7:5030`.
- `rgam5terra` installs `rgam5terra-nvme.conf`, which sets
  `options nvme poll_queues=4`. Other profiles do not install that file.
  `rgam5terra-nvme-check` reads it. With `--live` it also reads
  `module/nvme/parameters/poll_queues` and `queue/rq_affinity`.
  When `rgam5terra-nvme.rules` is present, the checker requires the
  PCI 15b7:5030 line that sets `rq_affinity` to 2.

### Tools

- `ci/location-surfaces` reads the sensors, the scan results and the address of
  a new interface in a KVM guest, as root and as a user without privilege.
- The guests of the sensor fence and the radio fence expect the modes and the
  refusals of `0056`, and test the fences on what is still readable without
  them.
- `linux-rg-bpf-memcontrol-check` reads each merged profile for
  `CONFIG_MEMCG=y`, `CONFIG_BPF_SYSCALL=y`, and `CONFIG_DEBUG_INFO_BTF=y`.
  Linux 7.4 compiles `mm/bpf_memcontrol.o` when the first two are on.
  `bpf_proactive_reclaim` is a sleepable kfunc for `BPF_PROG_TYPE_SYSCALL`.
  Its arguments are a memory cgroup, a size in bytes, and a swappiness.
  There is no `bpf_memcontrol_ops` struct_ops. `--build` compiles the
  object. `--compile-bpf` compiles `scripts/bpf/proactive-reclaim.bpf.c`
  with `clang -target bpf` against that tree's libbpf headers. `--live`
  and `--btf-dump` read `bpftool btf dump format raw`: a `FUNC`
  `type_id` points at its `FUNC_PROTO`, and the return type is the
  `INT` named `long` or `long int`, through a typedef or a const.

### Installation and checks

- A newer push cancels the workflow run that the previous push of that
  ref started, except on `main`. A run on `main` is left to finish.
  The package workflow is unchanged and still cancels a superseded run.

## 7.4-4 - 2026-12-25

### Kernel

- `0052` evaluates `raw_smp_processor_id()` once when it checks whether
  the current CPU is an efficiency core.
- `config.x86_64` sets `CONFIG_CHECK_WX=y` in place of the removed
  `CONFIG_DEBUG_WX` and `CONFIG_ARCH_HAS_DEBUG_WX`.

### Machines

- The laptop packages (`rglat5340`, `rgx1gen11`, `rgSURFLat`) install
  `80-linux-rg-kvm-low-power.rules`. An add or a change of a Mains supply
  sets `kvm.low_power_mode` to 1 when every mains adapter is offline and
  to 0 when one is online. The helper does nothing when `kvm` is not
  loaded or the parameter is absent. `generic` and `rgam5terra` do not
  install the rule.
- The same rule runs the helper when the `kvm` module is added. A boot
  on battery, or a reload of `kvm` while on battery, that loads the
  module after the power-supply coldplug sets `low_power_mode` to 1.
  Mains that is already online sets it to 0.
- `linux-rg-s0ix-preflight` checks `power/state`, `mem_sleep`, and
  `slp_s0_residency_usec` for `rglat5340`, `rgx1gen11`, and `rgSURFLat`.
  A missing sysfs root is offline. A missing debugfs mount is named.
  `rgx1gen11-s0ix-preflight` is that program plus the optional
  S0ixSelftestTool lookup, so existing X1 commands stay. `generic` and
  `rgam5terra` do not install it. `rglat5340-machine-check --live` and
  `rgSURFLat-machine-check --live` report `slp_s0` and s2idle.
- Those three overlays pin `CONFIG_INTEL_PMC_CORE=m`,
  `CONFIG_INTEL_PMC_SSRAM_TELEMETRY=m`, `CONFIG_DM_CRYPT=m`,
  `CONFIG_BLK_DEV_NVME=m`, and `CONFIG_DM_INTEGRITY=m`. `localmodconfig`
  keeps the PMC counter and the LUKS modules when a snapshot omits them.

### Tools

- `linux-rg-sandbox enter` scopes abstract Unix sockets and signals when
  the kernel's Landlock ABI is 6 or newer. A connect to an abstract
  socket created outside the sandbox, and a signal to a process outside
  it, including `kill(pid, 0)`, return `EPERM`. `--allow-abstract-unix`
  and `--allow-signal-escape` each leave one of those open. The default
  is both. An older ABI, or Landlock disabled, prints a notice and still
  enters. An unrecognized seccomp architecture is killed.
- `linux-rg-ctl audit` reads the booted machine and does not change it.
  The text report and `audit --json` cover the kernel release, the KVM
  parameters, BORE, the multi-gen LRU, `kernel.dmi_restrict`, privacy
  sysfs modes, the BPF LSM, pinned net-fence programs, the Landlock ABI,
  and the radio and sensor fence modes. `LINUX_RG_SYSROOT` prefixes
  `/proc` and `/sys`. Under that root the Landlock ABI is the number in
  `sys/kernel/security/landlock/abi`. `sandbox run` forwards
  `--allow-abstract-unix` and `--allow-signal-escape`.
- `linux-rg-ctl kvm` reads and writes `hide_host_wallclock`,
  `low_power_mode`, and `halt_poll_ns_low_power`. `status` prints the
  same three values, or `absent` when the parameter is missing.
  `profile apply hardened` sets `hide_host_wallclock` when it exists and
  continues when it does not. `profile apply minimal` clears it the same
  way. `profile apply audit` does not change it. `profile persist
  hardened` enables and starts `linux-rg-kvm-wallclock.service`.
  `profile persist minimal` disables that unit. `profile persist audit`
  leaves it alone.
- `linux-rg-sandbox enter` returns `EPERM` for `io_uring_setup`,
  `io_uring_enter` and `io_uring_register` unless `--allow-io-uring` is
  given. That flag keeps the opcode allow list: `READ` and `WRITE` stay,
  and `IORING_OP_MSG_RING` and `IORING_OP_FUTEX_WAIT` stay refused. Before
  exec, `enter` closes inherited descriptors at 3 and above. Linux 7.4
  `CLOSE_RANGE_CLOEXEC_ONLY` and `CLOSE_RANGE_EXCEPT` are tried first, then
  `close_range(3, ~0U, 0)`, then `/proc/self/fd`. `read` and `write` stay
  allowed. `linux-rg-ctl sandbox run` forwards `--allow-io-uring`.
- The privacy preset enables `linux-rg-privacy-sysfs.service`. That unit
  links udev rules which set mode `0600` on
  `/sys/class/thermal/thermal_zone*/temp` and on IIO `in_accel_*`,
  `in_anglvel_*`, `in_magn_*` and `in_pressure_*`, including an indexed
  name such as `in_accel0_x_raw`. The rules are not in
  the default udev directory. Root, including thermald, can still read
  them.
- The radio fence names `NL80211_CMD_PEER_MEASUREMENT_START`. A scan
  privilege still cannot start 802.11az ranging or read an LCI civic
  location. The supplicant allowlist is unchanged.

### Package

- `linux-rg-kvm-wallclock.service` is installed and not enabled. The
  example `80-linux-rg-privacy.preset` enables it, together with the
  radio and sensor units. The unit writes `kvm.hide_host_wallclock=1`.
  A machine that does not enable the unit leaves the parameter at its
  default, which is off. When `kvm` is loaded later,
  `80-linux-rg-kvm-wallclock.rules` applies the same write only if the
  unit is enabled. Guests already running keep the value from creation.
- Seat profiles (`rglat5340`, `rgx1gen11`, `rgSURFLat`, `rgam5terra`)
  install `50-linux-rg-mthp.conf`. It writes `madvise` to
  `hugepages-16kB/enabled`, `hugepages-32kB/enabled`, and
  `hugepages-64kB/enabled`. The 2M order is left on the top-level
  policy. Orders from 128K through 1024K stay `never`. `generic` and
  `warp-guest` do not install the file. The lines are `w-`, so a boot
  whose kernel has no such sysfs node does not fail.

## 7.4-3 - 2026-12-25

### Kernel

- `0050` keeps BORE's penalty away from the kernel threads of io_uring and
  vhost, and bounds that of a thread that runs a KVM guest. Such a thread gets
  no credit when its guest halts. `kernel.sched_bore_vcpu_penalty_cap` sets the
  bound: 10 by default, 39 for none.
- `generic.config` pins the virtual machine drivers a captured module list
  drops: KVM for Intel and AMD, bridge and macvtap, VFIO, virtio guest
  drivers, 9p, e1000, device-mapper snapshots and thin pools, vhost-scsi,
  vhost-vdpa, and legacy iptables NAT. `warp-guest.config` still turns
  off passthrough, 9p, and virtio-vsock.
- `0051` adds `kvm.hide_host_wallclock`, off by default. A VM that is created
  while it is on cannot read the host's clocks through KVM: the clock pairing
  hypercall fails, the wall clock and system time MSRs raise `#GP`, and
  kvmclock is no longer offered.
- `0052` limits how long KVM polls when a vCPU halts, to 10 us in place of
  200 us, on an efficiency core and everywhere while `kvm.low_power_mode` is
  set. `kvm.halt_poll_ns_low_power` changes the limit. Nothing sets
  `low_power_mode` on battery yet.
- `0053` adds `kernel.dmi_restrict`, default 1. A task without
  `CAP_SYS_ADMIN` in the initial user namespace gets `EACCES` from
  `product_uuid`, `product_serial`, `board_serial`, `chassis_serial`,
  `chassis_asset_tag` and `/proc/net/wireless`. `dmi_match()` is unchanged.
- `0054` adds `session_seal` on the Warp seal node. One process tree can
  enter a Warp plane without `warp_global_sealed`. Tasks outside that
  plane stay unrestricted. The plane is released when its tasks exit.
- `0055` keeps the I2C controllers of the Latitude 5340 active while `i2c_hid`
  is bound to its ELAN touchscreen and touchpad. They freeze when a controller
  is runtime suspended. The match is the ELAN vendor ID and the DMI name, and
  the order in which the drivers load does not matter. A controller whose
  device is unbound can suspend.

### Machines

- `rglat5340-elan-autosuspend.rules` no longer pins PCI `0000:00:15.0` and
  `0000:00:15.1` with `power/control=on`. The pin was lost when the driver of
  the controller loaded after the udev event. It did not keep the controllers
  out of D3 in suspend-to-idle, so removing it is no gain in S0ix. A fallback
  kernel without `0055` no longer has the pin, and the devices can freeze
  there.
- `rglat5340-machine-check` fails when the rule pins a controller. With
  `--live` it wants both controllers active with `power/control=auto`.

### Tools

- `linux-rg-vm-pins-selftest` checks those pins and the guest exclusions.
- `linux-rg-vm-guest-test` boots the `rgx1gen11` profile under KVM and
  checks that virtio-net attaches, and that macvtap, vfio-pci, 9p, and
  thin provisioning load. It also registers a `binfmt_misc` handler.
  The hosted image leaves debug info, Rust, and module compression off
  so it can be linked and loaded.
- `warpctl session -- CMD` launches CMD in that plane.
- The boot guest checks the read boundary and the session plane.
- The boot test starts an io_uring worker and a small KVM guest from a thread
  with the full penalty, and checks what BORE gives them.
- `ci/i2c-hid-elan` boots the kernel and the rule in a KVM guest. It checks
  that the controllers stay active with an ELAN device, suspend without one
  and on another machine, and reach D3hot in suspend-to-idle.
- `ci/kvm/run.sh` tests `0051` and `0052` with guests inside a virtual machine.

### Docs

- Intel passthrough needs `intel_iommu=on iommu=pt`. `binfmt_misc` is
  built in, so a user-mode emulator can register a handler.
  `qemu-system-riscv64` is a user program on these machines. A Warp
  underlay device must not be a `virbr`, `veth`, or `tap` interface.

### Package

- Opt-in Clang ThinLTO and AutoFDO. `LINUX_RG_LLVM=1` passes `LLVM=1`
  and `LLVM_IAS=1`. `LINUX_RG_LTO=thin` selects `CONFIG_LTO_CLANG_THIN`
  and requires that switch. `LINUX_RG_AUTOFDO_PROFILE` names a readable
  profile. Unset, the GCC build stays as it is. The headers package
  records the toolchain for out-of-tree modules.

## 7.4-2 - 2026-12-25

### Kernel

- `0049` keeps the drm-ras generic netlink family in the initial network
  namespace. A list or counter request from another namespace returns
  `EPERM`, error events are sent only in the initial namespace, and joining
  `error-report` requires `CAP_NET_ADMIN`. `CONFIG_DRM_RAS` stays enabled.
- `0004` limits the penalty of BORE to the least that a neighbour earned. A
  program that is late with its frames beside a build in the same cgroup stalls
  far less often. Runs with a frame of more than 0.5 s went from 98 to 9 of 320,
  and with heavier frames from 128 to 42 of 160.
- Some of those stalls remain, up to 5.2 s. With BORE off no run had one, so
  `sysctl kernel.sched_bore=0` avoids them.
- The cost: the median frame takes 2 to 8% longer. On machines where most runs
  did not stall, the slowest 1% of the frames take 10 to 61% longer.
- `0007`, `0008` and `0018` are no longer applied. BFQ and mq-deadline stay
  as mainline ships them. No profile was selecting ADIOS. The ratio floors
  made no difference on the multi-gen LRU, which every profile uses.
- `50-linux-rg-mglru.conf` sets `min_ttl_ms` to 1000 at boot. `0047` and
  `0048` are what keep that from a false OOM.

### Package

- `PKGBUILD` builds `linux-rg-fence` and `linux-rg-sandbox` against the
  kernel tree and `vmlinux`, and installs both programs. `clang` is the
  extra build dependency. The loaders take `CPPFLAGS`, `CFLAGS`, and
  `LDFLAGS`. The package depends on `libelf` and `zlib`. The units
  `linux-rg-fence.service` and `linux-rg-sandbox.service` are installed
  and left disabled. `/etc/linux-rg/fence.conf` and
  `/etc/linux-rg/sandbox.conf` supply `FENCE_OPTIONS` and `SANDBOX_OPTIONS`
  when those files exist.
- `80-linux-rg.preset` disables `asa-router.service` and
  `asa-router-sleep.service`. The units stay installed.
  `systemctl enable` is how a machine turns them on. `scx-scheds` 1.1.5
  ignores `cpu.weight`, and the measurements stall more than the fair class.
- `90-linux-rg-fence-reload.hook` reloads `linux-rg-fence.service` after
  `wpa_supplicant` or `iwd` changes, and only when that unit is active.
- `80-linux-rg-privacy.preset` is an example under
  `/usr/share/linux-rg/examples/`. It is not installed as a system preset.
  It enables `linux-rg-fence.service` and `linux-rg-sandbox.service`.

### Tools

- The boot test checks that fence.
- `linux-rg-ctl` is the runtime control for the fences, the TCP timestamp
  slope, the network-domain upcall, and the regulatory domain. `profile
  apply` loads or unloads the radio and sensor fences. `profile persist`
  writes the two configuration files and prints the `systemctl` commands
  without running them. `audit` and `hardened` enable the units and reload
  them. `fence egress status` exits 1 when that pin is not fenced.

## 7.4-1

### Kernel

- Linux 7.4 from kernel.org, because Arch has not tagged it yet. `0000` is
  Arch's switch `kernel.unprivileged_userns_clone`, so nothing is lost.
- `0001`, `0003`, `0018`, `0035`, `0036` and `0040` are ported to 7.4. The other
  patches changed only in line numbers, context and headers.
- `0047` and `0048` stop two false kills by the multi-gen LRU with `min_ttl_ms`:
  one while memory is free but fragmented, one with many small cgroups.
- Linux 7.4 brings the SMT-aware choice of an idle CPU, so no patch is needed.
  On these machines it changes nothing by default; `docs/patches.org` has the
  reason.

### Tools

- The scripts accept a version that Arch has not tagged.
- The boot test checks both cases of `min_ttl_ms` and the switch for user
  namespaces.
- The time namespace test waits until the kernel stamps packets. On a busy
  machine it failed now and then without a fault of the kernel.

## 7.3.11.arch1-7

### Tools

- `linux-rg-sandbox` loads a BPF program that refuses unprivileged opens of
  IIO motion, pressure and light channels, including indexed names, thermal
  zone temperature, the hwmon `temp*_input` mirror, and `scaling_cur_freq`.
  `enter` drops to `--uid` and denies `IORING_OP_MSG_RING`,
  `IORING_OP_FUTEX_WAIT`, `IORING_OP_FUTEX_WAITV` and register opcodes other
  than buffers, files, provided-buffer rings, probe and enable-rings. Nothing
  is on until the program is run. `docs/sandbox.org` describes both. The
  packages do not hold it yet.
- `rgx1gen11-damon-reclaim` is the opt-in switch for DAMON reclaim on the
  32 GiB X1. It stays off at boot. `ci/damon-reclaim` records reclaim
  counters and active-set latency in a KVM guest with the switch off and on.
  The cold buffer is anonymous. Latency samples cover the hold from
  `min_age` onward.

## 7.3.11.arch1-6

### Tools

- The radio fence refuses `NL80211_CMD_PEER_MEASUREMENT_START` and
  `NL80211_CMD_GET_FTM_RESPONDER_STATS` unless the executable inode was
  registered and the process has `CAP_NET_ADMIN` in the initial user
  namespace. The loader registers `/usr/bin/wpa_supplicant` and
  `/usr/lib/iwd/iwd` when those files exist. The key is the superblock
  device and the inode. The process name is not consulted.
- `rgx1gen11-ax211-check` records the AX211 ucode API from
  `iwlwifi-so-a0-gf-a0-<api>.ucode` and `iwlwifi-ma-b0-gf-a0-<api>.ucode`,
  including compressed names. API 81 and newer is `api-81-plus`. An older
  API is `ftm-capable-older`. `--require-firmware` asks for the
  `so-a0-gf-a0` ucode and for both `iwlwifi-so-a0-gf-a0.pnvm` and
  `iwlwifi-ma-b0-gf-a0.pnvm`.
- `warpctl` brings a WireGuard tunnel up and seals the interactive plane.
  `warp-portal` answers from the underlay. The package installs both
  programs and the initramfs hook. `iproute2` is optional, for
  `warpctl boot`.

## 7.3.11.arch1-5 - 2026-12-25

### Package

- On exit, `asa-router` returns to the fair class and waits until sched_ext
  says disabled. `scxctl stop` returns while the scheduler is still exiting.

### Tools

- `linux-rg-location-audit` reads the booted guest for a location leak. The
  boot part turns off router advertisements on the virtio NIC and the
  simulated radios, and those interfaces do not use an EUI-64 address.
- `linux-rg-warp-vm` builds and boots the virtio-only `warp-guest` profile.
  The build cleans the source tree before the out-of-tree compile.
- `linux-rg-location-profile` names one position, a regulatory country, a time
  zone, and a virtual access point. `linux-rg-gnss-sim` prints that position
  as NMEA 0183. The boot guest moves a mac80211_hwsim radio into its own
  network namespace and checks the feed. The feed and the radio are a local
  test boundary: they do not hide the machine from the network, and the radio
  is not an access point.
- `bbrrg` has the parameter `loss_bundles` for radios that drop a whole send
  bundle at once. It is 0, which changes nothing. With 1 and 2 a line of 100
  Mbit/s with such losses carries 81 and 83 instead of 73 Mbit/s in a guest,
  and a cubic flow on a short queue keeps as much as before. A few runs at 1
  Gbit/s with 3% loss were slow, most of them with 1.
- `tcp.yml` measures `bbrrg` with three values of `loss_bundles` and fails when
  the cubic flow on the short queue keeps less than 95%.
- `package.yml` builds `linux-rg` and `linux-rg-headers`, installs them into
  a clean root, and boots that disk. The guest requires `sched_bore`, BBRv3,
  and `fq_codel`.

## 7.3.11.arch1-4

### Kernel

- `0038` makes an IPv4 routing rule hold for a program that names the output
  device. With `SO_BINDTODEVICE`, `IP_UNICAST_IF` or `IP_PKTINFO` any program
  could send past `ip rule add ... unreachable`, also past the kill switch of a
  VPN. It is a fix of mainline after 7.4. Multicast with an output device still
  passes such a rule.
- `0039` holds an IPv4 socket to the device or VRF that it is bound to.
  `IP_PKTINFO` could name any other device, also for a program without
  privilege, and gets `EINVAL` now as in IPv6. The patch is written for
  mainline.
  `docs/patches.org` says which programs it can break.
- `0040` isolates `cfg80211` regulatory domain queries, per-namespace synthetic
  overrides (`net.cfg80211.regdom` and `NL80211_CMD_REQ_SET_REG`), and
  regulatory multicast notifications by network namespace so non-initial
  namespaces see `"00"` or their own configured alpha2 instead of the host
  country code. Global regulatory events go to `init_net` and wiphy events go
  to `wiphy_net()`, keeping host Wi-Fi operation in `init_net` intact while
  physical `wiphy` radios continue to enforce the global hardware regulatory
  domain (or their own private domain) for RF safety.
- `0041` adds `CLOCK_REALTIME` and `CLOCK_REALTIME_COARSE` offsets for one
  time namespace in `/proc/PID/timens_offsets`, and keeps `CLOCK_TAI` aligned
  across the syscall, the vDSO and absolute timers. Userspace `stat`, `statx`
  and `utimes` take that offset. A task outside the initial time namespace
  cannot set the host clock. `net.ipv4.tcp_ts_warp_ppm` (default 0) warps TCP
  timestamps on the wire for one network namespace, and only an administrator
  can set it.
- `0042` refuses a network-domain `request_key()` upcall, including
  `dns_resolver`, when the key domain is not `init_net`. A cached key for
  that namespace still resolves. `kernel.keys.net_domain_upcall_init_net`
  stays 0 unless an administrator sets it. Bluetooth HCI devices and `vhci`
  controllers belong to one network namespace. Other Bluetooth sockets stay
  unavailable outside `init_net`.
- `0043` adds a compiled-in immutable warp plane LSM (`CONFIG_SECURITY_WARP`,
  named in `CONFIG_LSM`) and an opt-in physical-device underlay TX allowlist
  enforced at `__netdev_start_xmit()`. Both stay inert behind static keys until
  a task seals a warp plane or underlay role via
  `/sys/kernel/security/warp/seal`
  or marks an underlay device via `/sys/kernel/security/warp/underlay`, leaving
  ordinary boots unaffected.
- `0044` adds opt-in boot-time DMI/SMBIOS profile overwrite via `dmi_profile=`
  and `dmi_warp=` (`generic`, `pc`, or `off`/`0`). It is off by default so
  stock hardware DMI and vendor quirk matching are unchanged. When enabled at
  early boot, `dmi_setup()` builds a valid, checksummed synthetic SMBIOS 3.0
  table (Types 0, 1, 2, 3, and 127) and populates `dmi_ident[]`,
  `/sys/class/dmi/id/*`, `/sys/firmware/dmi/tables/*`,
  `/sys/firmware/dmi/entries/*`,
  `dmi_get_system_info()`, and `dmi_walk()` from the selected profile instead
  of host DMI strings. Built-in profiles use BIOS date `01/01/2025` and desktop
  chassis type `3` (affecting kernel DMI match tables, `dmi_get_bios_year()`
  thresholds, portable AT keyboard probing, and EDAC DIMM slot names while
  enabled); EFI systab and kexec retain firmware SMBIOS addresses.
- `0045` closes the remaining wall-clock and NTP side channels in a time
  namespace other than the initial one, and changes nothing in `init_time_ns`.
  `adjtimex` there is read-only and hides the host NTP fields. Software
  timestamps on sockets, `/dev/rtc` and the RTC sysfs and proc nodes take the
  namespace offset, and a write to the RTC is refused.
- `0046` copies `--remap-path-prefix` onto the commands that build Rust
  proc-macro crates. Those commands do not take `KRUSTFLAGS`, so the headers
  package kept the build directory in their metadata. `--remap-path-scope` is
  not copied: an out-of-tree build sets `scope=macro`, and rustc accepts that
  option only once.

### Package

- `80-linux-rg-asa.rules` starts the power unit with
  `systemctl --no-block` when mains, USB (including USB-C and USB-PD) or
  a wireless supply changes `online`, or when a dock changes. A battery
  percentage does not match. The same power class twice does not reload a
  scheduler, and a class is recorded only after that load succeeds.
- `asa-router-sleep.service` returns to the fair class before suspend and
  waits until sched_ext is disabled. On resume it loads the allowlisted
  scheduler that was running, including the name `scxctl get` prints.
  The router does not load while that is in progress. The sleep unit
  keeps `/run/asa-router` when it stops, and the router does not remove it.
  It has a state directory, so resume can record the power class.
- Scheduler changes go through `scx_loader`. `scxctl` is the client. The
  system bus is used when that client is missing and `org.scx.Loader` is
  on the bus. That loader is queried with `current`. A missing service
  leaves the fair class in place when sched_ext is already disabled. A
  failed switch does too. `scx_bpfland` and `scx_p2dq` are the schedulers
  the router is built to switch; `scx_lavd` and `scx_rusty` stay allowed.
  On exit the router returns to the fair class and waits until sched_ext
  says disabled.
- `rgam5terra` and `rgSURFLat` set `net.core.default_qdisc` to `fq`, so
  systemd's `fq_codel` does not replace that queue on a wired NIC, a
  dock, or a TUN device. Kernel WireGuard is `noqueue` until `tc`
  attaches `fq`. `rglat5340` stays on cubic and does not pin the queue.
- The EESSI client sets `fs.fuse.passthrough_unpriv_ro=1` in
  `/usr/lib/sysctl.d/50-linux-rg-eessi-fuse.conf`, so CernVM-FS can hand the
  kernel files it has open for reading. The line begins with a dash, and
  sysctl ignores it when `0036` is absent. `linux-rg-eessi-check` requires 1
  when the knob exists.
- The headers build rewrites the build directory to `.` in `KCPPFLAGS`,
  `KCFLAGS`, `KAFLAGS` and `KRUSTFLAGS`, shortest prefix first. `0046` does
  the same for proc-macro crates. `linux-rg-headers-path-check` rejects a
  package that still carries that directory in Rust metadata or a vDSO.
- `rg-terra-power` prints the rgam5terra power profiles and, with `--apply`,
  writes the package power limit, the GPU cap and the CPU energy-performance
  preference. A dry run is the default.

### Tools

- `ci/text-folios` compares the kernel with and without `0037`, which reads
  program text in 16K folios on AMD Zen. `0037` is not in the package. In KVM
  guests clang compiled a file in 6 to 13% less time with an empty page cache,
  because the kernel worked less; its own code did not run faster. Random calls
  over 8 MiB of text took 6 to 7% longer on Zen 5. TLB misses are not measured
  yet.
- `linux-rg-fence` loads BPF programs that keep what the radios hear from
  programs without privilege, and pin the traffic of a cgroup to an interface.
  `CONFIG_CFG80211_WEXT` stays on. `docs/net-fence.org` describes both. The
  packages do not hold it yet.
- The boot test sends past `unreachable`, `prohibit` and `blackhole` rules
  without privilege and fails when a frame reaches the other end of the link.
- The boot test runs `dmi_warp` across default, `dmi_profile=generic`,
  `dmi_profile=pc`, `dmi_warp=1`, `dmi_warp=0` override, and unknown-profile
  (`dmi_profile=nonexistent`) boots, checking sysfs attributes, raw SMBIOS 3.0
  checksum and structure, `dmi-sysfs` entries, and absence of host DMI strings.
- `ci/tailscale` boots a guest with those rules, table 52 and the egress fence.
  Personal prefixes, MagicDNS and marked UDP keep working. After the exit route
  is removed, unmarked traffic still follows main, and the fence drops it.
  Rule 5250 then fails closed for a marked socket, including one that names a
  device, which is what `0038` changes. `0039` is the bound-device check:
  `IP_PKTINFO` may not name a device other than the one the socket is bound
  to, and that send gets `EINVAL`. The guest reports the running kernel open
  or closed, and either result passes.
- `scripts/linux-rg-tailscale-check` reads the options a Tailscale tunnel needs
  from each machine config, and with `--live` the `tailscale0` device, policy
  rules 5210, 5230, 5250 and 5270, the bypass mark, MagicDNS, the tun MTU
  and UDP segmentation on the tunnel. UDP GRO forwarding is reported on the
  physical underlay and is not required. `--selftest` checks those paths
  without a tunnel.
- `linux-rg-tailscale-gro` turns on `rx-udp-gro-forwarding` and turns off
  `rx-gro-list` on a physical uplink, and only when forwarding is on.
  A link that cannot is skipped. The unit is not enabled until
  `/etc/linux-rg/udp-gro-forwarding` exists. `ethtool` is optional.
- The boot guest checks those settings on a virtio uplink, skips a
  virtual route, forwards one UDP datagram, coalesces a segmented UDP
  payload, carries another through WireGuard, and checks that a new
  device takes the `fq` queue.
- `rgam5terra-boot-check` checks the install: the stock kernel stays, `nvme`
  is in the initramfs, `i915` is not, and `amd-ucode` is in the image. The
  NVIDIA modprobe file enables modeset. `--live` refuses the laptop `i915`
  argument and powersave ASPM.
- `rglat5340-machine-check` and `rgSURFLat-machine-check` read the overlay,
  the modprobe file and the network sysctl. The 5340 check also reads the
  ELAN udev rule. `--live` reads proc and sysfs. A different CPU is a skip,
  and a matching CPU with the wrong device fails.
- `rgx1gen11-net-check` reads the network sysctl for that laptop: the Wi-Fi
  lowat, `fq` and BBRv3.
- `scripts/linux-rg-archiso-profile` names the profile of an install image.
  `--profile` selects `generic`, `rgx1gen11`, `rglat5340`, `surf` or
  `rgam5terra`. `surf` uses the kernel profile `rgSURFLat`. With no argument
  it reads DMI, and a machine that matches none is `generic`.

## 7.3.11.arch1-3

### Kernel

- `0017` fixes TEO, the default idle governor. When it expected an early wakeup
  it chose a shallow idle state and stopped the tick all the same, so a CPU
  could stay in that state for a long time. Its effect on the power of the
  laptops is not measured yet.
- SysRq-S is bit `0x100`. No other SysRq bit is enabled.
- `0036` lets a FUSE server without privilege, such as CernVM-FS, hand
  the kernel
  files to read from directly. `fs.fuse.passthrough_unpriv_ro=1` turns it on.
  It is off by default. `user.max_fuse_backing_files` limits the files of one
  user.
- `0013` is not applied. 400 us of migration cost showed no difference, so
  the default stays 500 us.

### Package

- `asa-router` accepts only `scx_bpfland`, `scx_lavd`, `scx_p2dq`, and
  `scx_rusty`. A path, a flag, or any other name is refused. On exit it
  returns to the fair class, and the unit is sandboxed.

### Tools

- `scripts/linux-rg-cpuidle-ab` compares menu, TEO and TEO with that fix in one
  boot. `LINUX_RG_TEST_PATCHES` names patches that only such a measurement
  needs.
- The boot test runs both idle governors on the idle states of a laptop.

## 7.3.11.arch1-2

Linux 7.3.11 as in 7.3.11.arch1-1, with one more patch, other configurations
and other package contents.

### Kernel

- `0002` keeps the penalty of BORE inside of a cgroup. BORE used to lower the
  share of the whole cgroup on that CPU as well, so a program that draws frames
  beside a build in another cgroup was slower than without BORE.
- The laptop kernels have the options back that a build from a module list had
  dropped with the driver above them: long file names on CD images, compressed
  files on NTFS, ACLs over NFSv3, and force feedback of Logitech devices.
- `rgam5terra` leaves `CONFIG_CGROUP_FAVOR_DYNMODS` off. Builds are forks
  and exits, and that option makes them slower. EFI pstore stays enabled
  so a crash leaves its last messages in firmware variables.
- `rgam5terra` leaves the DDC/CI drivers off, because no monitor is
  attached. Its network file names the MT7922 radio on `mt7921e`.
- The three laptop overlays pin soft and hard lockup detection. The buddy
  hard-lockup detector stays the preferred one, and a lockup still does not
  panic.
- The Latitude overlays pin the Dell drivers those machines load (laptop
  extras, platform profile, SMBIOS, WMI, the airplane-mode switch, SMM
  hwmon, DDV, and the BIOS settings driver) and leave the Lenovo hotkey
  driver off. The IPU6 camera driver is off on the laptops; the webcams
  that were recorded are UVC.
- The Latitude 7430 overlay follows the probed devices: Iris Xe 8086:46a8,
  DTT/IPF 8086:461d, Thunderbolt 4, sensor hub 8086:51fc, AX211 8086:51f0,
  HD Audio 8086:51c8, and the KIOXIA XG7. AVS is off there, as on the other
  laptops. Kernel IBT, HFI, and intel_pstate stay on for that CPU.

### Package

- `generic` is a profile for any x86-64 machine: Arch's configuration with 15
  options changed. A build takes it when the machine has no overlay of its own.
- `generic` leaves the queue in front of a network device to Arch. systemd
  sets `fq_codel` at boot, and BBRv3 paces by itself. The machine overlays
  keep `fq` as the kernel default.
- What the overlays share stands in `generic.config` and `config.seat`, and an
  overlay holds only what its machine needs.
- A package holds the programs and settings of its own profile. Until now it
  held those of all four machines.
- The package names this repository and the schedulers it carries.
- `provides` names a module only when the profile builds it.
- The 5340 package installs a udev rule that keeps the ELAN touchscreen
  and touchpad controllers awake.
- The network policy check reads the running kernel as the installed seat
  profile. Callers of the existing command name are unchanged.
- `source=()` lists the four files that are downloaded. Patches and programs
  come from the checkout, where git has their checksums.
- `rgam5terra` does not install `80-linux-rg.preset`, so `asa-router.service`
  stays disabled. The NVMe check expects the `none` queue. The Slurm makepkg
  script builds `rgam5terra` when `LINUX_RG_PROFILE` is unset.
- That script compiles through ccache where it is installed, so the next
  build of a profile compiles only what changed.

### Installation and checks

- Two packages install the EESSI client on Arch: CernVM-FS 2.14.2, and the
  address, key, mount units, and check. CI builds them, boots a guest with
  Arch's kernel, loads a program, and removes both packages. The guest keeps
  pacman's configuration, which the image would otherwise omit, and the
  removal runs through a pipe so terminal cursor sequences stay off the
  result line.
- Workflows started by hand repeat four measurements in a virtual machine:
  congestion control on emulated lines, five I/O schedulers beside a heavy
  write, fair-class and sched_ext schedulers by frame time, and transparent
  huge pages on EESSI programs.
- One guest compares this kernel with Arch's on the same EESSI programs, by
  turns: a simulation alone and beside frames, and the time to start Python
  with the page cache full and empty.
- The measured tables have figures, and CI refuses a figure that does not
  match its table.
- The workflows run for a branch. A tag no longer starts them a second time.

## 7.3.11.arch1-1

Linux 7.3.11 with Arch's patch, after 7.2.9.arch1-1. This is the first version
with a tag.

### Kernel

- BORE 7.0.6 in the release of its author replaces 6.8.0, which had been ported
  by hand.
- BBRv3 is the port for 7.3. `bbrrg` differs from it in four measured values.
  It is much faster on lines that lose packets at random, and it leaves other
  connections about as much as BBRv3 does, except on a very short queue. It
  refuses a parameter that would divide by zero.
- ADIOS 3.3.0. A failed allocation no longer loses a request, and the time
  between two requests no longer counts as latency of the disk.
- le9uo 1.15. The floors for anonymous and clean file pages now work with the
  multi-gen LRU, which every profile uses, and hold for global reclaim only.
- The ASA router is one patch instead of nine. Its rates begin again when it is
  switched on or gets another seat, a walk covers 65536 tasks instead of 4096,
  and the pressure of an idle seat falls. `scx_bpfland` takes the place of
  `scx_rusty`, which can starve tasks that are bound to one CPU, and of
  `scx_lavd`, which ranks a CPU above 4.19 GHz far too low.
- v4l2loopback 0.15.4 and ddcci 0.4.5 no longer touch a camera or a monitor
  that has been freed.
- Four patches are gone. 7.3 has made `0011`, `0015` and `0022` unnecessary,
  and `0014` made memory pressure worse.

### Package

- Every profile gets the same eleven patches. The build applies them without
  fuzz and stops when a patch does not fit or an option of the overlay is lost.
- dkms leaves ddcci and v4l2loopback to the kernel. The patches for the sources
  of ddcci, evdi and rtl88xxau are gone: evdi 1.15.1 builds against 7.3 as it
  is, and the kernel's `rtw88` serves the RTL88xxAU sticks.
- The laptops keep drivers that a module list of a running system misses:
  OpenVPN, NFSv4, phone tethering, USB audio, Thunderbolt networking, printers
  and serial adapters.
- The laptops keep evidence of a freeze: crash records in the EFI store, the
  hard lockup detector, and reports about stalled workqueues, stalled RCU and
  devices that hang in suspend.
- `asa-router.service` can start. `asa-router` loads schedulers with `scxctl`.

### Installation and checks

- The boot installer of the X1 Carbon takes the newest package from the
  checkout or the artifact directory, looks for room on `/boot` first and puts
  the new kernel in place in one step.
- Every check prints `ok`, `FAIL` or `SKIP` with the value found and the value
  expected. What cannot be read is a `SKIP`.
- `linux-rg-bench` compares two settings by frame times, the time of a load and
  the energy it takes.
- CI starts the patched kernel in a virtual machine, plain and with KASAN.
