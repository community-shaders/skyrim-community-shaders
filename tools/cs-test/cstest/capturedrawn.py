"""expect.capture_drawn: objects a run's DCLF capture shows in view that the GPU-driven depth pass never drew.

The capture's mesh folder holds the depth pass's picture (mesh/object-picture.bin: the draw, the triangle and the depth's bits of
each pixel), its draws (mesh/draws.csv) and every table slot with its world bound and name chain (shadows/slots.txt). A slot whose
bound centre projects into the picture with nothing nearer at that pixel (sky or farther geometry), or only its own node's
leaves, is in view and unhidden. One
that has no draw in the depth pass at all is missing.

Fields:
- under: the name of a node in the slot's parent chain ("SkinnedTree": the trees' LOD switch). Required.
- max_missing: the most missing slots the run may have (default 0).
- min_open: the least slots in view and unhidden, so a camera looking elsewhere fails instead of passing (default 1).

A capture without the slot table (guest) is not checked, and the run's summary says so.
"""

import csv
import io
import json
import re
import struct
import zipfile
from pathlib import Path

EXPECT_FIELDS = ("under", "max_missing", "min_open")
SLOT_LINE = re.compile(r"^(\d+)\tflags \S+\t.*?parent (\S+)\t.*?bound \((\S+) (\S+) (\S+)\) r (\S+)\t.*?((?:'[^']*'(?: < )?)+)")


def check_expect(expect):
    """expect.capture_drawn's fields and types; returns the error text, or ''."""
    for key, value in expect.items():
        if key not in EXPECT_FIELDS:
            return f"unknown key 'expect.capture_drawn.{key}' (known: {', '.join(EXPECT_FIELDS)})"
        if key == "under" and not (isinstance(value, str) and value):
            return f"expect.capture_drawn.under takes a node name, not {value!r}"
        if key != "under" and (not isinstance(value, int) or isinstance(value, bool) or value < 0):
            return f"expect.capture_drawn.{key} takes a whole number of at least 0, not {value!r}"
    if expect and "under" not in expect:
        return "expect.capture_drawn needs under: the node name the checked slots hang under"
    return ""


def newest_capture(run_dir):
    captures = sorted(Path(run_dir).glob("DCLF-Capture-*.zip"))
    return captures[-1] if captures else None


def evaluate(capture_zip, under):
    """Counts of the slots under a node named a_under in a capture: in view, unhidden, and unhidden with no draw."""
    with zipfile.ZipFile(capture_zip) as archive:
        names = archive.namelist()

        def member(suffix):
            found = [n for n in names if n.endswith(suffix)]
            return archive.read(found[0]) if found else None

        frame_bytes, picture, draws_bytes, slots_bytes = (member(s) for s in ("mesh/frame.json", "mesh/object-picture.bin", "mesh/draws.csv",
                                                                             "shadows/slots.txt"))
    if not (frame_bytes and picture and draws_bytes):
        return {"error": f"{capture_zip.name} has no mesh picture"}
    if not slots_bytes:
        # The slot table comes from the native renderer's tables: guest captures have none.
        return {"skipped": f"{capture_zip.name} has no slot table"}
    frame = json.loads(frame_bytes)
    shape = frame.get("picture") or {}
    if not shape.get("width"):
        return {"error": f"{capture_zip.name} took no picture: {shape.get('reason', 'no reason given')}"}
    width, height = shape["width"], shape["height"]
    drawn_w, drawn_h = shape.get("drawnWidth", width), shape.get("drawnHeight", height)
    eye = frame["camera"]["position"]
    vp = frame["camera"]["viewProjection"]
    plane = width * height * 4
    draw_object = {int(row["draw"]): int(row["object"]) for row in csv.DictReader(io.StringIO(draws_bytes.decode("utf-8", "replace")))}
    drawn = set(draw_object.values())
    lines = [m for m in map(SLOT_LINE.match, slots_bytes.decode("utf-8", "replace").splitlines()) if m]
    parent_of = {int(m[1]): m[2] for m in lines}
    counts = {"slots": 0, "open": 0, "missing": 0}
    examples = []
    for match in lines:
        chain = re.findall(r"'([^']*)'", match[7])
        if under not in chain[1:]:
            continue
        counts["slots"] += 1
        slot = int(match[1])
        rel = (float(match[3]) - eye[0], float(match[4]) - eye[1], float(match[5]) - eye[2], 1.0)
        clip = [sum(vp[r][c] * rel[c] for c in range(4)) for r in range(4)]
        if clip[3] <= 0:
            continue
        x, y, depth = clip[0] / clip[3], clip[1] / clip[3], clip[2] / clip[3]
        if abs(x) > 1 or abs(y) > 1:
            continue
        px = min(max(int((x * 0.5 + 0.5) * drawn_w), 0), drawn_w - 1)
        py = min(max(int((0.5 - y * 0.5) * drawn_h), 0), drawn_h - 1)
        (pixel_draw,) = struct.unpack_from("<I", picture, (py * width + px) * 4)
        (pixel_depth,) = struct.unpack_from("<f", picture, 2 * plane + (py * width + px) * 4)
        # A drawn object covers its own centre, as do the other leaves of its node.
        if pixel_depth < depth and parent_of.get(draw_object.get(pixel_draw, -1)) != match[2]:
            continue  # something else nearer covers the centre
        counts["open"] += 1
        if slot not in drawn:
            counts["missing"] += 1
            if len(examples) < 5:
                examples.append(f"slot {slot} '{' < '.join(chain[:3])}' at pixel {px},{py}")
    return {**counts, "examples": examples}


def check_run(harness, run_dir):
    """expect.capture_drawn against the run's newest capture. "failures" is empty when it held."""
    expect = dict(harness.get("capture_drawn") or {})
    if not expect:
        return {"checked": False, "failures": []}
    capture = newest_capture(run_dir)
    if not capture:
        return {"checked": True, "failures": ["capture_drawn: the run kept no DCLF capture"]}
    found = evaluate(capture, expect["under"])
    if "error" in found:
        return {"checked": True, **found, "failures": [f"capture_drawn: {found['error']}"]}
    if "skipped" in found:
        return {"checked": False, **found, "failures": []}
    failures = []
    if found["open"] < expect.get("min_open", 1):
        failures.append(f"capture_drawn: {found['open']} slots under '{expect['under']}' in view, fewer than {expect.get('min_open', 1)}")
    if found["missing"] > expect.get("max_missing", 0):
        failures.append(f"capture_drawn: {found['missing']} of {found['open']} slots under '{expect['under']}' in view with no depth draw"
                        f" ({'; '.join(found['examples'])})")
    return {"checked": True, "capture": capture.name, **found, "failures": failures}


def text(result):
    if result and result.get("skipped"):
        return f"capture not checked: {result['skipped']}"
    if not result or not result.get("checked") or "open" not in result:
        return ""
    return f"capture: {result['missing']} of {result['open']} in view undrawn"
