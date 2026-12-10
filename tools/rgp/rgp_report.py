"""Report on an RGP capture extracted by rgp_extract.py: where a labelled stretch of the frame spent its GPU time.

Sections
  labels      every debug-label section (PUSH..POP) at the command processor's time, with its draws and dispatches
  binds       the pixel and geometry shaders bound inside a label, joined to their code objects' PAL metadata
              (registers, scratch, depth-test mode), and the draws issued under each
  shaders     traced waves inside a label grouped by the shader their program counter falls in: wave time, and how
              each wave's cycles split into issuing (exec), waiting on s_wait counters (wait) and stalls
  occupancy   resident waves per shader engine over a label, in bins (all waves, traced or not)

Times are shader-clock cycles (the capture's SCLK, e.g. 2.46 GHz on an RX 9070 XT, so 2.46M cycles = 1 ms). Label
boundaries are command-processor times: the CP runs ahead of the shaders until its queues fill, so a short label's
boundary can sit well before the work it encloses ran. Wave data does not have that problem; prefer it over the
label durations when they disagree.

Only one SIMD of one WGP per shader engine is traced at instruction level, so `shaders` is a sample: its shares are
representative, its absolute counts are not. Graphics waves carry no program address unless the capture traced
instructions (RGP's instruction timing on); without it they group as "gfx?", and only async compute is named.

usage: rgp_report.py <extract-dir> [labels|binds|shaders|occupancy|all] [--label SUBSTR] [--se N] [--bin CYCLES]
                     [--sclk MHZ] [--top N]
"""
import argparse
import bisect
import collections
import csv
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rgp_markers  # noqa: E402

# GFX12 SH registers (dword offsets) holding address >> 8 of the bound pixel and geometry (NGG) shaders. Shader
# addresses are 40-bit, so the low word is the whole address. Found by matching the values to code-object load
# addresses in an RX 9070 XT capture; other generations put them elsewhere (GFX11: 0x2C08 and 0x2C88 with HI words).
PGM_LO_PS, PGM_LO_GS = 0x2C08, 0x2C89


class ShaderIndex:
    """Maps a GPU virtual address to (code object, entry symbol) through the code objects' load addresses."""

    def __init__(self, shaders):
        self.by_index = {s["index"]: s for s in shaders}
        spans = []
        for s in shaders:
            size = s.get("image_size") or 0
            for b in s.get("bases", []):
                spans.append((int(b, 16), int(b, 16) + max(size, 1), s["index"]))
        spans.sort()
        self.starts = [x[0] for x in spans]
        self.spans = spans

    def lookup(self, addr):
        k = bisect.bisect_right(self.starts, addr) - 1
        while k >= 0 and self.spans[k][0] <= addr:
            base, end, idx = self.spans[k]
            if addr < end:
                s = self.by_index[idx]
                off = addr - base
                best = None
                for name, (value, _size) in s.get("symbols", {}).items():
                    if value <= off and (best is None or value > best[1]):
                        best = (name, value)
                return s, (best[0] if best else "?")
            k -= 1
        return None, None


def short_stage(sym):
    return (sym or "?").replace("_amdgpu_", "").replace("_main", "")


def describe(s, stage=None):
    """One line of a code object's metadata for a hardware stage (ps, gs, cs)."""
    if not s:
        return "(no code object at this address)"
    hw = (s.get("stages") or {}).get(stage or "", {})
    parts = [f"co{s['index']}", s.get("internal_hash", "")[:16]]
    if hw:
        parts.append(f"vgpr={hw.get('vgpr_count')} sgpr={hw.get('sgpr_count')} w{hw.get('wavefront_size')}")
        if hw.get("scratch_memory_size"):
            parts.append(f"SCRATCH={hw['scratch_memory_size']}")
        if hw.get("lds_size"):
            parts.append(f"lds={hw['lds_size']}")
        if hw.get("writes_uavs"):
            parts.append("writes-uavs")
    if stage == "ps":
        parts.append(f"z_order={s.get('z_order')} kill={s.get('kill_enable')} zexport={s.get('z_export')} interps={s.get('num_interps')}")
    return " ".join(str(p) for p in parts)


def load(dirpath):
    shaders = json.load(open(os.path.join(dirpath, "shaders.json")))
    ses = sorted(int(f[2:-12]) for f in os.listdir(dirpath) if f.startswith("se") and f.endswith(".markers.csv"))
    return shaders, ses


