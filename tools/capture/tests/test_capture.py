"""The reader on a small made-up capture. Run: python -m pytest tools/capture/tests"""

import copy
import json
import pathlib
import struct
import sys
import zipfile
import zlib

import pytest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1]))

import capture as cli
import checks
import contents as texels
import mesh as meshes
import report
from frame import Capture, CaptureError, Extent

def recording(number, passes, kept=True, frame=90, render=(1280, 720)):
    return {"id": number, "what": "passes", "kept": kept, "fromStart": True, "madeAt": 0, "madeFrame": frame, "render": list(render), "display": [1920, 1080],
        "run": {}, "entries": [{"pass": name, "index": i, "commands": commands} for i, (name, commands) in enumerate(passes)]}

def dispatch(x, y):
    return {"op": "dispatch", "x": x, "y": y, "z": 1}

def submit(sequence, serial, value, ticket=1):
    return {"kind": "submit", "sequence": sequence, "thread": 1, "us": sequence, "ticket": ticket, "queue": "graphics", "queueId": "0:1",
        "lists": [{"list": f"{sequence}:1", "recording": serial, "what": "passes", "ticket": ticket, "batch": 0}], "waits": [], "signals": [{"timeline": "1:1", "name": "graphics", "value": value}]}

GOOD = {
    "manifest": {"seconds": 1.0, "frames": 60, "sections": {"frame/": "ok", "amd": "skipped: off"}},
    "frame": {"formatVersion": 1, "backend": "vulkan", "renderFrame": 100, "counts": {"submissions": 2, "lists": 2, "passes": 3, "commands": 5, "opaque": 0},
        "dropped": {"unloggedLists": 0, "cutRecordings": 0, "epochsWithoutValues": []}},
    "sizes": {"render": [1280, 720], "display": [1920, 1080], "renderSizes": [[1129, 635], [1280, 720]], "displaySizes": [[1920, 1080]]},
    "submissions": [{"kind": "ticket", "sequence": 1, "thread": 1, "us": 0, "epoch": 7, "name": "deferred", "run": {}, "hostFrame": 5, "schedule": "schedule/7.json"},
        submit(2, 11, 40), submit(3, 12, 41), {"kind": "present", "sequence": 4, "thread": 1, "us": 9}],
    "recordings": [
        recording(11, [("cs.light", [{"op": "push", "set": 0, "binding": 0, "offset": 0, "words": [1280, 720, 5]}, dispatch(160, 90)]),
            ("cs.gate", [{"op": "counts-from", "offset": 16, "draw": False, "block": "gate"},
                {"op": "execute-indirect", "signature": {"id": "1:1", "stride": 16, "args": ["dispatch"]}, "arguments": {"buffer": "3:1", "offset": 0}, "count": None, "max": 1}])]),
        recording(12, [("cs.blit", [{"op": "targets", "x": 0, "y": 0, "width": 1920, "height": 1080, "colors": [{"resource": "2:1", "format": "R8", "mip": 0, "slice": 0, "slices": 1, "load": "load", "store": "store"}]},
            {"op": "draw", "vertices": 3, "instances": 1, "firstVertex": 0, "firstInstance": 0}])])],
    "resources": [
        {"id": "2:1", "name": "Main", "type": "texture2d", "format": "R8", "width": 1920, "height": 1080, "depthOrLayers": 1, "mips": 1, "memory": "device", "aliasPool": 1, "aliasOffset": 0, "aliasBytes": 100},
        {"id": "3:1", "name": "Gate", "type": "buffer", "bytes": 256, "memory": "upload"},
        {"id": "4:1", "name": "Other", "type": "buffer", "bytes": 64, "memory": "device", "aliasPool": 1, "aliasOffset": 50, "aliasBytes": 100}],
    "schedule": {"epoch": 7, "name": "deferred",
        "schedules": [{"executables": [{"label": "", "passes": [{"name": "cs.blit", "accesses": [{"resource": 0, "write": True, "accessName": "RenderTarget", "layoutName": "Color"}]}],
            "resources": [{"name": "Main", "id": 1, "hasLayout": True}]}]}],
        "executions": [{"ticket": 1, "schedule": 0, "resources": [{"resource": "2:1", "objectId": 1}]}]},
    "values": struct.pack("<8I", 0, 0, 0, 0, 80, 45, 1, 0),
}

def write(folder, data):
    root = folder / "CS-Capture-1"
    path = folder / "CS-Capture-1.zip"
    with zipfile.ZipFile(path, "w") as archive:
        def put(name, text):
            archive.writestr(f"{root.name}/{name}", text)
        def lines(rows):
            return "".join(json.dumps(row) + "\n" for row in rows)
        put("manifest.json", json.dumps(data["manifest"]))
        if "frame" in data:
            put("frame/frame.json", json.dumps(data["frame"]))
            put("frame/sizes.json", json.dumps(data["sizes"]))
            put("frame/submissions.jsonl", lines(data["submissions"]))
            put("frame/recordings.jsonl", lines(data["recordings"]))
            put("frame/resources.jsonl", lines(data["resources"]))
            put("frame/schedule/7.json", json.dumps(data["schedule"]))
            put("frame/descriptors.csv", "heap,slot,type,dimension,format,resource,plane,a,b,c,d,state\n0:1,5,srv,2,R8,2:1,0,0,1,0,1,\n")
            put("frame/values.jsonl", lines([{"ticket": 1, "epoch": 7, "block": "gate", "stride": 256, "at": 0, "bytes": len(data["values"])}]))
            put("frame/values.bin", data["values"])
        for name, value in data.get("more", {}).items():
            put(name, value if isinstance(value, str) else json.dumps(value))
    return path

