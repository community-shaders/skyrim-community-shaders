"""run.census: the CPU scheduling census beside a run (threads.py) and the
invariant's limits in expect.sched.

The recorder starts when the watch first sees the game and ends with it. After the run, threads.py's report splits the
census at the test marks (the stall probe's stall-updates.csv) and gives per segment:
- I-1: the game's runnable threads at its class's normal priority or above, against the CPUs it may use (mean, 95th
  percentile, the worst second's 95th percentile, the share of samples above the CPUs);
- I-2: the ready share (runnable, waiting for a CPU) of the frame-critical roles (data/thread-roles.json), and of
  Skyrim's serving thread for comparison;
- the busiest threads;
and over the whole recording I-3: CS, ORG and OMS threads with CPU that match no inventory row. I-4 is the harness's own
cpu_load: other processes saturated the CPUs.

expect.sched's limits fail a passed run that breaks them. A broken I-1 or I-2 limit while I-4 saw saturated seconds makes
the run inconclusive instead: other processes took the CPUs.
"""

import json
import subprocess
import sys

from .paths import TOOL_DIR

THREADS_PY = TOOL_DIR / "threads.py"
CENSUS_FILE = "census.jsonl"
REPORT_FILE = "census-report.json"
REPORT_TEXT = "census-report.txt"
FINISH_S = 300  # the recorder's last identification pass reads symbols after the game is gone
REPORT_S = 300

# expect.sched: each limit's type. Segments shorter than min_segment_s (default 5) are reported, not checked.
LIMITS = {
    "over_share": float,  # I-1: the most samples (a share) with more runnable threads than CPUs, per segment
    "p95_over_cpus": int,  # I-1: how far the worst second's 95th percentile may be above the CPUs
    "ready": float,  # I-2: the most ready share of each frame-critical thread, per segment
    "unknown_threads": bool,  # I-3: a CS, ORG or OMS thread outside the inventory fails the run
    "min_segment_s": int,
}
DEFAULT_MIN_SEGMENT_S = 5


def check_limits(limits):
    """expect.sched's problem as one line, or empty."""
    if not isinstance(limits, dict):
        return f"expect.sched must be a table, not {limits!r}"
    for key, value in limits.items():
        want = LIMITS.get(key)
        if want is None:
            return f"unknown key 'expect.sched.{key}' (known: {', '.join(LIMITS)})"
        if want is bool and not isinstance(value, bool):
            return f"expect.sched.{key} takes true or false, not {value!r}"
        if want is int and (isinstance(value, bool) or not isinstance(value, int) or value < 0):
            return f"expect.sched.{key} takes a whole number of at least 0, not {value!r}"
        if want is float and (isinstance(value, bool) or not isinstance(value, (int, float)) or not 0 <= value <= 1):
            return f"expect.sched.{key} takes a share from 0 to 1, not {value!r}"
    return ""


class Recorder:
    """threads.py record for one game process, writing into the run folder."""

    def __init__(self, pid, run_dir, popen=subprocess.Popen):
        self.pid = pid
        self.run_dir = run_dir
        self.log = open(run_dir / "census.log", "w", encoding="utf-8")
        self.process = popen([sys.executable, str(THREADS_PY), "record", str(run_dir / CENSUS_FILE), "--pid", str(pid)],
                             stdout=self.log, stderr=subprocess.STDOUT)

    def finish(self, timeout_s=FINISH_S):
        """Waits for the recorder, which ends with the game. Returns its exit code (None: it was stopped)."""
        try:
            return self.process.wait(timeout=timeout_s)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait()
            return None
        finally:
            self.log.close()


