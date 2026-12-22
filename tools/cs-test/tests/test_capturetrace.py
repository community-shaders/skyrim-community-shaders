"""expect.capture_trace: its types, and what a trace must have. The reader's own tests are in tools/capture/tests."""

from cstest import capturetrace


def test_types():
    assert not capturetrace.check_expect({})
    assert not capturetrace.check_expect({"through": "cs.a", "x": 3})
    assert "through" in capturetrace.check_expect({"x": 3})
    assert "takes int" in capturetrace.check_expect({"through": "cs.a", "x": "3"})
    assert "no 'nan'" in capturetrace.check_expect({"nan": True})


def test_failures():
    passes = ["cs.post", "cs.ssgi.gi", "cs.sky"]
    assert not capturetrace.failures_of({"through": "cs.ssgi.*"}, passes, [])
    assert capturetrace.failures_of({"through": "cs.water.*"}, passes, [])
    assert not capturetrace.failures_of({"starts_in": "cs.ssgi.*"}, passes, ["cs.ssgi.gi"])
    assert len(capturetrace.failures_of({"starts_in": "cs.ssgi.*"}, passes, [])) == 1
    assert len(capturetrace.failures_of({"starts_in": "cs.ssgi.*"}, passes, ["cs.ssgi.gi", "cs.sky"])) == 1
    assert len(capturetrace.failures_of({"starts_in": "cs.ssgi.*"}, passes, ["cs.sky"])) == 2


def test_a_run_without_a_capture_fails(tmp_path):
    assert capturetrace.check_run({"capture_trace": {"through": "cs.a"}}, tmp_path)["failures"]
    assert not capturetrace.check_run({}, tmp_path)["checked"]
