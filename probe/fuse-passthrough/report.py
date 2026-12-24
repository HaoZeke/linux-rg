#!/usr/bin/env python3
"""Summarize alternating A/B FUSE passthrough probe measurements."""

import json
import math
import sys
from collections import defaultdict
from itertools import combinations
from pathlib import Path
from statistics import median

MAX_STEAL = 0.02

WORKLOADS = [
    ("python_import_cold", "Python SciPy+pandas import (cold cache)"),
    ("python_import_hot", "Python SciPy+pandas import (hot cache, 3-run median)"),
    ("gromacs_start_cold", "GROMACS module load + gmx --version (cold cache)"),
    ("gromacs_mdrun", "GROMACS 5000-step water box mdrun (4 threads)"),
    ("libs_read_128k_cold", "EESSI mapped libs 128 KiB read (cold cache)"),
    ("libs_read_128k_hot", "EESSI mapped libs 128 KiB read (hot cache)"),
    ("libs_read_4k_cold", "EESSI mapped libs 4 KiB read (cold cache)"),
    ("libs_mmap_cold", "EESSI mapped libs mmap page-fault sweep (cold cache)"),
    ("libs_mmap_hot", "EESSI mapped libs mmap page-fault sweep (hot cache)"),
]


def rank_p(first, second):
    """Exact two-sided Mann-Whitney U p-value for small samples."""
    n, m = len(first), len(second)
    if n == 0 or m == 0:
        return 1.0
    combined = sorted([(v, 0) for v in first] + [(v, 1) for v in second])
    ranks = [0.0] * (n + m)
    i = 0
    while i < n + m:
        j = i
        while j < n + m and combined[j][0] == combined[i][0]:
            j += 1
        avg = (i + 1 + j) / 2.0
        for k in range(i, j):
            ranks[k] = avg
        i = j
    obs = sum(ranks[k] for k in range(n + m) if combined[k][1] == 0)
    mean_r = n * (n + m + 1) / 2.0
    obs_dist = abs(obs - mean_r) - 1e-12
    total = math.comb(n + m, n)
    if total > 200000:
        # Normal approximation fallback for large combined sample sizes.
        var = n * m * (n + m + 1) / 12.0
        z = abs(obs - mean_r) / math.sqrt(var) if var > 0 else 0.0
        return math.erfc(z / math.sqrt(2.0))
    extreme = 0
    for picked in combinations(ranks, n):
        if abs(sum(picked) - mean_r) >= obs_dist:
            extreme += 1
    return min(1.0, extreme / total)


def fmt_range(vals, unit="", decimals=3):
    if not vals:
        return "n/a"
    med = median(vals)
    lo, hi = min(vals), max(vals)
    if decimals == 0:
        return f"{med:.0f}{unit} ({lo:.0f}..{hi:.0f})"
    return f"{med:.{decimals}f}{unit} ({lo:.{decimals}f}..{hi:.{decimals}f})"


def fmt_delta(off_vals, on_vals):
    if not off_vals or not on_vals:
        return "n/a"
    m_off, m_on = median(off_vals), median(on_vals)
    if m_off == 0:
        return "n/a"
    pct = (m_on - m_off) / m_off * 100.0
    return f"{pct:+.1f}%"


def load_records(paths):
    by_machine = {}
    for p in paths:
        path = Path(p)
        machine = path.parent.name
        recs = []
        for line in path.read_text().splitlines():
            line = line.strip()
            if line:
                recs.append(json.loads(line))
        by_machine[machine] = recs
    return by_machine


def render_table(title, recs):
    dropped = 0
    grouped = defaultdict(lambda: {"off": [], "on": []})
    for r in recs:
        if r["kind"] == "boot":
            continue
        if r["steal"] > MAX_STEAL:
            dropped += 1
            continue
        grouped[r["kind"]][r["side"]].append(r["values"])

    lines = [f"### {title}", ""]
    if dropped:
        lines.append(f"Dropped {dropped} records with host CPU steal > {MAX_STEAL:.2f}.")
        lines.append("")

    lines.append(
        "| Workload | n (off/on) | Wall off (s) | Wall on (s) | Wall delta | p-val | cvmfs2 CPU off (s) | cvmfs2 CPU on (s) | CPU delta | Cached delta off (MiB) | Cached delta on (MiB) | Backing opens (on) |"
    )
    lines.append("|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|")

    for kind, label in WORKLOADS:
        off_list = grouped[kind]["off"]
        on_list = grouped[kind]["on"]
        if not off_list and not on_list:
            continue
        w_off = [v["wall_s"] for v in off_list]
        w_on = [v["wall_s"] for v in on_list]
        c_off = [v["cvmfs_cpu_s"] for v in off_list]
        c_on = [v["cvmfs_cpu_s"] for v in on_list]
        m_off = [v["cached_mb"] for v in off_list if "cached_mb" in v]
        m_on = [v["cached_mb"] for v in on_list if "cached_mb" in v]
        o_on = [v["backing_opens"] for v in on_list]
        pval = rank_p(w_off, w_on)
        lines.append(
            f"| {label} | {len(w_off)}/{len(w_on)} "
            f"| {fmt_range(w_off, '', 3)} | {fmt_range(w_on, '', 3)} "
            f"| {fmt_delta(w_off, w_on)} | {pval:.4f} "
            f"| {fmt_range(c_off, '', 3)} | {fmt_range(c_on, '', 3)} "
            f"| {fmt_delta(c_off, c_on)} "
            f"| {fmt_range(m_off, '', 1) if m_off else '-'} "
            f"| {fmt_range(m_on, '', 1) if m_on else '-'} "
            f"| {fmt_range(o_on, '', 0)} |"
        )
    lines.append("")
    return "\n".join(lines)


def main():
    if len(sys.argv) < 2:
        print("usage: report.py RECORDS_JSONL [...]", file=sys.stderr)
        sys.exit(2)

    by_machine = load_records(sys.argv[1:])
    all_recs = [r for recs in by_machine.values() for r in recs]

    boot_info = next((r["values"] for r in all_recs if r["kind"] == "boot"), {})
    out = ["## Unprivileged CernVM-FS FUSE Passthrough Measurement Probe", ""]
    if boot_info:
        out.append(
            f"- Kernel: `{boot_info.get('kernel', 'unknown')}`"
        )
        out.append(
            f"- Guest cvmfs2 uid/CapEff: `{boot_info.get('cvmfs_uid', '')}` / `{boot_info.get('cvmfs_cap_eff', '')}`"
        )
        out.append(
            f"- Mapped EESSI libraries: {boot_info.get('libs_count', '?')} files, {boot_info.get('libs_mb', '?')} MiB"
        )
        out.append("")

    out.append(render_table("Combined (all machines)", all_recs))
    if len(by_machine) > 1:
        for machine, recs in sorted(by_machine.items()):
            cpu = next(
                (r["values"].get("cpu", "unknown") for r in recs if r["kind"] == "boot"),
                "unknown",
            )
            out.append(render_table(f"Machine {machine} ({cpu})", recs))

    text = "\n".join(out)
    print(text)


if __name__ == "__main__":
    main()
