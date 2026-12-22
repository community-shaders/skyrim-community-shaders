"""expect.capture_sections: what the run's newest diagnostic capture says of its sections.

Each key is a section of the capture's manifest.json, and its value is the text its state must start with ("ok", "failed in Poll").
An empty value means the manifest must not have the section. A run without a capture fails.

expect.capture_files: what that capture's files hold. Each key is a file in the zip, and its value is a list of regular expressions that
must each be found in it (^ and $ match at its lines). One that starts with "!" must not be.
"""

import json
import re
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


def check_files_expect(expect):
    """expect.capture_files' types; returns the error text, or ''."""
    for key, value in expect.items():
        if not isinstance(value, list) or not value or not all(isinstance(v, str) for v in value):
            return f"expect.capture_files.{key} takes a list of regular expressions, not {value!r}"
        for text in value:
            try:
                re.compile(text.removeprefix("!"))
            except re.error as error:
                return f"expect.capture_files.{key}: {text!r}: {error}"
    return ""


def file_failures(expect, read):
    """The expectations that a capture's files do not meet, as texts. read(name): a file's text, or None."""
    failures = []
    for name, wanted in expect.items():
        text = read(name)
        if text is None:
            failures.append(f"capture_files: the capture has no '{name}'")
            continue
        for pattern in wanted:
            found = re.search(pattern.removeprefix("!"), text, re.MULTILINE)
            if bool(found) == pattern.startswith("!"):
                failures.append(f"capture_files: '{name}' {'holds' if found else 'does not hold'} '{pattern.removeprefix('!')}'")
    return failures


def check_run(harness, run_dir):
    """expect.capture_sections and expect.capture_files against the run's newest capture. "failures" is empty when they held."""
    expect = dict(harness.get("capture_sections") or {})
    files = dict(harness.get("capture_files") or {})
    if not expect and not files:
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
            top = manifests[0].rsplit("/", 1)[0]
            names = set(archive.namelist())
            wrong = file_failures(files, lambda name: archive.read(f"{top}/{name}").decode("utf-8", "replace") if f"{top}/{name}" in names else None)
    except zipfile.BadZipFile:
        return {"checked": True, "capture": capture.name, "failures": [f"capture_sections: {capture.name} is not whole: the game ended before it was written"]}
    return {"checked": True, "capture": capture.name, "failures": failures_of(expect, sections) + wrong}
