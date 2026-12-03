"""Backward steps of the player while walking, from the stall probe's movement columns (CS_STALL_PROBE=1, rel-judder.md).

Usage: judder.py <run folder> [--segment walk-start] [--verbose N]

stall-hops.csv carries, at each look hop, the player's data.location (loc), third-person root (root), root bone "NPC Root
[Root]" (bone), character controller (cc) and the world camera (cam). Per game update the script takes the values at CS's
capture (the snapshot's camera and the game half's start), at Main::Update's end and, when present, at DCLF's sampling job for
that snapshot (the rows the ticket draws) and at the unrouted Main::DrawFrame (the engine's draw in plain D3D11 and guest).

The walking direction is the location's displacement over five updates on each side. For each series and each point it counts:
- back: a step along the walking direction below -BACK units between consecutive updates;
- blip: a back step that recovers, the next step at least the size of a normal step (the one-frame flicker);
- rel: for the drawn body against the drawn camera (bone minus cam along the direction), a one-update dip of more than REL units
  that comes back (the body seen to jump towards the camera and recover).
Then the same over renders, keyed on Presents: each render's drawn player row against its drawn camera eye (stall-renders.csv's
player_* and cam_*), with the snapshot ids' backward steps, repeats and skips for reference.

Before those: which update's location the root bone holds at each point (the engine moves the 3D root in the Non render-safe AI
job, AE 40522, after the world view; the "player_moved" hop), and the camera's one-update jumps towards the body, each put down
to the third-person camera's collision snap when the camera_out hop's blend (ThirdPersonState::collisionPosValid) is 0. A route
corner or the route's sidestep turns the walking direction and shows as a jump too: read them with the run's route log lines.
"""
import argparse
import bisect
import csv
import math
import statistics
from collections import defaultdict
from pathlib import Path

BACK = 0.5  # units along the walk: smaller backward steps count as standing still
REL = 2.0  # units: a smaller one-update dip of body against camera is noise
SERIES = ("loc", "root", "bone", "cc", "cam")


def vec(row, name):
    return (float(row[f"{name}_x"]), float(row[f"{name}_y"]), float(row[f"{name}_z"]))


def sub(a, b):
    return (a[0] - b[0], a[1] - b[1], a[2] - b[2])


def dot2(a, d):
    return a[0] * d[0] + a[1] * d[1]


def segment_bounds(run, mark):
    """steady ns from the update that carries mark to the next marked update (stall-updates.csv)."""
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


def load_hops(run, start, end):
    by_hop = defaultdict(list)
    with open(run / "stall-hops.csv", newline="", encoding="utf-8") as f:
        for row in csv.DictReader(f):
            t = int(row["ns"])
            if (start and t < start) or (end and t > end):
                continue
            row["t"] = t
            row["sid"] = int(float(row.get("id") or 0))
            by_hop[row["hop"]].append(row)
    return by_hop


def directions(points):
    """Unit walking direction (xy) per index from the displacement five steps each side."""
    out = []
    for i in range(len(points)):
        a, b = points[max(0, i - 5)], points[min(len(points) - 1, i + 5)]
        d = (b[0] - a[0], b[1] - a[1])
        n = math.hypot(*d)
        # Under 50 units over ten updates is standing (the route's end, a stuck step): no direction.
        out.append((d[0] / n, d[1] / n) if n > 50.0 else None)
    return out


def steps(series, dirs):
    return [dot2(sub(series[i], series[i - 1]), dirs[i]) for i in range(1, len(series))]


def count_back(st, typical):
    back = [i for i, s in enumerate(st) if s < -BACK]
    blips = [i for i in back if i + 1 < len(st) and st[i + 1] > 0.5 * typical]
    return back, blips


def rel_dips(rel):
    """One-update dips of rel that come back: rel[i] below both neighbours by more than REL."""
    out = []
    for i in range(1, len(rel) - 1):
        down = min(rel[i - 1] - rel[i], rel[i + 1] - rel[i])
        if down > REL:
            out.append((i, down))
    return out


