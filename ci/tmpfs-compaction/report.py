#!/usr/bin/env python3
"""Markdown tables for the tmpfs and compaction study: report.py FOLDER BOOTS

FOLDER has records.jsonl of each machine in a directory of its own. Runs where
the host stole more than 2 percent of processor time do not count. Exit status
is 1 when any machine has fewer than BOOTS completed boots of any mode, or when
no machine directory exists.

advise is the generic tmpfs mount (huge=advise). within_size is the candidate.
20 is vm.compaction_proactiveness, the kernel default. 0 turns proactive
compaction off. A star marks more than 2 percent difference with p below 0.01
in the exact rank sum test. When the baseline median is 0, a star marks a
different median with that same p.
"""

import importlib.machinery
import importlib.util
import json
import sys
from pathlib import Path
from statistics import median

TMPFS = ["advise", "within_size"]
COMPACT = ["compact-20", "compact-0"]
LABELS = {
    "advise": "advise",
    "within_size": "within_size",
    "compact-20": "20",
    "compact-0": "0",
}

TMPFS_TIME = [
    ("Compile and link, s", "compile", "load_s", 1),
    ("Compile generate, s", "compile", "generate_s", 1),
    ("Compile objects, s", "compile", "cc_wall_s", 1),
    ("Compile link, s", "compile", "link_s", 1),
    ("Compile sys, s", "compile", "sys_s", 1),
    ("Compile user, s", "compile", "user_s", 1),
    ("Compile file p99, us", "compile", "op_p99_us", 1),
    ("Compile file max, us", "compile", "op_max_us", 1),
    ("Sequential write, s", "sequential", "write_s", 1),
    ("Sequential write, MiB/s", "sequential", "write_mib_s", 1),
    ("Sequential write p99, us", "sequential", "write_p99_us", 1),
    ("Sequential write max, us", "sequential", "write_max_us", 1),
    ("Sequential read, s", "sequential", "read_s", 1),
    ("Sequential read p99, us", "sequential", "read_p99_us", 1),
    ("Sequential read max, us", "sequential", "read_max_us", 1),
    ("Sequential unlink, s", "sequential", "unlink_s", 1),
    ("Random create, s", "random", "create_s", 1),
    ("Random create p99, us", "random", "create_p99_us", 1),
    ("Random create max, us", "random", "create_max_us", 1),
    ("Random read, s", "random", "read_s", 1),
    ("Random read p99, us", "random", "read_p99_us", 1),
    ("Random read max, us", "random", "read_max_us", 1),
    ("Random unlink, s", "random", "unlink_s", 1),
    ("Random unlink p99, us", "random", "unlink_p99_us", 1),
    ("Random unlink max, us", "random", "unlink_max_us", 1),
]

TMPFS_MEM = [
    ("Compile peak RSS, MiB", "compile", "max_rss_mb", 1),
    ("Compile cgroup peak, MiB", "compile", "mem_peak_mb", 1),
    ("Compile Shmem peak, MiB", "compile", "shmem_peak_mb", 1),
    ("Compile Shmem huge, MiB", "compile", "shmem_huge_peak_mb", 1),
    ("Compile Shmem PMD, MiB", "compile", "shmem_pmd_peak_mb", 1),
    ("Compile pgfault", "compile", "pgfault", 1),
    ("Compile pgmajfault", "compile", "pgmajfault", 1),
    ("Sequential peak RSS, MiB", "sequential", "max_rss_mb", 1),
    ("Sequential Shmem peak, MiB", "sequential", "shmem_peak_mb", 1),
    ("Sequential Shmem huge, MiB", "sequential", "shmem_huge_peak_mb", 1),
    ("Sequential Shmem PMD, MiB", "sequential", "shmem_pmd_peak_mb", 1),
    ("Sequential pgfault", "sequential", "pgfault", 1),
    ("Sequential pgmajfault", "sequential", "pgmajfault", 1),
    ("Random peak RSS, MiB", "random", "max_rss_mb", 1),
    ("Random Shmem peak, MiB", "random", "shmem_peak_mb", 1),
    ("Random Shmem huge, MiB", "random", "shmem_huge_peak_mb", 1),
    ("Random pgfault", "random", "pgfault", 1),
    ("Random pgmajfault", "random", "pgmajfault", 1),
]

