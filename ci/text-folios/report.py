#!/usr/bin/env python3
"""Markdown tables for the program text study: report.py FOLDER BOOTS

FOLDER has records.jsonl of each machine in a directory of its own. The kernels
boot by turns, so boot N of base and boot N of patched are a pair. A result
counts when both boots of the pair have it and the host took no more than 2
percent of the processor time from either. Exit status is 1 when a machine has
fewer than BOOTS complete boots of a kernel, when 0037 does not put most of the
text in 16K folios on Zen or most of it cannot share TLB entries there, or when
text is in such folios without it or on another processor.
"""

import json
import sys
from collections import Counter
from pathlib import Path
from statistics import median

SIDES = ("base", "patched")
STEAL = 0.02
ALPHA = 0.01
OBJECTS = {
    "pages-256": "library, 1 MiB",
    "pages-2048": "library, 8 MiB",
    "pages-8192": "library, 32 MiB",
    "clang": "clang and its libraries",
}
# What 0037 has to move on Zen. A library of less than 2 MiB can miss the
# alignment, and with much read-ahead it stays in small folios.
CHECKED = ("pages-8192", "clang")
COUNTERS = {
    "itlb_loads": "iTLB-loads",
    "itlb_load_misses": "iTLB-load-misses",
    "cycles": "cycles",
    "instructions": "instructions",
    "branch_misses": "branch-misses",
}
WALK = {
    "cold_ms": "cold first pass, ms",
    "ns_per_call": "warm, ns per call",
    **{f"{field}_per_call": f"warm, {name} per call" for field, name in COUNTERS.items()},
}
CLANG = {
    ("cold", "cold_wall_ms"): "cold, ms",
    ("cold", "cold_user_ms"): "cold, user ms",
    ("cold", "cold_system_ms"): "cold, system ms",
    ("cold", "cold_major_faults"): "cold, major faults",
    ("cold", "cached_mb"): "cold, libraries in the page cache, MiB",
    ("warm", "warm_wall_ms"): "warm, ms",
    ("warm", "warm_user_ms"): "warm, user ms",
    ("warm", "warm_system_ms"): "warm, system ms",
    ("warm", "warm_minor_faults"): "warm, minor faults",
    **{("warm", f"warm_{field}"): f"warm, {name}" for field, name in COUNTERS.items()},
}
HEADER = f"""\
Medians and ranges over boots. "Change" is the median over the pairs of boots, and
"rose" counts the pairs in which patched was higher. A star marks p below {ALPHA} in
the exact two-sided signed-rank test on the pairs, which needs 8 of them. The p
values are not corrected for the number of tests, so look for a star that repeats on
other machines and file systems. iTLB-loads are L1 misses that hit L2 on Zen, and
iTLB-load-misses miss both. Times are of the whole process, counters of its user
mode only."""


def signed_rank_p(differences):
    """Exact two-sided Wilcoxon signed-rank test. Pairs without a difference drop out."""
    sizes = sorted(abs(d) for d in differences if d)
    # Twice the mean rank of each size, so that ties stay whole numbers.
    ranks = {size: 2 * sizes.index(size) + sizes.count(size) + 1 for size in sizes}
    sums = Counter({0: 1})
    for size in sizes:
        after = Counter(sums)
        for total, ways in sums.items():
            after[total + ranks[size]] += ways
        sums = after
    rose = sum(ranks[abs(d)] for d in differences if d > 0)
    fell = sum(ranks[abs(d)] for d in differences if d < 0)
    extreme = sum(ways for total, ways in sums.items() if total <= min(rose, fell))
    return min(1.0, 2 * extreme / 2 ** len(sizes))


def boots_of(records):
    """The records of each boot of each side, in the order of the boots."""
    boots = {side: [] for side in SIDES}
    for r in records:
        if r["kind"] == "boot":
            boots[r["side"]].append([])
        boots[r["side"]][-1].append(r)
    return boots


def number(value):
    return f"{value:.0f}" if abs(value) >= 1000 else f"{value:.3g}"


def cell(values):
    return f"{number(median(values))} ({number(min(values))}..{number(max(values))})"


