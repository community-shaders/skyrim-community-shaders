"""An earlier render size's edge in made-up pictures."""

import json
import pathlib
import struct
import sys
import types
import zipfile
import zlib

import pytest

np = pytest.importorskip("numpy")
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1]))

import capture as cli
import checks
import screen
from contents import Contents
from frame import Capture, CaptureError
from test_capture import GOOD, dispatch, recording, submit, write

OLD, RENDER = (1129, 635), (1280, 720)


def picture(old=None, wall=None):
    """Noise on a slope of light. old: it is darker outside this size. wall: it is darker right of this column, all the way down."""
    out = np.random.default_rng(1).normal(1, 0.05, (270, 480, 4)) + np.linspace(0, 1, 480)[None, :, None]
    if old:
        inside = out.copy()
        out *= 0.5
        x, y = round(old[0] / RENDER[0] * 480), round(old[1] / RENDER[1] * 270)
        out[:y, :x] = inside[:y, :x]
    if wall:
        out[:, wall:] *= 0.5
    return out.astype(np.float16)


def test_edges():
    assert screen.edges(picture(), RENDER, [OLD]) == ([], [])
    assert screen.edges(picture(old=OLD), RENDER, [OLD]) == ([OLD], [])
    assert screen.edges(picture(old=OLD), RENDER, [(960, 600)]) == ([], [])
    # A step that goes on past the old size's corner is something of the scene.
    assert screen.edges(picture(wall=round(OLD[0] / RENDER[0] * 480)), RENDER, [OLD]) == ([], [])
    bottom = picture(old=(RENDER[0], OLD[1]))
    assert screen.edges(bottom, RENDER, [OLD])[0] == []


def kept(tmp_path, after, before=None, groups=(160, 90)):
    """cs.light writes Main, which was copied before and after it."""
    copies = [(before, True)] * (before is not None) + [(after, False)]
    data = {**GOOD, "resources": [{"id": "2:1", "name": "Main", "type": "texture2d", "format": "R16G16B16A16_Float", "width": 1280, "height": 720, "depthOrLayers": 1, "mips": 1, "memory": "device"}],
        "recordings": [recording(11, [("cs.light", [dispatch(*groups)])])], "submissions": [GOOD["submissions"][0], submit(2, 11, 40)],
        "schedule": {"schedules": [{"executables": [{"label": "", "resources": [], "passes": [{"name": "cs.light", "batch": 0, "position": 0, "accesses": [{"resource": 0, "write": True}]}]}]}],
            "executions": [{"ticket": 1, "schedule": 0, "resources": [{"resource": "2:1"}]}]}}
    path = write(tmp_path, data)
    rows, blob = [{"kind": "epoch", "epoch": 7, "name": "deferred"}, {"kind": "pass", "epoch": 7, "batch": 0, "pass": 0, "name": "cs.light", "ran": True}], b""
    for values, is_input in copies:
        rows.append({"kind": "copy", "epoch": 7, "batch": 0, "pass": 0, "what": "reduced", "resource": "2:1", "name": "Main", "format": "R16G16B16A16_Float", "width": 1280, "height": 720,
            "mip": 0, "slice": 0, "gridWidth": 480, "gridHeight": 270, "min": [0] * 4, "max": [2] * 4, "nan": 0, "inf": 0, "texels": 1280 * 720, "offset": len(blob), "bytes": 480 * 270 * 8,
            **({"input": True, "kept": True} if is_input else {})})
        blob += values.tobytes()
    # A part of 3x2 texels, with padded rows.
    rows.append({"kind": "copy", "epoch": 7, "batch": 0, "pass": 0, "what": "full", "resource": "2:1", "name": "Main", "format": "R11G11B10_Float", "width": 1280, "height": 720, "mip": 0, "slice": 0,
        "rowPitch": 16, "x": 5, "y": 6, "columns": 3, "rows": 2, "offset": len(blob), "bytes": 28})
    one = 15 << 6 | 15 << 17 | 15 << 27  # 1, 1, 1
    blob += struct.pack("<7I", one, 0, one, 77, 0, one, 0)
    with zipfile.ZipFile(path, "a") as archive:
        for name in [n for n in archive.namelist() if "/frame/" in n and not n.endswith("sizes.json")]:
            archive.writestr(name.replace("/frame/", "/frame/b/"), archive.read(name))
        archive.writestr("CS-Capture-1/frame/contents.jsonl", "\n".join(json.dumps(row) for row in rows))
        archive.writestr("CS-Capture-1/frame/contents.bin", blob)
    return path


