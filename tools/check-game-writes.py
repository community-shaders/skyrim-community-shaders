#!/usr/bin/env python3
"""
check-game-writes.py: keep CS's engine and game-state writes on GameThread::Write.

CS writes engine and game state only through GameThread::Write (src/Utils/GameThread.h) with a write from the catalogue
in src/Utils/GameWrites.h, which says when it lands. A direct call to an engine mutator elsewhere can run in the render
half, the ImGui frame or on the render thread, beside the frame's jobs. This check fails on a call to one of the mutators
below unless it is:

  1. inside the arguments of a GameThread::Write(...) call (the task's lambda), or
  2. inside a block that calls GameThread::ExpectWritable(...) (a setter that checks its caller at run time), or
  3. on a line marked `// game-write: <reason>` (the engine's own call passing through a CS hook, or an engine event).

Usage:
    python tools/check-game-writes.py          # CI mode: exit 1 on any violation
"""

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SRC_DIR = ROOT / "src"

# The files that implement the system itself.
SKIPPED = {
    "src/Utils/GameThread.cpp",
    "src/Utils/GameThread.h",
    "src/Utils/GameWrites.h",
}

# Engine mutators CS calls. Extend this list when CS starts writing another kind of engine state.
MUTATORS = [
    (re.compile(r"(?:->|\.)(?:ForceWeather|SetWeather|ResetWeather|ReleaseWeatherOverride)\s*\("), "a Sky weather mutator"),
    (re.compile(r"\bUtil::ForceWeather\s*\("), "Util::ForceWeather"),
    (re.compile(r"\bConsole::ExecuteCommand\s*\("), "a console command"),
    (re.compile(r"\b(?:gameHour|timeScale|daysPassed)->value\s*=(?!=)"), "a calendar global"),
    (re.compile(r"\bGetSoundHandle\s*\("), "an engine sound"),
    (re.compile(r"->ShowMenus\s*\("), "the UI's menu visibility"),
]

WRITE_RE = re.compile(r"\bGameThread::Write\s*\(")
EXPECT_RE = re.compile(r"\bGameThread::ExpectWritable\s*\(")
MARKER = "// game-write:"


def mask(text: str) -> str:
    """Blanks comments and string and char literals, keeping newlines and length."""
    out = []
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        if text.startswith("//", i):
            j = text.find("\n", i)
            j = n if j < 0 else j
            out.append(" " * (j - i))
            i = j
        elif text.startswith("/*", i):
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append("".join("\n" if ch == "\n" else " " for ch in text[i:j]))
            i = j
        elif c in "\"'":
            j = i + 1
            while j < n and text[j] != c and text[j] != "\n":
                j += 2 if text[j] == "\\" else 1
            j = min(j + 1, n)
            out.append(c + " " * (j - i - 2) + (c if j - i >= 2 else ""))
            i = j
        else:
            out.append(c)
            i += 1
    return "".join(out)


def close_of(masked: str, start: int, open_ch: str, close_ch: str) -> int:
    """The index of the bracket closing the one at start."""
    depth = 0
    for i in range(start, len(masked)):
        if masked[i] == open_ch:
            depth += 1
        elif masked[i] == close_ch:
            depth -= 1
            if depth == 0:
                return i
    return len(masked)


def open_brace_before(masked: str, pos: int) -> int:
    """The index of the innermost '{' enclosing pos, or -1."""
    depth = 0
    for i in range(pos - 1, -1, -1):
        if masked[i] == "}":
            depth += 1
        elif masked[i] == "{":
            if depth == 0:
                return i
            depth -= 1
    return -1


def allowed_spans(masked: str):
    spans = []
    for m in WRITE_RE.finditer(masked):
        spans.append((m.end() - 1, close_of(masked, m.end() - 1, "(", ")")))
    for m in EXPECT_RE.finditer(masked):
        brace = open_brace_before(masked, m.start())
        if brace >= 0:
            spans.append((brace, close_of(masked, brace, "{", "}")))
    return spans


def check_file(path: Path, rel: str):
    text = path.read_text(encoding="utf-8", errors="replace")
    masked = mask(text)
    lines = text.split("\n")
    spans = allowed_spans(masked)
    problems = []
    for pattern, what in MUTATORS:
        for m in pattern.finditer(masked):
            if any(a <= m.start() <= b for a, b in spans):
                continue
            line_no = masked.count("\n", 0, m.start()) + 1
            if MARKER in lines[line_no - 1]:
                continue
            problems.append(f"{rel}:{line_no}: {what} outside GameThread::Write: {lines[line_no - 1].strip()}")
    return problems


def main() -> int:
    problems = []
    for path in sorted(SRC_DIR.rglob("*")):
        if path.suffix not in {".cpp", ".h", ".hpp", ".inl"}:
            continue
        rel = path.relative_to(ROOT).as_posix()
        if rel in SKIPPED:
            continue
        problems.extend(check_file(path, rel))
    if problems:
        print("Engine state written outside GameThread::Write (see src/Utils/GameThread.h):")
        for p in problems:
            print("  " + p)
        print(
            f"{len(problems)} problem(s). Wrap the write in GameThread::Write with a GameWrite from src/Utils/GameWrites.h, call "
            "GameThread::ExpectWritable first in a setter, or mark the engine's own call with `// game-write: <reason>`."
        )
        return 1
    print("Game writes: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