@pytest.fixture
def made(tmp_path):
    def make(change=None, name="a"):
        data = copy.deepcopy(GOOD)
        if change:
            change(data)
        folder = tmp_path / name
        folder.mkdir()
        return write(folder, data)
    return make

def findings(path):
    found, lines = checks.summary(Capture.open(path))
    return found, "\n".join(lines)

def test_good_has_no_findings(made):
    found, text = findings(made())
    assert not found and "FINDINGS: none." in text and "amd: skipped" in text

HISTORY = """# 3 older build events were replaced
seconds\trender_frame\tkind\twhat\tdetail
-12.5000\t100\tbuild\tasked\ta test: every epoch
-11.0000\t190\tbuild\tattached\tepoch 7
0.5000\t900\tbuild\tattached\tepoch 8
0.7000\t912\tskipped\tscene main pass\tno execution owners
"""

def test_history_is_a_note(made):
    found, text = findings(made(lambda d: d.setdefault("more", {}).__setitem__("history/events.tsv", HISTORY)))
    assert not found
    assert "build asked: 1, 0 of them in the window. The last at -12.5 s: a test: every epoch" in text
    assert "build attached: 2, 1 of them in the window. The last at +0.5 s: epoch 8" in text

def test_a_recovered_session(tmp_path):
    folder = tmp_path / "r"
    folder.mkdir()
    path = write(folder, {"manifest": {"sections": {"faults/a.dmp": "ok", "cut-off/CS-Capture-2": "ok, as far as it was written"},
        "recovered": {"end": "hang", "started": "2026-12-22 10:00:00 UTC", "faults": [{"file": "a.dmp", "of": "hang"}]}}})
    found, text = findings(path)
    assert found and "The session ended badly: hang." in text and "faults/a.dmp (hang)" in text and "cut-off/CS-Capture-2: ok" in text
    assert "There is no frame/" not in text

def test_folder_reads_like_the_zip(made, tmp_path):
    path = made()
    with zipfile.ZipFile(path) as archive:
        archive.extractall(tmp_path / "out")
    assert len(Capture.open(tmp_path / "out" / "CS-Capture-1").frame.runs) == 3

def test_old_size_in_groups(made):
    # 1129x635 in groups of 8x8.
    found, text = findings(made(lambda d: d["recordings"][0]["entries"][0]["commands"].__setitem__(1, dispatch(142, 80))))
    assert found and "cs.light in deferred: groups 142x80 is of 1129x635, recorded in frame 90" in text

def test_old_size_in_indirect_counts(made):
    found, text = findings(made(lambda d: d.__setitem__("values", struct.pack("<8I", 0, 0, 0, 0, 71, 40, 1, 0))))
    assert found and "cs.gate in deferred: groups 71x40 is of 1129x635" in text

@pytest.mark.parametrize("words", [struct.pack("<2I", 1129, 635), struct.pack("<2f", 1129, 635), struct.pack("<2f", 1 / 1129, 1 / 635)])
def test_old_size_in_push_constants(made, words):
    found, text = findings(made(lambda d: d["recordings"][0]["entries"][0]["commands"][0].__setitem__("words", [5, *struct.unpack("<2I", words)])))
    assert found and "push constants at word 1" in text

def test_sizes_that_fit_the_frame_too_are_no_findings():
    assert checks.fits((1280, 720), Extent("area", 640, 360)) == 2
    assert checks.fits((1280, 720), Extent("groups", 160, 90)) == 8
    assert checks.fits((1280, 720), Extent("area", 640, 361)) == 0

def test_a_fraction_of_the_frame_s_sizes_is_said_to_be_untellable(made):
    found, text = findings(made(lambda d: d["sizes"].__setitem__("renderSizes", [[960, 540], [1280, 720]])))
    assert not found and "960x540 is 1/2 of 1920x1080" in text

def test_stale_recording_is_a_note(made):
    found, text = findings(made(lambda d: d["recordings"][0].__setitem__("render", [1129, 635])))
    assert not found and "cs.light: recorded in frame 90 at 1129x635" in text

def test_submission_past_the_api(made):
    own = {"kind": "backend", "sequence": 5, "thread": 1, "us": 9, "queue": "graphics", "what": "present relay"}
    assert not findings(made(lambda d: d["submissions"].append(own), "own"))[0]
    found, text = findings(made(lambda d: d["submissions"].append({**own, "what": ""}), "unknown"))
    assert found and "1 submissions went to a queue past the API" in text

def test_nan(made):
    nan = 0x7FC00000
    found, text = findings(made(lambda d: d["recordings"][0]["entries"][0]["commands"][0].__setitem__("words", [1, nan]), "push"))
    assert found and "cs.light in deferred: word 1" in text
    found, text = findings(made(lambda d: d.__setitem__("values", struct.pack("<8I", 0, nan, nan, 0, 80, 45, 1, 0)), "block"))
    assert not found and "gate of deferred: words 1 to 2" in text

