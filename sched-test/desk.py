#!/usr/bin/env python3
"""Medians and the exact rank-sum test for the desktop scheduler runs.

A difference counts when the two-sided exact rank-sum p is below 0.01 and
the medians differ by more than 5 percent of the baseline. ship2 is the
same settings as ship. When that pair counts, the job is too noisy to
claim any other difference of that measure.

  desk.py selftest
  desk.py report RUN [RUN]
"""

import math
import statistics
import sys
from collections import Counter
from pathlib import Path

ITEMS = [
    "eevdf",
    "eevdf400",
    "bore",
    "ship",
    "ship2",
    "inside",
    "across",
    "nocredit",
    "noinherit",
    "nopenalty",
    "noprotect",
    "lazy",
    "lavd",
    "bpfland",
    "p2dq",
]
LOADS = ["alone", "build", "hogs", "messaging"]
PLACES = ["flat", "grouped"]
MEASURES = ["wake_us_p99", "frame_us_p99", "late_per_1000", "throughput"]
LOWER = {
    "wake_us_p99": True,
    "frame_us_p99": True,
    "late_per_1000": True,
    "throughput": False,
}
# bore, migration_cost_ns, preempt, ops. ops is "-" when no external scheduler.
SPEC = {
    "eevdf": ("0", "500000", "full", "-"),
    "eevdf400": ("0", "400000", "full", "-"),
    "bore": ("1", "500000", "full", "-"),
    "ship": ("1", "400000", "full", "-"),
    "ship2": ("1", "400000", "full", "-"),
    "inside": ("1", "400000", "full", "-"),
    "across": ("1", "400000", "full", "-"),
    "nocredit": ("1", "400000", "full", "-"),
    "noinherit": ("1", "400000", "full", "-"),
    "nopenalty": ("1", "400000", "full", "-"),
    "noprotect": ("1", "400000", "full", "-"),
    "lazy": ("1", "400000", "lazy", "-"),
    "lavd": ("1", "400000", "full", "lavd"),
    "bpfland": ("1", "400000", "full", "bpfland"),
    "p2dq": ("1", "400000", "full", "p2dq"),
}
FRAME_ORDER = ["late_per_1000", "frame_us_p99", "wake_us_p99"]


def rank_p(a, b):
    """Two-sided p of the exact rank sum test; equal values share their rank."""
    values = sorted(a + b)
    # Twice the rank is a whole number.
    rank = {v: 2 * values.index(v) + values.count(v) + 1 for v in values}
    ways = [Counter() for _ in range(len(a) + 1)]
    ways[0][0] = 1
    for v in values:
        for chosen in reversed(range(len(a))):
            for total, count in ways[chosen].items():
                ways[chosen + 1][total + rank[v]] += count
    seen = sum(rank[v] for v in a)
    low = sum(count for total, count in ways[-1].items() if total <= seen)
    high = sum(count for total, count in ways[-1].items() if total >= seen)
    return min(1.0, 2 * min(low, high) / sum(ways[-1].values()))


def apart(baseline, other):
    """True when the medians differ by more than 5 percent of the baseline."""
    if baseline == 0:
        return other != 0
    return abs(other - baseline) > 0.05 * abs(baseline)


def counts(baseline, other):
    if len(baseline) < 1 or len(other) < 1:
        return False, 1.0
    p = rank_p(baseline, other)
    med_b = statistics.median(baseline)
    med_o = statistics.median(other)
    return p < 0.01 and apart(med_b, med_o), p


def fields(line):
    out = {}
    for tok in line.split():
        if "=" in tok:
            key, value = tok.split("=", 1)
            out[key] = value
    return out


def num(value):
    try:
        return float(value)
    except (TypeError, ValueError):
        return None


class Job:
    def __init__(self):
        self.reps = 8
        self.steps = ""
        self.setup = {}
        self.samples = {item: {m: [] for m in MEASURES} for item in ITEMS}
        self.kept_steal = []
        self.repeats = 0
        self.reclaims = 0
        self.failed = []
        self.probes = []

    def add_desk(self, got):
        item = got.get("item", "")
        if item not in SPEC:
            return
        if got.get("ok") != "1":
            self.failed.append(got)
            return
        bore, mig, pre, ops = SPEC[item]
        got_ops = got.get("ops", "")
        if ops == "-":
            ops_ok = got_ops in ("-", "")
        else:
            ops_ok = ops in got_ops
        if (
            got.get("bore") != bore
            or got.get("mig") != mig
            or got.get("preempt") != pre
            or not ops_ok
        ):
            got["reason"] = "readback"
            self.failed.append(got)
            return
        steal = num(got.get("steal_pct"))
        if steal is None or steal > 2:
            got["reason"] = "steal"
            self.failed.append(got)
            return
        values = {}
        for measure in MEASURES:
            if measure == "throughput" and got.get("load") == "alone":
                continue
            value = num(got.get(measure))
            if value is None:
                got["reason"] = "missing-" + measure
                self.failed.append(got)
                return
            values[measure] = value
        for measure, value in values.items():
            self.samples[item][measure].append(value)
        self.kept_steal.append(steal)