def report(run_dir, run=subprocess.run):
    """threads.py's report of the run's census: (its dict, or None, and an error line)."""
    census = run_dir / CENSUS_FILE
    if not census.exists():
        return None, "no census recorded"
    try:
        with open(run_dir / REPORT_TEXT, "w", encoding="utf-8") as text:
            done = run([sys.executable, str(THREADS_PY), "report", str(census), "--run", str(run_dir), "--json", str(run_dir / REPORT_FILE)],
                       stdout=text, stderr=subprocess.STDOUT, timeout=REPORT_S)
    except subprocess.TimeoutExpired:
        return None, f"the census report took over {REPORT_S} s"
    if done.returncode != 0 or not (run_dir / REPORT_FILE).exists():
        return None, f"the census report failed (exit {done.returncode}; see {REPORT_TEXT})"
    try:
        return json.loads((run_dir / REPORT_FILE).read_text(encoding="utf-8")), ""
    except ValueError as error:
        return None, f"the census report does not parse ({error})"


def evaluate(full, limits, cpu_load):
    """The run's sched block: per segment the invariant's numbers, I-3, I-4, the limits' failures and whether they are
    inconclusive."""
    limits = limits or {}
    min_s = limits.get("min_segment_s", DEFAULT_MIN_SEGMENT_S)
    quiet = not (cpu_load or {}).get("saturated_s", 0)
    out = {"segments": {}, "i3": full["i3"], "i4": {"quiet": quiet, "saturated_s": (cpu_load or {}).get("saturated_s", 0)},
           "limits": limits, "failures": [], "inconclusive": False, "worst": None}
    load_failures = []
    for name, summary in full["segments"].items():
        sched = {**summary["sched"], "wall_s": summary["wall_s"], "game_cores": summary["game_cores"]}
        out["segments"][name] = sched
        cpus, i1 = sched["cpus"], sched["i1"]
        for role, c in sched["i2"].items():
            if c["critical"] and (out["worst"] is None or c["ready"] > out["worst"]["ready"]):
                out["worst"] = {"role": role, "ready": c["ready"], "segment": name}
        if summary["wall_s"] < min_s:
            continue
        if "over_share" in limits and i1["over_share"] > limits["over_share"]:
            load_failures.append(f"I-1 {name}: over {cpus} CPUs in {i1['over_share'] * 100:.1f}% of samples "
                                 f"(limit {limits['over_share'] * 100:.1f}%)")
        if "p95_over_cpus" in limits and i1["worst_second_p95"] > cpus + limits["p95_over_cpus"]:
            load_failures.append(f"I-1 {name}: a second's p95 of {i1['worst_second_p95']} runnable threads on {cpus} CPUs")
        if "ready" in limits:
            for role, c in sched["i2"].items():
                if c["critical"] and c["ready"] > limits["ready"]:
                    load_failures.append(f"I-2 {name}: {role} ready {c['ready'] * 100:.1f}% (limit {limits['ready'] * 100:.1f}%)")
    out["failures"] = list(load_failures)
    if limits.get("unknown_threads") and full["i3"]["unknown"]:
        out["failures"].append("I-3: CS threads outside the inventory: " + ", ".join(u["label"] for u in full["i3"]["unknown"]))
    # Only the CPU-load limits depend on the machine being quiet.
    out["inconclusive"] = bool(load_failures) and not quiet and len(out["failures"]) == len(load_failures)
    return out


def text(sched):
    """One clause for the run's summary line, or empty."""
    if not sched:
        return ""
    if sched.get("error"):
        return f"census: {sched['error']}"
    parts = []
    segments = sched["segments"]
    if segments:
        name, worst = max(segments.items(), key=lambda kv: kv[1]["i1"]["over_share"])
        parts.append(f"over {worst['cpus']} CPUs in {worst['i1']['over_share'] * 100:.1f}% ({name})")
    if sched["worst"]:
        w = sched["worst"]
        parts.append(f"worst ready {w['role']} {w['ready'] * 100:.1f}% ({w['segment']})")
    if sched["i3"]["unknown"]:
        parts.append(f"{len(sched['i3']['unknown'])} CS threads outside the inventory")
    if not sched["i4"]["quiet"]:
        parts.append("machine busy")
    return "sched: " + ", ".join(parts)