def test_unlogged_list(made):
    def change(d):
        d["submissions"][2]["lists"][0]["recording"] = None
        d["frame"]["dropped"]["unloggedLists"] = 1
    found, text = findings(made(change))
    assert found and "1 submitted lists have no log" in text

def test_failed_part(made):
    def change(d):
        d["manifest"]["sections"]["end/vram"] = "timed out"
    found, text = findings(made(change))
    assert found and "end/vram: timed out" in text

def test_no_frame_says_why(made):
    def change(d):
        del d["frame"]
        d["manifest"]["sections"]["frame/"] = "skipped: the render graph is not running"
    path = made(change)
    assert "nothing is known of the frame's passes: skipped: the render graph is not running" in findings(path)[1]
    with pytest.raises(CaptureError, match="render graph is not running"):
        Capture.open(path).need_frame()
    assert cli.main(["passes", str(path)]) == 2

def test_passes_and_pass(made):
    frame = Capture.open(made()).frame
    text = "\n".join(report.passes(frame))
    assert "cs.gate" in text and "groups 80x45" in text and text.index("cs.light") < text.index("cs.blit")
    text = "\n".join(report.one_pass(frame, "cs.blit"))
    assert "writes (RenderTarget, Color) Main" in text and "targets 1920x1080+0+0: Main (load, store)" in text
    with pytest.raises(CaptureError, match="cs.blit"):
        report.one_pass(frame, "cs.blot")

def test_resource(made):
    text = "\n".join(report.resource(Capture.open(made()).frame, "Main"))
    assert "texture2d 1920x1080x1" in text and "shares it with Other" in text and "slot 5" in text
    assert "deferred: cs.blit writes" in text and "deferred: cs.blit: targets" in text

def test_diff(made):
    base = made()
    same = made(lambda d: d["recordings"][1]["entries"][0]["commands"].append({"op": "draw", "vertices": 6, "instances": 1, "firstVertex": 0, "firstInstance": 0}), "same")
    assert cli.main(["diff", str(base), str(same)]) == 0  # how many draws a pass has follows the scene
    other = made(lambda d: d["recordings"][0]["entries"][0]["commands"].__setitem__(1, dispatch(1, 1)), "other")
    different, lines = report.diff(Capture.open(base).frame, Capture.open(other).frame)
    assert different and "    -dispatch 160x90x1" in lines and "    +dispatch 1x1x1" in lines
    less = made(lambda d: d["recordings"][0]["entries"].pop(), "less")
    different, lines = report.diff(Capture.open(base).frame, Capture.open(less).frame)
    assert different and any("cs.gate" in line for line in lines)

def test_other_format_is_refused(made):
    path = made(lambda d: d["frame"].__setitem__("formatVersion", 9))
    assert cli.main(["summary", str(path)]) == 2

def with_contents(data, folder):
    """Two passes: one that ran and wrote a 2x2 texture, and one that was skipped."""
    cells = struct.pack("<16e", 0, 0, 0, 1, 0.5, 0, 0, 1, 1, 0, 0, 1, float("nan"), 0, 0, 1)
    rows = [{"kind": "epoch", "epoch": 7, "name": "deferred", "run": {}},
        {"kind": "pass", "epoch": 7, "batch": 0, "pass": 0, "name": "cs.light", "ran": True, "left": [["Volume", "a volume"]]},
        {"kind": "copy", "epoch": 7, "batch": 0, "pass": 0, "what": "reduced", "name": "Light", "format": "R16_Float", "width": 4, "height": 4, "mip": 0, "slice": 0,
            "gridWidth": 2, "gridHeight": 2, "min": [0, 0, 0, 1], "max": [1, 0, 0, 1], "nan": 4, "inf": 0, "texels": 16, "offset": 16, "bytes": len(cells)},
        {"kind": "copy", "epoch": 7, "batch": 0, "pass": 0, "what": "buffer", "name": "Counts", "sourceBytes": 64, "offset": 0, "bytes": 16},
        {"kind": "pass", "epoch": 7, "batch": 0, "pass": 1, "name": "cs.gate", "ran": False}]
    path = write(folder, data)
    with zipfile.ZipFile(path, "a") as archive:
        archive.writestr("CS-Capture-1/frame/contents.jsonl", "\n".join(json.dumps(row) for row in rows))
        archive.writestr("CS-Capture-1/frame/contents.bin", bytes(16) + cells)
    return path

def test_contents(tmp_path):
    text = report.contents(Capture.open(with_contents(GOOD, tmp_path)))
    assert text[0] == "deferred: cs.light"
    assert "Volume is left out: a volume" in text[1]
    assert "Light R16_Float 4x4, min 0 0 0 1, max 1 0 0 1, 4 NaN of 16 texels" in text[2]
    assert "Counts buffer, 16 of 64 bytes" in text[3]
    assert text[4] == "deferred: cs.gate (skipped this run)"
    assert report.contents(Capture.open(with_contents(GOOD, tmp_path)), "cs.gate") == [text[4]]

