"""What covered each cell during a run with CS_LOD_COVERAGE (the lod-handover config).

  python tools/cs-test/lodcoverage.py <run folder>... [--worst N]

Reads lod-coverage.csv and prints, for each handover fault, how many cells had it, for how long in all and at worst:

- object LOD over a loaded cell: the cell is attached with all its references' 3D, and object LOD segments of it are still on;
- object LOD hidden early: the cell is not attached, yet all of its segments are off;
- land lowered early: the cell is in the range where the LOD land is lowered, and its own land is not loaded;
- object LOD block no node holds: shown, near the loaded grid, and not the block of any quadtree node (a swap's outgoing block is
  one until its flip);
- no land: a level 4 square within the loaded cells' surroundings with no terrain block over it.
"""
import argparse
import collections
import csv
import pathlib

ATTACHED = 7


def faults(c):
    on = c["segments_on"] > 0
    attached = c["state"] == ATTACHED
    if attached and c["pending"] <= 0 and on:
        yield "object LOD over a loaded cell" if c["object_level"] == 4 else "coarse object LOD over a loaded cell"
    if attached and on and c.get("refs_seen", 0) > 0:
        yield "  of it, full objects show too"
    if attached and on and c.get("refs", 0) > 0 and c.get("refs_whole", 0) * 2 >= c.get("refs", 0):
        yield "  of it, the full objects at least half faded in"
    if attached and c["segments"] and not on and c.get("refs", 0) > 0 and c.get("refs_whole", 0) * 2 < c.get("refs", 0):
        yield "object LOD hidden before the full objects show"
    if attached and c["pending"] <= 0 and c["hide"] == 1 and on:
        yield "  of it, past the engine's hide time"
    if c["large_refs"] and c["large_shown"] == c["large_refs"] and c["large_on"]:
        yield "LOD over loaded large references"
        if c.get("large_seen", 0) > 0:
            yield "  of it, large references show too"
    if c["large"] and not c["large_on"] and c["large_shown"] < c["large_refs"]:
        yield "LOD of large references hidden early"
    if c["trees_over"]:
        yield "tree LOD over a full tree"
    if c["trees_over_faded"]:
        yield "  of it, the full tree is faded in"
    if c.get("trees_missing", 0) > 0:
        yield "neither the tree LOD nor the full tree shows"
    if attached and c["trees_unmatched"]:
        yield "tree LOD of a loaded cell not matched to its tree"
    if not attached and c["segments"] and not on:
        yield "object LOD hidden early"
    if c["range"] == 1 and c["land"] != 1:
        yield "land lowered early"
    if c["range"] == 0 and c["land"] != 1 and c["terrain_blocks"] == 0:
        yield "no land on a cell near the grid"
    if c["terrain_blocks"] > 1:
        yield "two terrain blocks over a cell"


def read(path):
    spans = collections.defaultdict(list)  # fault -> [(ms, start, key)]
    open_ = {}
    end = 0.0
    counts = collections.Counter()

    def close(key, now, keep=()):
        for fault in [f for (k, f) in open_ if k == key]:
            if fault not in keep:
                start = open_.pop((key, fault))
                spans[fault].append((now - start, start, key))

    with open(path, newline="") as f:
        rows = csv.reader(f)
        header = next(rows)
        width = len(header)
        least = {"cell": width, "gone": 5, "grid": 7, "above": 4, "land": 7, "stray": 5}
        grid = None
        for row in rows:
            if len(row) < 4 or len(row) < least.get(row[2], 0) or not row[-1]:
                break  # the game ended in the middle of this row
            ms, update, kind = float(row[0]), int(row[1]), row[2]
            end = ms
            if kind == "grid":
                grid = (int(row[3]), int(row[4]))
                counts["grid moves"] += 1
                counts["size"], counts["nodes"] = int(row[5]), int(row[6])
            elif kind == "above":
                counts["above max height " + row[3]] += 1
            elif kind == "cell":
                key = (int(row[3]), int(row[4]))
                now = set(faults(dict(zip(header[5:], map(int, row[5:])))))
                close(key, ms, now)
                for fault in now:
                    open_.setdefault((key, fault), ms)
            elif kind == "gone":
                close((int(row[3]), int(row[4])), ms)
            elif kind == "stray":
                now = {"object LOD block no node holds, near the grid"} if int(row[3]) > 0 else set()
                close("stray", ms, now)
                for fault in now:
                    open_.setdefault(("stray", fault), ms)
            elif kind == "land":
                key = ("land", int(row[3]), int(row[4]))
                blocks = int(row[5])
                distance = max(abs(key[1] + 2 - grid[0]), abs(key[2] + 2 - grid[1])) if grid else 0
                now = {"no land block, %s cells away" % ("under 10" if distance < 10 else "10-20" if distance < 20 else "20-50")} if blocks == 0 else set()
                close(key, ms, now)
                for fault in now:
                    open_.setdefault((key, fault), ms)
        updates = update
    for key, fault in list(open_):
        spans[fault].append((end - open_[(key, fault)], open_[(key, fault)], key))
    return spans, counts, end, updates


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("runs", nargs="+", type=pathlib.Path)
    parser.add_argument("--worst", type=int, default=0, help="list the N longest of each fault: seconds, start, place")
    args = parser.parse_args()
    for run in args.runs:
        spans, counts, end, updates = read(run / "lod-coverage.csv" if run.is_dir() else run)
        print(f"{run.name}: {end / 1000:.0f} s, {updates} updates, {dict(counts)}")
        for fault in sorted(spans, key=str.strip):
            times = sorted(s[0] for s in spans[fault])
            print(f"  {fault:44} {len(times):6} times, {sum(times) / 1000:9.1f} cell s, median {times[len(times) // 2]:8.0f} ms, p95 {times[int(len(times) * 0.95)]:8.0f}, max {times[-1]:8.0f}")
            for ms, start, key in sorted(spans[fault], reverse=True)[:args.worst]:
                print(f"      {ms / 1000:7.2f} s from {start / 1000:7.2f} at {key}")


if __name__ == "__main__":
    main()