def load_jobs(path):
    jobs = {}
    root = Path(path)
    files = [root] if root.is_file() else sorted(root.rglob("*.log"))
    for item in files:
        text = item.read_text(encoding="utf-8", errors="replace").splitlines()
        current = None
        for line in text:
            line = line.strip("\r")
            if line.startswith("SCHEDTEST SETUP "):
                got = fields(line)
                key = (got.get("place", ""), got.get("load", ""))
                current = jobs.setdefault(key, Job())
                current.setup = got
                if got.get("reps", "").isdigit():
                    current.reps = int(got["reps"])
                current.steps = got.get("steps", "")
            elif line.startswith("SCHEDTEST DESK ") and current is not None:
                current.add_desk(fields(line))
            elif line.startswith("SCHEDTEST STEAL ") and current is not None:
                if "action=repeat" in line:
                    current.repeats += 1
            elif line.startswith("SCHEDTEST RECLAIM ") and current is not None:
                if "action=repeat" in line:
                    current.reclaims += 1
            elif line.startswith("SCHEDTEST PROBE ") and current is not None:
                current.probes.append(fields(line))
            elif line.startswith("SCHEDTEST CAL "):
                jobs.setdefault(("cal", "cal"), Job()).probes.append(fields(line))
    return jobs


def cell_median(values):
    if not values:
        return None
    return statistics.median(values)


def fmt_measure(measure, value):
    if value is None:
        return "fail"
    if measure in ("wake_us_p99", "frame_us_p99"):
        return "%.0f" % value
    if measure == "late_per_1000":
        return "%.2f" % value
    return "%.4g" % value


def enough(job, item, measure):
    if job is None:
        return False
    return len(job.samples[item][measure]) >= job.reps


def pair_result(job, item, baseline, measure):
    """Whether item differs from baseline in this job. Positive change is higher."""
    if not enough(job, item, measure) or not enough(job, baseline, measure):
        return None
    sample = job.samples[item][measure]
    base = job.samples[baseline][measure]
    med_s = statistics.median(sample)
    med_b = statistics.median(base)
    ok, p = counts(base, sample)
    if med_b == 0:
        change = math.inf if med_s != 0 else 0.0
    else:
        change = (med_s - med_b) / abs(med_b)
    return {
        "counts": ok,
        "p": p,
        "change": change,
        "median": med_s,
        "baseline": med_b,
        "higher": med_s > med_b,
    }


def noisy(job, measure):
    if measure == "throughput" and job is not None and job.setup.get("load") == "alone":
        return False
    result = pair_result(job, "ship2", "ship", measure)
    return bool(result and result["counts"])


def same_steps(jobs):
    found = []
    for jobset in jobs:
        for key, job in jobset.items():
            if key == ("cal", "cal") or not job.steps:
                continue
            found.append(job.steps)
    return len(set(found)) <= 1


def confirmed(jobs, place, load, item, baseline, measure):
    """Same direction in every run, and the control is quiet in every run."""
    if not same_steps(jobs):
        return None
    results = []
    for jobset in jobs:
        job = jobset.get((place, load))
        if job is None or noisy(job, measure):
            return None
        result = pair_result(job, item, baseline, measure)
        if result is None or not result["counts"]:
            return None
        results.append(result)
    if not results:
        return None
    higher = results[0]["higher"]
    if any(result["higher"] != higher for result in results):
        return None
    return results


