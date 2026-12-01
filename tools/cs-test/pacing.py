"""Present pacing of a run, per test segment (frame-timing.md): python pacing.py <run folder>... [--json out.json]

Reads presents.csv (run.presents: every present from the console PresentMon) and CommunityShaders.log. The run is split at
each [TEST] mark: a segment runs from its mark to the next mark (or to the next load or the run's end). Per segment it prints,
for the present-to-present interval (MsBetweenPresents) and the display interval (MsBetweenDisplayChange, frames that reached
the display):
- the count, the rate, the median, p99, p99.9 and max in ms;
- excursions: intervals over 1.5x and over 2x the segment's median, and over 50 ms, with their counts a minute;
- the performance overlay's own readings logged inside the segment ([Pacing] lines: its average and 1% low frame rates and p99),
  and the [Perf] line's game updates a second, to set beside the ground truth.
"""

import argparse
import csv
import datetime as dt
import json
import re
import statistics
import sys
from pathlib import Path

LOG_TIME = re.compile(r"^\[(\d+):(\d+):(\d+)\.(\d+)\]")
MARK = re.compile(r"\[TEST\] step \d+ at frame \d+: mark (\S+)")
LOAD = re.compile(r"\[TEST\] (?:world-ready|loading)")
PACING = re.compile(r"\[Pacing\] (.*)$")
PERF = re.compile(r"\[Perf\] rendered ([0-9.]+) fps \| game ([0-9.]+) updates/s")


def log_events(log, day):
    """[(datetime, kind, text)] from the log: marks, the overlay's [Pacing] lines and the [Perf] update rates."""
    events = []
    for line in log.read_text(encoding="utf-8", errors="replace").splitlines():
        t = LOG_TIME.match(line)
        if not t:
            continue
        h, m, s, ms = (int(x) for x in t.groups())
        when = dt.datetime.combine(day, dt.time(h, m, s, ms * 1000))
        if mark := MARK.search(line):
            events.append((when, "mark", mark.group(1)))
        elif pacing := PACING.search(line):
            events.append((when, "pacing", pacing.group(1)))
        elif perf := PERF.search(line):
            events.append((when, "perf", f"rendered {perf.group(1)} | game {perf.group(2)} updates/s"))
    return events


def read_presents(path):
    """[(datetime of the present's CPU start, ms between presents, ms between display changes or None)] for the swap chain with
    the most presents, in PresentMon's clock (its date and time column, which is not the log's local time: see align)."""
    rows = {}
    with open(path, encoding="utf-8-sig", errors="replace", newline="") as f:
        for row in csv.DictReader(f):
            stamp = row.get("CPUStartDateTime") or row.get("TimeInDateTime")
            if not stamp:
                continue
            date, clock = stamp.split(" ")
            hms, frac = clock.split(".")
            h, m, sec = hms.split(":")
            year, month, day = (int(x) for x in date.split("-"))  # PresentMon writes 2026-12-1: no zero padding
            when = dt.datetime(year, month, day, int(h), int(m), int(sec)) + dt.timedelta(microseconds=int(frac[:6].ljust(6, "0")))

            def num(key):
                try:
                    return float(row[key])
                except (KeyError, TypeError, ValueError):
                    return None
            rows.setdefault(row.get("SwapChainAddress"), []).append((when, num("MsBetweenPresents"), num("MsBetweenDisplayChange")))
    if not rows:
        return []
    return max(rows.values(), key=len)


