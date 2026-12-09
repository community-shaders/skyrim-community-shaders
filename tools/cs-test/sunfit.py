"""The sun cascades' coverage of the drawn camera in each marked phase of a run with the sun trace and the stall probe.

    python tools/cs-test/sunfit.py <run folder>

Compose a pan run with the trace: native-vulkan+camfix-pan+camfix+sun-trace. Per phase, from the trace's rows
(CommunityShaders-ShadowTrace.csv; a row every 10 clean renders and every failing one): the rows and the failing ones, the
largest angle between the drawn camera and the one the game half fitted the cascades to, how many cascade rows the refit
moved, and per cascade the drawn slice's reach past its map (texels outside the drawn rectangle, and past the far plane as a
fraction of the depth range) beside the fitted slice's reach past the game half's map, and how far the map draw and the mask's
transform disagree. With the refit, the drawn reach stays at the fitted reach at any turn, and draw against mask stays under
half a texel.
"""

import csv
import sys
from pathlib import Path


def find(run, name):
    hits = sorted(Path(run).rglob(name))
    if not hits:
        sys.exit(f"no {name} under {run}")
    return hits[0]


def number(row, key):
    try:
        return float(row.get(key) or 0.0)
    except ValueError:
        return 0.0


def main():
    run = sys.argv[1]
    marks = []
    with open(find(run, "stall-updates.csv"), newline="") as f:
        for row in csv.DictReader(f):
            for name in row["mark"].split():
                marks.append((int(row["end_ns"]), name))
    rows = []
    with open(find(run, "CommunityShaders-ShadowTrace.csv"), newline="") as f:
        for row in csv.DictReader(f):
            row["_ns"] = int(number(row, "ms") * 1e6)
            rows.append(row)
    rows.sort(key=lambda r: r["_ns"])
    marks.sort()
    if not rows:
        sys.exit("the trace has no rows")
    print(f"{len(rows)} trace rows, {sum(1 for r in rows if r.get('bad') == '1')} failing")
    phases = [(rows[0]["_ns"], "start")] + marks
    for (start, name), (end, _) in zip(phases, phases[1:] + [(rows[-1]["_ns"] + 1, "")]):
        phase = [r for r in rows if start <= r["_ns"] < end]
        if not phase:
            continue
        bad = [r for r in phase if r.get("bad") == "1"]
        turn = max(number(r, "drawn_fit_deg") for r in phase)
        line = f"{name:12} {len(phase):5} rows {len(bad):4} failing, turn max {turn:6.2f} deg"
        for c in range(3):
            if not any(f"c{c}_drawn_out_texels" in r for r in phase[:1]):
                continue
            if all(number(r, f"c{c}_end") == 0.0 for r in phase):
                continue
            refit = sum(1 for r in phase if r.get(f"c{c}_refit") == "1")
            drawn = max(number(r, f"c{c}_drawn_out_texels") for r in phase)
            fitted = max(number(r, f"c{c}_fit_out_texels") for r in phase)
            added = max(number(r, f"c{c}_drawn_out_texels") - number(r, f"c{c}_fit_out_texels") for r in phase)
            far = max(number(r, f"c{c}_drawn_out_far") for r in phase)
            mask = max(number(r, f"c{c}_draw_vs_mask_texels") for r in phase)
            line += (
                f" | c{c}: refit {refit:4}, out {drawn:7.1f} tx (fitted {fitted:6.1f}, added {added:7.1f}), far {far:.5f}, draw vs mask {mask:.2f} tx"
            )
        print(line)
        for r in bad[:3]:
            print(f"    render {r.get('render')}: {r.get('problems', '').strip()}")


if __name__ == "__main__":
    main()
