#!/usr/bin/env python3
"""Compares runs' memory: kernel memory at each mark, and who holds it from each run's VRAM dumps.

    compare.py <run folder> <run folder> ...        One table per run set, columns in the order given.
    compare.py --owners <mark> <run folder> ...     Largest owners at that mark, side by side.
    compare.py --peaks <run folder> ...             Peak of the once-a-second rows, overall and per stretch.

A run folder is <Root>/runs/<id>. Kernel numbers come from CS-AB-memory.csv (CS_AB_PROBE=1, the same counter in every
build); owner numbers come from the dump written just after a mark (the nth dump belongs to the nth mark that has one).
Private bytes are the commit charge, which counts driver regions that are not in RAM (the NVIDIA driver commits 3-4 GB of
them in the graph modes); the working set is the process's pages in RAM. Both are shown. Files written before the probe
had peakWorkingSetMiB show "-" for it.
"""
import csv
import glob
import json
import os
import re
import sys
from collections import Counter, OrderedDict

MIB = 1024 * 1024


NUMBERS = ("epochMs", "frame", "localMiB", "budgetMiB", "nonLocalMiB", "privateMiB", "workingSetMiB", "peakWorkingSetMiB")


def read_rows(folder):
    """The probe's rows, numbers as ints. A column the file lacks (an older probe) is None."""
    with open(os.path.join(folder, "CS-AB-memory.csv"), newline="", encoding="utf-8", errors="replace") as f:
        return [{**r, **{k: int(r[k]) if r.get(k) not in (None, "") else None for k in NUMBERS}} for r in csv.DictReader(f)]


def peak(rows, key):
    values = [r[key] for r in rows if r[key] is not None]
    return max(values) if values else None


def text(value):
    return "-" if value is None else str(value)


def marks(folder):
    result = OrderedDict()
    for row in read_rows(folder):
        if row["label"]:
            result[row["label"].split(" @")[0]] = row
    return result


def dumps(folder):
    """Each dump, by the mark just before it in time."""
    table = marks(folder)
    result = {}
    for path in sorted(glob.glob(os.path.join(folder, "CommunityShaders-VRAM-*.json"))):
        stamp = int(re.search(r"VRAM-(\d+)", path).group(1))
        best = None
        for name, row in table.items():
            if row["epochMs"] <= stamp + 2000 and (best is None or row["epochMs"] > table[best]["epochMs"]):
                best = name
        if best:
            with open(path, encoding="utf-8", errors="replace") as f:
                result[best] = json.load(f)
    return result


def owner_group(row):
    """A resource class that means the same in every build."""
    owner = row["owner"]
    parts = owner.split("/")
    if row["source"] == "ORG":
        return "ORG/" + parts[1] if len(parts) > 1 else "ORG"
    if row["source"] == "DXVK":
        return "DXVK internal"
    if parts[0] == "Game" and len(parts) > 1:
        return "Game " + parts[1]
    if parts[0] == "CS" and len(parts) > 1:
        return "CS " + parts[1]
    return owner


def tally(dump, group=owner_group):
    totals = Counter()
    for row in dump["rows"]:
        if row["deviceLocal"] and not (row["flags"] & 2):
            totals[group(row)] += row["bytes"]
    return totals


def table_marks(folders):
    names = [os.path.basename(f.rstrip("\\/")) for f in folders]
    tables = [marks(f) for f in folders]
    order = []
    for t in tables:
        for k in t:
            if k not in order:
                order.append(k)
    print("mark".ljust(16) + "".join(n[-26:].rjust(28) for n in names))
    for key, title in (("localMiB", "VRAM use, kernel (MiB)"), ("nonLocalMiB", "Non-local GPU use (MiB)"), ("privateMiB", "Private bytes (MiB)"),
                       ("workingSetMiB", "Working set (MiB)")):
        print(f"-- {title}")
        for mark in order:
            print(mark.ljust(16) + "".join((text(t[mark][key]) if mark in t else "-").rjust(28) for t in tables))


def table_owners(mark, folders, top=45):
    names = [os.path.basename(f.rstrip("\\/")) for f in folders]
    totals = []
    for folder in folders:
        table = dumps(folder)
        totals.append(tally(table[mark]) if mark in table else Counter())
    keys = Counter()
    for t in totals:
        for k, v in t.items():
            keys[k] = max(keys[k], v)
    print(f"-- owners at {mark} (MiB)")
    print("owner".ljust(38) + "".join(n[-22:].rjust(24) for n in names))
    for k, _ in keys.most_common(top):
        print(k[:37].ljust(38) + "".join(f"{t[k] / MIB:.0f}".rjust(24) for t in totals))
    print("TOTAL listed".ljust(38) + "".join(f"{sum(t.values()) / MIB:.0f}".rjust(24) for t in totals))
    for folder, name in zip(folders, names):
        table = dumps(folder)
        if mark in table:
            for line in table[mark].get("reconciliation", []):
                if line["depth"] <= 2 and line["bytes"]:
                    print(f"  [{name[-22:]}] " + "  " * line["depth"] + f"{line['label']}: {line['bytes'] / MIB:.0f}")


def table_peaks(folders):
    """Peaks of the rows. Peak working set is the larger of the rows' working set and the kernel's own peak (a spike
    between two rows)."""
    print("run".ljust(50) + "peak VRAM".rjust(12) + "peak priv".rjust(12) + "peak nonlocal".rjust(14) + "peak WS".rjust(12))
    for folder in folders:
        rows = read_rows(folder)
        working = [v for v in (peak(rows, "workingSetMiB"), peak(rows, "peakWorkingSetMiB")) if v is not None]
        print(os.path.basename(folder.rstrip("\\/"))[-49:].ljust(50) + text(peak(rows, "localMiB")).rjust(12) + text(peak(rows, "privateMiB")).rjust(12)
              + text(peak(rows, "nonLocalMiB")).rjust(14) + text(max(working) if working else None).rjust(12))


def main(argv):
    if argv and argv[0] == "--owners":
        table_owners(argv[1], argv[2:])
    elif argv and argv[0] == "--peaks":
        table_peaks(argv[1:])
    else:
        table_marks(argv)
        table_peaks(argv)


if __name__ == "__main__":
    main(sys.argv[1:])
