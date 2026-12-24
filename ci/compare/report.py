#!/usr/bin/env python3
"""The tables of a comparison, in Markdown: report.py FOLDER BOOTS

FOLDER has records.jsonl of each machine in a directory of its own. A run
while the host took more than 2 percent of the processors does not count.
The exit status is 1 when a machine has fewer than BOOTS boots of a kernel,
and when there is no machine.
"""

import importlib.machinery
import importlib.util
import json
import sys
from pathlib import Path
from statistics import median

ROWS = [
    ("GROMACS alone, s", "alone", "load_s", 1),
    ("GROMACS and frames in one cgroup, s", "together", "load_s", 1),
    ("frames there, 99th percentile, ms", "together", "frame_us_p99", 1000),
    ("frames there, late of 1000", "together", "late_per_1000", 1),
    ("GROMACS and frames in two cgroups, s", "apart", "load_s", 1),
    ("frames there, 99th percentile, ms", "apart", "frame_us_p99", 1000),
    ("frames there, late of 1000", "apart", "late_per_1000", 1),
    ("Python with SciPy, page cache filled, s", "hot", "load_s", 1),
    ("Python with SciPy, page cache empty, s", "warm", "load_s", 1),
]
SIDES = ["arch", "linux-rg"]

loader = importlib.machinery.SourceFileLoader(
    "bench", str(Path(__file__).resolve().parents[2] / "scripts/linux-rg-bench")
)
spec = importlib.util.spec_from_loader(loader.name, loader)
bench = importlib.util.module_from_spec(spec)
loader.exec_module(bench)


def cell(values):
    low, middle, high = min(values), median(values), max(values)
    return f"{middle:.3g} ({low:.3g} to {high:.3g})"


def table(records):
    print("| | Arch | linux-rg | change |\n| --- | --- | --- | --- |")
    for name, kind, value, unit in ROWS:
        arch, own = (
            [
                r["values"][value] / unit
                for r in records
                if r["side"] == side and r["kind"] == kind and r["steal"] <= 0.02
            ]
            for side in SIDES
        )
        if not arch or not own:
            print(f"| {name} | | | |")
            continue
        change = ""
        if median(arch):
            change = f"{100 * (median(own) / median(arch) - 1):+.0f}%"
        apart = abs(median(own) - median(arch)) > 0.02 * median(arch)
        if apart and bench.rank_p(arch, own) < 0.01:
            change += " *"
        print(f"| {name} | {cell(arch)} | {cell(own)} | {change} |")


def main():
    machines = sorted(Path(sys.argv[1]).glob("*/records.jsonl"))
    boots = int(sys.argv[2])
    short = not machines
    print("Medians and ranges. A star: more than 2 percent apart, and p below")
    print("0.01 in the exact rank sum test.")
    for path in machines:
        records = [json.loads(line) for line in path.read_text().splitlines()]
        stolen = sum(r["steal"] > 0.02 for r in records)
        print(f"\nMachine {path.parent.name}")
        for side in SIDES:
            of_side = [r for r in records if r["side"] == side]
            done = sum(r["kind"] == "warm" for r in of_side)
            short |= done < boots
            first = next((r["values"] for r in of_side if r["kind"] == "boot"), {})
            print(f"- {side}: {done} boots,", ", ".join(map(str, first.values())))
        print(f"- {stolen} runs left out because the host was busy\n")
        table(records)
    return short


if __name__ == "__main__":
    sys.exit(main())
