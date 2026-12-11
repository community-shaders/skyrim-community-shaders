"""flightpath: maps a flight run's FlickerScope events to flight time and segment, so a crop from a full flight says which
segment to replay (Testing's "fly" command, configs with a fly step such as flickerscope-cellfly.toml).

python -m cstest.flightpath <run> [--instance <name>] [--segment-s S] [--events] [--json]

The flight is read from the run's CommunityShaders.log ("[Testing] fly: N points at S units a second, ... from (x, y): (x, y)
..."). Its flight time is the distance along the planned path over the speed, as the fly command counts it, so a segment run
(fly.segment, fly.from_s) reports the same times as the full flight. Each frame of the instance's fingerprint.bin is placed on the
path by its eye, walking forward from the frame before (the path can cross itself), and each event takes its first held frame's
time. The segment is floor(time / segment_s); replay it with --set fly.segment=N (and fly.segment_s=S if not the default 20).
"""

import argparse
import json
import math
import re
from pathlib import Path

from .flickerdiff import fingerprints
from .flickerscope import _jsonl, scopes_in

FLY_LINE = re.compile(r"\[Testing\] fly: (\d+) points at ([\d.]+) units a second, ([\d.]+) above the ground, from \((-?[\d.]+), (-?[\d.]+)\):(.*)")
POINT = re.compile(r"\((-?[\d.]+), (-?[\d.]+)\)")
SEGMENT_LINE = re.compile(r"\[Testing\] fly: segment from ([\d.]+) s")
DEFAULT_SEGMENT_S = 20.0
WALK_WINDOW = 4000.0  # units a frame's place may move on along the path from the frame before
WALK_BACK = 300.0     # and back (the flight only goes forward; this absorbs the eye's offset from the path)


class Flight:
    """A planned flight: the start, its points and the speed."""

    def __init__(self, start, points, speed, from_s=0.0):
        self.start, self.points, self.speed, self.from_s = start, points, speed, from_s
        self.legs = []  # (a, b, length, distance at a)
        at, total = start, 0.0
        for p in points:
            length = math.dist(at, p)
            self.legs.append((at, p, length, total))
            total += length
            at = p
        self.length = total

    @property
    def seconds(self):
        return self.length / self.speed if self.speed else 0.0

    def locate(self, x, y, near=None, window=WALK_WINDOW, back=WALK_BACK):
        """(distance along the path, leg index, distance off the path) of the path point nearest (x, y). With near, only points
        from back before that distance to window after it count, unless none is."""
        best = None
        for index, (a, b, length, before) in enumerate(self.legs):
            if length <= 0.0:
                continue
            t = ((x - a[0]) * (b[0] - a[0]) + (y - a[1]) * (b[1] - a[1])) / (length * length)
            lo, hi = 0.0, 1.0
            if near is not None:
                lo, hi = max(lo, (near - back - before) / length), min(hi, (near + window - before) / length)
                if lo > hi:
                    continue
            t = min(max(t, lo), hi)
            px, py = a[0] + (b[0] - a[0]) * t, a[1] + (b[1] - a[1]) * t
            off = math.dist((x, y), (px, py))
            if best is None or off < best[2]:
                best = (before + t * length, index, off)
        if best is None and near is not None:
            return self.locate(x, y)
        return best or (0.0, 0, float("inf"))


def flight_of(run_dir):
    """The run's flight from its CommunityShaders.log, or None."""
    log = Path(run_dir) / "CommunityShaders.log"
    if not log.exists():
        return None
    flight, from_s = None, 0.0
    for line in log.read_text(encoding="utf-8", errors="replace").splitlines():
        m = FLY_LINE.search(line)
        if m and flight is None:
            points = [(float(a), float(b)) for a, b in POINT.findall(m.group(6))]
            flight = (float(m.group(4)), float(m.group(5))), points, float(m.group(2))
            continue
        s = SEGMENT_LINE.search(line)
        if s and flight is not None:
            from_s = float(s.group(1))
    return Flight(*flight, from_s=from_s) if flight else None


