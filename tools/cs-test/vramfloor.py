#!/usr/bin/env python3
"""Owner table of the vram-json dumps of a run: what the kernel counts, by who holds it, and what no one accounts for.

    vramfloor.py <run folder> [--rows N] [--owner TEXT]     One column per dump. --rows lists the N largest rows of each owner that matches.
"""
import argparse
import json
import sys
from collections import Counter, defaultdict
from pathlib import Path

import compare

MIB = 1024 * 1024
NOT_COUNTED = 2


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("run")
    parser.add_argument("--rows", type=int, default=0)
    parser.add_argument("--owner", default="")
    parser.add_argument("--min", type=float, default=1.0, help="leave out owners below this many MiB everywhere")
    parser.add_argument("--reconciliation", action="store_true")
    args = parser.parse_args()
    dumps = compare.dumps(args.run)
    if not dumps:
        sys.exit("no dumps")
    owners = {}
    for mark, dump in dumps.items():
        table = Counter()
        for row in dump["rows"]:
            if row["deviceLocal"] and not row["flags"] & NOT_COUNTED:
                table[row["owner"]] += row["bytes"]
        owners[mark] = table
    names = sorted(set().union(*owners.values()), key=lambda n: -max(t[n] for t in owners.values()))
    print(f"{'MiB':42}" + "".join(f"{m[:14]:>15}" for m in dumps))
    print(f"{'kernel':42}" + "".join(f"{d['kernel']['localUsage'] / MIB:15.0f}" for d in dumps.values()))
    print(f"{'kernel, system memory':42}" + "".join(f"{d['kernel']['nonLocalUsage'] / MIB:15.0f}" for d in dumps.values()))
    for name in names:
        if max(t[name] for t in owners.values()) >= args.min * MIB:
            print(f"{name[:41]:42}" + "".join(f"{owners[m][name] / MIB:15.1f}" for m in dumps))
    print(f"{'rows in all':42}" + "".join(f"{sum(owners[m].values()) / MIB:15.0f}" for m in dumps))
    if args.reconciliation:
        for mark, dump in dumps.items():
            print(f"\n{mark}")
            for line in dump["reconciliation"]:
                print(f"  {'  ' * line['depth']}{line['label'][:60]:60} {line['bytes'] / MIB:9.1f}")
            for name, group in dump["relocation"]["memoryGroups"].items():
                print(f"  group {name:22} {group['blocks']:4} blocks {group['blockBytes'] / MIB:8.1f}, used {group['allocationBytes'] / MIB:8.1f} in {group['allocations']}")
    if args.rows:
        for mark, dump in dumps.items():
            print(f"\n{mark}")
            same = defaultdict(lambda: [0, 0])
            for row in dump["rows"]:
                if row["deviceLocal"] and args.owner.lower() in (row["owner"] + "/" + row["name"]).lower():
                    entry = same[(row["owner"], row["name"], row["detail"], row["flags"])]
                    entry[0] += row["bytes"]
                    entry[1] += 1
            for (owner, name, detail, flags), (size, count) in sorted(same.items(), key=lambda e: -e[1][0])[: args.rows]:
                print(f"  {size / MIB:8.1f} x{count:<4} {owner[:26]:26} {name[:58]:58} {detail[:60]} f{flags}")


if __name__ == "__main__":
    main()
