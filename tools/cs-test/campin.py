"""Reads a campin run (configs/campin.toml): where the pinned frames changed while the game camera swept.

With the drawn camera pinned, the "still" and "after" bursts (mouse idle, before and after the sweep) hold the noise floor of each
grid cell: jitter, temporal accumulation and what changes with time alone. The "swept" burst is taken while the game camera orbits. A cell whose frame-to-frame change in the swept burst stands
well above its still change depends on the game's camera. Prints the cells above the threshold, grouped by screen region, and
exits 1 when any are found. The player's own cells are expected to change: with time stopped the head still tracks the camera's
heading, which is game state. Flagged cells away from the player are the finding.

Usage: python campin.py <run directory> [--factor 3]
"""

import argparse
import json
import sys
from pathlib import Path

import numpy as np


# A frame whose whole-screen change is this many times the burst's median is a glitch, not a dependence (the render-resolution
# frame in docs/development/dclf-open-defects.md). It and the frames after it, while the upscaler's history recovers, are left out.
GLITCH_FACTOR = 20.0
GLITCH_RECOVERY = 12


def changes(grids: np.ndarray) -> tuple[np.ndarray, int]:
    """Mean absolute change between consecutive frames, per cell, without glitch frames; and how many changes were left out."""
    steps = np.abs(np.diff(grids, axis=0))
    whole = steps.mean(axis=(1, 2))
    keep = np.ones(len(steps), bool)
    for i in np.nonzero(whole > GLITCH_FACTOR * np.median(whole))[0]:
        keep[i : i + GLITCH_RECOVERY] = False
    if not keep.any():
        keep[:] = True
    return steps[keep].mean(axis=0), int((~keep).sum())


def load(burst: Path) -> np.ndarray:
    meta = json.loads((burst / "burst.json").read_text())
    w, h = meta["cells"]
    return np.fromfile(burst / "grid.bin", dtype=np.uint16).astype(np.float64).reshape(-1, h, w)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("run", type=Path)
    parser.add_argument("--factor", type=float, default=3.0, help="swept change over still change that flags a cell")
    args = parser.parse_args()

    bursts = args.run / "bursts"
    still, swept = load(bursts / "still"), load(bursts / "swept")
    after = load(bursts / "after") if (bursts / "after").exists() else None
    if still.shape[1:] != swept.shape[1:] or len(still) < 3 or len(swept) < 3:
        print(f"campin: bursts do not match ({still.shape} still, {swept.shape} swept)")
        return 2
    # Mean absolute change between consecutive frames, per cell.
    floor, dropped = changes(still)
    if after is not None and after.shape[1:] == still.shape[1:] and len(after) >= 3:
        after_floor, after_dropped = changes(after)
        floor = np.maximum(floor, after_floor)
        dropped += after_dropped
    moved, swept_dropped = changes(swept)
    dropped += swept_dropped
    # A cell's floor is its own idle change or the screen's median one, whichever is larger: a cell that happened to hold still
    # in the idle bursts would otherwise flag on ordinary jitter.
    flagged = moved > args.factor * np.maximum(floor, np.median(floor))
    h, w = moved.shape
    print(f"campin: {still.shape[0]} still and {swept.shape[0]} swept frames of {w}x{h} cells; {dropped} frame changes left out as glitches")
    print(f"  mean change: still {floor.mean():.2f}, swept {moved.mean():.2f}; flagged cells {int(flagged.sum())} of {w * h}")
    if not flagged.any():
        print("  no cell follows the game camera")
        return 0
    # Thirds of the screen, so a reader sees where the dependence is.
    names = ["top", "middle", "bottom"]
    for ry in range(3):
        for rx, col in enumerate(["left", "centre", "right"]):
            ys, xs = slice(ry * h // 3, (ry + 1) * h // 3), slice(rx * w // 3, (rx + 1) * w // 3)
            n = int(flagged[ys, xs].sum())
            if n:
                print(f"  {names[ry]} {col}: {n} cells, swept {moved[ys, xs][flagged[ys, xs]].mean():.1f} vs still {floor[ys, xs][flagged[ys, xs]].mean():.1f}")
    return 1


if __name__ == "__main__":
    sys.exit(main())
