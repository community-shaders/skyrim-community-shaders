"""How evenly the drawn camera eye, the player's body and a watched NPC move across Presents.

Usage: smooth.py <run folder> [<run folder> ...] [--segment walk-start] [--skip 2] [--json out.json]

Reads stall-renders.csv (CS_STALL_PROBE=1): each Present's drawn camera eye (cam_*), the drawn translation of the player's row
(player_*) and of the watched NPC's row (npc_*, the "watch" test command), as the render drew them, and the mean translation of the
player's and the watched NPC's skins whose bones HDT-SMP moved (phys_*, nphys_*; scored as a series and against the body). Rows are keyed on Presents, never
on snapshot ids: a render may repeat or skip snapshots. The segment runs from the update marked --segment to the next marked update
(the whole run without the mark), less its first --skip seconds.

Per series, over intervals between consecutive Presents (an interval over GAP_MS, a hitch or a load, a step over JUMP units, or a
camera cut, a drawn heading change over CUT_YAW in one interval, splits the series):
- speed: the median local speed, the displacement over +-WINDOW_MS around the Present divided by the time (units/s).
- d2: the RMS second difference of position per Present, |p[i+1] - 2 p[i] + p[i-1]|, in units. Even steps read near 0 at any speed.
- uneven: the mean of |d - v dt| / (|v| dt) over moving intervals, d the interval's displacement and v the local velocity. 0 is even
  displacement across renders; a source stepping at one Nth of the render rate reads about 2 (N - 1) / N.
- still: the share of moving intervals that moved under a tenth of the local speed's distance (a repeated position).
- jerk: the RMS change of velocity between consecutive intervals over the local speed.
Moving means a local speed over MOVING units/s.

For player and NPC against the camera (body - eye):
- rel d2: the RMS second difference of body - eye per Present (units). A body that holds its place on screen reads near 0.
- rel saw: the 99th percentile of |body - eye| against a straight line fitted over +-WINDOW_MS (units).

For the watched actors' points (blank when there is none): a light each carries (plight, nlight) and the centre of its grass
collision bodies (pgrass, ngrass), as drawn and as their newest sample (the same names with 0), each against its body (point - body):
rel d2 and saw as above. A point drawn ahead of its body by one period reads as a sawtooth in the newest point's d2.

The alpha columns (alpha_main, alpha_lane) are the presentation clock's blend factors, blank until the clock exists; their mean and
how many Presents carry them are printed.
"""
import argparse
import csv
import json
import math
import statistics
from bisect import bisect_left, bisect_right
from pathlib import Path

GAP_MS = 100.0  # a longer interval between Presents splits a series
WINDOW_MS = 100.0  # half the window the local velocity and the relative fit use
MOVING = 50.0  # units/s: slower is standing
JUMP = 300.0  # units in one interval: a teleport, or a palette block taken over by another skin, splits the series
CUT_YAW = 0.3  # radians of drawn heading in one interval: a camera cut (the route's sidestep turns and the chase catching up after them), drawn at once by design (over the rotation blend's 0.2), splits it
CUTS = set()  # the Presents (present_ns) that follow a camera cut, set per run by analyse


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


def point(row, name):
    try:
        return (float(row[f"{name}_x"]), float(row[f"{name}_y"]), float(row[f"{name}_z"]))
    except (KeyError, TypeError, ValueError):
        return None


def sub(a, b):
    return (a[0] - b[0], a[1] - b[1], a[2] - b[2])


def norm(a):
    return math.sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2])


def runs_of(ts, ps):
    """Splits (t, p) into runs with no interval over GAP_MS, no step over JUMP units and no camera cut."""
    out, cur = [], []
    for t, p in zip(ts, ps):
        if cur and ((t - cur[-1][0]) / 1e6 > GAP_MS or norm(sub(p, cur[-1][1])) > JUMP or t in CUTS):
            out.append(cur)
            cur = []
        cur.append((t, p))
    if cur:
        out.append(cur)
    return out