def test_contents_pictures(tmp_path):
    path, = report.pictures(Capture.open(with_contents(GOOD, tmp_path)), tmp_path / "pictures")
    data = path.read_bytes()
    assert data[:8] == b"\x89PNG\r\n\x1a\n" and struct.unpack(">II", data[16:24]) == (2, 2)
    pixels = zlib.decompress(data[data.index(b"IDAT") + 4:data.index(b"IEND") - 8])
    assert pixels == bytes([0, 0, 0, 0, 127, 0, 0, 0, 255, 0, 0, 255, 0, 0])

def test_contents_pictures_take_an_infinite_cell(tmp_path):
    source = with_contents(GOOD, tmp_path)
    changed = tmp_path / "infinite.zip"
    with zipfile.ZipFile(source) as old, zipfile.ZipFile(changed, "w") as new:
        for name in old.namelist():
            data = old.read(name)
            if name.endswith("contents.bin"):
                data = data[:16] + struct.pack("<2e", float("inf"), float("-inf")) + data[20:]
            new.writestr(name, data)
    path, = report.pictures(Capture.open(changed), tmp_path / "pictures")
    data = path.read_bytes()
    assert zlib.decompress(data[data.index(b"IDAT") + 4:data.index(b"IEND") - 8])[1:4] == bytes([255, 0, 0])

def test_no_contents_says_why(made):
    with pytest.raises(CaptureError, match="CS_CAPTURE_BUDGET_MB"):
        report.contents(Capture.open(made()))

NAN = float("nan")

def tsv(row):
    return "".join("\t".join(map(str, cells)) + "\n" for cells in (row.keys(), row.values()))

def anchor(tmp_path, noise=NAN, light=(NAN, 1.0), push=(), square=False, block=()):
    """An anchor frame of 2x1 textures: cs.noise writes Noise, cs.light reads it and writes Light, cs.blit reads that and writes the back buffer, cs.gate did
    not run, cs.sprite writes the back buffer and changes nothing. Everything is copied in full. square: Noise is 2x2, no picture of the
    screen, and has a reduced copy with its NaN in the last cell. block: the words of a host-written block named like cs.light."""
    names = ["Noise", "Light", "Engine::kFRAMEBUFFER"]
    passes = [("cs.noise", [], [0]), ("cs.light", [0], [1]), ("cs.blit", [1], [2]), ("cs.gate", [1], [2]), ("cs.sprite", [], [2])]
    data = copy.deepcopy(GOOD)
    data["resources"] = [{"id": f"{i}:1", "name": name, "type": "texture2d", "format": "R32_Float", "width": 2, "height": 1, "depthOrLayers": 1, "mips": 1, "memory": "device"}
        for i, name in enumerate(names)]
    if square:
        data["resources"][0]["height"] = 2
    data["recordings"] = [recording(11, [(name, [{"op": "push", "set": 0, "binding": 0, "offset": 0, "words": list(push) if name == "cs.noise" else []}, dispatch(1, 1)])
        for name, _, _ in passes])]
    data["submissions"] = [data["submissions"][0], submit(2, 11, 40)]
    data["schedule"]["schedules"] = [{"executables": [{"label": "", "resources": [], "passes": [
        {"name": name, "batch": 0, "position": i, "accesses": [{"resource": r, "write": r in writes} for r in [*reads, *writes]]} for i, (name, reads, writes) in enumerate(passes)]}]}]
    data["schedule"]["executions"] = [{"ticket": 1, "schedule": 0, "resources": [{"resource": f"{i}:1"} for i in range(3)]}]
    path = write(tmp_path, data)
    rows, blob = [{"kind": "epoch", "epoch": 7, "name": "deferred"}], b""
    # The final image has no NaN: its format cannot hold one, as a screenshot's.
    for index, pass_name, resource, values in ((0, "cs.noise", 0, (noise, 0.25)), (1, "cs.light", 1, light), (2, "cs.blit", 2, (0.0, 1.0)), (3, "cs.gate", None, ()),
            (4, "cs.sprite", 2, (0.0, 1.0))):
        rows.append({"kind": "pass", "epoch": 7, "batch": 0, "pass": index, "name": pass_name, "ran": pass_name != "cs.gate"})
        if values:
            rows.append({"kind": "copy", "epoch": 7, "batch": 0, "pass": index, "what": "full", "resource": f"{resource}:1", "name": names[resource], "format": "R32_Float",
                "width": 2, "height": 1, "mip": 0, "slice": 0, "rowPitch": 8, "rows": 1, "offset": len(blob), "bytes": 8})
            blob += struct.pack("<2f", *values)
        if square and resource == 0:
            rows[-1] = {**rows[-1], "what": "reduced", "height": 2, "gridWidth": 2, "gridHeight": 2, "min": [0, 0, 0, 1], "max": [1, 0, 0, 1], "nan": 1, "inf": 0, "texels": 4,
                "offset": len(blob), "bytes": 32}
            blob += struct.pack("<16e", *[0] * 12, noise, 0, 0, 1)
    with zipfile.ZipFile(path, "a") as archive:
        for name in [n for n in archive.namelist() if "/frame/" in n]:
            text = archive.read(name)
            if block and name.endswith("values.jsonl"):
                text = json.dumps({"ticket": 1, "epoch": 7, "block": "cs.light.latch", "stride": 256, "at": 0, "bytes": 4 * len(block)}).encode()
            if block and name.endswith("values.bin"):
                text = struct.pack(f"<{len(block)}I", *block)
            archive.writestr(name.replace("/frame/", "/frame/b/"), text)
        archive.writestr("CS-Capture-1/frame/contents.jsonl", "\n".join(json.dumps(row) for row in rows))
        archive.writestr("CS-Capture-1/frame/contents.bin", blob)
        picture = {"width": 4, "height": 2, "drawnWidth": 1, "drawnHeight": 1}
        archive.writestr("CS-Capture-1/mesh/frame.json", json.dumps({"renderFrame": 100, "picture": picture, "screenshot": {"file": "screenshot.png"}}))
        archive.writestr("CS-Capture-1/mesh/screenshot.png", bytes(16) + struct.pack(">II", 2, 1))
        archive.writestr("CS-Capture-1/mesh/object-picture.bin", struct.pack("<8I", 5, *[meshes.NO_DRAW] * 7) + struct.pack("<8I", 3, *[0] * 7) + struct.pack("<8f", 0.5, *[0] * 7))
        archive.writestr("CS-Capture-1/mesh/draws.csv", "draw,phase,object,mesh,pixels,index count,first index\n5,1,61,50,9,36,100\n")
        archive.writestr("CS-Capture-1/mesh/objects.tsv", tsv({"object": 61, "meshes": 50, "name < parents": "'Wall:0' < 'Wall'", "owner": "REFR 000D91C3", "object LOD": 0,
            "bound x": 1, "bound y": 2, "bound z": 3, "bound radius": 4, "world (3 rows)": "1 0 0", "drawn index ranges": "100+36", "material": "7: lighting, wall.dds"}))
        archive.writestr("CS-Capture-1/mesh/meshes.tsv", tsv({"mesh": 50, "result": "good", "step": "-", "vertices": "good", "indices": "good", "index pool": "good", "draw": "good",
            "indices in range": "good", "farthest corner (radii)": 1, "longest edge (radii)": 1, "leaves its bound": 0, "engine's vertices": "same", "engine's indices": "same", "detail": "",
            "objects": 61, "pixels": 9}))
    return path

