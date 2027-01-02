"""The memory files of a small made-up capture. Run: python -m pytest tools/capture/tests"""

import json
import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1]))

import capture as cli
import checks
import memory
from frame import Capture

HEAD = "seconds,loads,private_mb,private_peak_mb,working_set_mb,vram_mb,shared_gpu_mb,ram_free_mb,commit_free_mb,event\n"


def owners(process, unknown):
    return {"totals": {"walkedPrivateMB": process + unknown, "privateBytesMB": process + unknown, "workingSetMB": 50},
            "owners": [{"name": "process heap", "privateMB": process, "residentMB": 40}, {"name": "unknown", "privateMB": unknown, "residentMB": 10}],
            "heaps": [{"handle": "0x1", "processHeap": True, "allocatedMB": 60, "committedMB": 100, "freeMB": 40}]}


def make(folder, left=20000):
    for name in ("end", "history"):
        (folder / name).mkdir(parents=True)
    (folder / "manifest.json").write_text(json.dumps({"sections": {}}))
    (folder / "end/memory.json").write_text(json.dumps({"summary": {"commitAvailableMB": left, "privateMB": 120}}))
    (folder / "end/memory-owners.json").write_text(json.dumps(owners(100, 20)))
    (folder / "history/memory.csv").write_text(HEAD + "-60.0,0,80,80,40,1,1,9,9,\n-30.0,1,100,110,45,1,1,9,9,Whiterun\n-20.0,1,105,110,45,1,1,9,9,\n0.0,1,120,120,50,1,1,9,9,\n")
    return folder


def test_command(tmp_path, capsys):
    assert cli.main(["memory", str(make(tmp_path / "a"))]) == 0
    out = capsys.readouterr().out
    assert "process heap" in out and "unknown" in out and "40 of it freed blocks" in out
    # The first row, the load's end and the last row, not the one between.
    assert "Whiterun" in out and "the first row" in out and " 105 " not in out


def test_little_left_is_a_finding(tmp_path):
    assert not memory.problems(Capture.open(make(tmp_path / "a")))
    found, lines = checks.summary(Capture.open(make(tmp_path / "b", left=900)))
    assert found and any("900 MB left" in line for line in lines)
