#!/usr/bin/env python3
"""Tables for one scheduler measurement.

A cell is the median 99th percentile of frame time in ms, and in brackets the
median count of frames in 1000 that took longer than 16.7 ms. A star means the
exact rank-sum test against the fair class with BORE has p below 0.01 and the
medians differ by more than 5 percent. A missing job is empty.
"""
import math; import statistics; import sys; from collections import Counter; from pathlib import Path; ITEMS = ("bore", "fair", "lavd", "bpfland", "p2dq")
NAMES = {"bore": "Fair class with BORE", "fair": "Fair class without BORE",
         "lavd": "scx_lavd", "bpfland": "scx_bpfland", "p2dq": "scx_p2dq"}
LOADS = ("none", "hogs2", "hogs4", "hogs8", "compilers")
LOAD_NAME = {"none": "none", "hogs2": "two busy loops", "hogs4": "four busy loops",
             "hogs8": "eight busy loops", "compilers": "eight compilers"}
PLACES = ("shared", "own", "weight5")
PLACE_NAME = {"shared": "One cgroup", "own": "Separate cgroups, equal weight",
              "weight5": "Load group of weight 5"}
SURV = ("scx_lavd", "scx_bpfland", "scx_p2dq", "scx_rusty")
def places_for(load):
    if load == "none":
        return ("shared",)
    if load in ("hogs2", "hogs4"):
        return ("shared", "own")
    return PLACES
def fields(line):
    return dict(tok.split("=", 1) for tok in line.split() if "=" in tok)
def num(value):
    try:
        return float(value)
    except (TypeError, ValueError):
        return None
def rank_p(left, right):
    """Two-sided p of the exact rank-sum test. Tied values share a rank."""; values = sorted(left + right); rank = {v: 2 * values.index(v) + values.count(v) + 1 for v in values}
    ways = [Counter() for _ in range(len(left) + 1)]; ways[0][0] = 1
    for value in values:
        for chosen in reversed(range(len(left))):
            for total, count in list(ways[chosen].items()):
                ways[chosen + 1][total + rank[value]] += count
    seen = sum(rank[value] for value in left); total_ways = sum(ways[-1].values()) or 1
    low = sum(c for total, c in ways[-1].items() if total <= seen); high = sum(c for total, c in ways[-1].items() if total >= seen); return min(1.0, 2 * min(low, high) / total_ways)
def apart(base, other):
    return other != 0 if base == 0 else abs(other - base) > 0.05 * abs(base)
def starred(base, other):
    return bool(base and other) and rank_p(base, other) < 0.01 and apart(
        statistics.median(base), statistics.median(other))
def fmt_ms(us):
    return "%.1f" % (us / 1000.0)
def fmt_late(value):
    return str(int(round(value))) if abs(value - round(value)) < 1e-6 else "%.1f" % value
def fmt_wait(us):
    if us is None:
        return ""
    if us >= 1000000:
        return "%.1f s" % (us / 1e6)
    if us >= 1000:
        return "%.1f ms" % (us / 1000.0)
    return "%d us" % int(round(us))
def fresh():
    return {"versions": [], "kernels": [], "done": {}, "survive": False, "samples": {},
            "fails": [], "slow": [], "notes": [], "killed": [], "extra": [],
            "ok": {s: 0 for s in SURV}, "tried": {s: 0 for s in SURV},
            "why": {s: [] for s in SURV}, "ping": {}, "sw_ok": 0, "sw_n": 0}
def why(state, sched, reason):
    text = (reason or "").replace("_", " ")
    if sched in state["why"] and text and text != "-" and text not in state["why"][sched]:
        state["why"][sched].append(text)
def plain(reason):
    text = (reason or "left").replace("_", " "); return text if text != "-" else "left"
