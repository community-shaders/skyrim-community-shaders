"""The camera's vertical shake per segment, from the stall probe's movement columns (CS_STALL_PROBE=1, shake.md).

Usage: shake.py <run folder> [<run folder> ...]

Per segment (the run's marks) it reads the player's location and the world camera at each capture (one per game update), and
for native runs also the camera each Present drew (stall-renders.csv's snapshot, looked up in the captures). For each series:
- updates/s and the median update length;
- jumps: one-update steps up or down of more than JUMP units, a second (walking up or down a slope counts too);
- saw: the height against a straight line fitted over the 100 ms around it, the 1st to 99th percentile spread (units). A camera
  that stands or moves smoothly reads under 0.05; the decoupled lane's ground drift read 0.3-0.6.
"""
import csv
import statistics
import sys
from bisect import bisect_left
from pathlib import Path

JUMP = 0.1  # units in one update
WINDOW_NS = 50_000_000  # half the smoothing window


def marks(run):
    out = []
    with open(run / "stall-updates.csv", newline="", encoding="utf-8") as f:
        for row in csv.DictReader(f):
            if row.get("mark"):
                out.append((int(row["end_ns"]), row["mark"]))
    return out


def world(recs):
    """Drops the loading screen's captures: those before the first one with a non-zero location."""
    for i, r in enumerate(recs):
        if r[1] != 0.0:
            return recs[i + 60 :]
    return []


def segment_of(t, ms):
    name = "pre"
    for ns, m in ms:
        if t >= ns:
            name = m
    return name


def spread(ts, zs):
    """1st-99th percentile spread of z against a straight line fitted over +-WINDOW_NS (a slope walked at a steady pace reads 0)."""
    res = []
    for i, t in enumerate(ts):
        a = bisect_left(ts, t - WINDOW_NS)
        b = bisect_left(ts, t + WINDOW_NS)
        if b - a < 3:
            continue
        xs = [(ts[k] - t) / 1e9 for k in range(a, b)]
        ys = zs[a:b]
        mx = sum(xs) / len(xs)
        my = sum(ys) / len(ys)
        sxx = sum((x - mx) ** 2 for x in xs)
        slope = sum((x - mx) * (y - my) for x, y in zip(xs, ys)) / sxx if sxx else 0.0
        res.append(zs[i] - (my + slope * (0.0 - mx)))
    if len(res) < 20:
        return 0.0
    res.sort()
    return res[int(0.99 * (len(res) - 1))] - res[int(0.01 * (len(res) - 1))]


def describe(label, ts, zs):
    if len(ts) < 30:
        return None
    seconds = (ts[-1] - ts[0]) / 1e9
    steps = [b - a for a, b in zip(zs, zs[1:])]
    up = sum(1 for s in steps if s > JUMP)
    down = sum(1 for s in steps if s < -JUMP)
    dt = statistics.median([b - a for a, b in zip(ts, ts[1:])]) / 1e6
    return f"  {label}: {len(ts) / seconds:.0f}/s ({dt:.2f} ms), jumps up {up / seconds:.1f}/s down {down / seconds:.1f}/s, saw {spread(ts, zs):.3f}"


def main():
    for arg in sys.argv[1:]:
        run = Path(arg)
        print(f"== {run.name}")
        ms = marks(run)
        caps = {}
        by_seg = {}
        with open(run / "stall-hops.csv", newline="", encoding="utf-8") as f:
            for row in csv.DictReader(f):
                if row["hop"] != "capture":
                    continue
                t = int(row["ns"])
                rec = (t, float(row["loc_z"]), float(row["cam_z"]))
                caps[int(float(row["id"] or 0))] = rec
                by_seg.setdefault(segment_of(t, ms), []).append(rec)
        renders = {}
        path = run / "stall-renders.csv"
        if path.exists():
            with open(path, newline="", encoding="utf-8") as f:
                for row in csv.DictReader(f):
                    sid = int(row["snapshot"] or 0)
                    if sid in caps:
                        t = int(row["present_ns"])
                        renders.setdefault(segment_of(t, ms), []).append((t, caps[sid][2]))
        for name, recs in by_seg.items():
            # A run without marks reads as one segment, "pre", from its first world update.
            if (name == "pre" and len(by_seg) > 1) or len(recs) < 30:
                continue
            if name == "pre":
                recs = world(recs)
                t0 = recs[0][0] if recs else 0
                renders[name] = [r for r in renders.get(name, []) if r[0] >= t0]
            if len(recs) < 30:
                continue
            ts = [r[0] for r in recs]
            print(f"{name}:")
            for line in (describe("location", ts, [r[1] for r in recs]), describe("camera", ts, [r[2] for r in recs])):
                if line:
                    print(line)
            rs = renders.get(name, [])
            line = describe("drawn camera", [r[0] for r in rs], [r[1] for r in rs])
            if line:
                print(line)


if __name__ == "__main__":
    main()