def traced(path, name, x):
    contents = texels.Contents(Capture.open(path))
    found = texels.trace(contents, texels.find(contents, name), x, 0)
    return found.origins, found.lines

def test_trace_goes_past_a_format_without_nan(tmp_path):
    path = anchor(tmp_path)
    origins, lines = traced(path, "Engine::kFRAMEBUFFER", 0)
    assert [(o.step.name, o.resource, o.nan) for o in origins] == [("cs.noise", "Noise", True)]
    text = "\n".join(lines)
    assert "[0] Engine::kFRAMEBUFFER at 0,0: 0\n      written by cs.blit" in text and "1 later passes left the texel as it was" in text
    assert "cs.gate" not in text
    assert cli.main(["trace", str(path), "Engine::kFRAMEBUFFER", "0", "0"]) == 1

def test_trace_ends_where_the_inputs_are_good(tmp_path):
    origins, _ = traced(anchor(tmp_path, noise=0.5), "Engine::kFRAMEBUFFER", 0)
    assert [o.step.name for o in origins] == ["cs.light"]


def test_trace_names_a_nan_made_of_an_infinity(tmp_path):
    origins, _ = traced(anchor(tmp_path, noise=float("inf")), "Light", 0)
    assert [(o.step.name, o.nan) for o in origins] == [("cs.light", True), ("cs.noise", False)]


def test_trace_names_the_processor(tmp_path):
    origins, _ = traced(anchor(tmp_path, push=[0x7FC00000]), "Engine::kFRAMEBUFFER", 0)
    assert origins[0].cpu == ["push constant word 0"]

def test_trace_follows_a_nan_through_another_shape(tmp_path):
    origins, lines = traced(anchor(tmp_path, square=True), "Engine::kFRAMEBUFFER", 0)
    assert [o.step.name for o in origins] == ["cs.noise"]
    assert any("reads Noise at 1,1: nan" in line for line in lines)

def test_a_block_of_the_family_is_blamed_only_without_another_origin(tmp_path):
    nan = [0, 0x7FC00000]
    for name, options, expected in (("a", {}, "cs.noise"), ("b", {"square": True}, "cs.noise"), ("c", {"noise": 0.5}, "cs.light")):
        (tmp_path / name).mkdir()
        origins, lines = traced(anchor(tmp_path / name, block=nan, **options), "Engine::kFRAMEBUFFER", 0)
        assert [o.step.name for o in origins] == [expected]
        assert any("the processor gave it NaN: cs.light.latch word 1" in line for line in lines)