def table(jobs, place):
    # jobs is a list of job maps, last one is the displayed median.
    shown = jobs[-1]
    print("| load | measure | " + " | ".join(ITEMS) + " |")
    print("| --- | --- | " + " | ".join(["---"] * len(ITEMS)) + " |")
    for load in LOADS:
        for measure in MEASURES:
            cells = []
            for item in ITEMS:
                if measure == "throughput" and load == "alone":
                    cells.append("n/a")
                    continue
                job = shown.get((place, load))
                if job is None or not job.samples[item][measure]:
                    cells.append("fail")
                    continue
                text = fmt_measure(measure, cell_median(job.samples[item][measure]))
                n = len(job.samples[item][measure])
                if job.reps and n < job.reps:
                    text += " n=%d" % n
                if len(jobs) >= 2:
                    earlier = jobs[0].get((place, load))
                    if earlier and earlier.samples[item][measure]:
                        text += " (" + fmt_measure(
                            measure, cell_median(earlier.samples[item][measure])
                        ) + ")"
                    marks = []
                    for baseline, tag in (("ship", "s"), ("eevdf", "e")):
                        if item == baseline:
                            continue
                        result = confirmed(jobs, place, load, item, baseline, measure)
                        if result is None:
                            continue
                        marks.append(tag + ("+" if result[0]["higher"] else "-"))
                    if marks:
                        text += " " + "".join(marks)
                cells.append(text)
            print("| %s | %s | %s |" % (load, measure, " | ".join(cells)))
    print("")


def print_noise(jobs):
    print("Control, ship against ship2:")
    any_noise = False
    for index, jobset in enumerate(jobs, start=1):
        for place in PLACES:
            for load in LOADS:
                job = jobset.get((place, load))
                if job is None:
                    continue
                for measure in MEASURES:
                    if measure == "throughput" and load == "alone":
                        continue
                    result = pair_result(job, "ship2", "ship", measure)
                    if result is None:
                        print(
                            "  run %d %s %s %s: too few samples"
                            % (index, place, load, measure)
                        )
                        continue
                    flag = "NOISE" if result["counts"] else "quiet"
                    if result["counts"]:
                        any_noise = True
                    print(
                        "  run %d %s %s %s: %s p=%.3g change=%+.1f%% medians %s vs %s"
                        % (
                            index,
                            place,
                            load,
                            measure,
                            flag,
                            result["p"],
                            100 * result["change"] if math.isfinite(result["change"]) else float("inf"),
                            fmt_measure(measure, result["median"]),
                            fmt_measure(measure, result["baseline"]),
                        )
                    )
    if not any_noise:
        print("  no control difference counts")
    print("")


def print_steal(jobs):
    print("Steal time:")
    for index, jobset in enumerate(jobs, start=1):
        for place in PLACES:
            for load in LOADS:
                job = jobset.get((place, load))
                if job is None:
                    continue
                worst = max(job.kept_steal) if job.kept_steal else None
                print(
                    "  run %d %s %s: steal repeats %d, reclaim repeats %d, kept max steal %s"
                    % (
                        index,
                        place,
                        load,
                        job.repeats,
                        job.reclaims,
                        ("%.2f%%" % worst) if worst is not None else "none",
                    )
                )
    print("")


def print_pairs(jobs):
    pairs = [
        ("ship", "eevdf"),
        ("bore", "eevdf"),
        ("eevdf400", "eevdf"),
        ("lazy", "ship"),
        ("lavd", "ship"),
        ("bpfland", "ship"),
        ("p2dq", "ship"),
    ]
    print("Comparisons (change is the first item relative to the second):")
    for place in PLACES:
        for load in LOADS:
            for item, baseline in pairs:
                for measure in MEASURES:
                    if measure == "throughput" and load == "alone":
                        continue
                    bits = []
                    blocked = False
                    counted = []
                    for index, jobset in enumerate(jobs, start=1):
                        job = jobset.get((place, load))
                        if job is not None and noisy(job, measure):
                            blocked = True
                        result = pair_result(job, item, baseline, measure) if job else None
                        if result is None:
                            bits.append("run%d=missing" % index)
                            counted.append(False)
                        else:
                            change = result["change"]
                            change_s = "%+.1f%%" % (100 * change) if math.isfinite(change) else "inf"
                            bits.append(
                                "run%d p=%.3g %s %s"
                                % (
                                    index,
                                    result["p"],
                                    change_s,
                                    "counts" if result["counts"] else "no",
                                )
                            )
                            counted.append(result["counts"] and result["higher"])
                    both = confirmed(jobs, place, load, item, baseline, measure)
                    if both and len(jobs) >= 2:
                        word = "CONFIRMED " + ("higher" if both[0]["higher"] else "lower")
                    elif both:
                        word = "one run " + ("higher" if both[0]["higher"] else "lower")
                    elif blocked:
                        word = "blocked by noise"
                    else:
                        word = "no"
                    print(
                        "  %s %s %s vs %s %s: %s (%s)"
                        % (place, load, item, baseline, measure, word, "; ".join(bits))
                    )
    print("")


