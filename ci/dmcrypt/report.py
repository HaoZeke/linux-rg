#!/usr/bin/env python3
"""text, json, or check for one dm-crypt campaign.

The file is the guest's records: a probe, one object per arm per round, and
an end line. MB/s is 10^6 bytes, which is bytes per microsecond.
"""

import json
import sys
from statistics import median

ARMS = ("default", "no_write_workqueue")


def whole(record, key):
    value = record[key]
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        raise ValueError(f"{key} is not a number")
    if not float(value).is_integer() or value < 0:
        raise ValueError(f"{key} is not a whole number")
    return int(value)


def load(path):
    with open(path) as handle:
        lines = [line for line in handle.read().splitlines() if line.strip()]
    if not lines:
        raise ValueError("no records")
    rows = [json.loads(line) for line in lines]
    if rows[-1].get("kind") != "end":
        raise ValueError("the guest did not finish")
    if len(rows) < 2 or rows[0].get("kind") != "probe":
        raise ValueError("no probe")
    probe = rows[0]
    if probe.get("cipher") != "aes-xts-plain64":
        raise ValueError(f"cipher {probe.get('cipher')}")
    if probe.get("filesystem") != "btrfs":
        raise ValueError(f"filesystem {probe.get('filesystem')}")
    if probe.get("device") not in ("virtio-blk", "loop"):
        raise ValueError(f"device {probe.get('device')}")
    if probe.get("luks") != "LUKS2":
        raise ValueError("not luks")
    if whole(probe, "sector_size") != 4096:
        raise ValueError("sector size")
    if whole(probe, "no_write_workqueue") != 0 or whole(probe, "no_read_workqueue") != 0:
        raise ValueError("probe table is not the default")
    rounds, seconds = whole(probe, "rounds"), whole(probe, "seconds")
    if rounds < 1 or seconds < 1:
        raise ValueError("empty campaign")
    runs = []
    for record in rows[1:-1]:
        if record.get("kind") != "run":
            raise ValueError("unexpected record")
        arm = record.get("arm")
        if arm not in ARMS:
            raise ValueError(f"unexpected arm {arm}")
        if whole(record, "direct") != 1:
            raise ValueError("reads were not direct")
        if whole(record, "seconds") != seconds:
            raise ValueError("seconds differ")
        saves = whole(record, "saves")
        reads = whole(record, "read_count")
        bulk = whole(record, "bulk_bytes")
        elapsed = whole(record, "elapsed_us")
        med = whole(record, "fsync_median_us")
        p99 = whole(record, "fsync_p99_us")
        if saves < 1 or reads < 1 or bulk < 1 or elapsed < 1:
            raise ValueError("a run recorded no work")
        if p99 < med:
            raise ValueError("fsync p99 is below the median")
        whole(record, "read_p99_us")
        whole(record, "round")
        runs.append(record)
    if len(runs) != rounds * 2:
        raise ValueError(f"{len(runs)} runs")
    by_round = {}
    for record in runs:
        by_round.setdefault(record["round"], []).append(record["arm"])
    if sorted(by_round) != list(range(1, rounds + 1)):
        raise ValueError("rounds are not 1..N")
    for number, arms in by_round.items():
        first = "default" if number % 2 else "no_write_workqueue"
        second = "no_write_workqueue" if first == "default" else "default"
        if arms != [first, second]:
            raise ValueError(f"round {number} order")
    return probe, runs