def ingest(text, state):
    kind = load = ""; runs = done = 0; desks, loads, pings, switches = [], [], [], []
    for raw in text.splitlines():
        line = raw.strip("\r")
        if line.startswith("SCHEDTEST RELEASE "):
            got = fields(line); version = got.get("scx", "").replace("_", " "); kernel = got.get("kernel", "")
            if version and version not in state["versions"]:
                state["versions"].append(version)
            if kernel and kernel not in state["kernels"]:
                state["kernels"].append(kernel)
        elif line.startswith("SCHEDTEST SETUP "):
            got = fields(line); kind, load = got.get("mode", kind), got.get("load", load); runs = int(got["runs"]) if got.get("runs", "").isdigit() else runs
        elif line.startswith("SCHEDTEST ABORT "):
            state["notes"].append(line.split(" ", 2)[2])
        elif line.startswith("SCHEDTEST HANG "):
            state["notes"].append(line)
        elif line.startswith("SCHEDTEST KILLED "):
            state["killed"].append(fields(line).get("item", "?"))
        elif line.startswith("SCHEDTEST DESK "):
            desks.append(fields(line))
        elif line.startswith("SCHEDTEST LOAD "):
            loads.append(fields(line))
        elif line.startswith("SCHEDTEST PING "):
            pings.append(fields(line))
        elif line.startswith("SCHEDTEST SWITCH "):
            switches.append(fields(line))
        elif line.startswith("SCHEDTEST DONE "):
            done, kind = 1, "frames"
        elif line.startswith("SCHEDTEST SURVIVE DONE"):
            done, kind = 1, "survive"
    if kind == "frames" and done and load:
        state["done"][load] = runs
        for got in desks:
            if got.get("final") != "1":
                continue
            p99 = num(got.get("frame_us_p99"))
            if got.get("ok") == "1" and p99 is not None and num(got.get("late_per_1000")) is not None:
                state["samples"].setdefault((got.get("load"), got.get("place"), got.get("item")), []).append(
                    (p99, num(got.get("late_per_1000"))))
            else:
                state["fails"].append(got)
            if p99 is not None and p99 > 100000:
                state["slow"].append(got)
    elif kind == "frames" and not done:
        state["notes"].append("frames for %s did not finish" % LOAD_NAME.get(load, load or "?"))
    elif kind == "survive" and done:
        state["survive"] = True
        for got in loads:
            sched = got.get("sched", "")
            if sched not in state["tried"]:
                continue
            state["tried"][sched] += 1; state["ok"][sched] += got.get("ok") == "1"
            if got.get("ok") != "1":
                why(state, sched, got.get("reason")); state["extra"].append("- %s load %s: %s" % (sched, got.get("n", "?"), plain(got.get("reason"))))
        for got in pings:
            sched = got.get("sched", "")
            if sched not in state["tried"]:
                continue
            state["ping"][sched] = num(got.get("max_late_us"))
            if got.get("ok") != "1":
                why(state, sched, got.get("reason")); state["extra"].append("- %s pinned wait: %s" % (sched, plain(got.get("reason"))))
        for got in switches:
            state["sw_n"] += 1; state["sw_ok"] += got.get("ok") == "1"
            if got.get("ok") != "1":
                why(state, got.get("to", ""), got.get("reason")); state["extra"].append("- change %s to %s: %s" % (got.get("n", "?"), got.get("to", "?"), plain(got.get("reason"))))
    elif kind == "survive":
        state["notes"].append("survival measurement did not finish")
def drop_short(state):
    for load, runs in list(state["done"].items()):
        short = runs < 1
        for place in places_for(load):
            for item in ITEMS:
                got = len(state["samples"].get((load, place, item), ()))
                got += sum(1 for row in state["fails"]
                           if (row.get("load"), row.get("place"), row.get("item")) == (load, place, item))
                short = short or got < runs
        if not short:
            continue
        state["notes"].append("frames for %s stopped short" % LOAD_NAME[load]); del state["done"][load]; state["samples"] = {k: v for k, v in state["samples"].items() if k[0] != load}
        state["fails"] = [row for row in state["fails"] if row.get("load") != load]; state["slow"] = [row for row in state["slow"] if row.get("load") != load]
def problems(state):
    bad = list(state["notes"])
    if len(state["versions"]) != 1:
        bad.append("scx-scheds version was not recorded once")
    if len(state["kernels"]) != 1:
        bad.append("kernel version was not recorded once")
    if not state["survive"]:
        bad.append("survival measurement is missing")
    else:
        for sched in SURV:
            if state["tried"][sched] < 10:
                bad.append("%s loaded %d times" % (sched, state["tried"][sched]))
            if sched not in state["ping"]:
                bad.append("%s has no pinned-thread wait" % sched)
        if state["sw_n"] < 12:
            bad.append("%d scheduler changes" % state["sw_n"])
    for load in LOADS:
        if load not in state["done"]:
            bad.append("missing frames for %s" % LOAD_NAME[load]); continue
        for place in places_for(load):
            if not state["samples"].get((load, place, "bore")):
                bad.append("no fair-class sample for %s, %s" % (LOAD_NAME[load], PLACE_NAME[place]))
    return bad
def cell(state, load, place, item):
    if load not in state["done"]:
        return ""
    sample = state["samples"].get((load, place, item))
    if not sample:
        return ""
    frames = [frame for frame, _late in sample]; text = "%s (%s)" % (fmt_ms(statistics.median(frames)), fmt_late(statistics.median([row[1] for row in sample])))
    base = [frame for frame, _late in state["samples"].get((load, place, "bore"), ())]
    if item != "bore" and starred(base, frames):
        text += "*"
    return text