def test_trace_of_a_good_texel_lists_its_values(tmp_path):
    path = anchor(tmp_path, noise=0.5, light=(0.125, 1.0))
    origins, lines = traced(path, "Engine::kFRAMEBUFFER", 1)
    assert not origins
    assert any("Noise at 1,0: 0.25" in line for line in lines) and any("Light at 1,0: 1" in line for line in lines)
    assert cli.main(["trace", str(path), "Engine::kFRAMEBUFFER", "1", "0"]) == 0
    assert cli.main(["trace", str(path), "Engine::kFRAMEBUFFER", "9", "0"]) == 2
    assert cli.main(["trace", str(path), "None", "0", "0"]) == 2

def test_infinity_is_no_finding(tmp_path):
    path = anchor(tmp_path, noise=float("inf"), light=(1.0, 1.0))
    origins, lines = traced(path, "Engine::kFRAMEBUFFER", 0)
    assert [o.nan for o in origins] == [False] and any(line.startswith("Infinity starts in") for line in lines)
    assert cli.main(["trace", str(path), "Engine::kFRAMEBUFFER", "0", "0"]) == 0

def test_pixel(tmp_path):
    capture = Capture.open(anchor(tmp_path))
    found = texels.pixel(capture, 0, 0)
    origins, lines = found.origins, found.lines
    assert found.passes == ["cs.blit", "cs.light", "cs.noise"]
    assert "object 61: 'Wall:0' < 'Wall'" in lines and "  owner REFR 000D91C3, object LOD no" in lines and "mesh 50: good" in lines
    assert "draw 5 of phase 1: 36 indices from 100, triangle 3, depth 0.5, 9 pixels in all" in lines and "material 7: lighting, wall.dds" in lines
    assert "The colour, back from Engine::kFRAMEBUFFER:" in lines and origins[0].step.name == "cs.noise"
    with pytest.raises(CaptureError, match="screenshot is 2x1"):
        meshes.drawn_at(capture, 2, 0)

def test_pixel_without_the_trace(tmp_path, capsys):
    path = str(anchor(tmp_path))
    assert cli.main(["pixel", path, "0", "0", "--no-trace"]) == 0
    assert "mesh 50: good" in capsys.readouterr().out
    assert cli.main(["mesh", path, "--mesh", "50"]) == 0
    out = capsys.readouterr().out
    assert "object 61: 'Wall:0' < 'Wall'" in out and "no history" in out
    assert cli.main(["mesh", path, "--mesh", "51"]) == 2

def test_pixel_without_an_object(tmp_path):
    path = anchor(tmp_path)
    with zipfile.ZipFile(path, "a") as archive:
        archive.writestr("CS-Capture-1/mesh/object-picture.bin", struct.pack("<24I", *[meshes.NO_DRAW] * 24))
    assert any(line.startswith("object: none") for line in texels.pixel(Capture.open(path), 0, 0).lines)

def test_reduced_cells():
    # The reduce shader's cell i of n has the texels from i * size / n to (i + 1) * size / n.
    width, across = 1129, 480
    row = {"what": "reduced", "slice": 0, "mip": 0, "width": width, "height": 1, "gridWidth": across, "gridHeight": 1, "offset": 0}
    cells = b"".join(struct.pack("<4e", i, 0, 0, 0) for i in range(across))
    taken = texels.Copy(None, row)
    taken.data = cells
    for x in range(width):
        cell = int(taken.at(x, 0).channels[0])
        assert cell * width // across <= x < max((cell + 1) * width // across, cell * width // across + 1)

def test_packed_bytes_come_back(tmp_path):
    noise = bytes((i * i * 31 + (i >> 3)) & 0xFF for i in range(5 * 24 + 7))
    for size, texel, length in ((24, 8, 120), (24, 4, 120), (24, 2, 48), (24, 4, 127), (24, 1, 24)):
        data, rows, texels_of = noise[:length], length // size, size // texel
        packed = bytes((data[y * size + x * texel + place] - (data[(y - 1) * size + x * texel + place] if y else 0)) & 0xFF
            for place in range(texel) for y in range(rows) for x in range(texels_of)) + data[rows * size:]
        path = tmp_path / f"CS-Capture-{texel}-{length}.zip"
        with zipfile.ZipFile(path, "w") as archive:
            archive.writestr("CS-Capture-1/manifest.json", "{}")
            archive.writestr("CS-Capture-1/frame/contents.bin", b"head" + packed)
        row = {"offset": 4, "bytes": length, "packed": [size, texel]}
        assert Capture.open(path).copied(row) == data
        assert Capture.open(path).copied({"offset": 4, "bytes": length}) == packed

def test_a_copy_in_another_file_is_named(tmp_path):
    path = anchor(tmp_path)
    with zipfile.ZipFile(path) as archive:
        kept = {name: archive.read(name) for name in archive.namelist()}
    rows = [json.loads(line) for line in kept["CS-Capture-1/frame/contents.jsonl"].decode().splitlines()]
    rows = [{**row, "kind": "elsewhere", "file": "mesh/object-picture.bin"} if row["kind"] == "copy" and row["name"] == "Light" else row for row in rows]
    kept["CS-Capture-1/frame/contents.jsonl"] = "\n".join(json.dumps(row) for row in rows).encode()
    with zipfile.ZipFile(path, "w") as archive:
        for name, data in kept.items():
            archive.writestr(name, data)
    _, lines = traced(path, "Engine::kFRAMEBUFFER", 0)
    assert any("Light at 0,0: no copy has it: whole in mesh/object-picture.bin" in line for line in lines)

