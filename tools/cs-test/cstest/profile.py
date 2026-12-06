"""[profile]: CPU profiles of a window of the run, reduced to the render thread.

profile.tracy: a Tracy capture (tracy-capture), with each zone's inclusive and self time a frame on the render thread.
profile.uprof: an AMD uProf collection (AMDuProfCLI collect --pid; the value is its --config: tbp, hotspots, ibs, ...), with the
render thread's self and inclusive times from the session's databases (AMDuProfCLI translate, then uprofdb.py). profile.window
names zones uProf samples only inside (CS_UPROF_WINDOW, src/Utils/UProfWindow.h): the collection starts paused and CS resumes it
while one is open. profile.focus names functions whose call subtrees the report merges.

Both start when the step after the mark named profile.mark begins and run for profile.seconds. The render thread is the one CS
names in its log ("[FrameTiming] render thread: <id>"). Everything goes into <run>/profile/: the raw capture or session, the
reduced tables as text (tracy-render.txt, uprof-render.txt) and as JSON (profile.json).
"""

import collections
import csv
import io
import json
import os
import re
import shutil
import subprocess
import threading
import time
from pathlib import Path

from . import uprofdb

TRACY_DIRS = [os.environ.get("CS_TEST_TRACY_DIR", ""), r"C:\Users\matth\Downloads\windows-0.15.0", r"C:\Users\matth\source\repos\SARP\tracy"]
UPROF_CLI = Path(os.environ.get("CS_TEST_UPROF", r"C:\Program Files\AMD\AMDuProf\bin\AMDuProfCLI.exe"))
RENDER_THREAD = re.compile(r"\[FrameTiming\] render thread: (\d+)")
# The render thread's frame: one Present hook a frame.
FRAME_ZONE = "CS.Present"
TOP = 60
# The call tree leaves out paths below this many ms a frame.
TREE_MIN_MS = 0.01


class ProfileError(Exception):
    pass


def tool(name):
    """A Tracy tool from CS_TEST_TRACY_DIR, the usual folders or PATH."""
    for folder in TRACY_DIRS:
        if folder and (Path(folder) / name).exists():
            return Path(folder) / name
    found = shutil.which(name)
    if found:
        return Path(found)
    raise ProfileError(f"{name} not found: set CS_TEST_TRACY_DIR to the Tracy 0.15 tools' folder")


def mark_index(steps, mark):
    """The index of the step "mark <mark>", or None."""
    for index, step in enumerate(steps):
        if step.get("do") == "mark" and step.get("arg") == mark:
            return index
    return None


class Window:
    """Starts the profiles once the mark's step is done (poll, from the watch loop) and waits for them (finish)."""

    def __init__(self, contract, settings, log=print):
        self.settings = settings
        self.log = log
        self.out = Path(contract["run_dir"]) / "profile"
        self.mark = mark_index(contract["steps"], settings["mark"])
        if self.mark is None:
            raise ProfileError(f"profile.mark: no step 'mark {settings['mark']}'")
        self.threads = []
        self.started = False
        self.errors = []
        # The render thread's frame count when the window starts and once it has run its seconds (status.json's render_frame).
        self.frames = [None, None]
        self.began = None

    def poll(self, status, games):
        if not status:
            return
        if self.started:
            if self.frames[1] is None and time.monotonic() - self.began >= self.settings["seconds"]:
                self.frames[1] = status.get("render_frame")
            return
        if not games:
            return
        step = status.get("step")
        # status.step is null once every step ran, and its index counts up through them.
        if (step is None and "world-ready" in (status.get("milestones") or {})) or (step and step.get("index", 0) > self.mark):
            self.frames[0] = status.get("render_frame")
            self.start(games[0])

    def start(self, pid):
        self.started = True
        self.began = time.monotonic()
        self.out.mkdir(parents=True, exist_ok=True)
        seconds = self.settings["seconds"]
        if self.settings["tracy"]:
            self._spawn("tracy", [str(tool("tracy-capture.exe")), "-o", str(self.out / "capture.tracy"), "-a", "127.0.0.1", "-f", "-s", str(seconds)],
                        seconds + 60)
        if self.settings["uprof"]:
            if not UPROF_CLI.exists():
                raise ProfileError(f"{UPROF_CLI} not found: set CS_TEST_UPROF")
            command = [str(UPROF_CLI), "collect", "--config", self.settings["uprof"], "-o", str(self.out / "uprof"), "--pid", str(pid), "-d", str(seconds)]
            if self.settings.get("call_graph", True):
                # User-mode call stacks up to 128 frames, unwound through frame-pointer-omitted code: plain -g stops early there.
                command[4:4] = ["--call-graph", "1:128:user:fpo"]
            if self.settings.get("window"):
                # CS resumes it while a window zone is open (CS_UPROF_WINDOW).
                command[4:4] = ["--start-paused"]
            self._spawn("uprof", command, seconds + 180)
        self.log(f"  profile: {', '.join(name for name, _ in self.threads)} on process {pid} for {seconds} s")

    def _spawn(self, name, command, timeout):
        def run():
            try:
                with open(self.out / f"{name}-collect.txt", "w", encoding="utf-8") as output:
                    result = subprocess.run(command, stdin=subprocess.DEVNULL, stdout=output, stderr=subprocess.STDOUT, timeout=timeout)
                if result.returncode != 0:
                    self.errors.append(f"{name} exited with {result.returncode} (profile/{name}-collect.txt)")
            except (OSError, subprocess.TimeoutExpired) as error:
                self.errors.append(f"{name}: {error}")

        thread = threading.Thread(target=run, name=f"profile-{name}", daemon=True)
        thread.start()
        self.threads.append((name, thread))

    def finish(self, timeout=240):
        for _, thread in self.threads:
            thread.join(timeout)

    def frame_count(self):
        """Render frames in the window, or None when the status did not give both ends."""
        start, end = self.frames
        return end - start if isinstance(start, int) and isinstance(end, int) and end > start else None