class Machine:
    def __init__(self, records):
        self.boots = boots_of(records)
        self.tests = self.stars = 0

    def pairs(self, kind, fs, of, field):
        """The value of base and of patched in each pair of boots that has both."""

        def value(boot):
            for r in boot:
                values = r["values"]
                if (r["kind"], values.get("fs"), values.get("of")) == (kind, fs, of):
                    if field in values and r["steal"] <= STEAL:
                        return values[field]
            return None

        found = [(value(a), value(b)) for a, b in zip(*(self.boots[side] for side in SIDES))]
        return [pair for pair in found if None not in pair]

    def change(self, pairs):
        differences = [new - old for old, new in pairs]
        self.tests += 1
        star = ""
        if signed_rank_p(differences) < ALPHA:
            self.stars += 1
            star = " *"
        ratios = [new / old - 1 for old, new in pairs if old]
        text = f"{100 * median(ratios):+.1f}%{star}" if len(ratios) == len(pairs) else star.strip()
        return f"{text} | {sum(d > 0 for d in differences)} of {len(pairs)}"

    def table(self, title, kind, fs, rows, with_change=True):
        """ROWS has the object, the field and the name of each row."""
        print(f"\n#### {fs}: {title}\n")
        if with_change:
            print("| Measure | base | patched | change | rose |\n| --- | --- | --- | --- | --- |")
        else:
            print("| Text | base | patched |\n| --- | --- | --- |")
        missing = []
        for of, field, name in rows:
            pairs = self.pairs(kind, fs, of, field)
            if not pairs:
                missing.append(name)
                continue
            cells = [name, *(cell(values) for values in zip(*pairs))]
            if with_change:
                cells.append(self.change(pairs))
            print(f"| {' | '.join(cells)} |")
        # A counter that no library has is named once.
        tails = Counter(name.split(": ")[-1] for _, _, name in rows)
        for tail, count in Counter(name.split(": ")[-1] for name in missing).items():
            if count == tails[tail]:
                missing = [name for name in missing if name.split(": ")[-1] != tail] + [tail]
        if missing:
            print(f"\nNot counted: {'; '.join(missing)}.")

    def folios_hold(self, fs, zen):
        """Whether text is in the folios it should be in."""
        good = True
        for of in CHECKED:
            large = self.pairs("folios", fs, of, "large_percent")
            mergeable = self.pairs("folios", fs, of, "mergeable_percent")
            if not large or not mergeable:
                print(f"- FAIL {fs}, {OBJECTS[of]}: no pair of boots has a result")
                good = False
                continue
            base, patched = map(median, zip(*large))
            # Pages are neighbours by chance as well, so only a low share means something.
            share = median(new for _, new in mergeable)
            ok = base < 5 and (min(patched, share) > 50 if zen else patched < 5)
            good &= ok
            print(
                f"- {'ok' if ok else 'FAIL'} {fs}, {OBJECTS[of]}: {base:.1f}% base, {patched:.1f}%"
                f" patched in folios of 16K or more, {share:.1f}% patched can share TLB entries"
            )
        return good


def report(path, boots):
    records = [json.loads(line) for line in path.read_text().splitlines()]
    machine = Machine(records)
    good = True
    print(f"\n### Machine {path.parent.name}\n")
    zen = False
    for side in SIDES:
        done = sum((r["side"], r["kind"]) == (side, "done") for r in records)
        first = next(
            (r["values"] for r in records if (r["side"], r["kind"]) == (side, "boot")), {}
        )
        zen = zen or first.get("zen", False)
        good &= done >= boots
        print(f"- {side}: {done} boots ({', '.join(f'{k}={v}' for k, v in first.items())})")
    stolen = sum(r["steal"] > STEAL for r in records)
    print(f"- {stolen} results left out with their pair, because the host took processor time")
    filesystems = sorted({r["values"]["fs"] for r in records if r["kind"] == "folios"})
    good &= bool(filesystems)
    for fs in filesystems:
        good &= machine.folios_hold(fs, zen)
    for fs in filesystems:
        disk = next(
            (r["values"] for r in records if r["kind"] == "disk" and r["values"]["fs"] == fs), {}
        )
        print(f"- {fs}: read-ahead of {disk.get('read_ahead_kb', 'unknown')} KiB")
    for fs in filesystems:
        machine.table("mapped text after a cold start, percent", "folios", fs, [
            (of, field, f"{name}, {what}")
            for of, name in OBJECTS.items()
            for field, what in (
                ("large_percent", "in folios of 16K or more"),
                ("mergeable_percent", "four pages aligned and contiguous"),
            )
        ], with_change=False)  # fmt: skip
        machine.table("one call on each page, in random order", "walk", fs, [
            (of, field, f"{name}: {what}")
            for of, name in OBJECTS.items() if of != "clang"
            for field, what in WALK.items()
        ])  # fmt: skip
        machine.table("clang compiles one file", "clang", fs, [
            (of, field, what) for (of, field), what in CLANG.items()
        ])  # fmt: skip
    print(
        f"\n{machine.stars} of {machine.tests} tests have a star."
        f" Chance alone gives up to {ALPHA * machine.tests:.1f}."
    )
    return good


def main():
    if len(sys.argv) != 3 or not sys.argv[2].isdecimal():
        sys.exit("usage: report.py FOLDER BOOTS")
    machines = sorted(Path(sys.argv[1]).glob("*/records.jsonl"))
    print(HEADER)
    good = [report(path, int(sys.argv[2])) for path in machines]
    return 0 if good and all(good) else 1


if __name__ == "__main__":
    sys.exit(main())
