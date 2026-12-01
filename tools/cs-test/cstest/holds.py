"""Timing holds and the lead roster, so leads share the lab's CPUs without messaging each other.

A hold says "a timing run is going: builds wait". It lives in <root>/lab/hold.json, beside the slot locks, so every worktree
sees the same one. The file holds the current hold and a queue of who waits for it. A short lock (hold.lock) guards each
change, and each write is a temporary file and a rename.

A hold counts as released when its expiry has passed, or when it names a process and that process is gone.

The roster, <root>/lab/active-leads.txt, is the director's list of leads: "<name> <state> <note>" per line. A lead listed as
finished cannot take a hold.
"""

import datetime
import json
import os
import time
from pathlib import Path

from . import locks, procs

HOLD_FILE = "hold.json"
HOLD_LOCK = "hold.lock"
ROSTER_FILE = "active-leads.txt"
MAX_MINUTES = 60
ROSTER_STATES = ("active", "finished")


class HoldError(Exception):
    pass


def _iso(seconds):
    return datetime.datetime.fromtimestamp(seconds).isoformat(timespec="seconds")


def _seconds(text):
    try:
        return datetime.datetime.fromisoformat(text).timestamp()
    except (TypeError, ValueError):
        return 0.0


def hold_path(paths):
    return Path(paths.locks) / HOLD_FILE


def roster_path(paths):
    return Path(paths.locks) / ROSTER_FILE


def _read(paths):
    try:
        data = json.loads(hold_path(paths).read_text(encoding="utf-8"))
    except (OSError, ValueError):
        data = {}
    if not isinstance(data, dict):
        data = {}
    return {"hold": data.get("hold") if isinstance(data.get("hold"), dict) else None,
            "queue": [w for w in data.get("queue") or [] if isinstance(w, dict)]}


def _entry_live(entry, alive, clock):
    """Whether a hold or a queue entry still counts: not expired, and its process (when it names one) still runs."""
    if not entry:
        return False
    if "expires" in entry and _seconds(entry["expires"]) <= clock():
        return False
    pid = entry.get("pid")
    return not pid or alive(pid)


def _tidy(data, alive, clock):
    """Drops a released hold and queue entries whose process is gone."""
    if not _entry_live(data["hold"], alive, clock):
        data["hold"] = None
    data["queue"] = [w for w in data["queue"] if _entry_live(w, alive, clock)]
    return data


class _Guard:
    """The short lock around one read-change-write of the hold file."""

    def __init__(self, paths):
        self.lock = locks.Lock(Path(paths.locks) / HOLD_LOCK, "hold file")

    def __enter__(self):
        self.lock.acquire(30, log=lambda *_: None, poll_s=0.1)
        return self

    def __exit__(self, *_):
        self.lock.release()


def current(paths, alive=procs.alive, clock=time.time):
    """The live hold and the queue: {"hold": {...} or None, "queue": [...]}. Changes nothing."""
    return _tidy(_read(paths), alive, clock)


def describe(hold):
    left = ""
    if hold.get("expires"):
        left = f" until {hold['expires'][11:16]}"
    pid = f", PID {hold['pid']}" if hold.get("pid") else ""
    return f"{hold.get('owner', '?')}{left}{pid}: {hold.get('reason', '')}".rstrip(": ")


def take(paths, owner, minutes, reason="", pid=None, alive=procs.alive, clock=time.time):
    """Takes the hold for minutes (at most 60). Returns the hold. Raises HoldError when someone else holds it.

    The same owner taking it again renews it. pid, when given, is the process the hold lives with.
    """
    if not owner:
        raise HoldError("a hold needs an owner")
    if roster_state(paths, owner) == "finished":
        raise HoldError(f"{owner} is listed as finished in {roster_path(paths)}: a finished lead takes no holds")
    minutes = max(1, min(int(minutes), MAX_MINUTES))
    with _Guard(paths):
        data = _tidy(_read(paths), alive, clock)
        held = data["hold"]
        if held and held.get("owner") != owner:
            raise HoldError(f"the lab is held by {describe(held)}")
        start = clock()
        data["hold"] = {"owner": owner, "pid": pid, "started": held.get("started") if held else _iso(start),
                        "expires": _iso(start + minutes * 60), "reason": reason}
        data["queue"] = [w for w in data["queue"] if w.get("owner") != owner]
        locks.write_json(hold_path(paths), data)
        return data["hold"]