def frame_times(flight, prints):
    """{serial: (flight seconds, leg)} for an instance's fingerprints, walking forward along the path."""
    out, near = {}, None
    for serial, _, _, x, y in sorted(prints):
        if near is None:
            distance, leg, _ = flight.locate(x, y, flight.from_s * flight.speed, WALK_WINDOW, WALK_WINDOW) if flight.from_s else flight.locate(x, y)
        else:
            distance, leg, _ = flight.locate(x, y, near)
        near = distance
        out[serial] = (distance / flight.speed, leg)
    return out


def annotate(run_dir, instance=None, segment_s=DEFAULT_SEGMENT_S):
    """(flight, events with fly_s, fly_leg and fly_segment added). Events of frames the fingerprints lack are placed by their eye."""
    run_dir = Path(run_dir)
    flight = flight_of(run_dir)
    names = scopes_in(run_dir)
    if not flight or not names:
        return flight, []
    scope = run_dir / "flickerscope" / (instance or names[0])
    times = frame_times(flight, fingerprints(scope))
    serials = sorted(times)
    events = _jsonl(scope / "events.jsonl")
    for e in events:
        serial = e.get("test_serial")
        if serial in times:
            t, leg = times[serial]
        elif serials and serial is not None:
            nearest = min(serials, key=lambda s: abs(s - serial))
            t, leg = times[nearest]
        else:
            eye = e.get("eye") or [0.0, 0.0]
            distance, leg, _ = flight.locate(eye[0], eye[1])
            t = distance / flight.speed
        e["fly_s"] = round(t, 2)
        e["fly_leg"] = leg + 1
        e["fly_segment"] = int(t // segment_s)
    return flight, events


def main(argv=None):
    parser = argparse.ArgumentParser(prog="cstest.flightpath", description=__doc__.split("\n\n")[0])
    parser.add_argument("run")
    parser.add_argument("--instance")
    parser.add_argument("--segment-s", type=float, default=DEFAULT_SEGMENT_S)
    parser.add_argument("--events", action="store_true", help="list every event with its flight time and crop")
    parser.add_argument("--json", action="store_true")
    args = parser.parse_args(argv)
    flight, events = annotate(args.run, args.instance, args.segment_s)
    if not flight:
        print("no flight in the run's log, or no flicker-scope instance")
        return 1
    if args.json:
        print(json.dumps(events, indent=1))
        return 0
    segments = {}
    for e in events:
        segments.setdefault(e["fly_segment"], []).append(e)
    print(f"flight: {len(flight.points)} legs, {flight.length:.0f} units at {flight.speed:.0f} a second = {flight.seconds:.1f} s"
          f"{f', run from {flight.from_s:g} s' if flight.from_s else ''}; {len(events)} events")
    suffix = "" if args.segment_s == DEFAULT_SEGMENT_S else f" --set fly.segment_s={args.segment_s:g}"
    for n in sorted(segments):
        found = segments[n]
        local = sum(1 for e in found if e.get("kind") == "local")
        legs = sorted({e["fly_leg"] for e in found})
        print(f"  segment {n:3d} ({n * args.segment_s:6.1f}-{(n + 1) * args.segment_s:6.1f} s, leg {','.join(map(str, legs))}): {len(found):4d} events "
              f"({local} local, {sum(1 for e in found if e.get('crop'))} cropped)  replay: --set fly.segment={n}{suffix}")
        if args.events:
            for e in sorted(found, key=lambda e: e["fly_s"]):
                print(f"      {e['fly_s']:7.2f} s  {e.get('kind')} {e.get('id')} hold {e.get('hold')} rect {e.get('rect_px')} spike {e.get('spike', 0):.3f}"
                      f"{'  ' + e['crop'] if e.get('crop') else ''}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