def test_a_buffer_that_kept_a_size(tmp_path):
    path = kept(tmp_path, picture(old=OLD))
    for found, lines in (screen.summary(Capture.open(path)), checks.summary(Capture.open(path))):
        assert found and "  Main, after cs.light: 1129x635, last written by cs.light" in lines
    assert cli.main(["screen", str(path)]) == 1


def test_a_kept_recording_held_the_size(tmp_path):
    found, lines = screen.summary(Capture.open(kept(tmp_path, picture(), before=picture(old=OLD))))
    assert found and any("Main, before cs.light: 1129x635, last written by cs.light. It is gone after the frame" in line for line in lines)


def test_no_finding(tmp_path):
    (tmp_path / "good").mkdir()
    found, lines = screen.summary(Capture.open(kept(tmp_path / "good", picture())))
    assert not found and "pictures looked through for an earlier size's edges: 1" in lines
    # A pass without work leaves what an earlier frame wrote.
    (tmp_path / "idle").mkdir()
    idle = kept(tmp_path / "idle", picture(old=OLD))
    capture = Capture.open(idle)
    capture.need_frame(anchor=True).runs[0].commands.clear()
    assert screen.old_edges(capture)[:2] == ([], [])


def test_pictures(tmp_path):
    capture = Capture.open(kept(tmp_path, picture()))
    line, = screen.pictures(capture, tmp_path / "out")
    assert "000-Main-after_cs.light.png: 3x2 at 5,6 of 1280x720, white is 1" in line
    data = (tmp_path / "out" / "000-Main-after_cs.light.png").read_bytes()
    pixels = zlib.decompress(data[data.index(b"IDAT") + 4:data.index(b"IEND") - 8])
    white, black = b"\xff" * 6, bytes(6)
    assert data[24] == 16 and pixels == b"\0" + white + black + white + b"\0" + black + white + black


@pytest.mark.parametrize("name", ["R16G16B16A16_Float", "R8G8B8A8_UNorm", "R16_UNorm", "R32_Float", "R11G11B10_Float", "R10G10B10A2_UNorm", "D24_UNorm_S8_UInt", "R16G16_Float", "D32_Float"])
def test_texels_are_the_ones_trace_gives(name):
    from contents import Copy, texel_format
    size, decode = texel_format(name)
    data = np.random.default_rng(2).integers(0, 0x3C, 4 * 3 * size, np.uint8).tobytes()
    copy = Copy(None, {"what": "full", "format": name, "width": 4, "height": 3, "rows": 3, "rowPitch": 4 * size})
    copy.__dict__["data"] = data
    out = screen.texels(copy)
    for y in range(3):
        for x in range(4):
            at = (y * 4 + x) * size
            assert np.allclose(out[y, x], decode(data[at:at + size]), rtol=1e-6)


def test_only_the_last_row_s_padding_may_be_missing():
    from contents import Copy
    copy = Copy(None, {"what": "full", "name": "Main", "format": "R32_Float", "width": 2, "height": 3, "rows": 3, "rowPitch": 12})
    copy.__dict__["data"] = bytes(32)
    assert screen.texels(copy).shape == (3, 2, 1)
    copy.__dict__["data"] = bytes(31)
    with pytest.raises(CaptureError, match="Main is cut short"):
        screen.texels(copy)


@pytest.mark.parametrize("groups, work", [((160, 90, 1), True), ((0, 90, 1), False), ((160, 90, 0), False)])
def test_a_dispatch_of_no_groups_is_no_work(groups, work):
    run = types.SimpleNamespace(commands=[dict(zip("xyz", groups), op="dispatch")])
    assert screen.works(None, run) == work
    for draw in (False, True):
        run.commands = [{"op": "counts-from", "draw": draw, "block": "gate"}, {"op": "execute-indirect"}]
        # A draw's third word is its first vertex.
        assert screen.works(types.SimpleNamespace(counts=lambda *_: (*groups, 0)), run) == (work or draw and bool(groups[0]))
