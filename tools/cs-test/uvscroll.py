"""How evenly a scrolling texture moves across renders, from stall-texture.csv (CS_STALL_PROBE=1, tt-riverwood).

Usage: uvscroll.py <run folder> [<run folder> ...]

Each row is one render's draw of the watched texcoord entry (DCLF's texture transforms): the drawn offset (u, v), the newest read's,
whether the render lerped a pair (blend) and the pair's times. Per run, over the rows of the longest-watched entry:
- unblended: renders that drew the newest read although the clock was running (blend 0 after the entry's first pair), in percent;
- uneven: the mean of |d - r dt| / (r dt) over renders, d the drawn offset's change since the last render (whole units of a loop back
  removed), dt the time between renders and r the median rate over the 11 renders around. 0 is even motion; a value drawn a step early
  and held reads high;
- jumps: renders whose pair was too far apart to lerp (any entry), in percent.
"""
import csv
import statistics
import sys
from pathlib import Path


def analyse(run):
    rows = list(csv.DictReader(open(Path(run) / "stall-texture.csv", newline="", encoding="utf-8")))
    if not rows:
        print(f"{Path(run).name}: no rows")
        return
    counts = {}
    for r in rows:
        counts[r["key"]] = counts.get(r["key"], 0) + 1
    key = max(counts, key=counts.get)
    rows = [r for r in rows if r["key"] == key]
    first = next((i for i, r in enumerate(rows) if r["blend"] == "1"), len(rows))
    rows = rows[first:]
    unblended = sum(r["blend"] == "0" for r in rows)
    jumps = sum(int(r["jumps"]) > 0 for r in rows)
    # The component that moves most.
    comp = max(("u", "v"), key=lambda c: abs(float(rows[-1][c]) - float(rows[0][c])) if rows else 0)
    steps = []
    for a, b in zip(rows, rows[1:]):
        dt = (int(b["ns"]) - int(a["ns"])) / 1e9
        d = float(b[comp]) - float(a[comp])
        d -= round(d)
        if 0 < dt < 0.1:
            steps.append((dt, d))
    rates = [d / dt for dt, d in steps]
    errors = []
    for i, (dt, d) in enumerate(steps):
        window = rates[max(0, i - 5): i + 6]
        r = statistics.median(window)
        if abs(r) * dt > 1e-6:
            errors.append(abs(d - r * dt) / abs(r * dt))
    n = len(rows)
    print(f"{Path(run).name}: entry {key}, {n} renders on {comp}, unblended {100 * unblended / max(1, n):.1f}%, "
          f"uneven {statistics.fmean(errors) if errors else float('nan'):.3f}, jumps {100 * jumps / max(1, n):.1f}%")


if __name__ == "__main__":
    for run in sys.argv[1:]:
        analyse(run)
