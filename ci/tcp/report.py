#!/usr/bin/env python3
"""Tables of one TCP campaign, in Markdown.

    report.py FOLDER RUNS

FOLDER holds one directory with records.jsonl for each line of lines.json. A
line whose records are incomplete, or whose guest did not have the rate, the
round trip, or the loss of that line, gets no numbers, and the exit status
is 1.
"""

import itertools
import json
import sys
from pathlib import Path
from statistics import median

CONTROLS = ["cubic", "bbr", "bbr3", "bbrrg"]
LINES = json.loads((Path(__file__).parent / "lines.json").read_text())


def received(flow):
    return flow["end"]["sum_received"]["bits_per_second"] / 1e6


def mean_rtt(flow):
    return flow["end"]["streams"][0]["sender"]["mean_rtt"] / 1e3


def load(folder, line, runs):
    """The runs of one line by congestion control. ValueError names a fault."""
    path = Path(folder) / line["id"] / "records.jsonl"
    if not path.is_file():
        raise ValueError("no records")
    records = [
        json.loads(text) for text in path.read_text().splitlines() if text.strip()
    ]
    if records[-1]["kind"] != "end":
        raise ValueError("the guest did not finish")
    probe = records[0]
    if abs(probe["ping_ms"] - line["rtt"]) > max(2, line["rtt"] / 10):
        raise ValueError(f"a round trip of {probe['ping_ms']} ms")
    if not 0.85 <= received(probe["flow"]) / line["rate"] <= 1:
        raise ValueError(f"{received(probe['flow']):.0f} Mbit/s fit through")
    found = {control: [] for control in CONTROLS}
    for record in records[1:-1]:
        found[record["control"]].append(record)
        passed, lost = (b - a for a, b in zip(record["before"], record["after"]))
        meant = (passed + lost) * line["loss"] / 100
        # A bundle counts as one loss and as many packets.
        if "bundles" not in line and abs(lost - meant) > 5 * meant**0.5:
            raise ValueError(
                f"{lost} packets lost with {record['control']}, meant {meant:.0f}"
            )
    for control, of_control in found.items():
        if len(of_control) != runs:
            raise ValueError(f"{len(of_control)} runs with {control}")
    return found


def rank_sum_p(a, b):
    """Two-sided p of the exact rank sum test."""
    pool = sorted(a + b)
    rank = {x: pool.index(x) + (pool.count(x) + 1) / 2 for x in pool}
    ranks = [rank[x] for x in a + b]
    middle = len(a) * (len(pool) + 1) / 2
    seen = abs(sum(ranks[: len(a)]) - middle)
    sums = [abs(sum(c) - middle) for c in itertools.combinations(ranks, len(a))]
    return sum(s >= seen - 1e-9 for s in sums) / len(sums)


def cell(values, reference):
    text = "{} ({} to {})".format(
        *(
            f"{x:.0f}" if x >= 100 else f"{x:.1f}"
            for x in (median(values), min(values), max(values))
        )
    )
    apart = abs(median(values) - median(reference)) > 0.05 * median(reference)
    return text + (" *" if apart and rank_sum_p(values, reference) < 0.01 else "")


def table(title, lines, found, value):
    print(f"\n{title}\n")
    print("| Line | " + " | ".join(CONTROLS) + " |")
    print("| --- |" + " --- |" * len(CONTROLS))
    for line in lines:
        if line["id"] in found:
            values = {c: [value(r) for r in found[line["id"]][c]] for c in CONTROLS}
            cells = [cell(values[c], values["bbr3"]) for c in CONTROLS]
        else:
            cells = [""] * len(CONTROLS)
        print(f"| {line['name']} | " + " | ".join(cells) + " |")


def main():
    folder, runs = sys.argv[1], int(sys.argv[2])
    found, faults = {}, []
    for line in LINES:
        try:
            found[line["id"]] = load(folder, line, runs)
        except ValueError as fault:
            faults.append(f"{line['id']}: {fault}")
    alone = [line for line in LINES if "beside" not in line]
    beside = [line for line in LINES if "beside" in line]
    print(
        f"Medians and ranges of {runs} runs of 20 seconds. The queue is a multiple of"
    )
    print("the bandwidth-delay product: 1 at 20 and 30 ms, 4 at 5 ms, and 0.25 at")
    print("1 Gbit/s. A star is a difference from bbr3 of more than 5 percent with p")
    print("below 0.01 in the exact rank sum test.")
    table("One flow, Mbit/s:", alone, found, lambda r: received(r["flow"]))
    table("Its mean round trip, ms:", alone, found, lambda r: mean_rtt(r["flow"]))
    table(
        "What a cubic flow keeps beside it, Mbit/s:",
        beside,
        found,
        lambda r: received(r["beside"]),
    )
    table(
        "What the flow itself gets there, Mbit/s:",
        beside,
        found,
        lambda r: received(r["flow"]),
    )
    if faults:
        print("\nWithout a result:\n")
        print("\n".join(f"- {fault}" for fault in faults))
    return bool(faults)


if __name__ == "__main__":
    sys.exit(main())
