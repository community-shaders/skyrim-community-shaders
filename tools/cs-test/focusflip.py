"""Takes the foreground from the game at FSR-FG's swap chain recreate.

usage: python tools/cs-test/focusflip.py <delay s after the recreate line> <hold s>
Waits for a "presentation request 1" line stamped after this script started in lab slot 0's CommunityShaders.log, waits
the delay, starts Notepad and switches to it (SwitchToThisWindow, no keys), holds, then hands the foreground back to the game
(SetForegroundWindow with this thread attached to the foreground thread's input) and closes Notepad. Windows can refuse
the handback, and the game then stays unfocused to the end. Run it beside a foreground run of fgboot.
"""
import sys
import time
from pathlib import Path

import win32gui

sys.path.insert(0, str(Path(__file__).resolve().parent))
from cstest import paths  # noqa: E402

# Lab slot 0, where an exclusive run plays.
LOG = str(paths.default_paths().lab / "slots" / "0" / "home" / "Documents" / "My Games" / "Skyrim Special Edition" / "SKSE" / "CommunityShaders.log")
delay = float(sys.argv[1])
hold = float(sys.argv[2])
started = time.time()


def window(title_part, exact=False):
    hits = []

    def cb(h, _):
        t = win32gui.GetWindowText(h)
        if win32gui.IsWindowVisible(h) and ((t == title_part) if exact else (title_part in t)):
            hits.append(h)

    win32gui.EnumWindows(cb, None)
    return hits[0] if hits else None


import datetime
import re

deadline = started + 600
today = datetime.date.today()
while time.time() < deadline:
    hit = None
    try:
        with open(LOG, encoding="utf-8", errors="replace") as f:
            for line in f:
                if "presentation request 1 " in line:
                    m = re.match(r"\[(\d+):(\d+):(\d+)\.(\d+)\]", line)
                    if m:
                        stamp = datetime.datetime.combine(today, datetime.time(*map(int, m.groups()[:3]))).timestamp()
                        if stamp >= started - 1:
                            hit = line
                            break
    except OSError:
        pass
    if hit:
        break
    time.sleep(0.05)
else:
    sys.exit("no recreate line")
seen = time.time()
time.sleep(delay)
import ctypes
import subprocess

import win32api
import win32process

user32 = ctypes.windll.user32
note = subprocess.Popen(["notepad.exe"])
pad = None
for _ in range(300):
    pad = window("Notepad")
    if pad:
        break
    time.sleep(0.01)
if pad:
    user32.SwitchToThisWindow(pad, True)
switched = time.time()
time.sleep(0.05)
took = win32gui.GetWindowText(win32gui.GetForegroundWindow())
time.sleep(hold)
game = window("Skyrim Special Edition", exact=True)
if game:
    # Attached to the foreground thread's input, this thread may set the foreground (no keys sent).
    fore = win32gui.GetForegroundWindow()
    fore_thread, _ = win32process.GetWindowThreadProcessId(fore)
    me = win32api.GetCurrentThreadId()
    user32.AttachThreadInput(me, fore_thread, True)
    try:
        win32gui.SetForegroundWindow(game)
    except Exception as e:
        print("SetForegroundWindow failed:", e)
    user32.AttachThreadInput(me, fore_thread, False)
time.sleep(0.2)
note.kill()
print(f"foreground after the switch: '{took}'")
fg = win32gui.GetWindowText(win32gui.GetForegroundWindow())
print(f"recreate line seen {seen - started:.2f} s; notepad foreground at +{switched - seen:.2f} s; back to the game after {hold} s; foreground now '{fg}'")