def align(presents, log):
    """PresentMon 2.4.1's date and time column is shifted from local time by a whole time zone offset (seen: local minus 5 h
    in EST, so not UTC either). Returns the shift, in half hours, that puts the presents inside the log's time span."""
    times = []
    for line in log.read_text(encoding="utf-8", errors="replace").splitlines():
        t = LOG_TIME.match(line)
        if t:
            h, m, s, ms = (int(x) for x in t.groups())
            times.append(dt.datetime.combine(presents[0][0].date(), dt.time(h, m, s, ms * 1000)))
    if not times:
        return dt.timedelta(0)
    first, last = min(times), max(times)
    best, best_in = dt.timedelta(0), -1
    for k in range(-56, 57):
        shift = dt.timedelta(minutes=30 * k)
        n = sum(1 for p in presents[:: max(1, len(presents) // 200)] if first <= p[0] + shift <= last)
        if n > best_in:
            best, best_in = shift, n
    return best


def stats(values, seconds):
    values = [v for v in values if v is not None and v > 0]
    if len(values) < 10:
        return None
    s = sorted(values)
    med = statistics.median(s)

    def pct(p):
        return s[min(len(s) - 1, int(round((len(s) - 1) * p)))]
    minutes = max(seconds / 60.0, 1e-9)
    over15 = sum(1 for v in s if v > 1.5 * med)
    over2 = sum(1 for v in s if v > 2.0 * med)
    over50 = sum(1 for v in s if v > 50.0)
    return {"n": len(s), "rate": len(s) / seconds if seconds > 0 else 0.0, "median": med, "p99": pct(0.99), "p999": pct(0.999),
            "max": s[-1], "over1_5x": over15, "over2x": over2, "over50ms": over50, "over1_5x_per_min": over15 / minutes,
            "over2x_per_min": over2 / minutes}


def fmt(name, st):
    if not st:
        return f"    {name:8} (too few)"
    return (f"    {name:8} n {st['n']:6}  {st['rate']:6.1f}/s  median {st['median']:6.2f}  p99 {st['p99']:6.2f}  p99.9 {st['p999']:6.2f}"
            f"  max {st['max']:7.2f} ms  >1.5x {st['over1_5x']:4} ({st['over1_5x_per_min']:5.1f}/min)  >2x {st['over2x']:4}"
            f" ({st['over2x_per_min']:5.1f}/min)  >50ms {st['over50ms']}")


def report(folder):
    folder = Path(folder)
    log = folder / "CommunityShaders.log"
    pres = folder / "presents.csv"
    if not pres.exists():
        print(f"{folder.name}: no presents.csv (run with --set run.presents=true)")
        return None
    presents = read_presents(pres)
    if not presents:
        print(f"{folder.name}: presents.csv has no presents")
        return None
    if log.exists():
        shift = align(presents, log)
        presents = [(t + shift, a, b) for t, a, b in presents]
    events = log_events(log, presents[0][0].date()) if log.exists() else []
    marks = [(t, text) for t, kind, text in events if kind == "mark"]
    bounds = [(presents[0][0], "(start)")] + marks + [(presents[-1][0], "(end)")]
    out = {"run": folder.name, "segments": []}
    print(folder.name)
    for (t0, name), (t1, _) in zip(bounds, bounds[1:]):
        # The first and last second of a segment carry the step that ended the previous one.
        inside = [p for p in presents if t0 + dt.timedelta(seconds=1) <= p[0] < t1 - dt.timedelta(seconds=0.5)]
        seconds = (t1 - t0).total_seconds() - 1.5
        if len(inside) < 10 or seconds <= 0:
            continue
        seg = {"name": name, "seconds": seconds, "present": stats([p[1] for p in inside], seconds),
               "display": stats([p[2] for p in inside], seconds),
               "overlay": [text for t, kind, text in events if kind == "pacing" and t0 <= t < t1],
               "perf": [text for t, kind, text in events if kind == "perf" and t0 <= t < t1]}
        out["segments"].append(seg)
        print(f"  {name} ({seconds:.0f} s)")
        print(fmt("present", seg["present"]))
        print(fmt("display", seg["display"]))
        for text in seg["overlay"]:
            print(f"    overlay  {text}")
        for text in seg["perf"]:
            print(f"    hook     {text}")
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("runs", nargs="+")
    ap.add_argument("--json")
    args = ap.parse_args()
    results = [r for r in (report(f) for f in args.runs) if r]
    if args.json:
        Path(args.json).write_text(json.dumps(results, indent=1), encoding="utf-8")
    return 0 if results else 1


if __name__ == "__main__":
    sys.exit(main())
