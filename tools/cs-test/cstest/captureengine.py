"""expect.capture_engine: whether the engine/ files of the run's newest diagnostic capture hold together.

    [expect.capture_engine]
    updates = 60            at least so many whole updates
    wait_ms = 25            the step "main-wait" waited this long on the main thread: its row must be in engine/waits.csv, as long
    wait_call = "WaitForMultipleObjects"
    wait_owner = "CommunityShaders.dll"   the module the wait's stack must name first

The files must all be there, and every update's parts must add up to its interval. A run without a capture fails.
"""

import sys
from pathlib import Path

from .collect import newest_capture

TYPES = {"updates": int, "wait_ms": int, "wait_call": str, "wait_owner": str}


def check_expect(expect):
    """expect.capture_engine's types; returns the error text, or ''."""
    for key, value in expect.items():
        if key not in TYPES:
            return f"expect.capture_engine has no '{key}' (it has {', '.join(TYPES)})"
        if not isinstance(value, TYPES[key]):
            return f"expect.capture_engine.{key} takes {TYPES[key].__name__}, not {value!r}"
    return ""


def wait_failure(expect, waits):
    """The text of a deliberate wait that is not among the rows of engine/waits.csv, or ''."""
    if not (wanted := expect.get("wait_ms")):
        return ""
    call, owner = expect.get("wait_call", ""), expect.get("wait_owner", "").lower()
    # The system's timer can end a wait a little early, and a busy machine late.
    found = [row for row in waits if row["role"] == "main" and (not call or row["call"] == call) and wanted - 1.0 <= float(row["ms"]) <= wanted + 25.0]
    if not found:
        return f"capture_engine: no wait of {wanted} ms{f' in {call}' if call else ''} on the main thread among {len(waits)}"
    if not any(row["owner"].lower() == owner and owner in row["stack"].lower() for row in found) and owner:
        return f"capture_engine: the wait of {wanted} ms is {found[0]['owner']}'s, not {owner}'s: {found[0]['stack']}"
    return ""


def check_run(harness, run_dir):
    """expect.capture_engine against the run's newest capture. "failures" is empty when it held."""
    expect = dict(harness.get("capture_engine") or {})
    if not expect:
        return {"checked": False, "failures": []}
    capture = newest_capture(run_dir)
    if not capture:
        return {"checked": True, "failures": ["capture_engine: the run kept no capture"]}
    tools = str(Path(__file__).resolve().parents[2] / "capture")
    if tools not in sys.path:
        sys.path.append(tools)
    import enginewaits
    from frame import Capture, CaptureError

    try:
        opened = Capture.open(capture)
        rows = enginewaits.updates(opened)
    except (CaptureError, ValueError) as error:
        return {"checked": True, "capture": capture.name, "failures": [f"capture_engine: {error}"]}
    failures = [f"capture_engine: no engine/{name}" for name in enginewaits.FILES if f"engine/{name}" not in opened]
    if len(rows) < expect.get("updates", 1):
        failures.append(f"capture_engine: {len(rows)} whole updates, not {expect.get('updates', 1)}")
    failures += [f"capture_engine: {text}" for text in enginewaits.problems(rows)[:3]]
    if failure := wait_failure(expect, opened.csv("engine/waits.csv")):
        failures.append(failure)
    return {"checked": True, "capture": capture.name, "updates": len(rows), "failures": failures}
