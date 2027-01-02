"""The pose replay on a made-up arm of two bones. Run: python -m pytest tools/capture/tests"""

import json
import pathlib
import struct
import sys

import pytest

np = pytest.importorskip("numpy")
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1]))

import capture as cli

IDENTITY = (1, 0, 0, 0, 1, 0, 0, 0, 1)


def chunk(tag, payload):
    return struct.pack("<BI", tag, len(payload)) + payload


def string(text):
    return struct.pack("<H", len(text)) + text.encode()


def transform(x):
    return (*IDENTITY, x, 0, 0, 1)


def poses_bin(hand_at):
    """A triangle with two corners on the arm and one on the hand, in one pose an update with the hand at each of hand_at."""
    out = b"CSPOSES\0" + struct.pack("<2I", 1, 0)
    out += chunk(1, struct.pack("<2IB", 0, 0x14, 1) + string("Prisoner"))
    for bone, name in enumerate(("Arm", "Hand")):
        out += chunk(2, struct.pack("<2IQ", 0, bone, 0)) + chunk(3, struct.pack("<2IiB", 0, bone, bone - 1, 2) + string(name))
    # Full precision positions, then half weights and byte indices at 16.
    corners = b"".join(struct.pack("<4f4e4B", *at, 0, 1, 0, 0, 0, bone, 0, 0, 0) for at, bone in (((0, 0, 0), 0), ((0, 1, 0), 0), ((1, 0, 0), 1)))
    description = (1 | 1 << 6 | 0x400) << 44 | 4 << 28
    out += chunk(4, struct.pack("<2I", 0, 2) + struct.pack("<26f", *transform(0), *transform(0)) + struct.pack("<Q2I", description, 3, 28) + corners
        + struct.pack("<3I3HH2H", 0, 1, 1, 0, 1, 2, 2, 0, 1))
    out += chunk(5, struct.pack("<4IQ", 0, 0, 0, 0, 0) + string("glove") + struct.pack("<3I", 2, 0, 1))
    last = np.zeros(26, "<u4")
    for update, x in enumerate(hand_at):
        words = np.array([*transform(0), *transform(x)], "<f4").view("<u4")
        planes = (words ^ last).view("u1").reshape(26, 4).T.tobytes()
        last = words
        out += chunk(6, struct.pack("<IBBQIQ3fH", update, 1, 0, update, 0, update, 0, 0, 0, 1) + struct.pack("<IBQ", 0, 0, 7 + update) + struct.pack("<3I", 2, 0, 1) + planes)
    return out + chunk(14, string("made up"))


def capture(folder, hand_at):
    (folder / "poses").mkdir(parents=True)
    (folder / "manifest.json").write_text(json.dumps({"sections": {}}))
    (folder / "poses/poses.bin").write_bytes(poses_bin(hand_at))
    return str(folder)


def test_a_still_hand_has_no_findings(tmp_path, capsys):
    assert cli.main(["poses", capture(tmp_path / "a", [0, 0.1, 0.2]), "--list"]) == 0
    out = capsys.readouterr().out
    assert "made up" in out and "Prisoner (00000014), 2 bones, skins: 0 'glove'" in out and "no stretch" in out


def test_a_torn_hand_is_found_with_its_bone(tmp_path, capsys):
    path = capture(tmp_path / "a", [0, 0, 9])
    assert cli.main(["poses", path]) == 1
    out = capsys.readouterr().out
    assert "update 2 player-3d seq 2: Prisoner (00000014) skin 'glove' stretched: 2 edges" in out and "Hand 9.00" in out
    assert cli.main(["poses", path, "--obj", str(tmp_path / "out.obj"), "--update", "2"]) == 0
    assert "v 10.0000 0.0000 0.0000" in (tmp_path / "out.obj").read_text()


def test_no_poses_says_so(tmp_path, capsys):
    (tmp_path / "manifest.json").write_text("{}")
    assert cli.main(["poses", str(tmp_path)]) == 2
    assert "has no poses/poses.bin" in capsys.readouterr().err
