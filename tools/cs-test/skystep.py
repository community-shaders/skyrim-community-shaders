"""The sky's step on a snapshot's first render (configs/interp-sky.toml, plans/skyflicker.md).

For each burst of a run: the mean 8-bit luma of the top 40% of the frame, and its change from the previous frame grouped by the
frame's render index within its snapshot (i0 = the snapshot's first render, i1 = its first repeat, ...). A sky that dips on each
first render and recovers over the repeats shows as a negative i0 and positive i1.. of about the same total; a steady sky as values
near 0 at every index.

usage: python tools/cs-test/skystep.py <run folder> [...]
"""

import sys
from pathlib import Path

from cstest import flicker


def steps(burst_dir):
    meta, frames, grids = flicker.load(burst_dir)
    width, height = meta["cells"]
    cells = width * height * 2 // 5
    top = [sum(g[:cells]) / cells for g in grids]
    index, k = [], 0
    for frame in frames:
        k = 0 if not frame["repeat"] else k + 1
        index.append(k)
    by_index = {}
    for i in range(1, len(frames)):
        by_index.setdefault(index[i], []).append(top[i] - top[i - 1])
    return {k: (sum(v) / len(v), len(v)) for k, v in sorted(by_index.items())}


def main(argv):
    for run in argv:
        for burst in sorted(Path(run).glob("bursts/*/burst.json")):
            parts = " ".join(f"i{k}:{mean:+.2f} (n{n})" for k, (mean, n) in steps(burst.parent).items() if k < 6)
            print(f"{Path(run).name} {burst.parent.name}: {parts}")


if __name__ == "__main__":
    main(sys.argv[1:])
