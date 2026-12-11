import json
import struct

from cstest import flickerdiff, flickerscope


def _event(kind, serial, rect, eye=(0.0, 0.0, 0.0), path_key=None, dhash="00"):
    return {"id": f"{serial:016x}", "kind": kind, "hold": 1, "spike": 0.2, "ratio_over_floor": 3.0, "rect_px": [0, 0, 10, 10], "rect_norm": list(rect),
            "frames": [{"role": "hold1", "present": serial}], "test_serial": serial, "path_key": serial if path_key is None else path_key,
            "eye": list(eye), "dhash_b": dhash}


def _write(folder, events, injected=None, summary=None, prints=None):
    folder.mkdir(parents=True)
    (folder / "events.jsonl").write_text("".join(json.dumps(e) + "\n" for e in events), encoding="utf-8")
    if injected is not None:
        (folder / "injected.jsonl").write_text("".join(json.dumps(i) + "\n" for i in injected), encoding="utf-8")
    if summary is not None:
        (folder / "summary.json").write_text(json.dumps(summary), encoding="utf-8")
    if prints is not None:
        (folder / "fingerprint.bin").write_bytes(b"".join(struct.pack("<QQQff", d, s, sn, x, y) for s, d, sn, x, y in prints))


def test_score_matches_kinds_frames_and_rects():
    injected = [{"kind": "blip", "start": 100, "hold": 1, "rect_norm": [0.5, 0.5, 0.01, 0.01]},
                {"kind": "flash", "start": 200, "hold": 2, "rect_norm": [0, 0, 1, 1]},
                {"kind": "vanish", "start": 300, "hold": 1, "rect_norm": [0.1, 0.1, 0.05, 0.05]}]
    events = [_event("local", 101, (0.495, 0.495, 0.02, 0.02)),   # the blip, one frame late
              _event("flash", 200, (0, 0, 1, 1)),
              _event("local", 300, (0.7, 0.7, 0.05, 0.05)),       # wrong place: the vanish is missed, and this is false
              _event("local", 400, (0.2, 0.2, 0.05, 0.05))]       # no artifact: false
    scored, false = flickerscope.score(events, injected)
    assert scored["found"] == 2 and scored["injected"] == 3
    assert scored["kinds"]["blip"]["recall"] == 1.0 and scored["kinds"]["vanish"]["recall"] == 0.0
    assert scored["false_events"] == 2 and len(false) == 2
    assert scored["kinds"]["blip"]["iou_mean"] > 0.2


def test_check_run_limits(tmp_path):
    run = tmp_path / "run"
    _write(run / "flickerscope" / "scene", [_event("local", 10, (0, 0, 0.1, 0.1)), _event("flash", 20, (0, 0, 1, 1))],
           summary={"seconds": 60, "readbacks": 3600, "bytes": 3600 * 768, "max_bytes": 900, "gates": {}})
    contract = {"steps": [{"do": "flicker-scope", "arg": "scene:inject=1"}]}
    result = flickerscope.check_run(contract, {"flicker_scope": {"max_events": 1, "kinds": ["local"]}}, run)
    assert result["failures"] == []
    result = flickerscope.check_run(contract, {"flicker_scope": {"max_events": 1}}, run)
    assert len(result["failures"]) == 1
    assert result["scopes"]["scene"]["events_per_min"] == 2.0
    assert flickerscope.check_expect({"max_events": 1, "kinds": ["local"]}) == ""
    assert "unknown key" in flickerscope.check_expect({"bogus": 1})


def test_diff_aligns_a_flight_by_the_eye(tmp_path):
    # The same path, B drawn at another frame rate: serials differ, positions do not.
    prints_a = [(s, 0, s, s * 50.0, 0.0) for s in range(400)]
    prints_b = [(s, 0, s, s * 40.0, 0.0) for s in range(500)]
    a_events = [_event("local", 100, (0.3, 0.3, 0.05, 0.05), eye=(5000.0, 0.0, 0.0)), _event("local", 300, (0.6, 0.6, 0.05, 0.05), eye=(15000.0, 0.0, 0.0))]
    b_events = [_event("local", 125, (0.3, 0.3, 0.05, 0.05), eye=(5000.0, 0.0, 0.0)), _event("local", 10, (0.1, 0.1, 0.05, 0.05), eye=(400.0, 0.0, 0.0))]
    _write(tmp_path / "a", a_events, prints=prints_a)
    _write(tmp_path / "b", b_events, prints=prints_b)
    result = flickerdiff.diff(tmp_path / "a", tmp_path / "b")
    assert result["mode"] == "eye"
    assert len(result["deterministic"]) == 1 and len(result["a_only"]) == 1 and len(result["b_only"]) == 1


def test_diff_still_scene_by_path_key(tmp_path):
    _write(tmp_path / "a", [_event("blank", 50, (0, 0, 1, 1))])
    _write(tmp_path / "b", [_event("blank", 52, (0, 0, 1, 1))])
    result = flickerdiff.diff(tmp_path / "a", tmp_path / "b")
    assert len(result["deterministic"]) == 1
