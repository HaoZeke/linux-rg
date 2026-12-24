#!/usr/bin/env python3
"""Markdown tables for the transparent huge pages study: report.py FOLDER BOOTS

FOLDER has records.jsonl of each machine in a directory of its own. Runs where
the host stole more than 2 percent of processor time do not count. Exit status
is 1 when any machine has fewer than BOOTS completed boots of any mode, or when
no machine directory exists.
"""

import importlib.machinery
import importlib.util
import json
import sys
from pathlib import Path
from statistics import median

MODES = ["always", "madvise", "madvise-glibc"]

TIMING_ROWS = [
    ("GROMACS alone, s", "gromacs", "load_s", 1),
    ("GROMACS beside frames, s", "gromacs_frames", "load_s", 1),
    ("GROMACS frames p99, ms", "gromacs_frames", "frame_us_p99", 1000),
    ("GROMACS frames max, ms", "gromacs_frames", "frame_us_max", 1000),
    ("GROMACS frames late / 1000", "gromacs_frames", "late_per_1000", 1),
    ("SciPy import, s", "scipy_import", "load_s", 1),
    ("SciPy sparse total, s", "scipy_sparse", "load_s", 1),
    ("SciPy sparse compute, s", "scipy_sparse", "compute_s", 1),
    ("SciPy 3D FFT total, s", "scipy_fft", "load_s", 1),
    ("SciPy 3D FFT compute, s", "scipy_fft", "compute_s", 1),
    ("pandas groupby+merge total, s", "pandas_join", "load_s", 1),
    ("pandas groupby+merge compute, s", "pandas_join", "compute_s", 1),
    ("Fragmented sparse total, s", "frag_sparse_frames", "load_s", 1),
    ("Fragmented sparse compute, s", "frag_sparse_frames", "compute_s", 1),
    ("Fragmented frames p99, ms", "frag_sparse_frames", "frame_us_p99", 1000),
    ("Fragmented frames max, ms", "frag_sparse_frames", "frame_us_max", 1000),
    ("Fragmented frames late / 1000", "frag_sparse_frames", "late_per_1000", 1),
]

RSS_ROWS = [
    ("GROMACS alone", "gromacs"),
    ("GROMACS beside frames", "gromacs_frames"),
    ("SciPy import", "scipy_import"),
    ("SciPy sparse", "scipy_sparse"),
    ("SciPy 3D FFT", "scipy_fft"),
    ("pandas groupby+merge", "pandas_join"),
    ("Fragmented sparse", "frag_sparse_frames"),
]