def local_velocity(ts, ps, i):
    """The displacement over +-WINDOW_MS around Present i over its time, as a vector per second."""
    w = int(WINDOW_MS * 1e6)
    a = max(0, bisect_left(ts, ts[i] - w))
    b = min(len(ts) - 1, bisect_right(ts, ts[i] + w) - 1)
    if b <= a or ts[b] == ts[a]:
        return None
    dt = (ts[b] - ts[a]) / 1e9
    d = sub(ps[b], ps[a])
    return (d[0] / dt, d[1] / dt, d[2] / dt)


def rms(values):
    return math.sqrt(sum(v * v for v in values) / len(values)) if values else 0.0


def score_series(ts, ps):
    d2s, uneven, still, jerks, speeds = [], [], [], [], []
    intervals = 0
    for run in runs_of(ts, ps):
        rt = [t for t, _ in run]
        rp = [p for _, p in run]
        for i in range(1, len(rp) - 1):
            d2s.append(norm((rp[i + 1][0] - 2 * rp[i][0] + rp[i - 1][0], rp[i + 1][1] - 2 * rp[i][1] + rp[i - 1][1],
                             rp[i + 1][2] - 2 * rp[i][2] + rp[i - 1][2])))
        for i in range(1, len(rp)):
            v = local_velocity(rt, rp, i)
            if v is None:
                continue
            speed = norm(v)
            speeds.append(speed)
            if speed < MOVING:
                continue
            intervals += 1
            dt = (rt[i] - rt[i - 1]) / 1e9
            d = sub(rp[i], rp[i - 1])
            expected = (v[0] * dt, v[1] * dt, v[2] * dt)
            uneven.append(norm(sub(d, expected)) / (speed * dt))
            still.append(norm(d) < 0.1 * speed * dt)
            if i + 1 < len(rp):
                dt2 = (rt[i + 1] - rt[i]) / 1e9
                d2 = sub(rp[i + 1], rp[i])
                if dt > 0 and dt2 > 0:
                    jerks.append(norm(sub((d2[0] / dt2, d2[1] / dt2, d2[2] / dt2), (d[0] / dt, d[1] / dt, d[2] / dt))) / speed)
    return {
        "presents": len(ts),
        "moving": intervals,
        "speed": statistics.median(speeds) if speeds else 0.0,
        "d2": rms(d2s),
        "uneven": statistics.fmean(uneven) if uneven else 0.0,
        "still": sum(still) / len(still) if still else 0.0,
        "jerk": rms(jerks),
    }


def saw(ts, ps):
    """The 99th percentile of |p| against a straight line fitted over +-WINDOW_MS, per run."""
    res = []
    w = int(WINDOW_MS * 1e6)
    for run in runs_of(ts, ps):
        rt = [t for t, _ in run]
        rp = [p for _, p in run]
        for i, t in enumerate(rt):
            a = bisect_left(rt, t - w)
            b = bisect_right(rt, t + w)
            if b - a < 5:
                continue
            xs = [(rt[k] - t) / 1e9 for k in range(a, b)]
            mx = sum(xs) / len(xs)
            sxx = sum((x - mx) ** 2 for x in xs)
            fit = []
            for c in range(3):
                ys = [rp[k][c] for k in range(a, b)]
                my = sum(ys) / len(ys)
                slope = sum((x - mx) * (y - my) for x, y in zip(xs, ys)) / sxx if sxx else 0.0
                fit.append(my - slope * mx)
            res.append(norm(sub(rp[i], fit)))
    if len(res) < 20:
        return 0.0
    res.sort()
    return res[int(0.99 * (len(res) - 1))]


def score_relative(ts, body, eye):
    pairs = [(t, sub(b, e)) for t, b, e in zip(ts, body, eye) if b is not None and e is not None]
    if len(pairs) < 20:
        return None
    rt = [t for t, _ in pairs]
    rp = [p for _, p in pairs]
    d2s = []
    for run in runs_of(rt, rp):
        q = [p for _, p in run]
        for i in range(1, len(q) - 1):
            d2s.append(norm((q[i + 1][0] - 2 * q[i][0] + q[i - 1][0], q[i + 1][1] - 2 * q[i][1] + q[i - 1][1], q[i + 1][2] - 2 * q[i][2] + q[i - 1][2])))
    return {"presents": len(pairs), "d2": rms(d2s), "saw": saw(rt, rp)}


