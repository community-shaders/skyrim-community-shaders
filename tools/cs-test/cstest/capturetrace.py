"""expect.capture_trace: whether the reader of the run's newest diagnostic capture follows the screenshot back to a pass.

    [expect.capture_trace]
    through = "cs.ssgi.*"    a pass of this name must be among those the trace of the pixel finds
    starts_in = "cs.ssgi.*"  a NaN on the way must start in a pass of this name, and in no other
    x = 960                  the pixel of the screenshot, its middle without them
    y = 540

For runs that put a fault into one pass on purpose. A run without a capture fails.
"""

import fnmatch
import struct
import sys
from pathlib import Path

from .collect import newest_capture

TYPES = {"through": str, "starts_in": str, "x": int, "y": int}


def check_expect(expect):
    """expect.capture_trace's types; returns the error text, or ''."""
    for key, value in expect.items():
        if key not in TYPES:
            return f"expect.capture_trace has no '{key}' (it has {', '.join(TYPES)})"
        if not isinstance(value, TYPES[key]):
            return f"expect.capture_trace.{key} takes {TYPES[key].__name__}, not {value!r}"
    if expect and not ({"through", "starts_in"} & set(expect)):
        return "expect.capture_trace needs 'through' or 'starts_in'"
    return ""


def failures_of(expect, passes, starts):
    """The expectations that a trace does not meet, as texts. starts: the passes a NaN starts in."""
    failures = []
    if (wanted := expect.get("through")) and not fnmatch.filter(passes, wanted):
        failures.append(f"capture_trace: no '{wanted}' among the {len(passes)} passes of the trace")
    if wanted := expect.get("starts_in"):
        others = sorted({name for name in starts if not fnmatch.fnmatch(name, wanted)})
        if len(others) == len(set(starts)):
            failures.append(f"capture_trace: no NaN starts in '{wanted}'")
        if others:
            failures.append(f"capture_trace: a NaN starts in {', '.join(others)}, not only in '{wanted}'")
    return failures


def check_run(harness, run_dir):
    """expect.capture_trace against the run's newest capture. "failures" is empty when it held."""
    expect = dict(harness.get("capture_trace") or {})
    if not expect:
        return {"checked": False, "failures": []}
    capture = newest_capture(run_dir)
    if not capture:
        return {"checked": True, "failures": ["capture_trace: the run kept no capture"]}
    tools = str(Path(__file__).resolve().parents[2] / "capture")
    if tools not in sys.path:
        sys.path.append(tools)
    import contents
    from frame import Capture, CaptureError

    try:
        opened = Capture.open(capture)
        width, height = struct.unpack(">II", opened.bytes("screenshot.png")[16:24])
        x, y = expect.get("x", width // 2), expect.get("y", height // 2)
        found = contents.pixel(opened, x, y)
    except (CaptureError, KeyError) as error:
        return {"checked": True, "capture": capture.name, "failures": [f"capture_trace: {error}"]}
    starts = [origin.step.name for origin in found.origins if origin.nan]
    return {"checked": True, "capture": capture.name, "pixel": [x, y], "passes": found.passes, "nan_starts_in": starts, "failures": failures_of(expect, found.passes, starts)}
