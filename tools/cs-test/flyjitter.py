"""The fly command's steps along the flight, per update and per Present (fly-jitter.md; configs/flyjitter.toml, CS_STALL_PROBE=1).

Usage: flyjitter.py <run folder> [<run folder> ...] [--segment fly] [--skip 3] [--gap-ms 100] [--verbose N]

The segment runs from the update marked --segment to the next marked update, less its first --skip seconds (the flight's start).

Per update, at each hop that carries positions (stall-hops.csv: capture, camera_out, draw_in, update_end, ...; the first row of each
hop per update), it reads the player's data.location (loc), character controller (cc) and the world camera (cam). Per Present
(stall-renders.csv, native) it reads the drawn camera eye (cam_*). For each series it projects each step on the flight's direction
(the displacement over five samples each side) and prints:
- step: the median step and the median speed (step over the time between samples), units and units/s;
- back: steps backwards of more than BACK units (the jitter), and their share;
- still: steps under a tenth of the local speed's distance (a repeat);
- uneven: the mean of |step - v dt| / (v dt), v the local speed (0 is even, a 0/2 alternation reads about 1);
- worst: the most negative step.
A leg's corner turns the direction: the steps within a few samples of one are left out (direction change over TURN).
"""
import argparse
import csv
import math
import statistics
from collections import defaultdict
from pathlib import Path

BACK = 1.0  # units against the flight: smaller backward steps are noise
TURN = 0.98  # cosine between the direction five samples back and five ahead: below it, a corner
GAP_NS = 100_000_000  # a longer interval between samples is left out (a hitch); --gap-ms sets it


def segment_bounds(run, mark):
    start = end = None
    with open(run / "stall-updates.csv", newline="", encoding="utf-8") as f:
        for row in csv.DictReader(f):
            m = row.get("mark", "")
            t = int(row["end_ns"])
            if start is None and mark in m.split():
                start = t
            elif start is not None and m:
                end = t
                break
    return start, end


def directions(points):
    out = []
    for i in range(len(points)):
        a, b = points[max(0, i - 5)], points[min(len(points) - 1, i + 5)]
        d = (b[0] - a[0], b[1] - a[1])
        n = math.hypot(*d)
        out.append((d[0] / n, d[1] / n) if n > 1.0 else None)
    return out


def score(label, samples):
    """samples: (ns, (x, y, z)) in time order."""
    if len(samples) < 50:
        print(f"  {label:22s} {len(samples)} samples, skipped")
        return None
    pts = [p for _, p in samples]
    dirs = directions(pts)
    steps, speeds, uneven = [], [], []
    for i in range(1, len(samples)):
        dt = samples[i][0] - samples[i - 1][0]
        d, a, b = dirs[i], dirs[max(0, i - 5)], dirs[min(len(dirs) - 1, i + 5)]
        if dt <= 0 or dt > GAP_NS or not d or not a or not b or a[0] * b[0] + a[1] * b[1] < TURN:
            continue
        s = (pts[i][0] - pts[i - 1][0]) * d[0] + (pts[i][1] - pts[i - 1][1]) * d[1]
        lo, hi = max(0, i - 10), min(len(samples) - 1, i + 10)
        span = samples[hi][0] - samples[lo][0]
        v = ((pts[hi][0] - pts[lo][0]) * d[0] + (pts[hi][1] - pts[lo][1]) * d[1]) / (span / 1e9) if span > 0 else 0.0
        steps.append((i, s, dt, v))
        speeds.append(s / (dt / 1e9))
        if v > 100.0:
            uneven.append(abs(s - v * dt / 1e9) / (v * dt / 1e9))
    if not steps:
        print(f"  {label:22s} no moving steps")
        return None
    back = [x for x in steps if x[1] < -BACK]
    still = [x for x in steps if x[3] > 100.0 and abs(x[1]) < 0.1 * x[3] * x[2] / 1e9]
    worst = min(steps, key=lambda x: x[1])
    med = statistics.median(s for _, s, _, _ in steps)
    print(f"  {label:22s} n {len(steps):6d}  step {med:7.1f}  speed {statistics.median(speeds):7.0f}/s  back {len(back):5d} "
          f"({100.0 * len(back) / len(steps):5.1f}%)  still {len(still):5d} ({100.0 * len(still) / len(steps):5.1f}%)  "
          f"uneven {statistics.mean(uneven) if uneven else 0:5.2f}  worst {worst[1]:8.1f}")
    return {"steps": steps, "back": back, "samples": samples}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("runs", nargs="+", type=Path)
    ap.add_argument("--segment", default="fly")
    ap.add_argument("--skip", type=float, default=3.0)
    ap.add_argument("--gap-ms", type=float, default=100.0)
    ap.add_argument("--verbose", type=int, default=0)
    args = ap.parse_args()
    global GAP_NS
    GAP_NS = int(args.gap_ms * 1e6)
    for run in args.runs:
        start, end = segment_bounds(run, args.segment)
        if start is None:
            print(f"{run.name}: no '{args.segment}' mark")
            continue
        start += int(args.skip * 1e9)
        print(f"{run.name}: {((end or 0) - start) / 1e9:.1f} s")
        by_hop = defaultdict(dict)  # hop -> sid or ns -> row
        hops_path = run / "stall-hops.csv"
        if hops_path.exists():
            with open(hops_path, newline="", encoding="utf-8") as f:
                for row in csv.DictReader(f):
                    t = int(row["ns"])
                    if t < start or (end and t > end):
                        continue
                    if row["loc_x"] in ("", "0") and row["cam_x"] in ("", "0"):
                        continue
                    key = int(float(row.get("id") or 0)) or t
                    by_hop[row["hop"]].setdefault(key, (t, row))
        for hop, rows in sorted(by_hop.items()):
            ordered = sorted(rows.values(), key=lambda r: r[0])
            if len(ordered) < 50:
                continue
            for name in ("loc", "cc", "cam"):
                samples = [(t, (float(r[f"{name}_x"]), float(r[f"{name}_y"]), float(r[f"{name}_z"]))) for t, r in ordered]
                if all(p[:2] == (0.0, 0.0) for _, p in samples):
                    continue
                res = score(f"{hop}.{name}", samples)
                if res and args.verbose:
                    for i, s, dt, v in res["back"][: args.verbose]:
                        near = res["steps"]
                        k = next(j for j, x in enumerate(near) if x[0] == i)
                        ctx = ", ".join(f"{x[1]:.1f}" for x in near[max(0, k - 3) : k + 4])
                        print(f"      t {res['samples'][i][0]}: steps {ctx}")
        renders = run / "stall-renders.csv"
        if renders.exists():
            samples, players = [], []
            with open(renders, newline="", encoding="utf-8") as f:
                for row in csv.DictReader(f):
                    t = int(row["present_ns"])
                    if t < start or (end and t > end):
                        continue
                    if row.get("cam_x"):
                        samples.append((t, (float(row["cam_x"]), float(row["cam_y"]), float(row["cam_z"]))))
                    if row.get("player_x"):
                        players.append((t, (float(row["player_x"]), float(row["player_y"]), float(row["player_z"]))))
            res = score("present.drawn_eye", samples)
            if res and args.verbose:
                for i, s, dt, v in res["back"][: args.verbose]:
                    near = res["steps"]
                    k = next(j for j, x in enumerate(near) if x[0] == i)
                    print(f"      t {samples[i][0]}: steps {', '.join(f'{x[1]:.1f}' for x in near[max(0, k - 3) : k + 4])}")
            score("present.player_row", players)


if __name__ == "__main__":
    main()