COUNTER_METRICS = [
    ("anon_huge_peak_mb", "AnonHugePeak MiB"),
    ("thp_fault_alloc", "thp_fault_alloc"),
    ("thp_collapse_alloc", "thp_collapse_alloc"),
    ("thp_fault_fallback", "thp_fault_fallback"),
    ("compact_stall", "compact_stall"),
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
    if med_ref == 0:
        return ""
    pct = 100.0 * (med_val / med_ref - 1.0)
    text = f"{pct:+.1f}%"
    apart = abs(med_val - med_ref) > 0.02 * abs(med_ref)
    if apart and min(len(ref), len(values)) >= 5 and bench.rank_p(ref, values) < 0.01:
        text += " *"
    return text


def series(records, mode, kind, field, unit=1):
    return [
        r["values"][field] / unit
        for r in records
        if r["mode"] == mode
        and r["kind"] == kind
        and r["steal"] <= 0.02
        and field in r["values"]
    ]


def timing_table(records):
    print(
        "| Measure | always | madvise | madvise-glibc"
        " | madvise vs always | glibc vs always | glibc vs madvise |"
    )
    print("| --- | --- | --- | --- | --- | --- | --- |")
    for name, kind, field, unit in TIMING_ROWS:
        data = {m: series(records, m, kind, field, unit) for m in MODES}
        if not all(data.values()):
            print(f"| {name} | | | | | | |")
            continue
        print(
            f"| {name} | {cell(data['always'])} | {cell(data['madvise'])}"
            f" | {cell(data['madvise-glibc'])}"
            f" | {change(data['always'], data['madvise'])}"
            f" | {change(data['always'], data['madvise-glibc'])}"
            f" | {change(data['madvise'], data['madvise-glibc'])} |"
        )


def rss_table(records):
    print(
        "| Workload (peak RSS, MiB) | always | madvise | madvise-glibc"
        " | madvise vs always | glibc vs always | glibc vs madvise |"
    )
    print("| --- | --- | --- | --- | --- | --- | --- |")
    for name, kind in RSS_ROWS:
        data = {m: series(records, m, kind, "max_rss_mb", 1) for m in MODES}
        if not all(data.values()):
            print(f"| {name} | | | | | | |")
            continue
        print(
            f"| {name} | {cell(data['always'])} | {cell(data['madvise'])}"
            f" | {cell(data['madvise-glibc'])}"
            f" | {change(data['always'], data['madvise'])}"
            f" | {change(data['always'], data['madvise-glibc'])}"
            f" | {change(data['madvise'], data['madvise-glibc'])} |"
        )


def counter_table(records):
    print(
        "| Workload | AnonHugePeak MiB | thp_fault_alloc"
        " | thp_collapse | fallback | compact_stall |"
    )
    print("| --- | --- | --- | --- | --- | --- |")
    for name, kind in RSS_ROWS:
        cols = []
        for field, _ in COUNTER_METRICS:
            data = {m: series(records, m, kind, field, 1) for m in MODES}
            if all(data.values()):
                cols.append(" / ".join(fmt(median(data[m])) for m in MODES))
            else:
                cols.append("")
        print(f"| {name} | " + " | ".join(cols) + " |")
    # Show buddy order-9 free blocks before/after fragmentation and kcompactd wakes.
    frag_bits = []
    for field, label in (
        ("order9_free_before", "order9 before"),
        ("order9_free_after", "order9 after"),
        ("compact_daemon_wake", "kcompactd wake"),
    ):
        data = {m: series(records, m, "frag_sparse_frames", field, 1) for m in MODES}
        if all(data.values()):
            vals = " / ".join(fmt(median(data[m])) for m in MODES)
            frag_bits.append(f"{label}: {vals}")
    if frag_bits:
        print("\nFragmented RAM check (always / madvise / madvise-glibc): " + "; ".join(frag_bits))


def main():
    if len(sys.argv) != 3:
        sys.exit("usage: report.py FOLDER BOOTS")
    machines = sorted(Path(sys.argv[1]).glob("*/records.jsonl"))
    boots = int(sys.argv[2])
    short = not machines
    print("Medians and ranges (min..max). A star marks more than 2 percent")
    print("difference with p below 0.01 in the exact rank sum test.")
    for path in machines:
        records = [
            json.loads(line)
            for line in path.read_text().splitlines()
            if line.strip()
        ]
        stolen = sum(r["steal"] > 0.02 for r in records)
        print(f"\n### Machine {path.parent.name}\n")
        for mode in MODES:
            of_mode = [r for r in records if r["mode"] == mode]
            done = sum(r["kind"] == "frag_sparse_frames" for r in of_mode)
            short |= done < boots
            first = next((r["values"] for r in of_mode if r["kind"] == "boot"), {})
            summary = ", ".join(f"{k}={v}" for k, v in first.items())
            print(f"- {mode}: {done} boots ({summary})")
        print(f"- {stolen} workload runs excluded because host steal exceeded 2 percent\n")
        print("#### Timing and desktop frames\n")
        timing_table(records)
        print("\n#### Peak RSS\n")
        rss_table(records)
        print("\n#### THP and compaction counters (medians: always / madvise / madvise-glibc)\n")
        counter_table(records)
    return int(short)


if __name__ == "__main__":
    sys.exit(main())