def render(state):
    version = state["versions"][0] if state["versions"] else "scx-scheds (version missing)"; kernel = ", kernel " + state["kernels"][0] if len(state["kernels"]) == 1 else ""
    lines = ["# " + version + kernel, "", "## Survival", ""]
    if state["survive"]:
        lines += ["| Scheduler | Loaded | Longest wait on CPU 0 | Unload reason |", "| --- | --- | --- | --- |"]
        for sched in SURV:
            lines.append("| %s | %d/%d | %s | %s |" % (
                sched, state["ok"][sched], state["tried"][sched], fmt_wait(state["ping"].get(sched)),
                "; ".join(state["why"][sched]) or "-"))
        lines += ["", "%d of %d changes stayed loaded." % (state["sw_ok"], state["sw_n"]), ""]
    else:
        lines += ["The survival measurement did not finish.", ""]
    head = "| Load | " + " | ".join(NAMES[item] for item in ITEMS) + " |"; rule = "| --- | " + " | ".join("---" for _ in ITEMS) + " |"
    for place in PLACES:
        lines += ["## " + PLACE_NAME[place], "", head, rule]
        for load in LOADS:
            if place not in places_for(load):
                continue
            lines.append("| %s | %s |" % (LOAD_NAME[load], " | ".join(cell(state, load, place, item) for item in ITEMS)))
        lines.append("")
    lines += ["## Above 100 ms", ""]; slow = sorted(state["slow"], key=lambda row: num(row.get("frame_us_p99")) or 0, reverse=True)
    lines += ["- %s, %s, %s rep %s: %s ms" % (
        LOAD_NAME.get(row.get("load"), "?"), PLACE_NAME.get(row.get("place"), "?"),
        NAMES.get(row.get("item"), "?"), row.get("rep", "?"), fmt_ms(num(row.get("frame_us_p99"))))
              for row in slow] or ["none"]
    lines += ["", "## Failed runs", ""]; failed = []
    for row in state["fails"]:
        reason = row.get("reason", "?"); disable = row.get("disable", "-").replace("_", " ")
        if disable and disable != "-":
            reason += " (" + disable + ")"
        failed.append("- %s, %s, %s rep %s: %s" % (
            LOAD_NAME.get(row.get("load"), "?"), PLACE_NAME.get(row.get("place"), "?"),
            NAMES.get(row.get("item"), "?"), row.get("rep", "?"), reason))
    failed += ["- scheduler killed during the run: %s" % NAMES.get(item, item) for item in state["killed"]]; failed += state["extra"]; lines += failed or ["none"]; bad = problems(state)
    if bad:
        lines += ["", "## Not measured", ""] + ["- " + item for item in bad]
    return "\n".join(lines) + "\n", bad
def load_state(path):
    root = Path(path); files = [root] if root.is_file() else sorted(root.rglob("*.log")); state = fresh()
    for item in files:
        ingest(item.read_text(encoding="utf-8", errors="replace"), state)
    drop_short(state); return state
def selftest():
    import tempfile
    if abs(rank_p([100 + i for i in range(7)], [200 + i for i in range(7)]) - 2 / math.comb(14, 7)) > 1e-12:
        return "rank p"
    if rank_p([1, 1, 1, 1], [1, 1, 1, 1]) != 1 or abs(rank_p(list(range(8)), list(range(100, 108))) - 2 / math.comb(16, 8)) > 1e-12:
        return "ties or n=8"
    if apart(100, 105) or not apart(100, 106) or not apart(0, 1) or apart(0, 0):
        return "five percent"
    if not starred([10000] * 8, [10600] * 8) or starred([10000] * 8, [10400] * 8) or starred([4000], [9000]):
        return "star"
    body = ["SCHEDTEST RELEASE scx=scx-scheds_9.9.9-1 kernel=7.3.11\n", "SCHEDTEST SETUP mode=frames load=none runs=1\n"]
    for item, p99 in (("bore", 4000), ("fair", 4100), ("lavd", 9000), ("bpfland", 4200), ("p2dq", 4300)):
        body.append("SCHEDTEST DESK final=1 load=none place=shared item=%s rep=0 ok=1 reason=- frame_us_p99=%s late_per_1000=0 disable=-\n" % (item, p99))
    body.append("SCHEDTEST KILLED item=lavd\nSCHEDTEST DONE load=none\n")
    short = "SCHEDTEST SETUP mode=frames load=hogs8 runs=1\nSCHEDTEST DESK final=1 load=hogs8 place=shared item=bore rep=0 ok=1 reason=- frame_us_p99=200000 late_per_1000=1\n"
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp); (root / "none.log").write_text("".join(body), encoding="utf-8"); (root / "short.log").write_text(short, encoding="utf-8"); text, bad = render(load_state(root))
        if "9.0 (0) |" not in text or "9.0 (0)*" in text or "200.0" in text:
            return "cell\n" + text
        if "scheduler killed during the run: scx_lavd" not in text or "scx-scheds 9.9.9-1" not in text:
            return "kill or title"
        if not any("did not finish" in item for item in bad):
            return "unfinished"
    print("selftest ok"); return ""
def main():
    if len(sys.argv) == 2 and sys.argv[1] == "selftest":
        failed = selftest()
        if failed:
            print(failed, file=sys.stderr); return 1
        return 0
    if len(sys.argv) == 3 and sys.argv[1] == "summary":
        text, bad = render(load_state(sys.argv[2])); sys.stdout.write(text); return 1 if bad else 0
    print("usage: report.py selftest | summary DIR", file=sys.stderr); return 2
if __name__ == "__main__":
    sys.exit(main())
