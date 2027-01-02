"""memory: who holds the process's memory in a capture, and how it grew over the session.

It also reads the CommunityShaders-Memory-<time>.json that the menu's "Dump System Memory Owners" button writes.

    python tools/capture/memory.py owners <json> [json]...          the owners side by side, in MB
"""

import argparse
import json
import pathlib
import sys

MB = 1024 * 1024
SHORT_COMMIT_MB = 4096

def table(rows, head):
    rows = [head] + [[str(cell) for cell in row] for row in rows]
    widths = [max(len(row[i]) for row in rows) for i in range(len(head))]
    return ["  ".join(cell.ljust(width) if i == 0 else cell.rjust(width) for i, (cell, width) in enumerate(zip(row, widths))).rstrip() for row in rows]

def owners(files):
    """The owners of several memory-owners.json side by side: private MB, and RAM of the last."""
    of = [{o["name"]: o for o in file["owners"]} for file in files]
    names = sorted(dict.fromkeys(name for each in of for name in each), key=lambda name: -of[-1].get(name, {}).get("privateMB", 0))
    rows = [[name, *(round(each.get(name, {}).get("privateMB", 0)) for each in of), round(of[-1].get(name, {}).get("residentMB", 0))] for name in names]
    rows = [row for row in rows if any(row[1:])]
    # Windows charges some memory to the process that has no address in it, such as page tables and what drivers allocate in the kernel.
    rows.append(["charged, without an address", *(round(f["totals"]["privateBytesMB"] - f["totals"]["walkedPrivateMB"]) for f in files), ""])
    rows.append(["all of it", *(round(f["totals"]["privateBytesMB"]) for f in files), round(files[-1]["totals"]["workingSetMB"])])
    lines = table(rows, ["owner", *("private MB" for _ in files), "in RAM"])
    for name, held in sorted(files[-1].get("countedBySystems", {}).items(), key=lambda item: -item[1]):
        lines.append(f"of it, counted by CS: {held:.0f} MB {name}")
    for heap in files[-1].get("heaps", []):
        if heap["committedMB"] >= 16:
            lines.append(f"{'the process heap' if heap['processHeap'] else 'heap ' + heap['handle']}: {heap['committedMB']:.0f} MB, {heap['freeMB']:.0f} of it freed blocks it keeps")
    return lines

def history(rows):
    """history/memory.csv in short: the start, each load's end, and now."""
    if not rows:
        return []
    picked, loads = [rows[0]], 0
    for row in rows[1:]:
        if int(row["loads"]) > loads:
            loads = int(row["loads"])
            picked.append(row)
    if picked[-1] is not rows[-1]:
        picked.append(rows[-1])
    lines = table([[row["event"] or ("now" if row is rows[-1] else "the first row"), f"{float(row['seconds']):+.0f}", row["loads"], row["private_mb"], row["working_set_mb"], row["vram_mb"], row["shared_gpu_mb"],
                    row["commit_free_mb"]] for row in picked], ["when", "seconds", "loads", "private", "in RAM", "video", "shared", "left to commit"])
    if len(lines) > 41:
        lines = lines[:11] + [f"... {len(lines) - 41} more loads"] + lines[-30:]
    return lines

def summary(capture):
    """The lines of capture.py memory."""
    lines = []
    if "end/memory-owners.json" in capture:
        lines += ["Who holds the memory (end/memory-owners.json):", *("  " + line for line in owners([capture.json("end/memory-owners.json")]))]
    else:
        lines.append("The capture has no end/memory-owners.json: it is from a version without one, or the walk failed (see the manifest).")
    if "history/memory.csv" in capture:
        lines += ["", "Over the session (history/memory.csv, MB; seconds from the window's start):", *("  " + line for line in history(capture.table("history/memory.csv")))]
    return lines

def problems(capture):
    """What summary should warn of."""
    now = capture.json("end/memory.json", {}).get("summary", {})
    left = now.get("commitAvailableMB")
    if left is not None and left < SHORT_COMMIT_MB:
        return [f"Windows has only {left:.0f} MB left to give, page file included; the game holds {now.get('privateMB', 0):.0f} MB. Allocations fail when it runs out."]
    return []

def main(argv=None):
    parser = argparse.ArgumentParser(prog="memory.py", description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest="command", required=True)
    sub = commands.add_parser("owners")
    sub.add_argument("files", nargs="+")
    args = parser.parse_args(argv)
    print("\n".join(owners([json.loads(pathlib.Path(name).read_text("utf-8")) for name in args.files])))
    return 0

if __name__ == "__main__":
    sys.exit(main())
