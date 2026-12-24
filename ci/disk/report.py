#!/usr/bin/env python3
"""words DISK prints guest arguments. FOLDER RUNS prints the tables.

A probe that misses the disk, or a short run, gets no numbers. The status
is 1 when any situation does.
"""

import itertools
import json
import sys
from pathlib import Path
from statistics import median
# queues, depth, completion ns, mbps, asked B/s, heading
DISKS = {
    "sata": (1, 32, 100_000, 501, 500_000_000, "SATA SSD"),
    "nvme": (4, 256, 80_000, 2851, 3_000_000_000, "NVMe"),
    "slow": (1, 1, 5_000_000, 151, 150_000_000, "slow card"),
}
SCHEDULERS = ["none", "mq-deadline", "kyber", "bfq", "adios"]
_PCT = (("50.000000", "median ms"), ("99.000000", "99th ms"), ("99.900000", "99.9th ms"))
ROWS = [
    (sit, f"{title}, {name}", key)
    for sit, title in (("read", "read beside a copy"), ("save", "save beside a copy"))
    for key, name in (*_PCT, ("bw", "writer MB/s"))
] + [
    ("build", "a build, requests/s", "iops"),
    ("build", "a build, 99th ms", "99.000000"),
    ("alone", "the copy alone, MB/s", "bw"),
]
def quantum(mbps):
    """Bytes/s of whole 1 MiB writes in one 20 ms null_blk tick."""
    budget = (1 << 20) // 50 * mbps
    return budget // (1 << 20) * (1 << 20) / 0.02
def reference(queues):
    # elevator_set_default: mq-deadline on one queue, none on several.
    return "mq-deadline" if queues == 1 else "none"
def words(disk):
    if disk not in DISKS:
        raise SystemExit(f"no disk {disk}")
    queues, depth, nsec, mbps, bw, _title = DISKS[disk]
    print(
        f"disk.queues={queues} disk.depth={depth} disk.nsec={nsec} "
        f"disk.mbps={mbps} disk.bw={bw}"
    )
def named(fio, name):
    for job in fio["jobs"]:
        if job["jobname"] == name:
            return job
    raise KeyError(name)
def metric(fio, situation, which):
    if situation == "alone" or which == "bw":
        return named(fio, "copy")["write"]["bw_bytes"] / 1e6
    if situation == "build":
        job = named(fio, "build")["mixed"]
        if which == "iops":
            return job["iops"]
        return job["clat_ns"]["percentile"][which] / 1e6
    job = named(fio, "short")
    if situation == "read":
        return job["read"]["clat_ns"]["percentile"][which] / 1e6
    # fio keeps fdatasync apart from the write. The thread waits for both.
    write = job["write"]["clat_ns"]["percentile"][which]
    return (write + job["sync"]["lat_ns"]["percentile"][which]) / 1e6
def probe_fault(disk, probe):
    queues, depth, nsec, mbps, bw, _title = DISKS[disk]
    rate, lat, tick = probe["bw"], probe["lat_ns"], quantum(mbps)
    faults = []
    if probe["queues"] != queues or probe["depth"] != depth:
        faults.append(f"{probe['queues']} queues of depth {probe['depth']}")
    if probe["scheduler"] != reference(queues):
        faults.append(f"default scheduler {probe['scheduler']}")
    if abs(tick - bw) > 0.05 * bw or abs(rate - tick) > 0.03 * tick:
        faults.append(f"{rate / 1e6:.0f} MB/s, tick {tick / 1e6:.0f}, asked {bw / 1e6:.0f}")
    if not nsec / 2 <= lat <= nsec * 2 + 50_000:
        faults.append(f"{lat / 1e6:.3f} ms, timer {nsec / 1e6:.3f} ms")
    return ", ".join(faults)
