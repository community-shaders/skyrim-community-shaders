"""expect.capture_cutout: alpha-tested objects that the GPU-driven depth pass drew as solid cards.

The capture's depth picture (mesh/object-picture.bin) names the draw at each pixel. A cut-out surface such as a leaf card leaves
holes and ragged edges, so few of its pixels have the same draw on all four sides. A card whose alpha test was lost covers whole
triangles, so nearly all of them do. The check measures that share, the interior share, for each alpha-tested object (objects.tsv
flags bit 0) whose name is the given one and that covers enough pixels to judge.

Fields:
- name: the object's own node name, as objects.tsv quotes it first ("leaves"). Required.
- max_interior: the largest interior share an object may have (default 0.8). Cut-out leaves measure well under it, solid cards
  over 0.9.
- min_pixels: the fewest pixels an object must cover to be judged (default 2000).
- min_objects: the fewest objects judged, so a camera looking elsewhere fails instead of passing (default 1).
"""

import csv
import io
import json
import zipfile
from array import array
from pathlib import Path

EXPECT_FIELDS = ("name", "max_interior", "min_pixels", "min_objects")
ALPHA_TEST = 1  # Records.h, kObjectAlphaTest


def check_expect(expect):
    """expect.capture_cutout's fields and types; returns the error text, or ''."""
    for key, value in expect.items():
        if key not in EXPECT_FIELDS:
            return f"unknown key 'expect.capture_cutout.{key}' (known: {', '.join(EXPECT_FIELDS)})"
        if key == "name" and not (isinstance(value, str) and value):
            return f"expect.capture_cutout.name takes a node name, not {value!r}"
        if key == "max_interior" and not (isinstance(value, (int, float)) and not isinstance(value, bool) and 0 < value <= 1):
            return f"expect.capture_cutout.max_interior takes a share between 0 and 1, not {value!r}"
        if key in ("min_pixels", "min_objects") and (not isinstance(value, int) or isinstance(value, bool) or value < 0):
            return f"expect.capture_cutout.{key} takes a whole number of at least 0, not {value!r}"
    if expect and "name" not in expect:
        return "expect.capture_cutout needs name: the node name of the alpha-tested objects to judge"
    return ""


def newest_capture(run_dir):
    captures = sorted(Path(run_dir).glob("DCLF-Capture-*.zip"))
    return captures[-1] if captures else None


def evaluate(capture_zip, name, min_pixels):
    """Each judged object's pixels and interior share, by object number."""
    with zipfile.ZipFile(capture_zip) as archive:
        names = archive.namelist()

        def member(suffix):
            found = [n for n in names if n.endswith(suffix)]
            return archive.read(found[0]) if found else None

        frame_bytes, picture, draws_bytes, objects_bytes = (member(s) for s in ("mesh/frame.json", "mesh/object-picture.bin", "mesh/draws.csv",
                                                                               "mesh/objects.tsv"))
    if not (frame_bytes and picture and draws_bytes and objects_bytes):
        return {"error": f"{capture_zip.name} has no mesh picture"}
    shape = json.loads(frame_bytes).get("picture") or {}
    if not shape.get("width"):
        return {"error": f"{capture_zip.name} took no picture: {shape.get('reason', 'no reason given')}"}
    width, height = shape["width"], shape["height"]
    wanted = {}
    for row in csv.DictReader(io.StringIO(objects_bytes.decode("utf-8", "replace")), delimiter="\t", quoting=csv.QUOTE_NONE):
        chain = row.get("name < parents", "")
        if int(row["flags"], 16) & ALPHA_TEST and chain.startswith(f"'{name}'"):
            wanted[int(row["object"])] = f"{row['owner']} {chain.split(' < ')[0]}"
    draw_object = {}
    for row in csv.DictReader(io.StringIO(draws_bytes.decode("utf-8", "replace"))):
        if int(row["object"]) in wanted:
            draw_object[int(row["draw"])] = int(row["object"])
    draws = array("I")
    draws.frombytes(picture[: width * height * 4])
    pixels, interior = {}, {}
    for y in range(height):
        row = y * width
        for x in range(width):
            object_ = draw_object.get(draws[row + x])
            if object_ is None:
                continue
            pixels[object_] = pixels.get(object_, 0) + 1
            d = draws[row + x]
            if 0 < x < width - 1 and 0 < y < height - 1 and draws[row + x - 1] == d and draws[row + x + 1] == d and draws[row - width + x] == d and \
                    draws[row + width + x] == d:
                interior[object_] = interior.get(object_, 0) + 1
    judged = {o: {"name": wanted[o], "pixels": n, "interior": round(interior.get(o, 0) / n, 3)} for o, n in pixels.items() if n >= min_pixels}
    return {"judged": judged}


def check_run(harness, run_dir):
    """expect.capture_cutout against the run's newest capture. "failures" is empty when it held."""
    expect = dict(harness.get("capture_cutout") or {})
    if not expect:
        return {"checked": False, "failures": []}
    capture = newest_capture(run_dir)
    if not capture:
        return {"checked": True, "failures": ["capture_cutout: the run kept no DCLF capture"]}
    found = evaluate(capture, expect["name"], expect.get("min_pixels", 2000))
    if "error" in found:
        return {"checked": True, **found, "failures": [f"capture_cutout: {found['error']}"]}
    judged = found["judged"]
    limit = expect.get("max_interior", 0.8)
    failures = []
    if len(judged) < expect.get("min_objects", 1):
        failures.append(f"capture_cutout: {len(judged)} '{expect['name']}' objects to judge, fewer than {expect.get('min_objects', 1)}")
    solid = [f"object {o} {v['name']} {v['interior']:.2f} of {v['pixels']} px" for o, v in sorted(judged.items()) if v["interior"] > limit]
    if solid:
        failures.append(f"capture_cutout: {len(solid)} of {len(judged)} '{expect['name']}' objects drawn solid in the depth pass ({'; '.join(solid[:5])})")
    return {"checked": True, "capture": capture.name, "judged": len(judged), "solid": len(solid),
            "worst": max((v["interior"] for v in judged.values()), default=0.0), "failures": failures}


def text(result):
    if not result or not result.get("checked") or "judged" not in result:
        return ""
    return f"cut-out: {result['solid']} of {result['judged']} solid, worst interior {result['worst']:.2f}"
