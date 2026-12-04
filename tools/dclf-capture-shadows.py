"""Reads the shadows folder of a DCLF capture: python tools/dclf-capture-shadows.py <capture.zip | capture folder> [--sheet out.png]

A native capture's shadows folder holds (Features/ShadowMask/SunWatch.cpp):
- sun.csv: the sun trace's rows for the capture's window;
- mask-slots-low.png, -mid.png, -high.png: kSHADOW_MASK while the trace's shot set was taken. Red is the mask. Outside the top
  left corner, green is the depth each pixel read from its cascade's map. The top left 720x360 pixels hold cascade 0's whole map
  and then cascade 1's, 360 pixels square each: green is a texel's depth and blue its depth times 32, wrapped. A caster above a
  cascade's near plane is flattened onto it; in these shots its depth there carries five bits of its object slot (bits 0-4,
  5-9 and 10-14 by file);
- slots.txt: the object slots by name;
- audit.txt: the frame's rows and palettes checked against the engine.

It prints, per cascade, how much of the map is empty, drawn and flattened, and which object slots the flattened part belongs
to, by name. A flattened caster shadows everything under it: one that covers most of a map and is not terrain-sized is a draw
gone wrong (2026-12-04: an NPC head skinned by another vertex layout covered the far cascade). Then the trace's checks, and the
audit. With --sheet it also writes the maps as one grey image. Standard library only.
"""

import collections
import csv
import os
import sys
import tempfile
import zipfile

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "cs-test"))
from shotdiff import read_rgb, write_grey  # noqa: E402

THUMB = 360        # a map's thumbnail, in pixels
PARTS = ("low", "mid", "high")
# A flattened vertex's depth is ((part index) + (bits * 7 + 4) / 256) / 32 of the range, and the view's depth bias adds to it.
# The far cascade's bias measured 25/255 of a 32nd; a part's code is read to the nearest of its 32 steps around that.
BIAS = 25.0 / 255.0


def thumbnail(rows, cascade):
    """The (green, blue) pairs of a cascade's map thumbnail, row by row."""
    x0 = cascade * THUMB
    return [[(row[(x0 + x) * 3 + 1], row[(x0 + x) * 3 + 2]) for x in range(THUMB)] for row in rows[:THUMB]]


def decode(green, blue, part):
    """The five bits a flattened texel carries in this part's shot, or None when it is not this part's code."""
    whole = green * 32.0 / 255.0 - blue / 255.0  # the 32nds below the wrapped fraction
    if round(whole) != part:
        return None
    bits = round(((blue / 255.0 - BIAS) * 256.0 - 4.0) / 7.0)
    return bits if 0 <= bits <= 31 else None


def read_slots(path):
    slots = {}
    if os.path.exists(path):
        with open(path, encoding="utf-8", errors="replace") as f:
            for line in f:
                fields = line.rstrip("\n").split("\t")
                if fields and fields[0].isdigit():
                    slots[int(fields[0])] = fields[1:]
    return slots


def describe(slots, slot):
    fields = slots.get(slot)
    if not fields:
        return f"slot {slot}: not in slots.txt (freed since, or a mixed read)"
    by_name = {f.split(" ", 1)[0]: f for f in fields}
    return f"slot {slot}: {fields[-1]} | {by_name.get('bound', '')} | {by_name.get('flags', '')} | {by_name.get('bones', '')}"


def maps(folder, slots):
    shots = {}
    for index, part in enumerate(PARTS):
        path = os.path.join(folder, f"mask-slots-{part}.png")
        if os.path.exists(path):
            shots[index] = read_rgb(path)
    if not shots:
        print("maps: no mask shots in the capture (manifest.json says why)")
        return None
    for cascade in (0, 1):
        codes = {}
        shares = None
        for part, (width, height, rows) in shots.items():
            if width < 2 * THUMB or height < THUMB:
                print(f"maps: mask-slots-{PARTS[part]}.png is {width}x{height}, too small for the thumbnails")
                continue
            texels = [pair for row in thumbnail(rows, cascade) for pair in row]
            total = len(texels)
            empty = sum(1 for g, _ in texels if g >= 254)
            votes = collections.Counter()
            for g, b in texels:
                # A flattened texel is within this part's 32nd of the range.
                if g < 8 * (part + 1) + 2:
                    bits = decode(g, b, part)
                    if bits is not None:
                        votes[bits] += 1
            flattened = sum(votes.values())
            codes[part] = votes
            if shares is None:
                shares = (empty / total, flattened / total)
        if shares is None:
            continue
        print(f"cascade {cascade}: {shares[0]:.0%} of the map empty, {shares[1]:.0%} flattened onto the near plane, the rest drawn below it")
        if shares[1] < 0.02:
            continue
        # The largest flattened area's slot, one part per shot. Several casters flatten at once: each part's most common code is
        # taken, which names the largest when one dominates.
        slot, sure = 0, True
        for part in range(3):
            votes = codes.get(part)
            if not votes:
                sure = False
                continue
            (bits, count), = votes.most_common(1)
            slot |= bits << (5 * part)
            share = count / sum(votes.values())
            sure &= share > 0.5
            runners = ", ".join(f"{b} ({c / sum(votes.values()):.0%})" for b, c in votes.most_common(3))
            print(f"  bits {5 * part}-{5 * part + 4}: {runners}")
        print(f"  largest flattened caster: {describe(slots, slot)}{'' if sure else ' (no single caster dominates every part: read the parts above)'}")
    return shots


