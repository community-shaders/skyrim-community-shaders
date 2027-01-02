"""timing on made-up tables."""

import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1]))

import capture as cli
import timing
from frame import Capture
from test_capture import GOOD, write

FRAMES = """present_ms,render_wait_ms,main_thread_cpu_ms,render_thread_cpu_ms,submit_thread_cpu_ms,gpu_clock_mhz,gpu_memory_clock_mhz,gpu_power_percent,gpu_temperature_c,render_frame
10,6,3,2,1,,,,,100
30,8,5,4,1,2000,7000,60.5,,101
"""
PASSES = """render_frame,segment,epoch,kind,pass,inclusive_ms,exclusive_ms,begin_ms
100,opaque,0,span,,2.0,2.0,
100,opaque,0,pass,cs.a,1.5,1.0,0
100,opaque,0,sub,cs.a.part,0.5,0.5,0
101,opaque,0,span,,4.0,4.0,
101,opaque,0,pass,cs.a,1.5,1.0,0
101,opaque,0,pass,cs.b,3.0,3.0,0
101,"post, UI",0,span,,7.0,7.0,
"""


def made(tmp_path, **files):
    manifest = {**GOOD["manifest"], "renderFrames": [100, 101], "gpuEpochsDropped": 3}
    return write(tmp_path, {"manifest": manifest, "more": {name.replace("_", "-") + ".csv": text for name, text in files.items()}})


def test_timing(tmp_path):
    path = made(tmp_path, frames=FRAMES, gpu_passes=PASSES)
    text = "\n".join(timing.summary(Capture.open(path)))
    assert "over 2 frames: mean 20.000 ms (50.0 fps), p50 30.000, p95 30.000, max 30.000 ms." in text
    assert "waited 7.000 ms" in text and "main thread 4.000 ms, render thread 3.000 ms, submission thread 1.000 ms" in text
    assert "GPU: 2000 MHz, memory 7000 MHz, power 60.5% of its limit." in text
    assert "render frames 100 to 101, 3 timed epochs, and 3 dropped" in text
    assert text.index("post, UI: 3.500 ms span per frame, 0.50 epochs") < text.index("opaque: 3.000 ms span per frame, 1.00 epochs per frame; in the 2 frames it ran: p50 4.000")
    assert "in passes (exclusive): 2.500 ms" in text
    assert text.index("1.500 excl    1.500 incl  cs.b") < text.index("1.000 excl    1.500 incl  cs.a") < text.index("sub            0.250 excl    0.250 incl  cs.a.part")
    assert cli.main(["timing", str(path)]) == 0


def test_a_damaged_number_is_an_error(tmp_path, capsys):
    for name, files in (("a", {"frames": "present_ms\n1e\n"}), ("b", {"frames": FRAMES, "gpu_passes": PASSES.replace("2.0,2.0", "2.0e,2.0")}),
            ("c", {"frames": FRAMES, "gpu_passes": PASSES + "101,opaque,0,pass,cs.a\n"})):
        (tmp_path / name).mkdir()
        for command in ("timing", "summary") if name == "a" else ("timing",):
            assert cli.main([command, str(made(tmp_path / name, **files))]) == 2
            assert "is damaged or cut short" in capsys.readouterr().err


def test_without_passes_or_frames(tmp_path):
    for name in ("a", "b"):
        (tmp_path / name).mkdir()
    assert "No pass was timed" in timing.summary(Capture.open(made(tmp_path / "a", frames=FRAMES)))[-1]
    assert timing.frame_times(Capture.open(made(tmp_path / "b"))) == ["No frame was presented in the window."]


def test_longest_presents(tmp_path):
    head = "seconds,render_frame,waits_ms,image_ms,call_ms,whole_ms,camera_turn_deg,frame_generation,frames_shown\n"
    rows = "-2.5,90,0.1,0.2,98.0,99.0,3.25,DLSS-G,4\n1.0,100,0.1,0.2,1.0,2.0,0.00,off,\n"
    capture = Capture.open(write(tmp_path, {"manifest": GOOD["manifest"], "more": {"frames.csv": FRAMES, "history/presents.csv": head + rows}}))
    lines = timing.presents(capture)
    assert "last 2 presents" in lines[1]
    assert lines[2].strip() == "-2.500 s, render frame 90: 99.0 ms (waits 0.1, image 0.2, Present 98.0); camera turned 3.25 degrees; frame generation DLSS-G, 4 shown"
    assert lines[3].endswith("frame generation off")


def test_frames_without_their_times(tmp_path):
    path = made(tmp_path, frames=FRAMES.replace("\n10,", "\n,").replace("\n30,", "\n,"))
    lines = timing.frame_times(Capture.open(path))
    assert lines[0] == "Frame time over 2 frames: not known, no frame has its present_ms." and "waited 7.000 ms" in lines[1]
    assert cli.main(["summary", str(path)]) == 0
