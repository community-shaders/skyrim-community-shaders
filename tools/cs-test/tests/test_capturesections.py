import json
import zipfile

from cstest import capturesections, collect


def write_capture(folder, name, sections):
    with zipfile.ZipFile(folder / f"{name}.zip", "w") as archive:
        archive.writestr(f"{name}/manifest.json", json.dumps({"sections": sections}))


def test_sections(tmp_path):
    write_capture(tmp_path, "CS-Capture-20261221-120000", {"frames.csv": "ok", "test never": "timed out: not done after 500 ms"})
    held = {"frames.csv": "ok", "test never": "timed out", "screenshot.png": ""}
    assert capturesections.check_run({"capture_sections": held}, tmp_path)["failures"] == []
    broken = {"frames.csv": "failed", "test never": "", "mesh/": "ok"}
    assert len(capturesections.check_run({"capture_sections": broken}, tmp_path)["failures"]) == 3


def test_no_capture_fails(tmp_path):
    assert capturesections.check_run({"capture_sections": {"frames.csv": "ok"}}, tmp_path)["failures"]
    assert not capturesections.check_run({}, tmp_path)["checked"]


def test_newest_capture_takes_both_names(tmp_path):
    assert collect.newest_capture(tmp_path) is None
    write_capture(tmp_path, "CS-Capture-20261221-120000", {})
    write_capture(tmp_path, "DCLF-Capture-20261220-120000", {})
    assert collect.newest_capture(tmp_path).name.startswith("CS-")
    write_capture(tmp_path, "DCLF-Capture-20261222-120000", {})
    assert collect.newest_capture(tmp_path).name.startswith("DCLF-")
    assert all(any(pattern.match(zip.name) for pattern, _ in collect.SKSE_FILES) for zip in tmp_path.glob("*.zip"))


def test_a_capture_cut_off_fails(tmp_path):
    (tmp_path / "CS-Capture-20261221-120000.zip").write_bytes(b"PK\x03\x04 cut off")
    failures = capturesections.check_run({"capture_sections": {"frames.csv": "ok"}}, tmp_path)["failures"]
    assert len(failures) == 1 and "not whole" in failures[0]