def better_than(jobs, place, load, winner, loser, measure):
    """Winner beats loser on this measure in every run, with a quiet control."""
    lower = LOWER[measure]
    results = confirmed(jobs, place, load, winner, loser, measure)
    if results is None:
        return False
    higher = results[0]["higher"]
    return (not higher) if lower else higher


def measure_noisy(jobs, place, load, measure):
    for jobset in jobs:
        job = jobset.get((place, load))
        if job is not None and noisy(job, measure):
            return True
    return False


def print_choice(jobs):
    print("Choice, frames first (late, frame time, wakeup) and then the load:")
    if len(jobs) < 2:
        print("  waiting for the second run")
        print("")
        return
    for load in ("build", "hogs", "messaging"):
        for place in PLACES:
            if any(measure_noisy(jobs, place, load, measure) for measure in FRAME_ORDER):
                print("  %s %s: too noisy to choose" % (place, load))
                continue
            remain = list(ITEMS)
            for measure in FRAME_ORDER + ["throughput"]:
                if measure == "throughput" and measure_noisy(jobs, place, load, measure):
                    break
                nxt = []
                for item in remain:
                    beaten = False
                    for other in remain:
                        if other != item and better_than(
                            jobs, place, load, other, item, measure
                        ):
                            beaten = True
                            break
                    if not beaten:
                        nxt.append(item)
                remain = nxt
            print("  %s %s: %s" % (place, load, ", ".join(remain) if remain else "none"))
    print("")


def print_failures(jobs):
    print("Runs that are not samples:")
    any_fail = False
    for index, jobset in enumerate(jobs, start=1):
        for key, job in sorted(jobset.items()):
            if key[0] == "cal":
                continue
            for got in job.failed:
                any_fail = True
                print(
                    "  run %d %s %s %s rep=%s reason=%s"
                    % (
                        index,
                        key[0],
                        key[1],
                        got.get("item", "?"),
                        got.get("rep", "?"),
                        got.get("reason", "?"),
                    )
                )
    if not any_fail:
        print("  none")
    print("")


def print_setup(jobs):
    print("Setup:")
    for index, jobset in enumerate(jobs, start=1):
        for key in sorted(jobset):
            job = jobset[key]
            if not job.setup and not job.probes:
                continue
            setup = job.setup
            probe = ""
            for line in job.probes:
                if "frame_us_p50" in line:
                    probe = " probe_p50=%s probe_ok=%s" % (
                        line.get("frame_us_p50", ""),
                        line.get("ok", ""),
                    )
            if key == ("cal", "cal"):
                print("  run %d calibration:%s" % (index, probe))
                continue
            print(
                "  run %d %s %s steps=%s reps=%s autogroup=%s swap_kb=%s msg=%s%s"
                % (
                    index,
                    key[0],
                    key[1],
                    setup.get("steps", ""),
                    setup.get("reps", ""),
                    setup.get("autogroup", ""),
                    setup.get("swap_kb", ""),
                    setup.get("msg", ""),
                    probe,
                )
            )
    print("")


def incomplete(jobs):
    missing = False
    for jobset in jobs:
        for place in PLACES:
            for load in LOADS:
                job = jobset.get((place, load))
                if job is None:
                    print("missing job %s %s" % (place, load), file=sys.stderr)
                    missing = True
                    continue
                for item in ITEMS:
                    for measure in MEASURES:
                        if measure == "throughput" and load == "alone":
                            continue
                        n = len(job.samples[item][measure])
                        if n < job.reps:
                            print(
                                "short %s %s %s %s %d/%d"
                                % (place, load, item, measure, n, job.reps),
                                file=sys.stderr,
                            )
                            missing = True
    return missing


def report(paths):
    jobs = [load_jobs(path) for path in paths]
    print_setup(jobs)
    if not same_steps(jobs):
        print("Frame work differs between jobs. No difference is marked.")
        print("")
    print_steal(jobs)
    print_noise(jobs)
    print("A cell is the later run's median, with the earlier median in parentheses.")
    print("s- and s+ are lower and higher than ship. e- and e+ are the same against eevdf.")
    print("A mark is present when both runs count and ship against ship2 counts for neither.")
    print("")
    for place in PLACES:
        title = "flat, one cgroup" if place == "flat" else "grouped, equal cpu.weight"
        print("Placement %s:" % title)
        print("")
        table(jobs, place)
    print_pairs(jobs)
    print_choice(jobs)
    print_failures(jobs)
    if len(jobs) < 2:
        print("One run only: a difference here is not yet confirmed.")
        print("")
    return 1 if incomplete(jobs) else 0


