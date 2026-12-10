"""Report on the pipelines a DCLF diagnostic capture lists: the depth-test checks' findings, and each pipeline's driver
statistics (registers, spills) joined by name.

Inputs, from an unzipped DCLF-Capture-*.zip
  pipelines.csv              every pipeline DCLF created: name, stage module hashes, depth state, the fragment stage's
                             facts and the checks' findings (PipelineCensus)
  stages.csv                 every stage DCLF compiled: module hash, source, target and the -D defines that compile it again
  logs/CommunityShaders.log  the driver's statistics, as "PipelineStats: DCLF <name> | <executable>: name=value; ..."
                             lines. Present when DXVK_PIPELINE_STATS was set, which an AMD profile capture does.

Sections
  findings   pipelines with a defect (logged by the game) or an advisory (no early tests in a pipeline that writes no
             depth: a driver that treats the stage as writing memory then tests depth after shading)
  stats      pipelines by a driver statistic, highest first (--stat, default the first statistic naming VGPRs)
  stage      the define line of one module (--module HASH), to compile it again with DXC. A pulled build (DCLF_PULLED)
             also needs the code DCLF generates into its source at run time, so only its defines carry over

A debug label "cs.dclf.colour.bucket N: <name>" in a profile carries the same name as pipelines.csv.

usage: dclf_pipelines.py <capture-dir> [findings|stats|stage|all] [--stat NAME] [--module HASH] [--grep SUBSTR] [--top N]
"""
import argparse
import collections
import csv
import os
import re
import sys

STATS_LINE = re.compile(r"PipelineStats: (?:DCLF )?(?P<name>.*?) \| (?P<executable>[^:]*):(?P<stats>.*)$")


def read_csv(path):
    if not os.path.exists(path):
        sys.exit(f"{path} is missing: the capture predates the pipeline census, or was not unzipped here")
    with open(path, newline="", encoding="utf-8") as f:
        return list(csv.DictReader(f))


def read_stats(log_path):
    """Per pipeline name, per executable, its statistics as numbers where they parse."""
    stats = collections.defaultdict(dict)
    if not os.path.exists(log_path):
        return stats
    with open(log_path, encoding="utf-8", errors="replace") as f:
        for line in f:
            match = STATS_LINE.search(line.rstrip("\n"))
            if not match:
                continue
            values = {}
            for item in match["stats"].split(";"):
                if "=" not in item:
                    continue
                key, value = item.split("=", 1)
                try:
                    values[key.strip()] = float(value)
                except ValueError:
                    values[key.strip()] = value.strip()
            stats[match["name"]][match["executable"].strip()] = values
    return stats


def fragment_stats(per_executable):
    """The fragment executable's statistics, else the last executable's (a pipeline without a pixel stage)."""
    for executable, values in per_executable.items():
        if "fragment" in executable.lower() or "pixel" in executable.lower() or executable.lower().startswith("ps"):
            return values
    return list(per_executable.values())[-1] if per_executable else {}


def section_findings(pipelines, top):
    by_kind = collections.defaultdict(list)
    for row in pipelines:
        for finding in filter(None, (part.strip() for part in row["findings"].split(";"))):
            by_kind[finding].append(row)
    if not by_kind:
        print("findings: none")
        return
    for kind, rows in sorted(by_kind.items()):
        modules = {row["ps_module"] for row in rows}
        print(f"\n{kind}: {len(rows)} pipelines, {len(modules)} pixel modules")
        for row in rows[:top]:
            print(f"  ps {row['ps_module']}  depth test {row['depth_test']} write {row['depth_write']}  {row['name']}")
        if len(rows) > top:
            print(f"  ... {len(rows) - top} more")


def section_stats(pipelines, stats, stat, grep, top):
    if not stats:
        print("stats: no PipelineStats lines in the log (set DXVK_PIPELINE_STATS=1, or take an AMD profile capture)")
        return
    names = sorted({key for per_executable in stats.values() for values in per_executable.values() for key in values})
    if stat is None:
        stat = next((name for name in names if "vgpr" in name.lower() and "spill" not in name.lower()), names[0] if names else None)
    print(f"statistics in the log: {', '.join(names)}")
    print(f"pipelines by '{stat}' of their fragment stage" + (f", names containing '{grep}'" if grep else ""))
    # The log drops the "DCLF " prefix that pipelines.csv names keep (STATS_LINE).
    known = {row["name"].removeprefix("DCLF ") for row in pipelines}
    rows = []
    for name, per_executable in stats.items():
        if grep and grep.lower() not in name.lower():
            continue
        values = fragment_stats(per_executable)
        value = values.get(stat)
        if isinstance(value, float):
            # AMD reports spills as scratch bytes (scratchMemUsageInBytes); other drivers name them spills.
            spills = sum(v for k, v in values.items() if ("spill" in k.lower() or "scratch" in k.lower()) and isinstance(v, float))
            rows.append((value, spills, name, name in known))
    for value, spills, name, listed in sorted(rows, reverse=True)[:top]:
        print(f"  {value:8.0f}  spills/scratch {spills:6.0f}  {name}{'' if listed else '  (not in pipelines.csv)'}")


def section_stage(stages, module):
    for row in stages:
        if row["module"].lower() == module.lower():
            print(f"{row['source']} {row['target']} ({row['format']}, {row['bytes']} bytes)")
            # DCLF's SPIR-V register shifts (ShaderPrograms.h kBindingShift*).
            spirv = " -spirv -fvk-b-shift 0 0 -fvk-t-shift 200 0 -fvk-s-shift 400 0 -fvk-u-shift 500 0" if row["format"] == "spirv" else ""
            print(f"dxc -T {row['target']} -E main -HV 2018{spirv} {row['defines']} {row['source']}")
            return
    print(f"module {module}: not in stages.csv")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("capture")
    parser.add_argument("section", nargs="?", default="all", choices=["findings", "stats", "stage", "all"])
    parser.add_argument("--stat", help="the driver statistic to sort by")
    parser.add_argument("--module", help="a module hash from pipelines.csv, for the stage section")
    parser.add_argument("--grep", help="only pipelines whose name contains this")
    parser.add_argument("--top", type=int, default=25)
    args = parser.parse_args()

    pipelines = read_csv(os.path.join(args.capture, "pipelines.csv"))
    if args.grep:
        pipelines_shown = [row for row in pipelines if args.grep.lower() in row["name"].lower()]
    else:
        pipelines_shown = pipelines
    print(f"{len(pipelines)} pipelines in pipelines.csv")
    if args.section in ("findings", "all"):
        section_findings(pipelines_shown, args.top)
    if args.section in ("stats", "all"):
        print()
        section_stats(pipelines, read_stats(os.path.join(args.capture, "logs", "CommunityShaders.log")), args.stat, args.grep, args.top)
    if args.section == "stage" or (args.section == "all" and args.module):
        if not args.module:
            sys.exit("stage: give --module HASH")
        print()
        section_stage(read_csv(os.path.join(args.capture, "stages.csv")), args.module)


if __name__ == "__main__":
    main()
