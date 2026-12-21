"""rate: how often an outcome happens under a condition and under a control, and whether the two rates differ.

The pure parts live here so they can be tested without a game: the assignment parser, the ABAB schedule, scoring a run,
Fisher's exact test and the estimate of how many more runs a difference needs. commands.rate runs the games.
"""

import json
import math
import re
from pathlib import Path

from .paths import LOG_FILE

CONDITION, CONTROL = "condition", "control"

# What a run counts as, for every --outcome.
EVENT, NO_EVENT, VOID = "event", "no-event", "void"
# A hang run while other processes saturated the CPUs (result.json cpu_load.saturated_s at or past --busy-s): the D3D12 hang
# reproduces only on a quiet machine, so such a run says nothing either way. Left out of the counts and run again.
BUSY = "busy"
BUSY_S = 0.5

# Runs that say nothing about the build: the game never started, the lab refused it, the config did not resolve, or the person
# stopped cs-test. They are left out of the counts whatever the outcome asked for.
VOID_OUTCOMES = frozenset({"never-launched", "not-run", "config-error", "interrupted", "dry-run"})
# Only the census's CPU-load limits broke while other processes saturated the CPUs (sched.py). The game itself got through,
# so for --outcome hang it is a run without a hang; for fail it is neither a pass nor a failure of the build.
INCONCLUSIVE = "inconclusive"
# The run's own outcomes that are a hang: "hang" is the game's (the render thread did not present for its threshold) or the
# harness's (the status file stopped updating for run.stall_s); "device-lost" is the game's report of a lost or removed device.
HANG_OUTCOMES = frozenset({"hang", "device-lost"})
# A crash or failure whose reason or log names a lost device is a hang too: a removed device can crash the game before it
# reports, and a TDR shows as DXGI_ERROR_DEVICE_HUNG.
DEVICE_LOSS = re.compile(r"887A000[5-7]|DXGI_ERROR_DEVICE_(HUNG|REMOVED|RESET)|VK_ERROR_DEVICE_LOST|device (was )?lost|device removed",
                         re.IGNORECASE)
# The hang watchdog (src/HangWatchdog.cpp) writes a report pair when nothing presents for its threshold, also when the game
# recovers and the run goes on: a present stall. Its log lines are not read: it logs [HANG] at startup too, to say it is armed.
HANG_REPORT = "CommunityShaders-Hang-*.txt"
OUTCOME_KINDS = ("hang", "fail", "line:<regex>")

ENV_NAME = re.compile(r"^[A-Z][A-Z0-9_]*$")


# Assignments

def split_assignments(text):
    """'A=x,b.c=1 D=y' -> ['A=x', 'b.c=1', 'D=y']. A piece without '=' continues the value before it, so a list value
    survives: 'NAMES=LensFlare,Bloom' stays one assignment."""
    parts = re.split(r"(\s*,\s*|\s+)", (text or "").strip())
    out = []
    sep = ""
    for i, piece in enumerate(parts):
        if i % 2:
            sep = "," if "," in piece else " "
            continue
        if not piece:
            continue
        if "=" in piece or not out:
            out.append(piece)
        else:
            out[-1] += sep + piece
    for item in out:
        if "=" not in item or not item.split("=", 1)[0].strip():
            raise ValueError(f"'{item}' is not key=value")
    return out


def to_set(assignment, schema=None):
    """One condition assignment as a --set. KEY (an UPPER_CASE switch name) is an environment switch: its typed config key when
    the schema has one (so it replaces a config file's value instead of clashing with it), else env.KEY with the value as a
    string. lower.case.key=value passes through unchanged."""
    key, value = (part.strip() for part in assignment.split("=", 1))
    if not ENV_NAME.match(key):
        return f"{key}={value}"
    typed = schema.by_env.get(key) if schema is not None else None
    entry = schema.get(typed) if typed else None
    if entry and not entry.get("use_instead") and not typed.startswith("features.") and entry.get("type") != "preset":
        kind = entry.get("type", "string")
        if kind == "bool":
            lowered = value.lower()
            if lowered in ("1", "true", "on", "yes"):
                return f"{typed}=true"
            if lowered in ("0", "false", "off", "no"):
                return f"{typed}=false"
            return f"{typed}={value}"  # the config reports the wrong type
        if kind == "int":
            return f"{typed}={value}"
        return f"{typed}={json.dumps(value)}"
    # A TOML string, so the game sees the text as written (no 64 -> int, no true -> 1 surprises beyond what [env] itself does).
    return f"env.{key}={json.dumps(value)}"


def parse_side(text, schema=None):
    """A --condition or --control string as (assignments as written, --set list). Empty text is no assignments."""
    written = split_assignments(text)
    return written, [to_set(a, schema) for a in written]


# Schedule

def schedule(n, first=CONDITION):
    """2n sides alternating, first side first: condition, control, condition, control... so drift hits both sides alike."""
    other = CONTROL if first == CONDITION else CONDITION
    return [first if i % 2 == 0 else other for i in range(2 * n)]