def analyse(run, segment, skip):
    start, end = segment_bounds(run, segment)
    if start is None:
        print(f"{run.name}: no update marked {segment}, the whole run")
    else:
        start += int(skip * 1e9)
    rows = []
    with open(run / "stall-renders.csv", newline="", encoding="utf-8") as f:
        for row in csv.DictReader(f):
            t = int(row["present_ns"])
            if (start and t < start) or (end and t > end):
                continue
            rows.append(row)
    if "cam_x" not in (rows[0] if rows else {}):
        print(f"{run.name}: stall-renders.csv has no drawn columns (a run before the presentation measurement)")
        return None
    ts = [int(r["present_ns"]) for r in rows]
    seconds = (ts[-1] - ts[0]) / 1e9 if len(ts) > 1 else 0.0
    sids = [int(r["snapshot"] or 0) for r in rows]
    CUTS.clear()
    for a, b in zip(rows, rows[1:]):
        try:
            if abs(math.remainder(float(b["drawn_yaw"]) - float(a["drawn_yaw"]), 2 * math.pi)) > CUT_YAW:
                CUTS.add(int(b["present_ns"]))
        except (KeyError, TypeError, ValueError):
            pass
    out = {"run": run.name, "seconds": seconds, "presents": len(rows), "fps": len(rows) / seconds if seconds else 0.0,
           "snapshots": len(set(sids)), "series": {}, "relative": {}, "alpha": {}}
    print(f"{run.name}: {seconds:.1f} s, {len(rows)} presents ({out['fps']:.0f}/s), {out['snapshots']} snapshots "
          f"({out['snapshots'] / seconds if seconds else 0:.0f}/s), {len(CUTS)} camera cuts")
    for name in ("alpha_main", "alpha_lane"):
        values = [float(r[name]) for r in rows if r.get(name)]
        out["alpha"][name] = {"count": len(values), "mean": statistics.fmean(values) if values else None}
        if values:
            print(f"  {name}: {len(values)} presents, mean {statistics.fmean(values):.3f}")
    series = {name: [point(r, name) for r in rows] for name in ("cam", "player", "npc", "phys", "nphys")}
    for name, ps in series.items():
        pairs = [(t, p) for t, p in zip(ts, ps) if p is not None]
        if len(pairs) < 20:
            print(f"  {name:6s}: {len(pairs)} presents with a value, skipped")
            continue
        s = score_series([t for t, _ in pairs], [p for _, p in pairs])
        out["series"][name] = s
        print(f"  {name:6s}: speed {s['speed']:6.0f}/s  d2 {s['d2']:7.3f}  uneven {s['uneven']:5.2f}  still {100 * s['still']:5.1f}%  "
              f"jerk {s['jerk']:6.2f}  ({s['moving']} moving intervals)")
    for body in ("player", "npc"):
        r = score_relative(ts, series[body], series["cam"])
        if r:
            out["relative"][f"{body}-cam"] = r
            print(f"  {body}-cam: d2 {r['d2']:7.3f}  saw {r['saw']:6.3f}  ({r['presents']} presents)")
    for name, body in POINTS:
        r = score_relative(ts, [point(row, name) for row in rows], series[body])
        if r:
            out["relative"][f"{name}-{body}"] = r
            print(f"  {name}-{body}: d2 {r['d2']:7.3f}  saw {r['saw']:6.3f}  ({r['presents']} presents)")
    return out


# The watched points and the body each rides on. phys is the player's skin HDT-SMP moves (hair or cloth), on the player's body.
POINTS = [(f"{who}{what}{newest}", "player" if who == "p" else "npc") for what in ("light", "grass") for who in ("p", "n") for newest in ("", "0")]
POINTS += [("phys", "player"), ("nphys", "npc")]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("runs", nargs="+")
    ap.add_argument("--segment", default="walk-start")
    ap.add_argument("--skip", type=float, default=2.0, help="seconds left out after the segment's mark (the auto-move's start)")
    ap.add_argument("--json", help="write the scores here")
    args = ap.parse_args()
    results = [r for r in (analyse(Path(run), args.segment, args.skip) for run in args.runs) if r]
    if args.json:
        Path(args.json).write_text(json.dumps(results, indent=1), encoding="utf-8")


if __name__ == "__main__":
    main()
