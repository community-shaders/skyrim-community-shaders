"""engine/ of a small made-up capture. Run: python -m pytest tools/capture/tests"""

import json
import pathlib
import sys

import pytest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1]))

import capture as cli
import enginewaits
from frame import Capture, CaptureError

HEAD = "update,snapshot,kind,start_ms,interval_ms,cpu_ms,pass_ms,outside_pass_ms,player_ms,tick_ms,unaccounted_ms,unaccounted_after_tick_ms,unaccounted_in_pass_ms,unaccounted_cpu_ms,unaccounted_wait_ms,unseen_off_cpu_ms,import_wait_ms\n"


def make(folder, rows, sections=None):
    (folder / "engine").mkdir(parents=True)
    (folder / "manifest.json").write_text(json.dumps({"sections": sections or {}}))
    (folder / "engine/updates.csv").write_text(HEAD + "".join(rows))
    (folder / "engine/summary.txt").write_text("the summary\n")
    (folder / "engine/waits.csv").write_text("update,thread,role,start_ms,ms,calls,call,part,name,owner,stack\n1,0,main,3,4,1,Sleep,,,Some.dll,Some.dll+10\n1,2,job,3,9,1,Sleep,,,Other.dll,Other.dll+10\n")
    return folder


def row(number, interval, player, tick, after, inside):
    return f"{number},{number},lane,0,{interval},9,8,2,{player},{tick},{after + inside},{after},{inside},1,1,0,4\n"


def test_parts_add_up(tmp_path):
    good = Capture.open(make(tmp_path / "a", [row(1, 10, 3, 2, 4, 1), row(2, 12, 3, 4, 4, 1)]))
    assert enginewaits.parts(enginewaits.updates(good)[0]) == ["player_ms", "tick_ms", "unaccounted_ms"]
    assert not enginewaits.problems(enginewaits.updates(good))
    bad = Capture.open(make(tmp_path / "b", [row(1, 10, 3, 2, 4, 2)]))
    assert len(enginewaits.problems(enginewaits.updates(bad))) == 1
    assert any(line.startswith("PROBLEM") for line in enginewaits.summary(bad))


def test_command(tmp_path, capsys):
    a, b = make(tmp_path / "a", [row(1, 10, 3, 2, 4, 1)]), make(tmp_path / "b", [row(1, 16, 9, 2, 4, 1)])
    assert cli.main(["engine", str(a)]) == 0
    assert capsys.readouterr().out.strip() == "the summary"
    assert cli.main(["engine", str(a), str(b)]) == 0
    lines = capsys.readouterr().out.splitlines()
    player = next(line for line in lines if line.startswith("player"))
    assert player.split()[1:4] == ["3.00", "9.00", "+6.00"]
    assert any(line.startswith("Some.dll") and "4.000" in line for line in lines)


def test_a_capture_without_it(tmp_path):
    (tmp_path / "manifest.json").write_text(json.dumps({"sections": {"engine": "skipped: the simulation lane does not run"}}))
    with pytest.raises(CaptureError, match="does not run"):
        enginewaits.summary(Capture.open(tmp_path))
    assert cli.main(["engine", str(tmp_path)]) == 2