def release(paths, owner, alive=procs.alive, clock=time.time):
    """Releases the owner's hold. Returns whether it held one."""
    with _Guard(paths):
        data = _tidy(_read(paths), alive, clock)
        mine = bool(data["hold"]) and data["hold"].get("owner") == owner
        if mine:
            data["hold"] = None
        locks.write_json(hold_path(paths), data)
        return mine


def _queue(paths, owner, why, pid, add, alive, clock):
    with _Guard(paths):
        data = _tidy(_read(paths), alive, clock)
        data["queue"] = [w for w in data["queue"] if not (w.get("owner") == owner and w.get("pid") == pid)]
        if add:
            data["queue"].append({"owner": owner, "pid": pid, "since": _iso(clock()), "why": why})
        locks.write_json(hold_path(paths), data)


def wait(paths, owner="", why="wait", max_s=None, log=print, alive=procs.alive, clock=time.time, sleep=time.sleep,
         poll_s=5, say_every_s=60, pid=None):
    """Blocks until no other owner holds the lab. Says who holds it once a minute. Returns False when max_s ran out.

    A hold of the waiter's own owner name does not block it. While it waits it is in the queue.
    """
    pid = pid or os.getpid()
    owner = owner or f"pid-{pid}"
    queued = False
    start = clock()
    said = None
    try:
        while True:
            held = current(paths, alive, clock)["hold"]
            if not held or held.get("owner") == owner:
                return True
            if max_s is not None and clock() - start >= max_s:
                return False
            if not queued:
                _queue(paths, owner, why, pid, True, alive, clock)
                queued = True
            if said is None or clock() - said >= say_every_s:
                log(f"Waiting for the lab: held by {describe(held)}")
                said = clock()
            sleep(poll_s)
    finally:
        if queued:
            _queue(paths, owner, why, pid, False, alive, clock)


def status_lines(paths, alive=procs.alive, clock=time.time):
    data = current(paths, alive, clock)
    lines = [f"Hold: {describe(data['hold'])} (since {data['hold'].get('started', '?')[11:16]})" if data["hold"] else "Hold: none"]
    for w in data["queue"]:
        lines.append(f"  waiting: {w.get('owner')} ({w.get('why', '')}) since {w.get('since', '?')[11:16]}, PID {w.get('pid')}")
    return lines


# The roster.

def roster(paths):
    """The roster's entries in file order: [(name, state, note)]."""
    try:
        text = roster_path(paths).read_text(encoding="utf-8")
    except OSError:
        return []
    rows = []
    for line in text.splitlines():
        parts = line.strip().split(None, 2)
        if not parts or parts[0].startswith("#"):
            continue
        rows.append((parts[0], parts[1] if len(parts) > 1 else "", parts[2] if len(parts) > 2 else ""))
    return rows


def roster_state(paths, name):
    for row_name, state, _ in roster(paths):
        if row_name == name:
            return state
    return None


def roster_set(paths, name, state, note=""):
    if state not in ROSTER_STATES:
        raise HoldError(f"a roster state is one of {', '.join(ROSTER_STATES)}, not {state!r}")
    if not name or any(c.isspace() for c in name):
        raise HoldError(f"a roster name has no spaces: {name!r}")
    note = " ".join(note.split())
    with _Guard(paths):
        rows = [r for r in roster(paths) if r[0] != name]
        rows.append((name, state, note))
        width = max(len(r[0]) for r in rows)
        text = "".join(f"{n.ljust(width)}  {s.ljust(8)}  {t}".rstrip() + "\n" for n, s, t in rows)
        path = roster_path(paths)
        path.parent.mkdir(parents=True, exist_ok=True)
        temp = path.with_name(path.name + ".tmp")
        temp.write_text(text, encoding="utf-8")
        temp.replace(path)
