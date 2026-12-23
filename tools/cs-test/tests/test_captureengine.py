"""expect.capture_engine: its types, the deliberate wait, and a run's capture. The reader's own tests are in tools/capture/tests."""

import json

from cstest import captureengine

EXPECT = {"wait_ms": 25, "wait_call": "WaitForMultipleObjects", "wait_owner": "CommunityShaders.dll"}


def wait(**changes):
    return {"role": "main", "ms": "25.4", "call": "WaitForMultipleObjects", "owner": "CommunityShaders.dll", "stack": "CommunityShaders.dll+1a2b < SkyrimSE.exe+10", **changes}


def test_types():
    assert not captureengine.check_expect(EXPECT)
    assert "no 'waits'" in captureengine.check_expect({"waits": 1})
    assert "takes int" in captureengine.check_expect({"wait_ms": "25"})


def test_the_wait():
    assert not captureengine.wait_failure({}, [])
    assert not captureengine.wait_failure(EXPECT, [wait(ms="3"), wait()])
    for other in (wait(role="job"), wait(ms="3"), wait(call="Sleep")):
        assert "no wait" in captureengine.wait_failure(EXPECT, [other])
    assert "Other.dll's" in captureengine.wait_failure(EXPECT, [wait(owner="Other.dll")])


def test_a_run_without_a_capture_fails(tmp_path):
    assert captureengine.check_run({"capture_engine": EXPECT}, tmp_path)["failures"]
    assert not captureengine.check_run({}, tmp_path)["checked"]
