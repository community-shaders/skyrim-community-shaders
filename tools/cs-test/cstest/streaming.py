"""expect.streaming: what texture streaming and the memory target did, from the dclf:tex-stats and dclf:tex-dump steps of a run.

Each dclf:tex-stats step logs one sample; samples are named by their number, counting from 1. The checks:

- settled: samples taken once the target's readers had time to act. Each must keep within max_over MiB of the target, have at
  most max_spilled MiB in system memory, and be pulled back at most max_visible mips on screen.
- tight: samples whose budget is too small for the target, since everything but the windows takes most of it and the windows keep
  their share. Each must keep within the budget itself, and have at most max_spilled MiB in system memory.
- still: pairs of samples with the camera and the budget at rest between them. Windows that only go up are detail still arriving.
  Of the upgrades and of the downgrades between the two, the fewer may be at most still_windows: more is churn, textures that go
  up and down for nothing.
- returns: pairs of samples of the same place, before and after pressure. The later one may be pulled back at most a quarter of
  a mip more on screen and one mip more away from the camera, and its windows must be asked for at least 80% of the bytes the
  first one's were.
- max_behind: in every texture dump (texture-<name>.tsv), how many textures on screen may still have a coarser window than the
  one asked for. A texture the engine's own draws use, or one that failed to load, counts too.

A run without the samples a check names fails.
"""

import csv
import math
import re
from pathlib import Path

NUMBERS = {"max_over", "max_spilled", "max_visible", "still_windows", "max_behind"}
PAIRS = {"still", "returns"}
LISTS = {"settled", "tight"}
NEEDS = {"settled": {"max_over", "max_spilled", "max_visible"}, "still": {"still_windows"}}

WINDOWS = re.compile(r"\[TextureStreaming\] (?P<textures>\d+) textures .*?, (?P<resident>\d+) MiB resident, .*?; (?P<built>\d+) windows built "
                     r"\((?P<upgrades>\d+) upgrades, (?P<downgrades>\d+) downgrades, (?P<pressure>\d+) under pressure asked\), .*?, (?P<failed>\d+) failed,")
TARGET = re.compile(r"\[TextureStreaming\] target (?P<target>\d+) of budget (?P<budget>\d+) MiB .*?: (?P<used>\d+) used, (?P<spilled>\d+) of it in system "
                    r"memory, .*?, (?P<allowed>\d+) allowed for windows, (?P<wanted>\d+) wanted, (?P<on_screen>\d+) of that on screen; pulled back "
                    r"(?P<distance>[\d.]+) mips by distance, (?P<visible>[\d.]+) on screen")
DUMP = re.compile(r"^texture-(.+)\.tsv$")


def whole(value):
    return isinstance(value, int) and not isinstance(value, bool)


def check_expect(expect):
    """expect.streaming's fields and types; returns the error text, or ''."""
    if not isinstance(expect, dict):
        return f"expect.streaming must be a table, not {expect!r}"
    for key, value in expect.items():
        if key in NUMBERS:
            if isinstance(value, bool) or not isinstance(value, (int, float)) or value < 0:
                return f"expect.streaming.{key} takes a number of at least 0, not {value!r}"
        elif key in PAIRS:
            if not isinstance(value, list) or any(not isinstance(p, list) or len(p) != 2 or not all(whole(n) and n > 0 for n in p) or p[0] >= p[1] for p in value):
                return f"expect.streaming.{key} takes a list of pairs of sample numbers, the earlier first, not {value!r}"
        elif key in LISTS:
            if not isinstance(value, list) or not all(whole(n) and n > 0 for n in value):
                return f"expect.streaming.{key} takes a list of sample numbers, not {value!r}"
        else:
            return f"unknown key 'expect.streaming.{key}' (known: {', '.join(sorted(NUMBERS | PAIRS | LISTS))})"
    for key, limits in NEEDS.items():
        if key in expect and not limits & set(expect):
            return f"expect.streaming.{key} needs one of {', '.join(sorted(limits))}"
    return ""


def samples(text):
    """The log's dclf:tex-stats samples, in order."""
    found, windows = [], None
    for line in text.splitlines():
        if match := WINDOWS.search(line):
            windows = {key: int(value) for key, value in match.groupdict().items()}
        elif windows is not None and (match := TARGET.search(line)):
            found.append({**windows, **{key: float(value) if "." in value else int(value) for key, value in match.groupdict().items()}})
            windows = None
    return found