def render_thread(log_path):
    """The render thread's id from CS's log: its last registration."""
    found = None
    try:
        with open(log_path, encoding="utf-8", errors="replace") as log:
            for line in log:
                match = RENDER_THREAD.search(line)
                if match:
                    found = int(match.group(1))
    except OSError:
        pass
    return found


def tracy_events(capture):
    """Every zone event of a capture: (start ns, end ns, name, thread), sorted by start."""
    result = subprocess.run([str(tool("tracy-csvexport.exe")), "-u", str(capture)], capture_output=True, timeout=600)
    if result.returncode != 0:
        raise ProfileError(f"tracy-csvexport failed: {result.stderr.decode(errors='replace')[:300]}")
    reader = csv.DictReader(io.StringIO(result.stdout.decode("utf-8", errors="replace")))
    events = []
    for row in reader:
        try:
            start = int(row["ns_since_start"])
            events.append((start, start + int(row["exec_time_ns"]), row["name"], int(row["thread"])))
        except (KeyError, TypeError, ValueError):
            continue  # a row whose zone text broke the CSV
    events.sort()
    return events


def rank_zones(events, thread):
    """One thread's zones: frames (FRAME_ZONE count), wall time from the first to the last frame zone, and per zone name its
    inclusive time (outermost occurrences only, so recursion counts once), self time and count."""
    mine = [e for e in events if e[3] == thread]
    frames = [e for e in mine if e[2] == FRAME_ZONE]
    if len(frames) < 2:
        raise ProfileError(f"thread {thread} has {len(frames)} {FRAME_ZONE} zones")
    # The window: from the first frame zone's end to the last one's end, so it holds whole frames.
    begin, end = frames[0][1], frames[-1][1]
    count = len(frames) - 1
    inside = [e for e in mine if e[0] >= begin and e[1] <= end]
    inclusive = collections.Counter()
    self_time = collections.Counter()
    calls = collections.Counter()
    # The call tree: per path of zone names from the outermost, [inclusive ns, self ns, count].
    tree = collections.defaultdict(lambda: [0, 0, 0])
    stack = []
    top_level = 0
    for start, stop, name, _ in inside:
        while stack and stack[-1][1] <= start:
            stack.pop()
        if stack:
            self_time[stack[-1][2]] -= stop - start
            tree[stack[-1][3]][1] -= stop - start
        else:
            top_level += stop - start
        if not any(s[2] == name for s in stack):
            inclusive[name] += stop - start
        self_time[name] += stop - start
        calls[name] += 1
        path = (stack[-1][3] if stack else ()) + (name,)
        node = tree[path]
        node[0] += stop - start
        node[1] += stop - start
        node[2] += 1
        stack.append((start, stop, name, path))
    per_frame = lambda ns: ns / 1e6 / count
    wall = end - begin
    zones = [{"name": name, "self_ms": round(per_frame(self_time[name]), 4), "inclusive_ms": round(per_frame(inclusive[name]), 4),
              "calls": round(calls[name] / count, 2)} for name in calls]
    return {
        "thread": thread,
        "frames": count,
        "frame_ms": round(per_frame(wall), 4),
        "zoned_ms": round(per_frame(top_level), 4),
        "unzoned_ms": round(per_frame(wall - top_level), 4),
        "by_self": sorted(zones, key=lambda z: -z["self_ms"])[:TOP],
        "by_inclusive": sorted(zones, key=lambda z: -z["inclusive_ms"])[:TOP],
        "tree": [{"path": list(path), "inclusive_ms": round(per_frame(v[0]), 4), "self_ms": round(per_frame(v[1]), 4), "calls": round(v[2] / count, 2)}
                 for path, v in sorted(tree.items()) if per_frame(v[0]) >= TREE_MIN_MS],
    }


def tracy_text(ranking):
    lines = [f"render thread {ranking['thread']}: {ranking['frames']} frames, {ranking['frame_ms']:.3f} ms a frame, "
             f"{ranking['zoned_ms']:.3f} in zones, {ranking['unzoned_ms']:.3f} outside any zone", "", "-- self time, ms a frame (inclusive, calls a frame)"]
    lines += [f"{z['self_ms']:8.3f}  ({z['inclusive_ms']:8.3f}, {z['calls']:7.2f})  {z['name']}" for z in ranking["by_self"]]
    lines += ["", "-- inclusive time, ms a frame (self, calls a frame)"]
    lines += [f"{z['inclusive_ms']:8.3f}  ({z['self_ms']:8.3f}, {z['calls']:7.2f})  {z['name']}" for z in ranking["by_inclusive"]]
    return "\n".join(lines) + "\n"


