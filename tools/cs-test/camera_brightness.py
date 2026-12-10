"""Reads a camera-brightness run (configs/camera-brightness*.toml): the frame's brightness pinned, turned and back.

For each grid burst, prints the mean luma of the whole frame and of its top third (the hall's back wall, away from the player's
body, which turns with the game camera), and each against the "pinned" burst of the same round (camera-brightness: "" and "2";
a round without its own pinned burst, such as camera-brightness-sun's "turned1", takes "pinned") and kind (the frame, or the main target before tonemapping: "...main"). With the drawn camera pinned, the turned and back bursts
should match pinned within the bursts' own spread; a turned burst off by more reads the game camera.

Usage: python camera_brightness.py <run directory>
"""

import argparse
import json
import sys
from pathlib import Path

import numpy as np


def load(burst: Path) -> np.ndarray:
    meta = json.loads((burst / "burst.json").read_text())
    w, h = meta["cells"]
    return np.fromfile(burst / "grid.bin", dtype=np.uint16).astype(np.float64).reshape(-1, h, w)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("run", type=Path)
    args = parser.parse_args()

    bursts = args.run / "bursts"
    if not bursts.exists():
        print("camera_brightness: no bursts")
        return 2
    rows = {}
    for burst in sorted(bursts.iterdir()):
        if not (burst / "grid.bin").exists():
            continue
        grids = load(burst)
        top = grids[:, : grids.shape[1] // 3, :]
        rows[burst.name] = (grids.mean(axis=(1, 2)), top.mean(axis=(1, 2)))

    print(f"{'burst':<12} {'frame':>9} {'spread':>7} {'vs pinned':>10} {'top':>9} {'spread':>7} {'vs pinned':>10}")
    for name, (full, top) in rows.items():
        # The pinned burst of the same round ("", "2") and kind (frame or main target).
        kind = "main" if name.endswith("main") else ""
        stem = name[: -len(kind)] if kind else name
        round_tag = stem[-1] if stem[-1].isdigit() else ""
        base = rows.get(f"pinned{round_tag}{kind}") or rows.get(f"pinned{kind}")

        def against(values: np.ndarray, reference: np.ndarray | None) -> str:
            if reference is None:
                return ""
            return f"{100.0 * (values.mean() / reference.mean() - 1.0):+.2f}%"

        print(
            f"{name:<12} {full.mean():9.1f} {100.0 * np.ptp(full) / full.mean():6.2f}% {against(full, base[0] if base else None):>10}"
            f" {top.mean():9.1f} {100.0 * np.ptp(top) / top.mean():6.2f}% {against(top, base[1] if base else None):>10}"
        )
    return 0


if __name__ == "__main__":
    sys.exit(main())
