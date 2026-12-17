"""Third person's boom during pans, from the stall probe (configs/pan-orbit.toml).

    python tools/cs-test/boom.py <run folder> [phase]

Per marked phase, the eye's offset from the orbit's pivot in the camera's axes (back, right) and its length, for the game's newest
camera (one row a snapshot) and for the drawn one (one row a render): the mean, the spread and the typical step from row to row.
"world" is the pivot's own horizontal movement. A horizontal pan should change none of them. With a phase name, prints its renders.
"""

import csv
import math
import statistics
import sys
from pathlib import Path


def point(row, name):
    return tuple(float(row[f"{name}_{axis}"]) for axis in "xyz")


def offset(eye, pivot, forward, right):
    d = [e - p for e, p in zip(eye, pivot)]
    along = lambda axis: sum(a * b for a, b in zip(d, axis))
    return -along(forward), along(right), math.sqrt(sum(v * v for v in d))


def summary(values):
    steps = [abs(b - a) for a, b in zip(values, values[1:])] or [0.0]
    return f"{statistics.mean(values):8.2f} ±{(max(values) - min(values)) / 2:6.2f} step {statistics.mean(steps):5.3f} max {max(steps):6.2f}"


def main():
    run = Path(sys.argv[1])
    only = sys.argv[2] if len(sys.argv) > 2 else None
    updates = next(run.rglob("stall-updates.csv"))
    marks = [(int(r["end_ns"]), n) for r in csv.DictReader(open(updates, newline="")) for n in r["mark"].split()]
    rows = [r for r in csv.DictReader(open(next(run.rglob("stall-renders.csv")), newline="")) if r.get("pivot_x") and r.get("cam_x")]
    for (start, name), (end, _) in zip(marks, marks[1:] + [(1 << 63, "")]):
        part = [r for r in rows if start <= int(r["present_ns"]) < end]
        if len(part) < 3 or (only and only != name):
            continue
        game, drawn, pivots, seen = [], [], [], None
        for r in part:
            d = offset(point(r, "cam"), point(r, "pivot"), point_f(r, "drawn", "f"), point_f(r, "drawn", "r"))
            drawn.append(d)
            g = offset(point(r, "eye0"), point(r, "pivot0"), point_f(r, "snap", "f"), point_f(r, "snap", "r"))
            if r["snapshot"] != seen:
                seen = r["snapshot"]
                game.append(g)
                pivots.append(point(r, "pivot0"))
            if only:
                print(r["snapshot"], *(f"{v:9.3f}" for v in (math.degrees(float(r["yaw"])), math.degrees(float(r["drawn_yaw"])), *g, *d, *point(r, "pivot0"))))
        print(f"{name}: {len(part)} renders, {len(game)} snapshots, pivot moved x {summary([p[0] for p in pivots])}, y {summary([p[1] for p in pivots])}")
        for k, axis in enumerate(("back", "right", "length")):
            print(f"  {axis:7} game {summary([g[k] for g in game])}   drawn {summary([d[k] for d in drawn])}")


def point_f(row, camera, axis):
    return tuple(float(row[f"{camera}_{axis}{k}"]) for k in "xyz")


if __name__ == "__main__":
    main()