def tree_text(ranking):
    """The call tree, children under their parent ordered by inclusive time."""
    nodes = {tuple(n["path"]): n for n in ranking["tree"]}
    children = collections.defaultdict(list)
    for path in nodes:
        children[path[:-1]].append(path)
    lines = [f"render thread call tree, ms a frame: inclusive (self, calls a frame); paths below {TREE_MIN_MS} ms left out"]

    def walk(parent, depth):
        for path in sorted(children[parent], key=lambda p: -nodes[p]["inclusive_ms"]):
            node = nodes[path]
            lines.append(f"{'  ' * depth}{node['inclusive_ms']:8.3f} ({node['self_ms']:7.3f}, {node['calls']:7.2f})  {path[-1]}")
            walk(path, depth + 1)

    walk((), 0)
    return "\n".join(lines) + "\n"


def uprof_session(folder):
    """The uProf session folder (the one holding session.uprof) under folder."""
    for path in [folder, *folder.glob("*")]:
        if (path / "session.uprof").exists():
            return path
    raise ProfileError(f"no uProf session in {folder}")


def uprof_translate(session, out):
    """The session's DuckDB databases (AMDuProfCLI translate; seconds, unlike its report, which annotates every function's source)."""
    if (session / "cpu.db").exists():
        return
    with open(out / "uprof-translate.txt", "w", encoding="utf-8") as output:
        subprocess.run([str(UPROF_CLI), "translate", "-i", str(session)], stdin=subprocess.DEVNULL, stdout=output, stderr=subprocess.STDOUT,
                       timeout=600)
    if not (session / "cpu.db").exists():
        raise ProfileError("uProf translate wrote no cpu.db (profile/uprof-translate.txt)")


def finish(run_dir, settings, window, log_path, log=print):
    """Reduces the window's profiles to the render thread. Returns the summary kept in result.json."""
    out = Path(run_dir) / "profile"
    summary = {"settings": settings, "errors": list(window.errors) if window else ["the window never started"]}
    if not window or not window.started:
        return summary
    thread = render_thread(log_path)
    summary["render_thread"] = thread
    if settings["tracy"] and (out / "capture.tracy").exists():
        try:
            events = tracy_events(out / "capture.tracy")
            # Tracy's export numbers threads itself, so the render thread is the one with the most frame zones.
            frames = collections.Counter(e[3] for e in events if e[2] == FRAME_ZONE)
            if not frames:
                raise ProfileError(f"no {FRAME_ZONE} zones in the capture")
            ranking = rank_zones(events, frames.most_common(1)[0][0])
            ranking["os_thread"] = thread
            (out / "tracy-render.txt").write_text(tracy_text(ranking), encoding="utf-8")
            (out / "tracy-tree.txt").write_text(tree_text(ranking), encoding="utf-8")
            summary["tracy"] = ranking
            log(f"profile: Tracy, render thread {ranking['frame_ms']:.3f} ms a frame over {ranking['frames']} frames (profile/tracy-render.txt)")
        except ProfileError as error:
            summary["errors"].append(f"tracy: {error}")
    if settings["uprof"] and (out / "uprof").exists():
        try:
            if thread is None:
                raise ProfileError("CS logged no render thread")
            session = uprof_session(out / "uprof")
            uprof_translate(session, out)
            frames = window.frame_count()
            summary["frames"] = frames
            text, numbers = uprofdb.report(session, thread, settings.get("focus", []), seconds=settings["seconds"], frames=frames,
                                           top=settings.get("functions", TOP))
            (out / "uprof-render.txt").write_text(text, encoding="utf-8")
            summary["uprof"] = numbers
            log(f"profile: uProf, render thread {numbers['samples']:.0f} {numbers['event']} samples"
                f"{f' over {frames} frames' if frames else ''} (profile/uprof-render.txt)")
        except (ProfileError, uprofdb.SessionError, OSError, subprocess.TimeoutExpired) as error:
            summary["errors"].append(f"uprof: {error}")
    (out / "profile.json").write_text(json.dumps(summary, indent=2), encoding="utf-8")
    for error in summary["errors"]:
        log(f"profile: {error}")
    return summary


class _Done:
    """A finished window, for reducing an old run again."""
    started = True
    errors = []

    def __init__(self, frames=None):
        self.frames = frames

    def frame_count(self):
        return self.frames


if __name__ == "__main__":
    # python -m cstest.profile <run folder>: the reduction again, from the run's kept capture and session.
    import sys

    run = Path(sys.argv[1])
    result = json.loads((run / "result.json").read_text(encoding="utf-8"))
    settings = result["harness"]["profile"]
    if len(sys.argv) > 2:
        settings["focus"] = sys.argv[2:]
    finish(run, settings, _Done((result.get("profile") or {}).get("frames")), run / "CommunityShaders.log")