def test_diff_of_the_two_stages(tmp_path):
    assert cli.main(["diff", str(anchor(tmp_path))]) == 0

def test_summary_of_contents():
    rows = [{"kind": "epoch", "epoch": 1, "name": "sun", "otherLists": 1, "commands": {"lists": 4}},
        {"kind": "epoch", "epoch": 2, "name": "sky", "failed": "it had no run in the frame"},
        {"kind": "pass", "epoch": 1, "batch": 0, "pass": 0, "name": "cs.sun"},
        {"kind": "copy", "epoch": 1, "batch": 0, "pass": 0, "name": "Sun"}]
    findings, about = [], []
    checks.contents_summary(rows, findings, about)
    assert [line for _, lines in findings for line in lines] == ["  sky: it had no run in the frame", "  sun: 1 of 4 lists"]

def values_of(copies, compute=()):
    """What the summary says of one pass's copies, each a row and its bytes."""
    rows = [{"kind": "pass", "epoch": 1, "batch": 0, "pass": 0, "name": "cs.sun"}]
    data = {}
    for row, blob in copies:
        rows.append({"kind": "copy", "epoch": 1, "batch": 0, "pass": 0, **row})
        data[row["name"], row["what"]] = blob
    findings, notes, about = [], [], []
    looked = checks.values_summary(rows, lambda row: data[row["name"], row["what"]], set(compute), findings, notes, about)
    return looked, findings, notes, about

def test_summary_looks_through_every_copy():
    counts = {"what": "reduced", "name": "Sun", "format": "R16_Float", "nan": 0, "inf": 3, "texels": 8}
    looked, findings, notes, about = values_of([(counts, b"")])
    assert looked == 1 and findings[0][1] == ["  Sun: first in cs.sun, 3 infinite of 8 texels"] and not notes
    looked, findings, notes, _ = values_of([({**counts, "nan": 1}, b"")], compute=["cs.sun"])
    assert not findings and "compute passes" in notes[0][0] and notes[0][1] == ["  Sun: first in cs.sun, 1 NaN, 3 infinite of 8 texels"]
    looked, findings, notes, _ = values_of([({**counts, "input": True}, b"")])
    assert not findings and "before the pass" in notes[0][0]

def test_summary_reads_a_copy_without_counts():
    # Two rows of two texels, each with four bytes past its texels that read as NaN.
    texels = b"".join(struct.pack("<2f", *line) + b"\xff" * 4 for line in ((1, NAN), (-float("inf"), 2)))
    full = {"what": "full", "name": "Depth", "format": "R32_Float", "width": 2, "height": 2, "rowPitch": 12, "rows": 2}
    looked, findings, _, _ = values_of([(full, texels)])
    assert looked == 1 and findings[0][1] == ["  Depth: first in cs.sun, 1 NaN, 1 infinite of 4 texels"]
    # The same copy of a texture whose texels were counted is not looked through again.
    counted = {"what": "reduced", "name": "Depth", "format": "R32_Float", "nan": 0, "inf": 0, "texels": 4}
    looked, findings, _, _ = values_of([(full, texels), (counted, b"")])
    assert looked == 1 and not findings
    looked, findings, notes, _ = values_of([({**full, "format": "BC6H_UF16"}, texels), ({**full, "name": "Ids", "format": "R32_UInt"}, texels)])
    assert not looked and not findings and notes[0][1] == ["  Depth: BC6H_UF16"]

def test_summary_looks_through_buffers():
    looked, findings, notes, _ = values_of([({"what": "buffer", "name": "Rows"}, struct.pack("<4I", 7, 0x7FC00000, 0xFF800000, 0xFFFFFFFF))])
    assert looked == 1 and not findings and notes[0][1] == ["  Rows: first in cs.sun, 1 NaN, 1 infinite of 4 words"]


def test_summary_keeps_an_input_s_counts_apart():
    # The input was counted, and what the pass wrote was not.
    counted = {"what": "reduced", "name": "Sun", "format": "R32_Float", "nan": 0, "inf": 0, "texels": 2, "input": True}
    full = {"what": "full", "name": "Sun", "format": "R32_Float", "width": 2, "height": 1, "rowPitch": 8, "rows": 1}
    looked, findings, _, _ = values_of([(counted, b""), (full, struct.pack("<2f", 1, NAN))])
    assert looked == 2 and findings[0][1] == ["  Sun: first in cs.sun, 1 NaN of 2 texels"]


def test_a_texel_changed_under_an_equal_mean(tmp_path):
    contents = texels.Contents(Capture.open(anchor(tmp_path)))
    def made(what, *values):
        row = {"what": what, "resource": "2:1", "format": "R32_Float", "width": 2, "height": 1, "mip": 0, "slice": 0, "rowPitch": 8, "rows": 1, "gridWidth": 1, "gridHeight": 1}
        out = texels.Copy(contents, row)
        out.data = struct.pack("<2f" if what == "full" else "<4e", *values)
        return out
    blit, sprite = contents.steps[2], contents.steps[4]
    mean = made("reduced", 0.5, 0, 0, 1)
    blit.copies, sprite.copies = [made("full", 0, 1), mean], [made("full", 1, 1), mean]
    assert contents.changed(sprite, "2:1", 0, 0) and not contents.changed(sprite, "2:1", 1, 0)
    # Without whole copies the means decide.
    blit.copies, sprite.copies = [mean], [mean]
    assert not contents.changed(sprite, "2:1", 0, 0)


