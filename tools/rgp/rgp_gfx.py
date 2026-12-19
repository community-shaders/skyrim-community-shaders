"""Graphics shaders at instruction level on GFX11 (RDNA3): which pixel and vertex (NGG) shaders a label's waves ran, and
where their cycles went, ISA line by ISA line.

GFX11 graphics waves carry no start address in the trace: their wave-start PC is the last compute program's, so
rgp_report.py's `shaders` groups them wrongly. OpenRGP's `gfxwaves` (openrgp-cs.patch) matches each traced wave instead
against the pixel and NGG programs bound just before it began (SPI_SHADER_PGM_LO_PS 0x2C08, SPI_SHADER_PGM_LO_ES 0x2CC8), by
walking each candidate's disassembly along the wave's traced instructions. It decodes the shader engines and disassembles the
code objects on every hardware thread, and keeps llvm-objdump's output in %TEMP%/openrgp-isa-cache, so a second run of the
same capture skips the disassembly.

usage:
  rgp_gfx.py match  <capture.rgp> <extract-dir>          run gfxwaves (needs rgp_extract.py's shaders.json in <extract-dir>)
  rgp_gfx.py label  <extract-dir> <label> [--top N]       a label's traced graphics waves by code object and entry point
  rgp_gfx.py insts  <extract-dir> <co> [--entry N] [--lines N]   a code object's hottest ISA lines (whole capture)

A code object holds a whole pipeline: entry 0 is usually the NGG (vertex) stage, a later entry the pixel stage; `label`
shows each separately. Two pipelines whose code is identical along a wave's path (a colour program and its variant) tie, and
the wave goes to the more recently bound one. Waves that start before the trace saw any bind, or whose program has no loaded
code object, stay unmatched (co -1).
"""
import argparse
import collections
import csv
import json
import os
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rgp_markers  # noqa: E402
import rgp_report as R  # noqa: E402


def match(capture, out):
    exe = os.environ.get("OPENRGP")
    if not exe:
        raise SystemExit("set OPENRGP to the openrgp.exe built with openrgp-cs.patch")
    shaders = json.load(open(os.path.join(out, "shaders.json")))
    bases = os.path.join(out, "bases.txt")
    with open(bases, "w") as f:
        for s in shaders:
            for b in s.get("bases", []):
                f.write(f"{s['index']} {b} {s.get('image_size') or 0}\n")
    r = subprocess.run([exe, "gfxwaves", capture, bases, os.path.join(out, "g"), "--mcpu", os.environ.get("OPENRGP_MCPU", "gfx1101")],
                       capture_output=True, text=True)
    sys.stderr.write(r.stderr)
    if r.returncode:
        raise SystemExit(r.returncode)


def label(d, name, top):
    markers = rgp_markers.read_csv(os.path.join(d, "se0.markers.csv"))
    lo, hi = R.window(markers, name)
    shaders, _ = R.load(d)
    by = {s["index"]: s for s in shaders}
    agg = collections.defaultdict(lambda: [0, 0, 0, 0, 0, 0])
    total = 0
    for r in csv.DictReader(open(os.path.join(d, "g.gfxwaves.csv"))):
        b, e = int(r["begin"]), int(r["end"])
        if e <= lo or b >= hi:
            continue
        a = agg[(int(r["co"]), int(r["start"]))]
        a[0] += 1
        a[1] += e - b
        a[2] += int(r["exec"])
        a[3] += int(r["wait"])
        a[4] += int(r["stall"])
        a[5] += int(r["tokens"])
        total += e - b
    print(f"{name}: {sum(a[0] for a in agg.values())} traced graphics waves, {total} wave-cycles (one SIMD per SE traced: a sample)")
    print(f"{'share':>6} {'waves':>6} {'avg-cyc':>8} {'insts':>6} {'exec%':>6} {'wait%':>6} {'stall%':>6}  code object, entry")
    for (co, entry), a in sorted(agg.items(), key=lambda kv: -kv[1][1])[:top]:
        cyc = max(a[1], 1)
        desc = "(unmatched)" if co < 0 else f"co{co} entry {entry}: {R.describe(by.get(co), None)}"
        print(f"{100 * a[1] / max(total, 1):>5.1f}% {a[0]:>6} {a[1] / a[0]:>8.0f} {a[5] / a[0]:>6.0f} {100 * a[2] / cyc:>6.1f} "
              f"{100 * a[3] / cyc:>6.1f} {100 * a[4] / cyc:>6.1f}  {desc}")


def insts(d, co, entry, lines):
    rows = [r for r in csv.DictReader(open(os.path.join(d, "g.gfxinsts.csv"))) if int(r["co"]) == co]
    if entry is not None:
        starts = sorted({int(r["start"]) for r in csv.DictReader(open(os.path.join(d, "g.gfxwaves.csv"))) if int(r["co"]) == co})
        later = [s for s in starts if s > entry]
        end = later[0] if later else 1 << 30
        rows = [r for r in rows if entry <= int(r["index"]) < end]
    total = sum(int(r["cycles"]) for r in rows)
    print(f"co{co}{'' if entry is None else f' entry {entry}'}: {total} instruction-cycles; hottest {lines}")
    print(f"{'index':>6} {'offset':>8} {'count':>7} {'cyc%':>6} {'cyc/exec':>8} {'stall%':>6}  instruction")
    for r in sorted(rows, key=lambda r: -int(r["cycles"]))[:lines]:
        c = int(r["cycles"])
        print(f"{r['index']:>6} {r['offset']:>8} {r['count']:>7} {100 * c / max(total, 1):>6.1f} {c / max(int(r['count']), 1):>8.1f} "
              f"{100 * int(r['stall']) / max(c, 1):>6.1f}  {r['text'][:100]}")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    m = sub.add_parser("match")
    m.add_argument("capture")
    m.add_argument("dir")
    lb = sub.add_parser("label")
    lb.add_argument("dir")
    lb.add_argument("label")
    lb.add_argument("--top", type=int, default=12)
    ins = sub.add_parser("insts")
    ins.add_argument("dir")
    ins.add_argument("co", type=int)
    ins.add_argument("--entry", type=int)
    ins.add_argument("--lines", type=int, default=30)
    a = ap.parse_args()
    if a.cmd == "match":
        match(a.capture, a.dir)
    elif a.cmd == "label":
        label(a.dir, a.label, a.top)
    else:
        insts(a.dir, a.co, a.entry, a.lines)


if __name__ == "__main__":
    main()
