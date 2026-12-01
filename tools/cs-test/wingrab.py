"""Grab what the game's window shows (the presented stream, generated frames included) as fast as GDI allows (a BitBlt of the
desktop, about 18 ms at 1920x1080, so a sample of the presented frames).

usage: python tools/cs-test/wingrab.py <out dir> <seconds> [start glob]
Capture starts when the window appears, or when a file matches the start glob (a run's shot, e.g.
"C:/Modding/CS-AB/runs/*-mylabel/shots/fg*.png"), and lasts the given seconds or until the window closes.
Writes stats.csv (t, mean luma, black share, white share, change vs previous) and a PNG of every frame that is an outlier
(black or white share over 20%, a mean luma jump over 6, or a change three times the recent median), plus one PNG every 5 s.
"""
import csv
import glob
import os
import sys
import time

import ctypes

import numpy as np
import win32con
import win32gui
import win32ui
from PIL import Image

# Physical pixels, so the window's rectangle matches the screen's.
ctypes.windll.shcore.SetProcessDpiAwareness(2)

out = sys.argv[1]
seconds = float(sys.argv[2])
start_glob = sys.argv[3] if len(sys.argv) > 3 else None
os.makedirs(out, exist_ok=True)

def find():
    hits = []

    def cb(h, _):
        if win32gui.IsWindowVisible(h) and win32gui.GetWindowText(h) == "Skyrim Special Edition":
            hits.append(h)

    win32gui.EnumWindows(cb, None)
    return hits[0] if hits else None

deadline = time.time() + 900
# With a start glob, the window is looked up once the file appears, so an earlier run's window is never taken.
while start_glob and not glob.glob(start_glob):
    if time.time() > deadline:
        sys.exit("the start file never appeared")
    time.sleep(0.2)
hwnd = None
while time.time() < deadline:
    hwnd = find()
    if hwnd:
        break
    time.sleep(0.5)
if not hwnd:
    sys.exit("no window")
screen = win32gui.GetWindowDC(0)
source = win32ui.CreateDCFromHandle(screen)
memory = source.CreateCompatibleDC()
bitmap = None
size = None
start = time.time()
rows = []
prev = None
last_keep = 0.0
n = 0
saved = 0
while time.time() - start < seconds:
    if not win32gui.IsWindow(hwnd):
        break
    try:
        _, _, w, h = win32gui.GetClientRect(hwnd)
        x, y = win32gui.ClientToScreen(hwnd, (0, 0))
        if size != (w, h):
            bitmap = win32ui.CreateBitmap()
            bitmap.CreateCompatibleBitmap(source, w, h)
            memory.SelectObject(bitmap)
            size = (w, h)
        memory.BitBlt((0, 0), (w, h), source, (x, y), win32con.SRCCOPY)
        bgra = np.frombuffer(bitmap.GetBitmapBits(True), dtype=np.uint8).reshape(h, w, 4)
    except Exception:
        time.sleep(0.05)
        continue
    now = time.time() - start
    a = bgra[::4, ::4, 2::-1].astype(np.float32)
    luma = a[..., 0] * 0.299 + a[..., 1] * 0.587 + a[..., 2] * 0.114
    mean = float(luma.mean())
    black = float((a.max(axis=2) < 3).mean())
    white = float((a.min(axis=2) > 252).mean())
    change = float(np.abs(luma - prev).mean()) if prev is not None else 0.0
    rows.append((round(now, 3), round(mean, 2), round(black, 4), round(white, 4), round(change, 2)))
    recent = [row[4] for row in rows[-30:-1]]
    floor = float(np.median(recent)) if len(recent) >= 5 else 1e9
    jump = abs(mean - rows[-2][1]) if len(rows) > 1 else 0.0
    keep = black > 0.2 or white > 0.2 or jump > 6.0 or change > 3.0 * floor + 8.0 or now - last_keep > 5.0
    if keep and saved < 400:
        saved += 1
        Image.fromarray(np.ascontiguousarray(bgra[..., 2::-1])).save(os.path.join(out, f"f{n:05d}_{now:07.2f}.png"))
        if now - last_keep > 5.0:
            last_keep = now

    prev = luma
    n += 1
with open(os.path.join(out, "stats.csv"), "w", newline="") as f:
    w = csv.writer(f)
    w.writerow(["t", "mean", "black", "white", "change"])
    w.writerows(rows)
print(f"{n} frames, {saved} saved, in {time.time() - start:.1f} s")
