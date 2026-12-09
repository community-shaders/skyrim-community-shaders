"""The drawn camera's motion in each marked phase of a stall-probe run (camfix-pan.toml).

    python tools/cs-test/panlook.py <run folder> [phase]

Per phase: the drawn yaw's net turn, how even its speed is (the spread of degrees per millisecond between presents while it
turns), its steps back against the turn, and the gap between the drawn yaw and the snapshot's (late look's correction). A smooth
pan turns at an even speed and never steps back. With a phase name, prints every render of that phase.
"""

import csv
import math
import statistics
import sys
from pathlib import Path


def find(run, name):
    hits = sorted(Path(run).rglob(name))
    if not hits:
        sys.exit(f"no {name} under {run}")
    return hits[0]


def wrap(angle):
    return math.remainder(angle, 2.0 * math.pi)


def main():
    run = sys.argv[1]
    only = sys.argv[2] if len(sys.argv) > 2 else None
    marks = []
    with open(find(run, "stall-updates.csv"), newline="") as f:
        for row in csv.DictReader(f):
            for name in row["mark"].split():
                marks.append((int(row["end_ns"]), name))
    renders = []
    with open(find(run, "stall-renders.csv"), newline="") as f:
        for row in csv.DictReader(f):
            try:
                renders.append((int(row["present_ns"]), int(row["snapshot"]), float(row["yaw"]), float(row["drawn_yaw"])))
            except (KeyError, ValueError):
                continue
    renders.sort()
    marks.sort()
    print(f"{len(renders)} renders")
    for (start, name), (end, _) in zip(marks, marks[1:] + [(renders[-1][0] + 1, "")]):
        phase = [r for r in renders if start <= r[0] < end]
        if len(phase) < 3 or name.endswith("-end"):
            continue
        steps = [(b[0] - a[0], wrap(b[3] - a[3]), b[1] != a[1]) for a, b in zip(phase, phase[1:])]
        net = sum(s[1] for s in steps)
        sign = 1.0 if net >= 0 else -1.0
        moving = [s for s in steps if abs(s[1]) > 1e-5]
        speeds = [math.degrees(s[1]) / (s[0] / 1e6) for s in moving if s[0] > 0]
        backs = [-sign * s[1] for s in steps if -sign * s[1] > 1e-5]
        gaps = [math.degrees(wrap(r[3] - r[2])) for r in phase]
        fresh = sum(1 for s in steps if s[2])
        spread = statistics.pstdev(speeds) / abs(statistics.fmean(speeds)) if len(speeds) > 2 and statistics.fmean(speeds) else 0.0
        print(
            f"{name:12} net {math.degrees(net):8.2f} deg over {len(steps)} presents ({fresh} new snapshots), speed spread {spread * 100:5.1f}%, "
            f"{len(backs)} steps back (max {math.degrees(max(backs, default=0.0)):6.3f} deg), gap mean {statistics.fmean(gaps):6.2f} "
            f"max {max(gaps, key=abs):6.2f} deg"
        )
        if only == name:
            t0 = phase[0][0]
            prev = phase[0]
            for r in phase:
                print(
                    f"  {(r[0] - t0) / 1e6:8.2f} ms snap {r[1]:6d} yaw {math.degrees(r[2]):9.3f} drawn {math.degrees(r[3]):9.3f} "
                    f"step {math.degrees(wrap(r[3] - prev[3])):7.3f} gap {math.degrees(wrap(r[3] - r[2])):7.3f}"
                )
                prev = r


if __name__ == "__main__":
    main()