def analyse(rows, label, dirs_by_sid, minutes, verbose):
    rows = [r for r in rows if r["sid"] in dirs_by_sid]
    if len(rows) < 20:
        print(f"{label}: {len(rows)} rows, skipped")
        return
    dirs = [dirs_by_sid[r["sid"]] for r in rows]
    print(f"{label}: {len(rows)} rows")
    for name in SERIES:
        series = [vec(r, name) for r in rows]
        if all(p == (0.0, 0.0, 0.0) for p in series):
            continue
        st = steps(series, dirs)
        typical = statistics.median(st) if st else 0.0
        back, blips = count_back(st, typical)
        print(f"  {name:5s} median step {typical:6.2f}  back {len(back):4d} ({len(back) / minutes:5.1f}/min)  blips {len(blips):4d} "
              f"({len(blips) / minutes:5.1f}/min)  min step {min(st):7.2f}")
        for i in blips[:verbose]:
            r = rows[i + 1]
            print(f"      snapshot {r['sid']} t {r['t']}: steps {', '.join(f'{s:.1f}' for s in st[max(0, i - 2):i + 3])}")
    bone = [vec(r, "bone") for r in rows]
    cam = [vec(r, "cam") for r in rows]
    for body in ("bone", "root", "loc"):
        series = [vec(r, body) for r in rows]
        rel = [dot2(sub(series[i], cam[i]), dirs[i]) for i in range(len(rows))]
        dips = rel_dips(rel)
        print(f"  {body}-cam: dips {len(dips)} ({len(dips) / minutes:.1f}/min), largest {max((d for _, d in dips), default=0):.1f}")
        for i, d in dips[:verbose]:
            print(f"      snapshot {rows[i]['sid']}: {body}-cam {', '.join(f'{v:.1f}' for v in rel[max(0, i - 2):i + 3])}")
    _ = bone


def lag(hops, captures, dirs_by_sid):
    """Which update's location the body holds at each point: the root bone against data.location at this capture and the one before.
    The engine moves the 3D root to the location once per update; a point that sees it on some updates and not on others draws the
    body one update apart."""
    loc = {r["sid"]: vec(r, "loc") for r in captures}
    order = [r["sid"] for r in captures]
    prev = dict(zip(order[1:], order[:-1]))
    near = lambda a, b: math.hypot(a[0] - b[0], a[1] - b[1]) < 0.5
    print("body (root bone) against the location, per point (walking updates):")
    points = [("capture", hops.get("capture", []))]
    for hop in ("sample_out", "draw_in", "draw_out"):
        if hops.get(hop):
            points.append((hop, hops[hop]))
    for name, rows in points:
        seen, prev_loc, this_loc, other = set(), 0, 0, 0
        for r in rows:
            s = r["sid"]
            if s in seen or s not in dirs_by_sid or s not in prev:
                continue
            seen.add(s)
            b = vec(r, "bone")
            if near(b, loc[prev[s]]):
                prev_loc += 1
            elif near(b, loc[s]):
                this_loc += 1
            else:
                other += 1
        print(f"  {name:10s} previous update's location {prev_loc}, this update's {this_loc}, neither {other}")
    stalls = [s for s in order if s in dirs_by_sid and s in prev and near(loc[s], loc[prev[s]])]
    print(f"  data.location not yet moved at the capture: {len(stalls)} updates")


