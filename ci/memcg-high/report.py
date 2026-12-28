#!/usr/bin/env python3
"""Judge the serial log of ci/memcg-high/probe.c.

  report.py KERNEL LOG

KERNEL is stock, without, with or unguarded, as in run.sh. Prints one line for
each check and exits 1 unless the log is what that kernel has to give:

  stock, without  every check fails, so each one shows what 0075 changes
  with            every check passes
  unguarded       only "no self-queue" fails, with a self-queue in the trace

The controls have to hold on every kernel.
"""

from __future__ import annotations

import re
import sys

MB = 1024  # The log counts in KiB.
RESULT = re.compile(r"^memcg-high: (?:result )?(\w+) (\w+=.*)$")
SELF = "no self-queue"
NAMES = ("local", "khugepaged", "loop", "remote", "burst", "caller", "max")


def load(path: str) -> dict[str, dict[str, int]]:
    tests: dict[str, dict[str, int]] = {}
    with open(path, encoding="utf-8", errors="replace") as handle:
        for line in handle:
            match = RESULT.match(line.rstrip())
            if match:
                pairs = (item.split("=", 1) for item in match.group(2).split())
                values = {key: int(value) for key, value in pairs}
                tests.setdefault(match.group(1), {}).update(values)
    missing = [name for name in NAMES if "runs" not in tests.get(name, {})]
    if missing:
        raise SystemExit(f"FAIL: the log has no result for {', '.join(missing)}")
    return tests


def self_queued(t: dict[str, dict[str, int]]) -> int:
    return sum(t[name]["self"] for name in ("khugepaged", "loop", "burst"))


def checks(t: dict[str, dict[str, int]]) -> list[tuple[str, bool, str]]:
    huge, loop, remote = t["khugepaged"], t["loop"], t["remote"]
    burst, caller = t["burst"], t["caller"]
    zswap = [huge, loop, burst]
    runs = sum(x["runs"] for x in zswap)
    own = self_queued(t)
    return [
        (
            "kernel thread",
            huge["by_kthread"] > 0
            and huge["events_high"] > 0
            # high_work frees one batch and does not throttle khugepaged,
            # so a huge page already in flight can sit above the limit.
            and huge["current_kb"] <= huge["high_kb"] + 4 * MB,
            f"khugepaged leaves {huge['current_kb']} KiB in a cgroup with "
            f"memory.high at {huge['high_kb']} KiB, high events {huge['events_high']}, "
            f"high_work runs {huge['runs']}",
        ),
        (
            "remote charge",
            remote["by_user"] > 0
            and remote["events_high"] > 0
            # The worker follows the writer by a few batches.
            and remote["current_kb"] <= remote["high_kb"] + 4 * MB,
            f"another cgroup leaves {remote['current_kb']} KiB in a cgroup with "
            f"memory.high at {remote['high_kb']} KiB, high events "
            f"{remote['events_high']}, high_work runs {remote['runs']}",
        ),
        (
            "caller",
            # One sleep of the throttle takes up to two seconds.
            caller["writer_events_high"] == 0 and caller["ms"] < 1900,
            f"4 MiB of faults in another cgroup take {caller['ms']} ms, high events "
            f"of the caller {caller['writer_events_high']}",
        ),
        (
            "loop worker",
            loop["by_kthread"] > 0 and loop["ms"] < 20000,
            f"32 MiB through a loop device take {loop['ms']} ms, high_work runs "
            f"{loop['runs']}",
        ),
        (
            SELF,
            all(x["runs"] > 0 and x["zswpout"] > 0 for x in zswap) and own == 0,
            f"high_work ran {runs} times with incompressible data in zswap and "
            f"queued itself {own} times",
        ),
    ]


def controls(t: dict[str, dict[str, int]]) -> list[tuple[str, bool, str]]:
    local, limit = t["local"], t["max"]
    return [
        (
            "own charge",
            local["events_high"] > 0 and local["current_kb"] <= local["high_kb"] + MB,
            f"the task of the cgroup stays at {local['current_kb']} KiB with "
            f"memory.high at {local['high_kb']} KiB",
        ),
        (
            "memory.max",
            limit["events_max"] > 0
            and limit["oom_kill"] == 0
            and limit["current_kb"] <= limit["high_kb"] + MB,
            f"the parent stays at {limit['current_kb']} KiB with memory.max at "
            f"{limit['high_kb']} KiB, max events {limit['events_max']}",
        ),
    ]


def main(argv: list[str]) -> int:
    if len(argv) != 3 or argv[1] not in ("stock", "without", "with", "unguarded"):
        print(__doc__, file=sys.stderr)
        return 2
    kernel, tests = argv[1], load(argv[2])
    wrong = 0
    for name, passed, text in checks(tests):
        want = kernel == "with" or (kernel == "unguarded" and name != SELF)
        if kernel == "unguarded" and name == SELF:
            # Only a self-queue counts as the failure that is wanted here.
            passed = not self_queued(tests)
        note = "" if passed == want else ", which this kernel should not"
        wrong += passed != want
        print(f"{kernel}: {'pass' if passed else 'fail'}  {name}: {text}{note}")
    for name, passed, text in controls(tests):
        wrong += not passed
        print(f"{kernel}: {'pass' if passed else 'fail'}  control {name}: {text}")
    if wrong:
        print(f"FAIL: {wrong} lines are not what {kernel} has to give", file=sys.stderr)
        return 1
    print(f"ok: {kernel} gives what it has to give")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
