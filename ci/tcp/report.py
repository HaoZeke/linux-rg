#!/usr/bin/env python3
"""Tables of one TCP campaign, in Markdown.

    report.py FOLDER RUNS

FOLDER holds one directory with records.jsonl for each line of lines.json. A
line whose records are incomplete, or whose guest did not have the rate, the
round trip, or the loss of that line, gets no numbers, and the exit status
is 1.

The lines with "gate" have a short queue and a cubic flow beside the measured
one. The exit status is also 1 when the median of that cubic flow beside bbrrg
with loss_bundles 1 or 2 is below GATE times its median with loss_bundles 0.
lines.json has 84 runs of each arm for it. Resampling 189 recorded runs with
loss_bundles 0 as all three arms, the gate fails in 18% of the draws with 21
runs in each arm and in 2% with 84.
"""

import json
import sys
from math import comb
from pathlib import Path
from statistics import median

ARMS = ["cubic", "bbr", "bbr3", "bbrrg", "bbrrg+1", "bbrrg+2"]
BASE = "bbrrg"
REVISED = ["bbrrg+1", "bbrrg+2"]
GATE = 0.95
LINES = json.loads((Path(__file__).parent / "lines.json").read_text())


def received(flow):
    return flow["end"]["sum_received"]["bits_per_second"] / 1e6


def mean_rtt(flow):
    return flow["end"]["streams"][0]["sender"]["mean_rtt"] / 1e3


def resent(flow):
    return flow["end"]["sum_sent"]["retransmits"]


def runs_of(line, arm, runs):
    return runs * line.get("repeat", 1) if arm in [BASE, *REVISED] else runs


def load(folder, line, runs):
    """The runs of one line by arm. ValueError names a fault."""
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
    found = {arm: [] for arm in ARMS}
    for record in records[1:-1]:
        arm = record["control"]
        if record["loss_bundles"]:
            arm += f"+{record['loss_bundles']}"
        found[arm].append(record)
        passed, lost = (b - a for a, b in zip(record["before"], record["after"]))
        meant = (passed + lost) * line["loss"] / 100
        # A bundle counts as one loss and as many packets.
        if "bundles" not in line and abs(lost - meant) > 5 * meant**0.5:
            raise ValueError(f"{lost} packets lost with {arm}, meant {meant:.0f}")
    for arm, of_arm in found.items():
        if len(of_arm) != runs_of(line, arm, runs):
            raise ValueError(f"{len(of_arm)} runs with {arm}")
    return found


def rank_sum_p(a, b):
    """Two-sided p of the exact rank sum test."""
    pool = sorted(a + b)
    # Twice the rank, so that a tie is a whole number as well.
    rank = {x: 2 * pool.index(x) + pool.count(x) + 1 for x in pool}
    middle = len(a) * (len(pool) + 1)
    seen = abs(sum(rank[x] for x in a) - middle)
    if not seen:
        return 1.0
    # The number of ways to draw each sum of ranks, by the size of the draw.
    # One long integer holds those of a size, in a field of WIDTH bits each.
    draws = comb(len(pool), len(a))
    width = draws.bit_length() + 1
    ways = [1] + [0] * len(a)
    for x in pool:
        for size in range(len(a), 0, -1):
            ways[size] += ways[size - 1] << rank[x] * width
    low = ways[-1] & (1 << (middle - seen + 1) * width) - 1
    high = ways[-1] >> (middle + seen) * width
    # The remainder modulo 2^WIDTH - 1 is the sum of the fields.
    return (low % ((1 << width) - 1) + high % ((1 << width) - 1)) / draws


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
    print("| Line | " + " | ".join(ARMS) + " |")
    print("| --- |" + " --- |" * len(ARMS))
    for line in lines:
        if line["id"] in found:
            values = {a: [value(r) for r in found[line["id"]][a]] for a in ARMS}
            cells = [cell(values[a], values["bbr3"]) for a in ARMS]
        else:
            cells = [""] * len(ARMS)
        print(f"| {line['name']} | " + " | ".join(cells) + " |")


def changes(title, lines, found, value):
    """What each allowance changes against loss_bundles 0."""
    print(f"\n{title}\n")
    print("| Line | " + " | ".join(f"{a} | p" for a in REVISED) + " |")
    print("| --- |" + " --- | --- |" * len(REVISED))
    for line in lines:
        if line["id"] not in found:
            continue
        base = [value(r) for r in found[line["id"]][BASE]]
        cells = []
        for arm in REVISED:
            values = [value(r) for r in found[line["id"]][arm]]
            change = 100 * (median(values) / median(base) - 1) if median(base) else 0
            cells.append(f"{change:+.1f}% | {rank_sum_p(values, base):.2g}")
        print(f"| {line['name']} | " + " | ".join(cells) + " |")


def gate(lines, found):
    """Print the verdict on the short queues. True when every arm passes."""
    print("\nGate: beside bbrrg on a short queue, a cubic flow keeps at least")
    print(f"{GATE:.0%} of what it keeps with loss_bundles 0. Medians in Mbit/s:\n")
    print("| Line | Arm | Runs | Keeps | At least | Verdict |")
    print("| --- | --- | --- | --- | --- | --- |")
    passed = True
    for line in lines:
        if line["id"] not in found:
            print(f"| {line['name']} | | | | | no result |")
            passed = False
            continue
        kept = {
            arm: [received(r["beside"]) for r in found[line["id"]][arm]]
            for arm in [BASE, *REVISED]
        }
        floor = GATE * median(kept[BASE])
        for arm in REVISED:
            good = median(kept[arm]) >= floor
            passed = passed and good
            print(
                f"| {line['name']} | {arm} | {len(kept[arm])} |"
                f" {median(kept[arm]):.1f} | {floor:.1f} |"
                f" {'pass' if good else 'FAIL'} |"
            )
    return passed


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
    print("below 0.01 in the exact rank sum test. bbrrg+1 and bbrrg+2 are bbrrg with")
    print("loss_bundles 1 and 2.")
    for line in LINES:
        if "repeat" in line:
            print(
                f"On {line['name']}, the three bbrrg arms have"
                f" {runs * line['repeat']} runs."
            )

    def own(record):
        return received(record["flow"])

    def neighbour(record):
        return received(record["beside"])

    def again(record):
        return resent(record["flow"])

    table("One flow, Mbit/s:", alone, found, own)
    table("Its mean round trip, ms:", alone, found, lambda r: mean_rtt(r["flow"]))
    table("Packets it sends again:", LINES, found, again)
    table("What a cubic flow keeps beside it, Mbit/s:", beside, found, neighbour)
    table("What the flow itself gets there, Mbit/s:", beside, found, own)
    print("\nChange of the median against bbrrg with loss_bundles 0, and p of the")
    print("exact rank sum test.")
    changes("Rate of the flow:", LINES, found, own)
    changes("What the cubic flow keeps:", beside, found, neighbour)
    changes("Packets sent again:", LINES, found, again)
    passed = gate([line for line in LINES if "gate" in line], found)
    if faults:
        print("\nWithout a result:\n")
        print("\n".join(f"- {fault}" for fault in faults))
    return bool(faults) or not passed


if __name__ == "__main__":
    sys.exit(main())
