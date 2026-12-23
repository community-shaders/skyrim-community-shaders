"""What a run did to the mouse cursor and the focus, and whether it read the user's input, from the lab helper's record (lab/plugin/src/CursorWatch.h).

A background run shares the machine with whoever is using it: it may not become the foreground window, nor confine, move, hide or
capture the cursor, nor read the keyboard and mouse. The record names the module and offset of each caller.
"""

import json
from pathlib import Path

RECORD = "CSTestLab-cursor.jsonl"

# The effects that touch the cursor of a person working in another window. Releasing and showing it do not.
TOUCHES = ("confine", "move", "hide", "capture")


def read(path):
    """The record's entries. A line cut short by a killed game is skipped."""
    entries = []
    for line in Path(path).read_text(encoding="utf-8", errors="replace").splitlines():
        try:
            entries.append(json.loads(line))
        except ValueError:
            continue
    return entries


def _touches(entry):
    effect = entry.get("effect", "")
    return not entry.get("focus") and (effect.split(",")[0] in TOUCHES or "clip changed" in effect)


def _takes_focus(entry):
    if entry.get("effect") == "takes the foreground":
        return True
    return entry.get("api") == "foreground" and entry.get("effect") == "gained"


def _class(entry):
    """The class of the window a focus entry is about."""
    return entry.get("detail", "").split(",")[0]


def _hands_on(entry, allowed):
    """The focus left the process from a window that is not one of allowed, so the game's own had taken it over from them."""
    if entry.get("api") != "foreground" or entry.get("effect") != "lost":
        return False
    last = entry.get("detail", "").partition(", after ")[2]
    return bool(last) and last not in allowed


def _reads_input(entry):
    """A DirectInput device acquired without the focus reads what the user types and moves in other windows."""
    return entry.get("api") == "Acquire" and not entry.get("focus") and "failed" not in entry.get("effect", "")


def _origin(entry):
    """The caller, and behind it the first module that is not only passing the call on through a hook of its own."""
    caller = entry.get("caller") or "no call of the game's"
    for frame in entry.get("stack", "").split():
        if not frame.startswith(("gameoverlayrenderer64.dll", "CommunityShaders.dll", "!CSTestLab.dll")):
            return caller if frame == caller else f"{caller}, for {frame}"
    return caller


def exempt(contract, harness, background):
    """Why this run may act on the cursor or take the focus, or None."""
    if not background:
        return "a focused run"
    if harness.get("cs_off"):
        return "CS is off"
    if contract.get("env", {}).get("CS_WINDOW_BACKGROUND") == "0":
        return "CS_WINDOW_BACKGROUND=0"
    if any(step.get("do") == "window" and step.get("arg") == "foreground" for step in contract.get("steps", [])):
        return "a step takes the foreground"
    return None


def check_run(contract, harness, run_dir, background):
    """The run's record: counts, whether the user gave the window the focus, and the failures of a background run."""
    path = Path(run_dir) / RECORD
    if not path.exists():
        return {"checked": False, "reason": "no record: rebuild the lab helper (lab/plugin/build.cmd)", "failures": []}
    entries = read(path)
    focus = [entry for entry in entries if _takes_focus(entry)]
    allowed = harness.get("focus_windows") or []
    mods = [entry for entry in focus if _class(entry) in allowed]
    by_user = any(entry.get("api") == "foreground" and entry.get("effect") == "gained by the user" for entry in entries)
    if mods:
        focus = [entry for entry in focus if entry not in mods]
        if not by_user:
            focus += [entry for entry in entries if _hands_on(entry, allowed)]
    touches = [entry for entry in entries if _touches(entry)]
    reads = [entry for entry in entries if _reads_input(entry)]
    result = {
        "checked": True,
        "took_focus": len(focus),
        "touched_unfocused": len(touches),
        "read_input_unfocused": len(reads),
        "focused_by_user": by_user,
        "failures": [],
    }
    reason = exempt(contract, harness, background)
    if reason:
        result["exempt"] = reason
        return result
    seen = set()
    found = [(e, "took the focus") for e in focus] + [(e, "touched the cursor while unfocused") for e in touches]
    found += [(e, "read the user's input while unfocused") for e in reads if e not in touches]
    for entry, text in found:
        key = (entry.get("api"), entry.get("caller"), entry.get("effect"))
        if key not in seen:
            seen.add(key)
            result["failures"].append(f"cursor: a background run {text}: {entry.get('api')} ({entry.get('effect')}) by {_origin(entry)} at {entry.get('time')}")
    return result