def label_sections(markers):
    """(path, begin, end, events) for each PUSH..POP pair, in push order."""
    open_, out = [], []
    for m in markers:
        if m["kind"] == "PUSH":
            open_.append([m["label"], m["time"], None, 0])
        elif m["kind"] == "POP" and open_:
            sec = open_.pop()
            sec[2] = m["time"]
            out.append(sec)
        elif m["kind"] == "EVENT":
            for sec in open_:
                sec[3] += 1
    out.sort(key=lambda s: s[1])
    return out


def window(markers, label):
    """The CP-time span of the first section whose label path contains `label`."""
    for path, b, e, _n in label_sections(markers):
        if label in path.split("/")[-1] or path.endswith(label):
            return b, e
    raise SystemExit(f"no label section matching '{label}'")


def ms(cycles, sclk):
    return cycles / (sclk * 1000.0)


def report_labels(markers, sclk, top):
    secs = label_sections(markers)
    print(f"{'begin':>12} {'cycles':>11} {'ms':>8} {'events':>6}  label")
    rows = sorted(secs, key=lambda s: -(s[2] - s[1]))[:top] if top else secs
    for path, b, e, n in sorted(rows, key=lambda s: s[1]):
        depth = path.count("/")
        print(f"{b:>12} {e - b:>11} {ms(e - b, sclk):>8.3f} {n:>6}  {'  ' * depth}{path.split('/')[-1]}")


def report_binds(markers, regs_path, index, lo, hi, sclk):
    """Pixel/geometry program writes inside [lo, hi) and the draw events after each, at CP time."""
    state = []  # (time, ps address, gs address) after each program write
    ps = gs = 0
    with open(regs_path) as f:
        for line in f:
            p = line.split()
            if len(p) < 6:
                continue
            addr = int(p[1], 16)
            if addr == PGM_LO_PS:
                ps = int(p[5], 16) << 8
            elif addr == PGM_LO_GS:
                gs = int(p[5], 16) << 8
            else:
                continue
            state.append((int(p[0]), ps, gs))
    times = [s[0] for s in state]
    draws = [m for m in markers if m["kind"] == "EVENT" and lo <= m["time"] < hi]
    groups = collections.OrderedDict()
    for i, d in enumerate(draws):
        k = bisect.bisect_right(times, d["time"]) - 1
        ps, gs = (state[k][1], state[k][2]) if k >= 0 else (0, 0)
        nxt = draws[i + 1]["time"] if i + 1 < len(draws) else hi
        g = groups.setdefault((d["label"].split("/")[-1], ps, gs), [0, 0])
        g[0] += 1
        g[1] += nxt - d["time"]  # CP time until the next draw: a stall here means the GPU was behind
    print(f"{'draws':>5} {'cp-ms':>8}  label / pixel shader / geometry shader")
    for (label, ps, gs), (n, cp) in groups.items():
        s_ps, sym_ps = index.lookup(ps)
        s_gs, sym_gs = index.lookup(gs)
        print(f"{n:>5} {ms(cp, sclk):>8.3f}  {label}")
        print(f"{'':>15}ps {ps:#x} {short_stage(sym_ps)}: {describe(s_ps, 'ps')}")
        print(f"{'':>15}gs {gs:#x} {short_stage(sym_gs)}: {describe(s_gs, 'gs')}")


def read_waves(dirpath, se):
    with open(os.path.join(dirpath, f"se{se}.waves.csv"), newline="") as f:
        for r in csv.DictReader(f):
            yield r