def test_a_later_whole_input_goes_before_a_mean(tmp_path):
    contents = texels.Contents(Capture.open(anchor(tmp_path)))
    contents.size = lambda handle: (2, 1)
    shape = {"resource": "2:1", "format": "R32_Float", "width": 2, "height": 1, "mip": 0, "slice": 0, "rowPitch": 8, "rows": 1, "gridWidth": 1, "gridHeight": 1}
    mean, whole = texels.Copy(contents, {**shape, "what": "reduced"}), texels.Copy(contents, {**shape, "what": "full", "input": True})
    mean.data, whole.data = struct.pack("<4e", NAN, 0, 0, 1), struct.pack("<2f", 3, NAN)
    blit, later = contents.steps[2], contents.steps[3]
    blit.copies, later.inputs, later.writes = [mean], [whole], []
    assert contents.written(blit, "2:1", 0, 0).channels == (3,)
    # What a pass finds: the whole copy of the pass before goes before the mean it has itself.
    blit.copies, later.inputs = [whole], [mean]
    assert contents.before(later, "2:1", 0, 0).channels == (3,)
    blit.copies, later.inputs = [mean], []
    assert contents.written(blit, "2:1", 0, 0).nan


def test_bad_texels_are_counted_in_parts(monkeypatch):
    monkeypatch.setattr(texels, "KEPT_TEXELS", 2)
    values = [1, 2, 3, NAN, 4, float("inf"), 5, 6, NAN, 7, 8, 9]
    row = {"what": "full", "format": "R32_Float", "width": 3, "rowPitch": 12, "rows": 4}
    assert texels.non_finite(row, struct.pack("<12f", *values)) == (2, 1, 12)


def test_trace_takes_each_texel_of_a_resource(tmp_path):
    # Read at another size, one texel of the screen is two of Noise's.
    contents = texels.Contents(Capture.open(anchor(tmp_path)))
    places = {"0:1": (1, 0), "1:1": (0, 0)}
    contents.steps[2].reads.insert(0, "0:1")
    contents.across = lambda handle, x, y, other: places[other] if handle == "2:1" else (x, y)
    lines = texels.trace(contents, "2:1", 0, 0).lines
    assert [line for line in lines if line.startswith("[") and "Noise" in line] == ["[2] Noise at 0,0: nan  <- NaN or infinity", "[1] Noise at 1,0: 0.25"]


def test_diff_finds_another_order(made, capsys):
    def swapped(data):
        data["recordings"][0]["entries"].reverse()
    assert cli.main(["diff", str(made()), str(made(swapped, "b"))]) == 1
    assert "runs its passes in another order" in capsys.readouterr().out


def rewritten(path, name, change):
    """The capture with a file of it changed."""
    with zipfile.ZipFile(path) as archive:
        kept = {each: archive.read(each) for each in archive.namelist()}
    kept["CS-Capture-1/" + name] = change(kept["CS-Capture-1/" + name])
    with zipfile.ZipFile(path, "w") as archive:
        for each, data in kept.items():
            archive.writestr(each, data)
    return str(path)


@pytest.mark.parametrize("name, change, command", [
    ("manifest.json", lambda data: data[:-4], ["summary"]),
    ("frame/b/submissions.jsonl", lambda data: data[:-4], ["trace", "Light", "0", "0"]),
    ("frame/b/frame.json", lambda data: b"\xff" + data, ["trace", "Light", "0", "0"]),
    ("frame/contents.bin", lambda data: data[:-4], ["summary"]),
    ("mesh/screenshot.png", lambda data: data[:20], ["pixel", "0", "0", "--no-trace"]),
    ("mesh/object-picture.bin", lambda data: data[:40], ["pixel", "0", "0", "--no-trace"]),
])
def test_a_cut_file_is_an_error(tmp_path, capsys, name, change, command):
    assert cli.main([command[0], rewritten(anchor(tmp_path), name, change), *command[1:]]) == 2
    assert "cut short" in capsys.readouterr().err


def test_cut_counts_are_an_error(made, capsys):
    assert cli.main(["summary", rewritten(made(), "frame/values.bin", lambda data: data[:20])]) == 2
    assert "cut short" in capsys.readouterr().err


def test_a_packed_copy_of_no_whole_row(tmp_path):
    with zipfile.ZipFile(tmp_path / "a.zip", "w") as archive:
        archive.writestr("CS-Capture-1/manifest.json", "{}")
        archive.writestr("CS-Capture-1/frame/contents.bin", b"tail")
    capture = Capture.open(tmp_path / "a.zip")
    assert capture.copied({"offset": 0, "bytes": 4, "packed": [1 << 40, 8]}) == b"tail"
    for packed in ([0, 8], [4, 0], [4, 3]):
        with pytest.raises(CaptureError, match="damaged"):
            capture.copied({"offset": 0, "bytes": 4, "packed": packed})
