#!/usr/bin/env python3
"""Markdown tables for the FUSE io_uring study: report.py FOLDER RUNS

FOLDER holds records.jsonl of each machine in a directory of its own. Runs
where the host stole more than 2 percent of processor time do not count.
The exit status is 1 when a machine has fewer than RUNS records of a mode,
when io_uring was not actually in use, or when no machine directory exists.
"""

import importlib.machinery
import importlib.util
import json
import math
import sys
import tempfile
from pathlib import Path
from statistics import median

MODES = ["std", "uring"]
LABEL = {"std": "standard", "uring": "io_uring"}
WORKS = ["meta", "small", "seq", "rand4k", "rand128k"]
# Higher is better for ops_s and mb_s. Lower is better for the rest of these.
HIGHER = {"ops_s", "mb_s"}
LOWER = {"median_us", "p99_us", "rss_mib", "daemon_cpu_s"}
ROWS = [
    ("meta", "ops_s", "meta stat, ops/s"),
    ("meta", "median_us", "meta stat, median us"),
    ("meta", "p99_us", "meta stat, p99 us"),
    ("meta", "daemon_cpu_s", "meta stat, daemon cpu s"),
    ("small", "ops_s", "small file read, ops/s"),
    ("small", "mb_s", "small file read, MB/s"),
    ("small", "median_us", "small file read, median us"),
    ("small", "p99_us", "small file read, p99 us"),
    ("small", "daemon_cpu_s", "small file read, daemon cpu s"),
    ("seq", "mb_s", "sequential read, MB/s"),
    ("seq", "median_us", "sequential read, median us"),
    ("seq", "p99_us", "sequential read, p99 us"),
    ("seq", "daemon_cpu_s", "sequential read, daemon cpu s"),
    ("rand4k", "ops_s", "random 4 KiB, ops/s"),
    ("rand4k", "median_us", "random 4 KiB, median us"),
    ("rand4k", "p99_us", "random 4 KiB, p99 us"),
    ("rand4k", "daemon_cpu_s", "random 4 KiB, daemon cpu s"),
    ("rand128k", "mb_s", "random 128 KiB, MB/s"),
    ("rand128k", "median_us", "random 128 KiB, median us"),
    ("rand128k", "p99_us", "random 128 KiB, p99 us"),
    ("rand128k", "daemon_cpu_s", "random 128 KiB, daemon cpu s"),
    ("rand128k", "rss_mib", "peak RSS, MiB"),
    ("meta", "uring_fds", "uring fds"),
    ("meta", "waiting", "waiting peak"),
    ("meta", "max_background", "max_background"),
    ("meta", "congestion", "congestion"),
    ("meta", "read_bytes", "meta read_bytes"),
    ("meta", "syscr", "meta syscr"),
    ("small", "read_bytes", "small file read_bytes"),
    ("small", "syscr", "small file syscr"),
    ("seq", "read_bytes", "sequential read_bytes"),
    ("seq", "syscr", "sequential syscr"),
    ("rand4k", "read_bytes", "random 4 KiB read_bytes"),
    ("rand4k", "syscr", "random 4 KiB syscr"),
    ("rand128k", "read_bytes", "random 128 KiB read_bytes"),
    ("rand128k", "syscr", "random 128 KiB syscr"),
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


def metric(record, field):
    if field == "ops_s":
        return record["ops"] / record["sec"]
    if field == "mb_s":
        return record["bytes"] / record["sec"] / 1e6
    if field == "rss_mib":
        return record["rss_kb"] / 1024.0
    return record[field]


def kept(record):
    return record.get("kind") == "run" and record.get("steal", 1) <= 0.02


def series(records, mode, work, field):
    return [
        metric(record, field)
        for record in records
        if kept(record) and record["mode"] == mode and record["work"] == work
    ]


def compare(ref, values):
    """Change text, p text, and whether the star rule matches."""
    if not ref or not values:
        return "", "", False
    p = bench.rank_p(ref, values)
    ptext = f"{p:.6f}"
    if median(ref) == 0:
        return "", ptext, False
    pct = 100.0 * (median(values) / median(ref) - 1.0)
    text = f"{pct:+.1f}%"
    apart = abs(median(values) - median(ref)) > 0.02 * abs(median(ref))
    starred = apart and min(len(ref), len(values)) >= 5 and p < 0.01
    if starred:
        text += " *"
    return text, ptext, starred


def paired(records, work, field):
    left, right = {}, {}
    for record in records:
        if not kept(record) or record["work"] != work:
            continue
        side = left if record["mode"] == "std" else right if record["mode"] == "uring" else None
        if side is None:
            continue
        side.setdefault(record["round"], []).append(metric(record, field))
    pcts = []
    for key in sorted(set(left) & set(right)):
        if len(left[key]) != 1 or len(right[key]) != 1 or left[key][0] == 0:
            continue
        pcts.append(100.0 * (right[key][0] / left[key][0] - 1.0))
    if not pcts:
        return ""
    return f"{median(pcts):+.1f}% ({len(pcts)})"


def machine_files(folder):
    root = Path(folder)
    found = sorted(root.glob("*/records.jsonl"))
    if found:
        return found
    return sorted(root.glob("*/*/records.jsonl"))


def machine_name(path):
    parent = path.parent
    if parent.name == "out":
        parent = parent.parent
    return parent.name


def shape_text(records):
    for record in records:
        if record.get("kind") != "shape":
            continue
        return (
            f"Tree of {record['meta']} files, {record['small']} files of "
            f"{record['small_b']} bytes, one {record['large']} byte file. "
            f"Sequential reads are {record['seq_b']} bytes and random reads are "
            f"{record['rand4']} and {record['rand128']} bytes. Each workload runs "
            f"at least {record['min_s']} s and {record['min_ops']} calls, and stops "
            f"by {record['max_s']} s."
        )
    return ""


def probe_text(records):
    for record in records:
        if record.get("kind") != "probe":
            continue
        return (
            f"kernel {record.get('kernel', '')}, libfuse {record.get('libfuse', '')}, "
            f"enable_uring at boot {record.get('enable_uring', '')}, "
            f"{record.get('threads', '')} threads, direct-io {record.get('direct_io', '')}, "
            f"nocache {record.get('nocache', '')}, nopassthrough {record.get('nopassthrough', '')}, "
            f"splice {record.get('splice', '')}"
        )
    return ""


def boot_value(records):
    for record in records:
        if record.get("kind") == "probe":
            return str(record.get("enable_uring", ""))
    return ""


def check(records, runs):
    faults = []
    if not records or records[-1].get("kind") != "end":
        faults.append("the guest did not finish")
    seen = set()
    for record in records:
        if record.get("kind") != "run":
            continue
        if record.get("sec", 0) <= 0:
            faults.append("a run has no duration")
            continue
        mode = record.get("mode")
        if mode == "std" and (record.get("uring_fds") != 0 or record.get("param") != 0):
            faults.append("a standard record used io_uring")
        if mode == "uring" and (record.get("uring_fds", 0) < 1 or record.get("param") != 1):
            faults.append("an io_uring record did not use io_uring")
        if not kept(record):
            continue
        key = (mode, record.get("work"), record.get("round"))
        if key in seen:
            faults.append("a round was recorded twice")
        seen.add(key)
    for mode in MODES:
        for work in WORKS:
            count = sum(
                record.get("kind") == "run" and record.get("mode") == mode and record.get("work") == work
                for record in records
            )
            if count < runs:
                faults.append(f"{LABEL[mode]} {work}: {count} runs")
    return faults


def recommend(starred, boot):
    gains, regs = [], []
    for title, text, field, base, other in starred:
        if field in HIGHER:
            better = other > base
        elif field in LOWER:
            better = other < base
        else:
            continue
        item = f"{title} {text}"
        if better:
            gains.append(item)
        else:
            regs.append(item)
    where = f" The boot value of enable_uring was {boot}." if boot else ""
    if gains and not regs:
        body = (
            "io_uring was faster where a difference was shown ("
            + "; ".join(gains)
            + "). Leave enable_uring at its boot value until a separate change turns it on."
        )
    elif regs and not gains:
        body = (
            "keep enable_uring at its boot value. io_uring was slower where a difference was shown ("
            + "; ".join(regs)
            + ")."
        )
    elif gains and regs:
        body = (
            "mixed results, so keep enable_uring at its boot value. Faster: "
            + "; ".join(gains)
            + ". Slower: "
            + "; ".join(regs)
            + "."
        )
    else:
        body = "no difference was shown at this bar. Keep enable_uring at its boot value."
    return "Recommendation: " + body + where


def render_machine(path, runs):
    records = [json.loads(line) for line in path.read_text().splitlines() if line.strip()]
    faults = check(records, runs)
    stolen = sum(record.get("kind") == "run" and record.get("steal", 0) > 0.02 for record in records)
    lines = [f"\n### Machine {machine_name(path)}\n", f"- {probe_text(records)}"]
    shape = shape_text(records)
    if shape:
        lines.append(f"- {shape}")
    for mode in MODES:
        done = sum(
            record.get("kind") == "run" and record.get("mode") == mode and record.get("work") == "rand128k"
            for record in records
        )
        lines.append(f"- {LABEL[mode]}: {done} rounds")
    lines.append(f"- {stolen} records left out because host steal exceeded 2 percent\n")
    lines.append("| Measure | standard | io_uring | change | p | paired |")
    lines.append("| --- | --- | --- | --- | --- | --- |")
    starred = []
    for work, field, title in ROWS:
        data = {mode: series(records, mode, work, field) for mode in MODES}
        if not all(data.values()):
            lines.append(f"| {title} | | | | | |")
            continue
        change, ptext, mark = compare(data["std"], data["uring"])
        lines.append(
            f"| {title} | {cell(data['std'])} | {cell(data['uring'])} | {change} | {ptext} | {paired(records, work, field)} |"
        )
        if mark:
            starred.append((title, change, field, median(data["std"]), median(data["uring"])))
    lines.append("")
    lines.append(recommend(starred, boot_value(records)))
    if faults:
        lines.append("\nWithout a result:\n")
        lines.extend(f"- {fault}" for fault in faults)
    return "\n".join(lines) + "\n", faults


def render(folder, runs):
    files = machine_files(folder)
    lines = [
        "Medians and ranges (min..max). Rounds alternate which mode runs first.",
        "The p column is the two-sided exact rank sum test. A star marks more",
        "than 2 percent difference with p below 0.01 and at least 5 kept runs.",
        "Paired is the median within-round change, uring against standard, and",
        "the number of pairs. MB/s is 10^6 bytes. passthrough_hp runs with",
        "kernel backing passthrough off, attribute cache off, and direct I/O,",
        "so each timed call reaches the daemon. Splice stays on for /dev/fuse.",
    ]
    if not files:
        lines.append("\nWithout a result:\n")
        lines.append("- no records")
        return "\n".join(lines) + "\n", ["no records"]
    faults = []
    for path in files:
        text, found = render_machine(path, runs)
        lines.append(text.rstrip("\n"))
        faults.extend(found)
    return "\n".join(lines) + "\n", faults


def write_records(path):
    rows = []
    for round in range(7):
        for mode in MODES:
            for work in WORKS:
                ops = 1000 + round if mode == "std" else 1200 + round
                if work != "meta":
                    ops = 500
                rows.append(
                    {
                        "kind": "run",
                        "round": round,
                        "mode": mode,
                        "work": work,
                        "ops": ops,
                        "sec": 1.0,
                        "bytes": 100_000_000,
                        "median_us": 40.0,
                        "p99_us": 80.0,
                        "rss_kb": 4096,
                        "steal": 0.0,
                        "uring_fds": 0 if mode == "std" else 4,
                        "waiting": 0,
                        "max_background": 12,
                        "congestion": 9,
                        "syscr": 100,
                        "syscw": 20,
                        "read_bytes": 1000,
                        "write_bytes": 0,
                        "daemon_cpu_s": 0.5,
                        "param": 0 if mode == "std" else 1,
                    }
                )
    rows.append(
        {
            "kind": "run",
            "round": 99,
            "mode": "std",
            "work": "meta",
            "ops": 999999,
            "sec": 1.0,
            "bytes": 1,
            "median_us": 1.0,
            "p99_us": 1.0,
            "rss_kb": 1,
            "steal": 0.5,
            "uring_fds": 0,
            "waiting": 0,
            "max_background": 12,
            "congestion": 9,
            "syscr": 1,
            "syscw": 1,
            "read_bytes": 1,
            "write_bytes": 0,
            "daemon_cpu_s": 9.0,
            "param": 0,
        }
    )
    shape = {
        "kind": "shape",
        "meta": 4096,
        "small": 2048,
        "small_b": 4096,
        "large": 134217728,
        "seq_b": 1048576,
        "rand4": 4096,
        "rand128": 131072,
        "min_s": 2,
        "max_s": 8,
        "min_ops": 800,
    }
    probe = {
        "kind": "probe",
        "kernel": "7.3.11-fuse",
        "libfuse": "3.18.3",
        "enable_uring": "N",
        "threads": 4,
        "direct_io": 1,
        "nocache": 1,
        "nopassthrough": 1,
        "splice": 1,
    }
    with path.open("w") as handle:
        handle.write(json.dumps(probe) + "\n")
        handle.write(json.dumps(shape) + "\n")
        for row in rows:
            handle.write(json.dumps(row) + "\n")
        handle.write('{"kind":"end"}\n')


def selftest():
    got = bench.rank_p([100 + i for i in range(7)], [200 + i for i in range(7)])
    want = 2 / math.comb(14, 7)
    if abs(got - want) > 1e-12:
        raise SystemExit(f"rank_p {got} != {want}")
    if bench.rank_p([1, 1, 1, 1], [1, 1, 1, 1]) != 1:
        raise SystemExit("tied rank_p")
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        record = root / "machine-1" / "records.jsonl"
        record.parent.mkdir()
        write_records(record)
        text, faults = render(root, 7)
        checks = [
            "1003 (1000..1006)",
            "1203 (1200..1206)",
            "+19.9% *",
            "0.000583",
            "+19.9% (7)",
            "1 records left out",
            "7.3.11-fuse",
            "3.18.3",
            "4096 files",
            "meta stat, ops/s +19.9%",
            "Recommendation:",
        ]
        for item in checks:
            if item not in text:
                raise SystemExit(f"missing {item}")
        if "999999" in text:
            raise SystemExit("a stolen run was counted")
        if faults:
            raise SystemExit(faults)
        text, faults = render(root, 8)
        if not faults:
            raise SystemExit("short run was accepted")
        row = json.loads(record.read_text().splitlines()[3])
        row["uring_fds"] = 0
        row["mode"] = "uring"
        record.write_text(record.read_text() + json.dumps(row) + "\n")
        text, faults = render(root, 7)
        if not any("did not use io_uring" in fault for fault in faults):
            raise SystemExit("uring check missed a classic channel")
    print("selftest ok")
    return 0


def main(argv):
    if len(argv) == 2 and argv[1] == "selftest":
        return selftest()
    if len(argv) != 3:
        print("usage: report.py selftest | report.py FOLDER RUNS", file=sys.stderr)
        return 2
    text, faults = render(argv[1], int(argv[2]))
    sys.stdout.write(text)
    return 1 if faults else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
