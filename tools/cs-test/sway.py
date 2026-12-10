"""Foliage motion in a burst (plans/tree-sway.md): how much a still view's pixels move from frame to frame.

    python tools/cs-test/sway.py <run folder or burst folder> [--burst tree] [--box x0,y0,x1,y1] [--heat out.png]

Reads the burst's kept PNGs (keep_pngs) in frame order, as 8-bit luma, inside a box of pixels (by default the whole frame;
tree-sway.toml's notes give the boxes that hold only foliage). It prints:

- step: the mean absolute luma change between consecutive frames, the region's average (wind moves leaves every frame);
- drift: the largest mean absolute change from the first frame to any later one (how far the leaves swing over the burst);
- moving: the share of the region's pixels whose luma spread (max - min over the burst) is above 24, leaves that swing
  across their background rather than antialiasing noise.

A still tree scores close to the noise floor of temporal antialiasing; a swaying one is several times above it. --heat writes
each pixel's spread as a grey image, for looking at where the motion is.
"""

import argparse
import json
import sys
from pathlib import Path

import numpy as np
from PIL import Image

SPREAD_MOVING = 24


def burst_folder(path, name):
    path = Path(path)
    if (path / "burst.json").exists():
        return path
    folder = path / "bursts" / name
    if not (folder / "burst.json").exists():
        sys.exit(f"no burst '{name}' in {path}")
    return folder


def luma(png):
    rgb = np.asarray(Image.open(png).convert("RGB"), dtype=np.float32)
    return rgb[..., 0] * 0.299 + rgb[..., 1] * 0.587 + rgb[..., 2] * 0.114


def score(folder, box, heat=None):
    pngs = sorted(p for p in folder.glob("f*.png") if p.stem[1:].isdigit())
    if len(pngs) < 2:
        sys.exit(f"{folder}: fewer than two PNGs (the burst needs keep_pngs)")
    frames = []
    for png in pngs:
        y = luma(png)
        x0, y0, x1, y1 = box or (0, 0, y.shape[1], y.shape[0])
        frames.append(y[y0:y1, x0:x1])
    stack = np.stack(frames)
    steps = np.abs(np.diff(stack, axis=0)).mean(axis=(1, 2))
    drift = np.abs(stack[1:] - stack[0]).mean(axis=(1, 2))
    spread = stack.max(axis=0) - stack.min(axis=0)
    result = {
        "frames": len(pngs),
        "step": float(steps.mean()),
        "drift": float(drift.max()),
        "moving": float((spread > SPREAD_MOVING).mean()),
    }
    if heat:
        Image.fromarray(np.clip(spread * 2.0, 0, 255).astype(np.uint8)).save(heat)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("path", help="a run folder or a burst folder")
    parser.add_argument("--burst", default="tree", help="the burst's name in a run folder")
    parser.add_argument("--box", help="the region, x0,y0,x1,y1 in pixels (default: the whole frame)")
    parser.add_argument("--heat", help="write each pixel's luma spread over the burst to this PNG")
    parser.add_argument("--json", action="store_true", help="print the result as JSON")
    args = parser.parse_args()
    box = tuple(int(v) for v in args.box.split(",")) if args.box else None
    result = score(burst_folder(args.path, args.burst), box, args.heat)
    if args.json:
        print(json.dumps(result))
    else:
        print(f"{result['frames']} frames: step {result['step']:.2f}, drift {result['drift']:.2f}, moving {result['moving'] * 100:.1f}%")


if __name__ == "__main__":
    main()