COMPACT_ROWS = [
    ("Scratch wall, s", "frag_scratch_frames", "load_s", 1),
    ("Scratch sys, s", "frag_scratch_frames", "sys_s", 1),
    ("Compile and link, s", "frag_scratch_frames", "compile_s", 1),
    ("Sequential, s", "frag_scratch_frames", "sequential_s", 1),
    ("Random, s", "frag_scratch_frames", "random_s", 1),
    ("kcompactd CPU, s", "frag_scratch_frames", "kcompactd_cpu_s", 1),
    ("compact_stall", "frag_scratch_frames", "compact_stall", 1),
    ("compact_success", "frag_scratch_frames", "compact_success", 1),
    ("compact_fail", "frag_scratch_frames", "compact_fail", 1),
    ("kcompactd wake", "frag_scratch_frames", "compact_daemon_wake", 1),
    ("compact_migrate_scanned", "frag_scratch_frames", "compact_migrate_scanned", 1),
    ("compact_free_scanned", "frag_scratch_frames", "compact_free_scanned", 1),
    ("Frames p50, ms", "frag_scratch_frames", "frame_us_p50", 1000),
    ("Frames p99, ms", "frag_scratch_frames", "frame_us_p99", 1000),
    ("Frames max, ms", "frag_scratch_frames", "frame_us_max", 1000),
    ("Frames late / 1000", "frag_scratch_frames", "late_per_1000", 1),
    ("Frames over 100 ms", "frag_scratch_frames", "frames_over_100ms", 1),
    ("pgfault", "frag_scratch_frames", "pgfault", 1),
    ("pgmajfault", "frag_scratch_frames", "pgmajfault", 1),
    ("Peak RSS, MiB", "frag_scratch_frames", "max_rss_mb", 1),
    ("Shmem peak, MiB", "frag_scratch_frames", "shmem_peak_mb", 1),
    ("Shmem PMD peak, MiB", "frag_scratch_frames", "shmem_pmd_peak_mb", 1),
    ("thp_file_alloc", "frag_scratch_frames", "thp_file_alloc", 1),
    ("thp_fault_alloc", "frag_scratch_frames", "thp_fault_alloc", 1),
    ("order9 before", "frag_scratch_frames", "order9_free_before", 1),
    ("order9 after", "frag_scratch_frames", "order9_free_after", 1),
]

TMPFS_COUNTERS = [
    ("thp_file_alloc", "thp_file_alloc"),
    ("thp_fault_alloc", "thp_fault_alloc"),
    ("thp_collapse_alloc", "thp_collapse"),
    ("compact_stall", "compact_stall"),
    ("compact_daemon_wake", "kcompactd wake"),
    ("pgfault", "pgfault"),
    ("kcompactd_cpu_s", "kcompactd s"),
]

loader = importlib.machinery.SourceFileLoader(
    "bench", str(Path(__file__).resolve().parents[2] / "scripts/linux-rg-bench")
)
spec = importlib.util.spec_from_loader(loader.name, loader)
bench = importlib.util.module_from_spec(spec)
loader.exec_module(bench)


def fmt(val):
    if val == 0:
        return "0"
    if abs(val) >= 100:
        return f"{val:.0f}"
    return f"{val:.3g}"


def cell(values):
    low, middle, high = min(values), median(values), max(values)
    return f"{fmt(middle)} ({fmt(low)}..{fmt(high)})"


def change(ref, values):
    if not ref or not values:
        return ""
    med_ref = median(ref)
    med_val = median(values)
    p_value = bench.rank_p(ref, values)
    ptext = f"p={p_value:.4g}"
    enough = min(len(ref), len(values)) >= 5
    if med_ref == 0:
        if med_val == med_ref:
            return ptext
        star = " *" if enough and p_value < 0.01 else ""
        return f"{fmt(med_val - med_ref)}{star} ({ptext})"
    pct = 100.0 * (med_val / med_ref - 1.0)
    apart = abs(med_val - med_ref) > 0.02 * abs(med_ref)
    star = " *" if apart and enough and p_value < 0.01 else ""
    return f"{pct:+.1f}%{star} ({ptext})"


def series(records, mode, kind, field, unit=1):
    return [
        record["values"][field] / unit
        for record in records
        if record["mode"] == mode
        and record["kind"] == kind
        and record["steal"] <= 0.02
        and field in record["values"]
    ]