def report_shaders(dirpath, ses, index, lo, hi, sclk, top):
    agg = collections.defaultdict(lambda: [0, 0, 0, 0, 0, 0])  # waves, wave-cycles, exec, wait, stall, instructions
    total = 0
    for se in ses:
        for w in read_waves(dirpath, se):
            if w["traced"] != "1" or w["complete"] != "1":
                continue
            b, e = int(w["begin"]), int(w["end"])
            if e <= lo or b >= hi:
                continue
            # A wave's first PC is the compute program register at its launch: only right for compute waves on their own
            # queue (me 1) or for waves whose instructions were traced. Graphics waves would inherit the last dispatch's.
            pc = int(w["first_pc"], 16) if (w["me"] == "1" or int(w["instructions"]) > 0) else 0
            s, sym = index.lookup(pc) if pc else (None, None)
            key = (s["index"] if s else -1, short_stage(sym) if s else ("gfx?" if not pc else f"{pc:#x}"))
            a = agg[key]
            dur = e - b
            a[0] += 1
            a[1] += dur
            a[2] += int(w["exec"])
            a[3] += int(w["wait"])
            a[4] += int(w["stall"])
            a[5] += int(w["instructions"])
            total += dur
    print(f"traced waves in {lo}..{hi} ({ms(hi - lo, sclk):.3f} ms): {sum(a[0] for a in agg.values())} waves, {total} wave-cycles")
    print(f"{'share':>6} {'waves':>6} {'avg-cyc':>9} {'insts':>6} {'exec%':>6} {'wait%':>6} {'stall%':>6}  stage  code object")
    for (idx, stage), a in sorted(agg.items(), key=lambda kv: -kv[1][1])[:top or None]:
        cyc = max(a[1], 1)
        s = index.by_index.get(idx)
        print(f"{100.0 * a[1] / max(total, 1):>5.1f}% {a[0]:>6} {a[1] / a[0]:>9.0f} {a[5] / a[0]:>6.0f} {100.0 * a[2] / cyc:>6.1f} "
              f"{100.0 * a[3] / cyc:>6.1f} {100.0 * a[4] / cyc:>6.1f}  {stage:<5}  {describe(s, stage) if s else ''}")


def report_occupancy(dirpath, ses, lo, hi, binsize, sclk):
    nbins = max(1, (hi - lo + binsize - 1) // binsize)
    print(f"resident waves (mean per bin of {binsize} cycles = {ms(binsize, sclk):.3f} ms) and wave launches, per SE")
    cols = {}
    for se in ses:
        occ = [0] * nbins
        starts = [0] * nbins
        for w in read_waves(dirpath, se):
            b, e = int(w["begin"]), int(w["end"]) if w["complete"] == "1" else hi
            if e <= lo or b >= hi:
                continue
            if lo <= b < hi:
                starts[(b - lo) // binsize] += 1
            b, e = max(b, lo), min(e, hi)
            k = (b - lo) // binsize
            while b < e:
                edge = min(e, lo + (k + 1) * binsize)
                occ[k] += edge - b
                b, k = edge, k + 1
        cols[se] = (occ, starts)
    print(f"{'t0':>12} {'ms':>7}  " + "  ".join(f"se{se}:res/launch" for se in ses))
    for k in range(nbins):
        t = lo + k * binsize
        print(f"{t:>12} {ms(t - lo, sclk):>7.2f}  " + "  ".join(f"{cols[se][0][k] / binsize:>7.1f}/{cols[se][1][k]:<6}" for se in ses))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("dir")
    ap.add_argument("what", nargs="?", default="all", choices=["labels", "binds", "shaders", "occupancy", "all"])
    ap.add_argument("--label", default="cs.dclf.main-opaque", help="label whose span the binds/shaders/occupancy reports cover")
    ap.add_argument("--se", type=int, default=0, help="shader engine whose markers give the label times")
    ap.add_argument("--bin", type=int, default=0, help="occupancy bin in cycles (default: the span / 40)")
    ap.add_argument("--sclk", type=float, default=2460.0, help="shader clock in MHz, for ms columns")
    ap.add_argument("--top", type=int, default=0)
    a = ap.parse_args()
    shaders, ses = load(a.dir)
    index = ShaderIndex(shaders)
    markers = rgp_markers.read_csv(os.path.join(a.dir, f"se{a.se}.markers.csv"))
    if a.what in ("labels", "all"):
        report_labels(markers, a.sclk, a.top)
        print()
    lo, hi = window(markers, a.label)
    if a.what in ("binds", "all"):
        report_binds(markers, os.path.join(a.dir, f"se{a.se}.regs"), index, lo, hi, a.sclk)
        print()
    if a.what in ("shaders", "all"):
        report_shaders(a.dir, ses, index, lo, hi, a.sclk, a.top)
        print()
    if a.what in ("occupancy", "all"):
        report_occupancy(a.dir, ses, lo, hi, a.bin or max(1, (hi - lo) // 40), a.sclk)


if __name__ == "__main__":
    main()