def load(folder, disk, situation, runs):
    """Fio documents by scheduler. ValueError names a fault."""
    path = Path(folder) / f"{disk}-{situation}" / "records.jsonl"
    if not path.is_file():
        raise ValueError("no records")
    records = [json.loads(line) for line in path.read_text().splitlines() if line.strip()]
    if not records or records[-1].get("kind") != "end":
        raise ValueError("the guest did not finish")
    if records[0].get("kind") != "probe":
        raise ValueError("no probe")
    fault = probe_fault(disk, records[0])
    if fault:
        raise ValueError(fault)
    found = {name: [] for name in SCHEDULERS}
    for record in records[1:-1]:
        name = record.get("scheduler")
        if name not in found:
            raise ValueError(f"unexpected scheduler {name}")
        if any(job.get("error") for job in record["fio"]["jobs"]):
            raise ValueError(f"fio failed with {name}")
        found[name].append(record["fio"])
    want = [which for sit, _label, which in ROWS if sit == situation]
    for name, jobs in found.items():
        if len(jobs) != runs:
            raise ValueError(f"{len(jobs)} runs with {name}")
        for fio in jobs:
            for which in want:
                metric(fio, situation, which)
    return found
def rank_sum_p(left, right):
    """Two-sided p of the exact rank sum test."""
    pool = sorted(left + right)
    rank = {value: pool.index(value) + (pool.count(value) + 1) / 2 for value in pool}
    ranks = [rank[value] for value in left + right]
    middle = len(left) * (len(pool) + 1) / 2
    seen = abs(sum(ranks[: len(left)]) - middle)
    sums = [abs(sum(pick) - middle) for pick in itertools.combinations(ranks, len(left))]
    return sum(item >= seen - 1e-9 for item in sums) / len(sums)
def show(number):
    digits = 0 if abs(number) >= 100 else 1 if abs(number) >= 10 else 2
    return f"{number:.{digits}f}"
def cell(values, baseline):
    text = "{} ({} to {})".format(*(show(n) for n in (median(values), min(values), max(values))))
    gap = abs(median(values) - median(baseline))
    if gap > 0.05 * abs(median(baseline)) and rank_sum_p(values, baseline) < 0.01:
        return text + " *"
    return text
def main():
    if sys.argv[1] == "words":
        words(sys.argv[2])
        return 0
    folder, runs = sys.argv[1], int(sys.argv[2])
    found, faults = {}, []
    situations = list(dict.fromkeys(row[0] for row in ROWS))
    for disk in DISKS:
        for situation in situations:
            try:
                found[(disk, situation)] = load(folder, disk, situation, runs)
            except (ValueError, KeyError, IndexError, TypeError) as fault:
                faults.append(f"{disk} {situation}: {fault}")
    print(f"Medians and ranges of {runs} runs of 20 seconds after 3 seconds of warm-up.")
    print("One 4 KiB read, or one 4 KiB write and fdatasync, beside 1 MiB writes of depth")
    print("256. A build is eight mixed 4 KiB threads. MB/s is 10^6 bytes. The reference")
    print("is mq-deadline on one queue and none on several (elevator_set_default). A star")
    print("is more than 5 percent with p below 0.01 in the exact rank sum test.")
    for disk, spec in DISKS.items():
        tick = quantum(spec[3]) / 1e6
        asked = spec[4] / 1e6
        print(f"\n{spec[5]}, {spec[0]} queue(s), depth {spec[1]}, {spec[2] / 1e6:.3f} ms, {tick:.0f} MB/s in 1 MiB steps (asked {asked:.0f})\n")
        print("| | " + " | ".join(SCHEDULERS) + " |")
        print("| --- |" + " --- |" * len(SCHEDULERS))
        ref = reference(spec[0])
        for situation, label, which in ROWS:
            jobs = found.get((disk, situation))
            if not jobs:
                cells = [""] * len(SCHEDULERS)
            else:
                values = {
                    name: [metric(fio, situation, which) for fio in jobs[name]]
                    for name in SCHEDULERS
                }
                cells = [cell(values[name], values[ref]) for name in SCHEDULERS]
            print(f"| {label} | " + " | ".join(cells) + " |")
    if faults:
        print("\nWithout a result:\n")
        print("\n".join(f"- {fault}" for fault in faults))
    return bool(faults)

if __name__ == "__main__":
    sys.exit(main())
