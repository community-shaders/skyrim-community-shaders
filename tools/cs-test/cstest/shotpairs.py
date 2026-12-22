"""expect.shot_pairs: two shots of one run that must show the same picture, or must not.

For one view drawn two ways, such as land through its virtual texture and land that blends its layers itself. The shots are taken seconds
apart with the time, weather and AI held, so what is left is wind, particles and TAA. Each shot becomes a grid of cells with their mean
colour. A cell is off when a channel's mean moved more than cell_off (8-bit). Too many off cells in the region fail the pair, and so does a
region whose mean colour moved. A pair with exposure set may differ in the whole region's brightness and tint.
"""

from pathlib import Path

import shotdiff  # tools/cs-test, beside cs_test.py: the standard library PNG reader

from .collect import shots_in

CELL = 24  # pixels a side
FIELDS = {"a": str, "b": str, "region": list, "cell_off": (int, float), "max_off": (int, float), "max_mean": (int, float), "min_off": (int, float), "exposure": bool}


def check_expect(pairs):
    """expect.shot_pairs' fields and types; returns the error text, or ''."""
    for name, pair in pairs.items():
        if not isinstance(pair, dict):
            return f"expect.shot_pairs.{name} takes a table"
        for key, value in pair.items():
            if key not in FIELDS:
                return f"unknown key 'expect.shot_pairs.{name}.{key}' (known: {', '.join(FIELDS)})"
            if not isinstance(value, FIELDS[key]) or (isinstance(value, bool) and FIELDS[key] is not bool):
                return f"expect.shot_pairs.{name}.{key} does not take {value!r}"
        if "a" not in pair or "b" not in pair:
            return f"expect.shot_pairs.{name} needs a and b: the names of its two shots"
        region = pair.get("region", [0, 0, 1, 1])
        if len(region) != 4 or not (0 <= region[0] < region[2] <= 1 and 0 <= region[1] < region[3] <= 1):
            return f"expect.shot_pairs.{name}.region takes [left, top, right, bottom] as shares of the picture"
    return ""


def _cells(path, region):
    """The mean colours of the region's cells, by row."""
    width, height, rows = shotdiff.read_rgb(path)
    left, top, right, bottom = (int(region[0] * width), int(region[1] * height), int(region[2] * width), int(region[3] * height))
    out = []
    for y in range(top, bottom - CELL + 1, CELL):
        line = []
        for x in range(left, right - CELL + 1, CELL):
            sums = [0, 0, 0]
            for row in rows[y:y + CELL]:
                span = row[x * 3:(x + CELL) * 3]
                for c in range(3):
                    sums[c] += sum(span[c::3])
            line.append([s / (CELL * CELL) for s in sums])
        out.append(line)
    return out


def _match_exposure(reference, cells):
    """cells with each channel scaled so that its mean is the reference's."""
    scale = []
    for c in range(3):
        wanted, has = (sum(cell[c] for row in grid for cell in row) for grid in (reference, cells))
        scale.append(wanted / has if has else 1.0)
    return [[[value * k for value, k in zip(cell, scale)] for cell in row] for row in cells]


def evaluate(a, b, region, cell_off, exposure=False):
    """The share of cells that are off, the largest channel difference of the region's mean, and the worst cell's difference and place."""
    left, right = _cells(a, region), _cells(b, region)
    if len(left) != len(right) or not left or len(left[0]) != len(right[0]):
        raise ValueError("the shots differ in size")
    if exposure:
        right = _match_exposure(left, right)
    off, count, worst, at, means = 0, 0, 0.0, (0, 0), [0.0, 0.0, 0.0]
    for y, (la, lb) in enumerate(zip(left, right)):
        for x, (ca, cb) in enumerate(zip(la, lb)):
            differences = [q - p for p, q in zip(ca, cb)]
            most = max(abs(d) for d in differences)
            means = [m + d for m, d in zip(means, differences)]
            off += most > cell_off
            count += 1
            if most > worst:
                worst, at = most, (x, y)
    return {"off": off / count, "mean": max(abs(m) / count for m in means), "worst": worst, "worst_cell": at, "cells": count}


def check_run(harness, run_dir):
    """expect.shot_pairs against the run's shots. "failures" is empty when every pair held."""
    pairs = dict(harness.get("shot_pairs") or {})
    if not pairs:
        return {"checked": False, "pairs": {}, "failures": []}
    shots = {name: Path(run_dir) / "shots" / f"{name}.png" for name in shots_in(run_dir) if (Path(run_dir) / "shots" / f"{name}.png").exists()}
    found, failures = {}, []
    for name, pair in pairs.items():
        missing = [shot for shot in (pair["a"], pair["b"]) if shot not in shots]
        if missing:
            failures.append(f"shot_pairs: {name} has no shot {', '.join(missing)}")
            continue
        try:
            result = evaluate(shots[pair["a"]], shots[pair["b"]], pair.get("region", [0, 0, 1, 1]), pair.get("cell_off", 12), pair.get("exposure", False))
        except ValueError as error:
            failures.append(f"shot_pairs: {name}: {error}")
            continue
        found[name] = result
        if "min_off" in pair:
            if result["off"] < pair["min_off"]:
                failures.append(f"shot_pairs: {name}: {result['off']:.1%} of the cells differ, fewer than {pair['min_off']:.1%}, so it shows nothing")
            continue
        if result["off"] > pair.get("max_off", 0.02):
            failures.append(f"shot_pairs: {name}: {result['off']:.1%} of the cells differ by more than {pair.get('cell_off', 12)}, over {pair.get('max_off', 0.02):.1%}; worst {result['worst']:.0f} at cell {result['worst_cell']}")
        if result["mean"] > pair.get("max_mean", 4):
            failures.append(f"shot_pairs: {name}: the mean colour moved by {result['mean']:.1f}, over {pair.get('max_mean', 4)}")
    return {"checked": True, "pairs": found, "failures": failures}


def text(result):
    if not result["checked"]:
        return ""
    return "pairs off: " + ", ".join(f"{name} {found['off']:.1%}" for name, found in result["pairs"].items())