def camera_jumps(hops, captures, dirs_by_sid, minutes):
    """The camera jumping towards the body in one update (the body seen to step back): (bone - cam) along the walk dropping by
    more than JUMP units between consecutive captures. Each is put down to the third-person camera's collision when that update's
    camera_out hop shows the caster's blend at 0 (ThirdPersonState::collisionPosValid: the camera snapped in this update)."""
    blend = {}
    cur = None
    for r in sorted(hops.get("capture", []) + hops.get("camera_out", []), key=lambda r: r["t"]):
        if r["hop"] == "camera_out":
            cur = float(r["value2"])
        else:
            blend[r["sid"]] = cur
            cur = None
    rows = [r for r in captures if r["sid"] in dirs_by_sid]
    rel = [dot2(sub(vec(r, "bone"), vec(r, "cam")), dirs_by_sid[r["sid"]]) for r in rows]
    for jump in (5.0, 10.0):
        hit = other = 0
        for i in range(1, len(rows)):
            if rows[i]["t"] - rows[i - 1]["t"] > 200_000_000 or rel[i - 1] - rel[i] <= jump:
                continue
            if blend.get(rows[i]["sid"]) == 0.0:
                hit += 1
            else:
                other += 1
        print(f"camera towards the body by more than {jump:.0f} units in one update: {hit + other} ({(hit + other) / minutes:.1f}/min), "
              f"{hit} on a camera collision snap, {other} otherwise")
    snaps = sum(1 for r in rows if blend.get(r["sid"]) == 0.0)
    print(f"camera collision snaps while walking: {snaps} ({snaps / minutes:.1f}/min)")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("run")
    ap.add_argument("--segment", default="walk-start")
    ap.add_argument("--verbose", type=int, default=5)
    args = ap.parse_args()
    run = Path(args.run)
    start, end = segment_bounds(run, args.segment)
    if start is None:
        raise SystemExit(f"no update marked {args.segment}")
    # The walk starts at the route step; skip the first two seconds (the auto-move's start).
    start += 2_000_000_000
    minutes = ((end or 0) - start) / 60e9 if end else 1.0
    hops = load_hops(run, start, end)
    captures = hops.get("capture", [])
    print(f"{run.name}: walk {minutes * 60:.1f} s, {len(captures)} captures")
    locs = [vec(r, "loc") for r in captures]
    dirs = directions(locs)
    dirs_by_sid = {r["sid"]: d for r, d in zip(captures, dirs) if d}
    # Rates are per minute of walking: the time between consecutive walking captures.
    walking = [r["t"] for r, d in zip(captures, dirs) if d]
    minutes = max(sum(b - a for a, b in zip(walking, walking[1:]) if b - a < 200_000_000) / 60e9, 1e-6)
    print(f"walking {minutes * 60:.1f} s, {len(walking)} updates")
    lag(hops, captures, dirs_by_sid)
    camera_jumps(hops, captures, dirs_by_sid, minutes)
    analyse(captures, "capture (per update)", dirs_by_sid, minutes, args.verbose)
    # Main::Update's end: no id, so pair each with the capture before it.
    ends = hops.get("update_end", [])
    paired, ci = [], 0
    for r in ends:
        while ci + 1 < len(captures) and captures[ci + 1]["t"] < r["t"]:
            ci += 1
        if captures and captures[ci]["t"] < r["t"]:
            r = dict(r)
            r["sid"] = captures[ci]["sid"]
            paired.append(r)
    analyse(paired, "update end (per update)", dirs_by_sid, minutes, args.verbose)
    # What moved between the capture and the update's end.
    cap_by = {r["sid"]: r for r in captures}
    for name in SERIES:
        moved = [math.hypot(*sub(vec(r, name), vec(cap_by[r["sid"]], name))[:2]) for r in paired if r["sid"] in cap_by]
        if moved:
            print(f"  {name} moved capture -> update end: median {statistics.median(moved):.2f}, max {max(moved):.2f}, "
                  f"over 1 unit {sum(m > 1 for m in moved)} of {len(moved)}")
    for hop in ("sample_out", "draw_in"):
        rows = hops.get(hop, [])
        if rows:
            seen, firsts = set(), []
            for r in rows:
                if r["sid"] not in seen:
                    seen.add(r["sid"])
                    firsts.append(r)
            analyse(firsts, f"{hop} (per snapshot)", dirs_by_sid, minutes, args.verbose)
            moved = [math.hypot(*sub(vec(r, "bone"), vec(cap_by[r["sid"]], "bone"))[:2]) for r in firsts if r["sid"] in cap_by]
            if moved:
                print(f"  bone moved capture -> {hop}: median {statistics.median(moved):.2f}, max {max(moved):.2f}, over 1 unit "
                      f"{sum(m > 1 for m in moved)} of {len(moved)}")
    ins = {r["sid"]: r for r in hops.get("sample_in", [])}
    outs = {r["sid"]: r for r in hops.get("sample_out", [])}
    moved = [math.hypot(*sub(vec(outs[k], "bone"), vec(ins[k], "bone"))[:2]) for k in outs if k in ins]
    if moved:
        print(f"  bone moved during the sampling job: over 0.01 unit {sum(m > 0.01 for m in moved)} of {len(moved)}, max {max(moved):.2f}")
    # Renders, keyed on Presents: each carries the camera eye and the player's row it drew (stall-renders.csv's cam_* and player_*).
    # The render thread may repeat or skip snapshots, so nothing is looked up by snapshot id; the walking direction is the nearest
    # capture's before the Present (it changes slowly).
    renders = run / "stall-renders.csv"
    if renders.exists():
        drawn = []
        with open(renders, newline="", encoding="utf-8") as f:
            for row in csv.DictReader(f):
                t = int(row["present_ns"])
                if start <= t <= (end or t):
                    drawn.append(row)
        if drawn:
            sids = [int(r["snapshot"] or 0) for r in drawn]
            backs = sum(1 for a, b in zip(sids, sids[1:]) if b < a)
            repeats = sum(1 for a, b in zip(sids, sids[1:]) if b == a)
            skips = sum(1 for a, b in zip(sids, sids[1:]) if b > a + 1)
            print(f"renders: {len(drawn)}, snapshot id back {backs}, repeats {repeats}, skipped updates {skips}")
            if "player_x" not in drawn[0]:
                print("  no drawn columns (a run before the presentation measurement): per-render body-cam skipped")
                return
            cap_t = [r["t"] for r in captures]
            rel = []
            for r in drawn:
                if not r.get("player_x") or not r.get("cam_x"):
                    continue
                i = bisect.bisect_right(cap_t, int(r["present_ns"])) - 1
                d = dirs_by_sid.get(captures[i]["sid"]) if i >= 0 else None
                if d:
                    rel.append(dot2(sub(vec(r, "player"), vec(r, "cam")), d))
            dips = rel_dips(rel)
            print(f"  drawn player row - cam per render: {len(rel)} renders, dips {len(dips)} ({len(dips) / minutes:.1f}/min), "
                  f"largest {max((x for _, x in dips), default=0):.1f}")

if __name__ == "__main__":
    main()