def behind(path):
    """The textures on screen whose window is coarser than the one asked for, in a dump: (path, side, side asked for)."""
    late = []
    with open(path, encoding="utf-8", errors="replace", newline="") as file:
        for row in csv.DictReader(file, delimiter="\t", quoting=csv.QUOTE_NONE):
            if math.isfinite(float(row["visible"])) and int(row["residentSide"]) < int(row["wantedSide"]):
                late.append((row["path"], int(row["residentSide"]), int(row["wantedSide"])))
    return late


def evaluate(expect, found, dumps):
    """The failures of expect against the samples and the dumps ({name: textures behind})."""
    failures = []
    named = {n for key in LISTS for n in expect.get(key, [])} | {n for key in PAIRS for pair in expect.get(key, []) for n in pair}
    if named and max(named) > len(found):
        return [f"streaming: sample {max(named)} is named, the run took {len(found)} (dclf:tex-stats steps)"]
    for number in expect.get("settled", []):
        sample = found[number - 1]
        over = sample["used"] - sample["target"]
        if "max_over" in expect and over > expect["max_over"]:
            failures.append(f"streaming: sample {number} uses {sample['used']} MiB, {over} over the target of {sample['target']}, more than {expect['max_over']}")
        if "max_visible" in expect and sample["visible"] > expect["max_visible"]:
            failures.append(f"streaming: sample {number} is pulled back {sample['visible']} mips on screen, more than {expect['max_visible']}")
    for number in expect.get("tight", []):
        if found[number - 1]["used"] > found[number - 1]["budget"]:
            failures.append(f"streaming: sample {number} uses {found[number - 1]['used']} MiB of a budget of {found[number - 1]['budget']}")
    for number in sorted({*expect.get("settled", []), *expect.get("tight", [])}):
        if "max_spilled" in expect and found[number - 1]["spilled"] > expect["max_spilled"]:
            failures.append(f"streaming: sample {number} has {found[number - 1]['spilled']} MiB in system memory, more than {expect['max_spilled']}")
    for first, last in expect.get("still", []):
        before, after = found[first - 1], found[last - 1]
        up = after["upgrades"] - before["upgrades"]
        down = after["downgrades"] + after["pressure"] - before["downgrades"] - before["pressure"]
        if min(up, down) > expect["still_windows"]:
            failures.append(f"streaming: {up} upgrades and {down} downgrades at rest between samples {first} and {last}, more than {expect['still_windows']} of each")
    for first, last in expect.get("returns", []):
        before, after = found[first - 1], found[last - 1]
        for key, slack in (("distance", 1.0), ("visible", 0.25)):
            if after[key] > before[key] + slack:
                failures.append(f"streaming: sample {last} is pulled back {after[key]} mips ({key}), sample {first} was {before[key]}")
        if after["wanted"] < before["wanted"] * 0.8:
            failures.append(f"streaming: sample {last} has {after['wanted']} MiB of windows asked for, sample {first} had {before['wanted']}")
    if "max_behind" in expect:
        if not dumps:
            failures.append("streaming: max_behind needs a texture dump (a dclf:tex-dump=<name> step)")
        for name, late in dumps.items():
            if len(late) > expect["max_behind"]:
                worst = ", ".join(f"{path} {side} of {asked}" for path, side, asked in late[:3])
                failures.append(f"streaming: {len(late)} textures on screen are coarser than asked for in dump {name}, more than {expect['max_behind']}: {worst}")
    return failures


def check_run(harness, run_dir, log_file):
    """expect.streaming against the run. "failures" is empty when it held."""
    expect = dict(harness.get("streaming") or {})
    if not expect:
        return {"checked": False, "failures": []}
    try:
        found = samples((Path(run_dir) / log_file).read_text(encoding="utf-8", errors="replace"))
        dumps = {DUMP.match(path.name)[1]: behind(path) for path in sorted(Path(run_dir).glob("texture-*.tsv"))}
    except (OSError, ValueError, KeyError) as error:
        return {"checked": True, "failures": [f"streaming: the run's figures could not be read: {error}"]}
    return {"checked": True, "samples": found, "behind": {name: len(late) for name, late in dumps.items()}, "failures": evaluate(expect, found, dumps)}


def text(result):
    if not result or not result.get("checked"):
        return ""
    return f"streaming: {len(result.get('samples', []))} samples, {len(result['failures'])} failures"