def trace(folder):
    path = os.path.join(folder, "sun.csv")
    if not os.path.exists(path):
        print("sun.csv: missing")
        return
    with open(path, newline="", encoding="utf-8", errors="replace") as f:
        rows = list(csv.DictReader(f))
    if not rows:
        print("sun.csv: no rows (no world render in the window)")
        return
    number = lambda row, key: float(row.get(key) or 0)  # noqa: E731
    bad = [r for r in rows if r.get("bad") == "1"]
    print(f"sun.csv: {len(rows)} rows, {len(bad)} with a failed check; {rows[-1].get('maps')} cascades of {rows[-1].get('resolution')} texels")
    for key, label in (("drawn_fit_deg", "drawn against fitted camera, degrees"), ("drawn_fit_units", "drawn against fitted camera, units"),
                       ("c0_drawn_out_far", "cascade 0: drawn slice past the far plane (share of the depth range)"),
                       ("c1_drawn_out_far", "cascade 1: drawn slice past the far plane"),
                       ("c0_draw_vs_mask_texels", "cascade 0: map draw against the mask's transform, texels"),
                       ("c1_draw_vs_mask_texels", "cascade 1: map draw against the mask's transform, texels"),
                       ("c0_constants_vs_transform", "cascade 0: mask constants against the transform"),
                       ("light_sun_deg", "the light against the smoothed sun direction, degrees")):
        if key in rows[0]:
            print(f"  largest {label}: {max(number(r, key) for r in rows):.4g}")
    kinds = collections.Counter()
    for r in bad:
        for problem in r.get("problems", "").split(";"):
            words = problem.split()
            if words:
                kinds[" ".join(w for w in words[:9] if not w[0].isdigit())] += 1
    for kind, count in kinds.most_common(6):
        print(f"  {count} rows: {kind}")
    last = rows[-1]
    print(f"  last row: eye ({last.get('drawn_eye_x')} {last.get('drawn_eye_y')} {last.get('drawn_eye_z')}), sun ({last.get('sun_dir_x')} {last.get('sun_dir_y')} "
          f"{last.get('sun_dir_z')}), splits end {last.get('c0_end')} / {last.get('c1_end')}, views {last.get('views')}")


def main(argv):
    args = [a for a in argv[1:] if not a.startswith("--")]
    sheet = argv[argv.index("--sheet") + 1] if "--sheet" in argv and argv.index("--sheet") + 1 < len(argv) else None
    if sheet in args:
        args.remove(sheet)
    if len(args) != 1:
        print(__doc__)
        return 2
    source = args[0]
    with tempfile.TemporaryDirectory() as scratch:
        if os.path.isfile(source):
            with zipfile.ZipFile(source) as z:
                z.extractall(scratch, [n for n in z.namelist() if n.replace("\\", "/").lstrip("./").startswith("shadows/")])
            root = scratch
        else:
            root = source
        folder = os.path.join(root, "shadows")
        if not os.path.isdir(folder):
            print(f"{source}: no shadows folder (the capture was not taken in a native mode, or predates the section)")
            return 1
        slots = read_slots(os.path.join(folder, "slots.txt"))
        print(f"slots.txt: {len(slots)} object slots")
        shots = maps(folder, slots)
        trace(folder)
        audit = os.path.join(folder, "audit.txt")
        if os.path.exists(audit):
            with open(audit, encoding="utf-8", errors="replace") as f:
                for line in f:
                    print("audit:", line.strip()[:600])
        if sheet and shots:
            # Both cascades' maps from the first shot, depth as grey, side by side.
            _, _, rows = next(iter(shots.values()))
            write_grey(sheet, 2 * THUMB, [bytes(row[x * 3 + 1] for x in range(2 * THUMB)) for row in rows[:THUMB]])
            print(f"sheet: {sheet}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
