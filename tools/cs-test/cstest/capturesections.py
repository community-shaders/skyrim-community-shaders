"""expect.capture_sections: what the run's newest diagnostic capture says of its sections.

Each key is a section of the capture's manifest.json, and its value is the text its state must start with ("ok", "failed in Poll").
An empty value means the manifest must not have the section. A run without a capture fails.
"""

import json
import zipfile

from .collect import newest_capture


def check_expect(expect):
    """expect.capture_sections' types; returns the error text, or ''."""
    for key, value in expect.items():
        if not isinstance(value, str):
            return f"expect.capture_sections.{key} takes the text the section's state starts with, not {value!r}"
    return ""


def failures_of(expect, sections):
    """The expectations that a manifest's sections do not meet, as texts."""
    failures = []
    for name, wanted in expect.items():
        state = sections.get(name)
        if not wanted:
            if state is not None:
                failures.append(f"capture_sections: '{name}' is in the manifest: {state}")
        elif state is None:
            failures.append(f"capture_sections: the manifest has no '{name}'")
        elif not state.startswith(wanted):
            failures.append(f"capture_sections: '{name}' is '{state}', not '{wanted}'")
    return failures


def check_run(harness, run_dir):
    """expect.capture_sections against the run's newest capture. "failures" is empty when it held."""
    expect = dict(harness.get("capture_sections") or {})
    if not expect:
        return {"checked": False, "failures": []}
    capture = newest_capture(run_dir)
    if not capture:
        return {"checked": True, "failures": ["capture_sections: the run kept no capture"]}
    try:
        with zipfile.ZipFile(capture) as archive:
            manifests = [n for n in archive.namelist() if n.endswith("/manifest.json") and n.count("/") == 1]
            if not manifests:
                return {"checked": True, "capture": capture.name, "failures": [f"capture_sections: {capture.name} has no manifest"]}
            sections = json.loads(archive.read(manifests[0])).get("sections", {})
    except zipfile.BadZipFile:
        return {"checked": True, "capture": capture.name, "failures": [f"capture_sections: {capture.name} is not whole: the game ended before it was written"]}
    return {"checked": True, "capture": capture.name, "failures": failures_of(expect, sections)}
