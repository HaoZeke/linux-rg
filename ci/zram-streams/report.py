#!/usr/bin/env python3
"""Compare the measurements of ci/zram-streams/run.sh.

  report.py before-*.log after-*.log
  report.py selftest

A file name that starts with "before" is a boot without patch 0086, one that
starts with "after" a boot with it. Prints the median of the boots and the
lowest and highest value.
"""

import re
import statistics
import sys
from pathlib import Path

SCENARIOS = (
    "same-nice",
    "background-writers",
    "paced-same-nice",
    "paced-background-writers",
)
FIELDS = (
    ("read_p50_us", "read latency p50, us"),
    ("read_p99_us", "read latency p99, us"),
    ("read_p999_us", "read latency p99.9, us"),
    ("read_max_us", "read latency max, us"),
    ("read_mib_s", "read, MiB/s"),
    ("write_mib_s", "write, MiB/s"),
)


def words(line):
    return dict(re.findall(r"(\w+)=([\d.]+)", line))


def parse(text):
    """One boot: {(scenario, field): value}, and the writeback passes."""
    values, passes = {}, []
    lines = [line[4:] for line in text.splitlines() if line.startswith("zs: ")]
    if not lines or lines[-1] != "ok":
        raise ValueError("the guest did not finish")
    for line in lines:
        kind, _, rest = line.partition(" ")
        if kind == "streams" and rest.split()[0] in SCENARIOS:
            found = words(rest)
            for field, _ in FIELDS:
                values[rest.split()[0], field] = float(found[field])
        elif kind == "writeback" and rest.startswith("pass="):
            found = words(rest)
            passes.append((int(found["used_blocks"]), float(found["ms"])))
    if len(values) != len(SCENARIOS) * len(FIELDS) or not passes:
        raise ValueError("a measurement is missing")
    return values, passes


def spread(values):
    return f"{statistics.median(values):.1f} ({min(values):.1f} to {max(values):.1f})"


def report(boots):
    """boots: {"before": [(values, passes)], "after": [...]}. Returns lines."""
    count = {side: len(runs) for side, runs in boots.items()}
    if not count.get("before") or not count.get("after"):
        raise ValueError("needs boots of both kernels")
    out = [
        f"boots: {count['before']} before, {count['after']} after; "
        "median (lowest to highest)"
    ]
    row = "{:<34} {:>32} {:>32}"
    for scenario in SCENARIOS:
        out += ["", row.format(scenario, "before", "after")]
        for field, label in FIELDS:
            cells = [
                spread([values[scenario, field] for values, _ in boots[side]])
                for side in ("before", "after")
            ]
            out.append(row.format(label, *cells))
    out += ["", row.format("writeback, ms per pass", "before", "after")]
    used = [blocks for blocks, _ in boots["before"][0][1]]
    for side in ("before", "after"):
        for _, passes in boots[side]:
            if [blocks for blocks, _ in passes] != used:
                raise ValueError("the boots have different writeback passes")
    for index, blocks in enumerate(used):
        cells = [
            spread([passes[index][1] for _, passes in boots[side]])
            for side in ("before", "after")
        ]
        out.append(row.format(f"{blocks} blocks in use", *cells))
    cells = [
        spread([sum(ms for _, ms in passes) for _, passes in boots[side]])
        for side in ("before", "after")
    ]
    out.append(row.format("all passes", *cells))
    return out


def selftest():
    def boot(latency, slope):
        lines = ["[    1.0] noise", "zs: version Linux version 7.4.0"]
        for scenario in SCENARIOS:
            fields = " ".join(f"{field}={latency}" for field, _ in FIELDS)
            lines.append(f"zs: streams {scenario} readers=4 {fields}")
        for index in range(3):
            lines.append(
                f"zs: writeback pass={index} used_blocks={index * 100} "
                f"pages=100 ms={10 + slope * index}.0 us_per_page=1.00"
            )
        return "\n".join(lines + ["zs: ok"])

    boots = {
        "before": [parse(boot(value, 5)) for value in (30.0, 10.0, 20.0)],
        "after": [parse(boot(value, 0)) for value in (3.0, 1.0, 2.0)],
    }
    text = "\n".join(report(boots))
    for want in (
        r"p99\.9, us +20\.0 \(10\.0 to 30\.0\) +2\.0 \(1\.0 to 3\.0\)",
        r"200 blocks in use +20\.0 \(20\.0 to 20\.0\) +10\.0 ",
        r"all passes +45\.0 .* 30\.0 ",
    ):
        assert re.search(want, text), f"{want} is not in:\n{text}"
    for broken in ("", boot(1.0, 0).replace("zs: ok", ""), "zs: ok"):
        try:
            parse(broken)
        except ValueError:
            continue
        raise AssertionError(f"accepted: {broken!r}")
    for sides in ({"before": boots["before"]}, {"after": boots["after"]}):
        try:
            report(sides)
        except ValueError:
            continue
        raise AssertionError("a report without both kernels")
    print("ok")


def main():
    if sys.argv[1:] == ["selftest"]:
        selftest()
        return
    boots = {"before": [], "after": []}
    for name in sys.argv[1:]:
        side = Path(name).name.split("-")[0]
        if side not in boots:
            sys.exit(f"{name}: the name starts with neither before nor after")
        try:
            boots[side].append(parse(Path(name).read_text(errors="replace")))
        except ValueError as error:
            sys.exit(f"{name}: {error}")
    try:
        print("\n".join(report(boots)))
    except ValueError as error:
        sys.exit(str(error))


if __name__ == "__main__":
    main()