def parse_selftest():
    import tempfile

    def line(item, wake, frame, late, rate, steal="0.10"):
        bore, mig, pre, ops = SPEC[item]
        return (
            "SCHEDTEST DESK item=%s load=hogs place=flat rep=0 ok=1 reason=- "
            "steal_pct=%s bore=%s mig=%s preempt=%s ops=%s wake_us_p99=%s "
            "frame_us_p99=%s late_per_1000=%s throughput=%s window_s=20 "
            "steps=4400000 major=0 attempt=1"
            % (item, steal, bore, mig, pre, ops, wake, frame, late, rate)
        )

    setup = (
        "SCHEDTEST SETUP campaign=1 load=hogs place=flat steps=4400000 reps=8 "
        "warmup=3 window=20 autogroup=0 swap_kb=0 frame_weight=100 "
        "load_weight=100 llc=0-3 smt=0 cpus=4 warn_ms=0 builders=8 "
        "msg=perf_bench_sched_messaging_-l_10 model=test cgroup=/desk\n"
    )
    body = [setup]
    for i in range(8):
        body.append(line("ship", 100, 3000, 0, 1000 + i) + "\n")
        body.append(line("ship2", 101, 3010, 0, 1000 + i) + "\n")
        body.append(line("eevdf", 400, 9000, 20, 500) + "\n")
        body.append("SCHEDTEST STEAL item=ship load=hogs place=flat rep=%d steal_pct=3.5 action=repeat\n" % i)
        body.append(line("ship", 100, 3000, 0, 1000, steal="3.50").replace("ok=1", "ok=0").replace("reason=-", "reason=steal") + "\n")
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "job.log"
        path.write_text("".join(body), encoding="utf-8")
        jobs = load_jobs(path)
        job = jobs[("flat", "hogs")]
        if len(job.samples["ship"]["wake_us_p99"]) != 8:
            print("kept samples %s" % len(job.samples["ship"]["wake_us_p99"]), file=sys.stderr)
            return 1
        if job.repeats != 8:
            print("repeats %s" % job.repeats, file=sys.stderr)
            return 1
        if not job.failed:
            print("high steal was kept", file=sys.stderr)
            return 1
        result = pair_result(job, "eevdf", "ship", "frame_us_p99")
        if result is None or not result["counts"] or not result["higher"]:
            print("expected eevdf frames worse than ship", file=sys.stderr)
            return 1
        if noisy(job, "frame_us_p99"):
            print("control looked noisy", file=sys.stderr)
            return 1
    return 0


def selftest():
    left = [100 + i for i in range(7)]
    right = [200 + i for i in range(7)]
    p = rank_p(left, right)
    expect = 2 / math.comb(14, 7)
    if abs(p - expect) > 1e-12:
        print("rank p %s want %s" % (p, expect), file=sys.stderr)
        return 1
    if rank_p([1, 1, 1, 1], [1, 1, 1, 1]) != 1:
        print("tied samples are not p=1", file=sys.stderr)
        return 1
    # Eight against eight, completely separated: p = 2 / C(16, 8).
    p8 = rank_p(list(range(8)), list(range(100, 108)))
    if abs(p8 - 2 / math.comb(16, 8)) > 1e-12:
        print("n=8 p %s" % p8, file=sys.stderr)
        return 1
    if apart(100, 105) or not apart(100, 106):
        print("5 percent boundary failed", file=sys.stderr)
        return 1
    if not apart(0, 1) or apart(0, 0):
        print("zero baseline failed", file=sys.stderr)
        return 1
    if parse_selftest():
        return 1
    # Six percent apart, but the runs overlap, so the rank test stays quiet.
    overlap_a = [90, 100, 110, 120, 130, 140, 150]
    overlap_b = [96, 106, 116, 126, 136, 146, 156]
    ok, p = counts(overlap_a, overlap_b)
    if ok or p < 0.01:
        print("overlapping samples counted p=%s" % p, file=sys.stderr)
        return 1
    ok, p = counts(list(range(8)), list(range(100, 108)))
    if not ok:
        print("separated samples did not count p=%s" % p, file=sys.stderr)
        return 1
    print("selftest ok")
    return 0


def main():
    if len(sys.argv) < 2:
        print("usage: desk.py selftest | report RUN [RUN]", file=sys.stderr)
        return 2
    if sys.argv[1] == "selftest":
        return selftest()
    if sys.argv[1] == "report":
        if len(sys.argv) < 3:
            print("usage: desk.py report RUN [RUN]", file=sys.stderr)
            return 2
        return report(sys.argv[2:])
    print("usage: desk.py selftest | report RUN [RUN]", file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main())