# Scoring

def parse_outcome(text):
    """'hang', 'fail' or 'line:<regex>' -> (kind, compiled regex or None)."""
    if text in ("hang", "fail"):
        return text, None
    if text.startswith("line:") and len(text) > 5:
        try:
            return "line", re.compile(text[5:])
        except re.error as error:
            raise ValueError(f"--outcome {text}: {error}") from error
    raise ValueError(f"--outcome takes hang, fail or line:<regex>, not '{text}'")


def read_result(run_dir):
    """A run folder's result.json, or None."""
    try:
        return json.loads((Path(run_dir) / "result.json").read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return None


def _log_lines(run_dir):
    if run_dir is None:
        return []
    try:
        return (Path(run_dir) / LOG_FILE).read_text(encoding="utf-8", errors="replace").splitlines()
    except OSError:
        return []


def busy_seconds(result):
    """How long other processes saturated the CPUs during the run (cpu_load.saturated_s), 0 when not measured."""
    load = (result or {}).get("cpu_load") or {}
    try:
        return float(load.get("saturated_s") or 0)
    except (TypeError, ValueError):
        return 0.0


def score(outcome, result, run_dir=None, busy_s=BUSY_S):
    """(EVENT | NO_EVENT | VOID | BUSY, why) for one run. result: the run's result dict (result.json or what runner.run
    returned); run_dir: its folder, for the log and the hang watchdog's reports (None when the run made no folder). busy_s: for
    hang outcomes, the CPU saturation from which a run is BUSY (None: never)."""
    kind, pattern = outcome if isinstance(outcome, tuple) else parse_outcome(outcome)
    result = result or {}
    name = result.get("outcome") or "?"
    if name in VOID_OUTCOMES or name == "?":
        return VOID, name
    if kind == "hang" and busy_s is not None and busy_seconds(result) >= busy_s:
        return BUSY, f"{name}, CPUs saturated by other processes {busy_seconds(result):.1f} s"
    if kind == "fail":
        if name == INCONCLUSIVE:
            return VOID, name
        return (NO_EVENT, name) if name == "passed" else (EVENT, name)
    if kind == "hang":
        if name in HANG_OUTCOMES:
            return EVENT, name
        text = " ".join(str(result.get(k) or "") for k in ("reason", "first_error")) + " " + json.dumps(result.get("fault") or {})
        if name != "passed" and DEVICE_LOSS.search(text):
            return EVENT, f"{name} (device loss in its reason)"
        if run_dir is not None and any(Path(run_dir).glob(HANG_REPORT)):
            return EVENT, f"{name} (hang watchdog report)"
        if name in ("crashed", "failed") and any(DEVICE_LOSS.search(line) for line in _log_lines(run_dir)):
            return EVENT, f"{name} (device loss in the log)"
        return NO_EVENT, name
    lines = _log_lines(run_dir)
    for line in lines:
        if pattern.search(line):
            return EVENT, f"{name} (log: {line.strip()[:120]})"
    return NO_EVENT, name


# Statistics

def fisher_p(a, b, c, d):
    """Two-sided Fisher exact p for [[a, b], [c, d]]: the sum of the probabilities of every table with the same margins that
    is no more likely than the observed one (with R's and scipy's relative tolerance of 1e-7)."""
    if min(a, b, c, d) < 0:
        raise ValueError("negative count")
    row1, col1, n = a + b, a + c, a + b + c + d
    if n == 0:
        return 1.0
    total = math.comb(n, col1)
    lo, hi = max(0, col1 - (c + d)), min(row1, col1)

    def prob(x):
        return math.comb(row1, x) * math.comb(n - row1, col1 - x) / total

    observed = prob(a)
    p = sum(q for q in (prob(x) for x in range(lo, hi + 1)) if q <= observed * (1 + 1e-7))
    return min(1.0, p)


def side_p(counts):
    """counts: {side: (events, runs)} -> Fisher p for condition against control."""
    k1, n1 = counts.get(CONDITION, (0, 0))
    k2, n2 = counts.get(CONTROL, (0, 0))
    return fisher_p(k1, n1 - k1, k2, n2 - k2)


def runs_to_reach(k1, n1, k2, n2, target=0.01, cap=200):
    """The runs per side that would give p < target if the observed rates held: None when not reachable (equal rates, a side
    with no runs, or past cap). Returns the per-side total, which may already be the current count."""
    if n1 == 0 or n2 == 0:
        return None
    r1, r2 = k1 / n1, k2 / n2
    if r1 == r2:
        return None
    if fisher_p(k1, n1 - k1, k2, n2 - k2) < target:
        return max(n1, n2)
    for m in range(max(n1, n2) + 1, cap + 1):
        x1, x2 = round(r1 * m), round(r2 * m)
        if fisher_p(x1, m - x1, x2, m - x2) < target:
            return m
    return None


def rate_text(k, n):
    return f"{k}/{n} ({100 * k / n:.0f}%)" if n else "0/0"