def per_arm(runs):
    grouped = {arm: [] for arm in ARMS}
    for record in runs:
        elapsed = whole(record, "elapsed_us")
        grouped[record["arm"]].append(
            {
                "fsync_median_us": whole(record, "fsync_median_us"),
                "fsync_p99_us": whole(record, "fsync_p99_us"),
                "read_p99_us": whole(record, "read_p99_us"),
                "saves": whole(record, "saves"),
                # Bytes per microsecond is 10^6 bytes per second.
                "bulk_MBps": whole(record, "bulk_bytes") / elapsed,
            }
        )
    summary = {}
    for arm, rows in grouped.items():
        summary[arm] = {
            "fsync_median_ms": round(median(row["fsync_median_us"] for row in rows) / 1000, 3),
            "fsync_p99_ms": round(median(row["fsync_p99_us"] for row in rows) / 1000, 3),
            "read_p99_ms": round(median(row["read_p99_us"] for row in rows) / 1000, 3),
            "saves": median(row["saves"] for row in rows),
            "bulk_MBps": round(median(row["bulk_MBps"] for row in rows), 3),
        }
        saves = summary[arm]["saves"]
        if float(saves).is_integer():
            summary[arm]["saves"] = int(saves)
    return summary


def show_saves(value):
    if float(value).is_integer():
        return str(int(value))
    return f"{value:.3f}"


def text(probe, runs):
    rounds = whole(probe, "rounds")
    noun = "round" if rounds == 1 else "rounds"
    print(f"dm-crypt LUKS aes-xts-plain64 on btrfs ({probe['device']}).")
    print(
        f"{rounds} interleaved {noun} of {whole(probe, 'seconds')} seconds. "
        "Odd rounds run the default arm first."
    )
    print(
        "Two buffered 1 MiB writers, a 16 KiB write and fsync every 50 ms, "
        "and 4 KiB direct reads."
    )
    print("MB/s is 10^6 bytes. Each cell is the median of the rounds.")
    print()
    for record in runs:
        elapsed = whole(record, "elapsed_us")
        print(
            f"round {record['round']} {record['arm']}: "
            f"fsync median {whole(record, 'fsync_median_us') / 1000:.3f} ms, "
            f"fsync p99 {whole(record, 'fsync_p99_us') / 1000:.3f} ms, "
            f"direct-read p99 {whole(record, 'read_p99_us') / 1000:.3f} ms, "
            f"saves {whole(record, 'saves')}, "
            f"bulk {whole(record, 'bulk_bytes') / elapsed:.3f} MB/s"
        )
    print()
    summary = per_arm(runs)
    print("| | default | no_write_workqueue |")
    print("| --- | --- | --- |")
    rows = (
        ("fsync median ms", "fsync_median_ms", lambda n: f"{n:.3f}"),
        ("fsync p99 ms", "fsync_p99_ms", lambda n: f"{n:.3f}"),
        ("direct-read p99 ms", "read_p99_ms", lambda n: f"{n:.3f}"),
        ("saves completed", "saves", show_saves),
        ("bulk write MB/s", "bulk_MBps", lambda n: f"{n:.3f}"),
    )
    for label, key, fmt in rows:
        print(
            f"| {label} | {fmt(summary['default'][key])} | "
            f"{fmt(summary['no_write_workqueue'][key])} |"
        )


def summary(probe, runs):
    return {
        "cipher": "aes-xts-plain64",
        "filesystem": "btrfs",
        "device": probe["device"],
        "luks": "LUKS2",
        "sector_size": 4096,
        "rounds": whole(probe, "rounds"),
        "seconds": whole(probe, "seconds"),
        "workload": (
            "two buffered 1 MiB writers, a 16 KiB fsync every 50 ms, "
            "4 KiB direct reads"
        ),
        "arms": per_arm(runs),
    }


def main(argv):
    if len(argv) != 3 or argv[1] not in ("text", "json", "check"):
        sys.stderr.write("usage: report.py text|json|check FILE\n")
        return 2
    try:
        probe, runs = load(argv[2])
    except FileNotFoundError:
        sys.stdout.write("fault: no records\n")
        return 1
    except (OSError, ValueError, KeyError, json.JSONDecodeError) as err:
        sys.stdout.write(f"fault: {err}\n")
        return 1
    if argv[1] == "check":
        sys.stdout.write("ok\n")
        return 0
    if argv[1] == "json":
        json.dump(summary(probe, runs), sys.stdout)
        sys.stdout.write("\n")
        return 0
    text(probe, runs)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
