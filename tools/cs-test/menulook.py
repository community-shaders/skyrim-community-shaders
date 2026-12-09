"""The drawn camera's turn in each marked phase of a stall-probe run (camfix-menu.toml).

    python tools/cs-test/menulook.py <run folder>

For each phase between two test marks: the drawn yaw's net turn, its largest step back against the phase's turn (a camera that
turns under a menu and is pulled back by the next game update steps back), and the largest gap between the drawn yaw and the
snapshot's (late look's correction). Under a menu the turn after the menu opens and the gap are 0, and nothing steps back.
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


def wrap(angle):
    return math.remainder(angle, 2.0 * math.pi)


def main():
    run = sys.argv[1]
    marks = []
    with open(find(run, "stall-updates.csv"), newline="") as f:
        for row in csv.DictReader(f):
            for name in row["mark"].split():
                marks.append((int(row["end_ns"]), name))
    renders = []
    with open(find(run, "stall-renders.csv"), newline="") as f:
        for row in csv.DictReader(f):
            try:
                renders.append((int(row["present_ns"]), float(row["yaw"]), float(row["drawn_yaw"])))
            except (KeyError, ValueError):
                continue
    renders.sort()
    marks.sort()
    print(f"{len(renders)} renders, marks: {', '.join(name for _, name in marks)}")
    for (start, name), (end, _) in zip(marks, marks[1:] + [(renders[-1][0] + 1, "")]):
        phase = [r for r in renders if start <= r[0] < end]
        if len(phase) < 2:
            continue
        steps = [wrap(b[2] - a[2]) for a, b in zip(phase, phase[1:])]
        net = sum(steps)
        sign = 1.0 if net >= 0 else -1.0
        back = max([0.0] + [-sign * s for s in steps])
        gap = max(abs(wrap(r[2] - r[1])) for r in phase)
        moving = [i for i, s in enumerate(steps) if abs(s) > 1e-5]
        span = f"frames {moving[0]}..{moving[-1]} of {len(steps)}" if moving else f"still over {len(steps)} frames"
        print(
            f"{name:16} net {math.degrees(net):8.3f} deg, back-step {math.degrees(back):7.4f} deg, "
            f"late gap {math.degrees(gap):7.4f} deg, turning {span}"
        )


if __name__ == "__main__":
    main()
