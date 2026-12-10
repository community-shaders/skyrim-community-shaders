"""Flicker under a moving camera, from a recording flicker watch (`flicker-watch` with `:record`).

A frame-to-frame spike cannot tell flicker from motion once the camera moves a few pixels a frame, and a third-person camera
orbiting the player moves its eye every frame. A scripted camera path that comes back to the same views (a sweep back and forth)
gives another reference: each frame is compared with every other frame drawn from the same camera (eye and view rows within a
tolerance). A region that is wrong on some visits and right on the rest stands out against their median, whatever the motion.

Reads <watch>/record/frames.jsonl (a header line, then a line a frame with its "grid" place and "camera") and grid.bin
(240x135 cell lumas a frame, times 256). Tiles are 5x5 cells (40x40 pixels at 1080p), as in flicker.py.

    python tools/cs-test/cstest/revisit.py <run folder | watch folder | record folder> [--tolerance 0.003] [--luma 10] [--tiles 40]
"""

import argparse
import json
import statistics
import sys
from array import array
from pathlib import Path

TILE = 5


def record_dir(path):
    path = Path(path)
    if (path / "frames.jsonl").exists():
        return path
    if (path / "record" / "frames.jsonl").exists():
        return path / "record"
    found = sorted((path / "bursts").glob("*/record/frames.jsonl")) if (path / "bursts").exists() else []
    if not found:
        raise SystemExit(f"no recording watch (record/frames.jsonl) under {path}")
    return found[0].parent


def load(folder):
    """The header, the frames (with a grid and a camera) and each frame's tile means, in frame order."""
    lines = (folder / "frames.jsonl").read_text(encoding="utf-8").splitlines()
    header = json.loads(lines[0])
    cells_x, cells_y = header["cells"]
    raw = array("H")
    with open(folder / "grid.bin", "rb") as f:
        raw.frombytes(f.read())
    per = cells_x * cells_y
    frames = []
    for line in lines[1:]:
        try:
            frame = json.loads(line)
        except json.JSONDecodeError:
            continue  # the last line of a game that exited mid-write
        if (frame["grid"] + 1) * per <= len(raw) and len(frame.get("camera", [])) == 12:
            frames.append(frame)
    tiles_x, tiles_y = cells_x // TILE, cells_y // TILE
    scale = 1.0 / (256 * TILE * TILE)
    tiles = []
    for frame in frames:
        base = frame["grid"] * per
        sums = [0] * (tiles_x * tiles_y)
        for y in range(tiles_y * TILE):
            row = raw[base + y * cells_x: base + y * cells_x + tiles_x * TILE]
            t0 = (y // TILE) * tiles_x
            for tx in range(tiles_x):
                sums[t0 + tx] += sum(row[tx * TILE: tx * TILE + TILE])
        tiles.append([s * scale for s in sums])
    return header, frames, tiles, tiles_x, tiles_y


def camera_distance(a, b):
    """As the watch measures it: the largest change of a view row entry, or of the eye in units of 100 game units."""
    return max(abs(x - y) * (0.01 if i < 3 else 1.0) for i, (x, y) in enumerate(zip(a, b)))


def views(frames, tolerance):
    """Groups of frames drawn from the same camera: each frame joins the first group whose first frame is within tolerance."""
    groups = []
    for i, frame in enumerate(frames):
        for group in groups:
            if camera_distance(frames[group[0]]["camera"], frame["camera"]) <= tolerance:
                group.append(i)
                break
        else:
            groups.append([i])
    return groups


def analyse(folder, tolerance=0.003, luma=10.0, min_tiles=40):
    header, frames, tiles, tiles_x, tiles_y = load(folder)
    width = header.get("width") or tiles_x * 40
    height = header.get("height") or tiles_y * 40
    px_x, px_y = width / tiles_x, height / tiles_y
    groups = views(frames, tolerance)
    compared, off_counts, hits = 0, [], []
    for group in groups:
        if len(group) < 5:
            continue  # too few visits for a median that the wrong ones cannot move
        median = [statistics.median(tiles[i][t] for i in group) for t in range(tiles_x * tiles_y)]
        for i in group:
            compared += 1
            diff = [tiles[i][t] - median[t] for t in range(len(median))]
            off = [t for t, d in enumerate(diff) if abs(d) > luma]
            off_counts.append(len(off))
            if len(off) < min_tiles:
                continue
            # The region's bounds: the columns and rows with at least a quarter of the most crowded one's off tiles, so a few stray
            # tiles elsewhere do not stretch it to the screen's edges.
            cols = [sum(1 for t in off if t % tiles_x == x) for x in range(tiles_x)]
            rows = [sum(1 for t in off if t // tiles_x == y) for y in range(tiles_y)]
            xs = [x for x, c in enumerate(cols) if c * 4 >= max(cols)]
            ys = [y for y, c in enumerate(rows) if c * 4 >= max(rows)]
            dark = sum(1 for t in off if diff[t] < 0)
            ratios = [tiles[i][t] / median[t] for t in off if median[t] > 1]
            frame = frames[i]
            hits.append({"frame": i, "present": frame.get("present"), "snapshot": frame.get("snapshot"),
                         "repeat": frame.get("repeat", False), "tiles": len(off), "dark": dark,
                         "ratio": round(statistics.median(ratios), 3) if ratios else None,
                         "x": [round(min(xs) * px_x), round((max(xs) + 1) * px_x)],
                         "y": [round(min(ys) * px_y), round((max(ys) + 1) * px_y)],
                         "visits": len(group), "camera": frame["camera"]})
    hits.sort(key=lambda h: h["frame"])
    # Consecutive frames make one occurrence.
    occurrences = []
    for hit in hits:
        if occurrences and hit["frame"] - occurrences[-1][-1]["frame"] <= 2:
            occurrences[-1].append(hit)
        else:
            occurrences.append([hit])
    return {"frames": len(frames), "views": len(groups), "compared": compared,
            "median_off_tiles": statistics.median(off_counts) if off_counts else None,
            "occurrences": occurrences}


def lines(found):
    out = [f"{found['frames']} frames, {found['views']} camera views, {found['compared']} compared with their view's other visits; "
           f"median {found['median_off_tiles']} tiles off a frame; {len(found['occurrences'])} occurrences"]
    for occurrence in found["occurrences"]:
        worst = max(occurrence, key=lambda h: h["tiles"])
        presents = ", ".join(f"{h['present']}{' (repeat)' if h['repeat'] else ''}" for h in occurrence)
        kind = "dark" if worst["dark"] * 2 > worst["tiles"] else "bright"
        out.append(f"  frames {occurrence[0]['frame']}-{occurrence[-1]['frame']} (Presents {presents}): {worst['tiles']} tiles {kind}, "
                   f"x {worst['x'][0]}-{worst['x'][1]} y {worst['y'][0]}-{worst['y'][1]}, luma x{worst['ratio']}, "
                   f"{worst['visits']} visits of the view")
    return out


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("path")
    parser.add_argument("--tolerance", type=float, default=0.003, help="camera distance for the same view (view rows, eye/100)")
    parser.add_argument("--luma", type=float, default=10.0, help="a tile is off when its mean is this far from its view's median")
    parser.add_argument("--tiles", type=int, default=40, help="tiles off for a frame to count")
    parser.add_argument("--json", action="store_true")
    args = parser.parse_args(argv)
    found = analyse(record_dir(args.path), args.tolerance, args.luma, args.tiles)
    print(json.dumps(found, indent=1) if args.json else "\n".join(lines(found)))
    return 1 if found["occurrences"] else 0


if __name__ == "__main__":
    sys.exit(main())
