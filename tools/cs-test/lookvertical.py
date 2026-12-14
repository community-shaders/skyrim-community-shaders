"""How evenly the drawn camera turns in each marked phase of a stall-probe run (look-vertical.toml), near the vertical included.

    python tools/cs-test/lookvertical.py <run folder> [phase]

Every number is an angle between whole rotations, so none is singular when the camera looks straight up or down. Per phase: the
elevation's range, the length of the path the rotation took, its largest step between presents, the largest change from one step to
the next (a view that flips between orientations has steps as large as its flips, back and forth), the same for the snapshot's camera
(the game's own), the gap between the two, and the drawn camera's largest roll. With a phase name, prints every render of it.
"""

import csv
import math
import sys
from pathlib import Path


def find(run, name):
    hits = sorted(Path(run).rglob(name))
    if not hits:
        sys.exit(f"no {name} under {run}")
    return hits[0]


def matrix(row, name):
    """The rotation as its axes: forward, right and up."""
    f = [float(row[f"{name}_f{c}"]) for c in "xyz"]
    r = [float(row[f"{name}_r{c}"]) for c in "xyz"]
    return f, r, [r[1] * f[2] - r[2] * f[1], r[2] * f[0] - r[0] * f[2], r[0] * f[1] - r[1] * f[0]]


def turn(a, b):
    """The rotation vector from a to b, in degrees."""
    m = [[sum(b[k][i] * a[k][j] for k in range(3)) for j in range(3)] for i in range(3)]
    v = [m[2][1] - m[1][2], m[0][2] - m[2][0], m[1][0] - m[0][1]]
    sine, cosine = math.hypot(*v) / 2.0, (m[0][0] + m[1][1] + m[2][2] - 1.0) / 2.0
    angle = math.degrees(math.atan2(sine, cosine))
    if sine < 1e-9:
        return [angle, 0.0, 0.0]
    return [angle * x / (2.0 * sine) for x in v]


def motion(rotations):
    steps = [turn(a, b) for a, b in zip(rotations, rotations[1:])]
    sizes = [math.hypot(*s) for s in steps]
    changes = [math.dist(a, b) for a, b in zip(steps, steps[1:])]
    return sum(sizes), max(sizes, default=0.0), max(changes, default=0.0)


def elevation(rotation):
    f = rotation[0]
    return math.degrees(math.atan2(f[2], math.hypot(f[0], f[1])))


def main():
    run = sys.argv[1]
    only = sys.argv[2] if len(sys.argv) > 2 else None
    marks = []
    with open(find(run, "stall-updates.csv"), newline="") as f:
        for row in csv.DictReader(f):
            marks += [(int(row["end_ns"]), name) for name in row["mark"].split()]
    renders = []
    with open(find(run, "stall-renders.csv"), newline="") as f:
        for row in csv.DictReader(f):
            try:
                renders.append((int(row["present_ns"]), int(row["snapshot"]), matrix(row, "snap"), matrix(row, "drawn")))
            except (KeyError, TypeError, ValueError):
                continue
    if not renders:
        sys.exit("no rotations in stall-renders.csv")
    renders.sort(key=lambda r: r[0])
    marks.sort()
    print(f"{len(renders)} renders; degrees")
    print(f"{'phase':18} {'renders':>7} {'elevation':>16} | drawn {'path':>8} {'step':>7} {'change':>7} | game {'path':>8} {'step':>7} {'change':>7} | {'gap':>7} {'roll':>6}")
    for (start, name), (end, _) in zip(marks, marks[1:] + [(renders[-1][0] + 1, "")]):
        phase = [r for r in renders if start <= r[0] < end]
        if len(phase) < 3:
            continue
        drawn = motion([r[3] for r in phase])
        game = motion([a[2] for a, b in zip(phase, phase[1:]) if a[1] != b[1]] + [phase[-1][2]])
        elevations = [elevation(r[3]) for r in phase]
        gap = max(math.hypot(*turn(r[2], r[3])) for r in phase)
        roll = max(math.degrees(math.asin(min(1.0, abs(r[3][1][2])))) for r in phase)
        print(
            f"{name:18} {len(phase):7d} {min(elevations):7.2f} {max(elevations):8.2f} |       {drawn[0]:8.1f} {drawn[1]:7.2f} {drawn[2]:7.2f} |      "
            f"{game[0]:8.1f} {game[1]:7.2f} {game[2]:7.2f} | {gap:7.2f} {roll:6.2f}"
        )
        if only == name:
            previous = phase[0]
            for r in phase:
                f, right, _ = r[3]
                print(
                    f"  {(r[0] - start) / 1e6:8.2f} ms snap {r[1]:6d} elevation {elevation(r[3]):8.3f} (game {elevation(r[2]):8.3f}) "
                    f"step {math.hypot(*turn(previous[3], r[3])):7.3f} gap {math.hypot(*turn(r[2], r[3])):7.3f} "
                    f"right {math.degrees(math.atan2(right[1], right[0])):8.2f} (game {math.degrees(math.atan2(r[2][1][1], r[2][1][0])):8.2f})"
                )
                previous = r


if __name__ == "__main__":
    main()