def comparison_table(records, rows, baseline, candidate):
    left = LABELS[baseline]
    right = LABELS[candidate]
    print(f"| Measure | {left} | {right} | {right} vs {left} |")
    print("| --- | --- | --- | --- |")
    for name, kind, field, unit in rows:
        base = series(records, baseline, kind, field, unit)
        other = series(records, candidate, kind, field, unit)
        if not base or not other:
            print(f"| {name} | | | |")
            continue
        print(f"| {name} | {cell(base)} | {cell(other)} | {change(base, other)} |")


def counter_table(records, kinds):
    print("| Workload | " + " | ".join(label for _field, label in TMPFS_COUNTERS) + " |")
    print("| --- | " + " | ".join("---" for _ in TMPFS_COUNTERS) + " |")
    for name, kind in kinds:
        cols = []
        for field, _label in TMPFS_COUNTERS:
            data = {mode: series(records, mode, kind, field, 1) for mode in TMPFS}
            if all(data.values()):
                cols.append(" / ".join(fmt(median(data[mode])) for mode in TMPFS))
            else:
                cols.append("")
        print("| " + name + " | " + " | ".join(cols) + " |")


def shmem_orders(records, kind):
    keys = sorted(
        {
            key
            for record in records
            if record["kind"] == kind
            for key in record["values"]
            if key.startswith("shmem_alloc_")
        }
    )
    if not keys:
        return
    bits = []
    for key in keys:
        data = {mode: series(records, mode, kind, key, 1) for mode in TMPFS}
        if not all(data.values()):
            continue
        vals = " / ".join(fmt(median(data[mode])) for mode in TMPFS)
        bits.append(f"{key.removeprefix('shmem_alloc_')} {vals}")
    if bits:
        print(
            "\nShmem alloc deltas (advise / within_size), "
            + kind
            + ": "
            + "; ".join(bits)
        )


def finished(records, mode):
    if mode in TMPFS:
        return sum(record["kind"] == "random" for record in records if record["mode"] == mode)
    return sum(
        record["kind"] == "frag_scratch_frames"
        for record in records
        if record["mode"] == mode
    )


def main():
    if len(sys.argv) != 3:
        sys.exit("usage: report.py FOLDER BOOTS")
    machines = sorted(Path(sys.argv[1]).glob("*/records.jsonl"))
    boots = int(sys.argv[2])
    short = not machines
    print("Medians and ranges (min..max). A star marks more than 2 percent")
    print("difference with p below 0.01 in the exact rank sum test. When the")
    print("baseline median is 0, a star marks a different median with p below")
    print("0.01. The comparison column prints that exact two-sided p-value.")
    print("Runs where the host stole more than 2 percent of processor time")
    print("do not count. Compaction scratch time is two passes beside the frame")
    print("probe, with transparent_hugepage=madvise and fragmented memory.")
    for path in machines:
        records = [
            json.loads(line) for line in path.read_text().splitlines() if line.strip()
        ]
        stolen = sum(record["steal"] > 0.02 for record in records)
        print(f"\n### Machine {path.parent.name}\n")
        for mode in TMPFS + COMPACT:
            of_mode = [record for record in records if record["mode"] == mode]
            done = finished(records, mode)
            short |= done < boots
            first = next((record["values"] for record in of_mode if record["kind"] == "boot"), {})
            summary = ", ".join(f"{key}={value}" for key, value in first.items())
            print(f"- {LABELS[mode]}: {done} boots ({summary})")
        print(f"- {stolen} workload runs excluded because host steal exceeded 2 percent\n")
        print("#### Tmpfs huge=advise against huge=within_size\n")
        comparison_table(records, TMPFS_TIME, "advise", "within_size")
        print("\n#### Tmpfs memory, page faults, and shmem\n")
        comparison_table(records, TMPFS_MEM, "advise", "within_size")
        print("\n#### Tmpfs THP and compaction counters (medians: advise / within_size)\n")
        counter_table(
            records,
            (
                ("Compile and link", "compile"),
                ("Sequential files", "sequential"),
                ("Random files", "random"),
            ),
        )
        shmem_orders(records, "sequential")
        shmem_orders(records, "compile")
        print("\n#### compaction_proactiveness 20 against 0\n")
        comparison_table(records, COMPACT_ROWS, "compact-20", "compact-0")
    return int(short)


if __name__ == "__main__":
    sys.exit(main())
