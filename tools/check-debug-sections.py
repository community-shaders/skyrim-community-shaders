#!/usr/bin/env python3
"""
check-debug-sections.py — Keep feature Debug UI on Util::DebugSection.

Every feature's debug UI goes through Util::DebugSection (src/Utils/DebugSection.h) so it looks
the same everywhere and respects the CS Editor's "Show Debug sections" switch. This check fails on:

  1. A hand-rolled section header titled "Debug" (TreeNode / CollapsingHeader / SeparatorText /
     DrawSectionHeader / BeginTabItem). Use `Util::DebugSection section; if (!section) return;`.
  2. A call to Util::ShowDebugSections() outside src/Utils/DebugSection.*. The class already checks it.

Usage:
    python tools/check-debug-sections.py          # CI mode: exit 1 on any violation
"""

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SRC_DIR = ROOT / "src"

# The files that implement the system itself.
ALLOWED_SHOW_DEBUG = {
    "src/Utils/DebugSection.cpp",
    "src/Utils/DebugSection.h",
}

HEADER_CALL_RE = re.compile(
    r"\b(?:ImGui|Util)::(?:TreeNode|TreeNodeEx|CollapsingHeader|SeparatorText|DrawSectionHeader|BeginTabItem)\s*\("
)
DEBUG_TITLE_RE = re.compile(r'"Debug(?:\s[^"]*)?"|"[^"]*\.debug"')
SHOW_DEBUG_RE = re.compile(r"\bShowDebugSections\s*\(")


def mask(text: str) -> str:
    """Blank comments, keeping strings and newlines (length-preserving)."""
    out, i, n = [], 0, len(text)
    while i < n:
        c = text[i]
        if c == '"':
            j = i + 1
            while j < n and text[j] != '"':
                j += 2 if text[j] == "\\" else 1
            out.append(text[i : j + 1])
            i = j + 1
        elif text.startswith("//", i):
            j = text.find("\n", i)
            j = n if j < 0 else j
            out.append(" " * (j - i))
            i = j
        elif text.startswith("/*", i):
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append("".join(ch if ch == "\n" else " " for ch in text[i:j]))
            i = j
        else:
            out.append(c)
            i += 1
    return "".join(out)


def strip_strings(text: str) -> str:
    """Blank string literal contents so braces inside strings do not count."""
    return re.sub(r'"(?:[^"\\\n]|\\.)*"', lambda m: '"' + " " * (len(m.group(0)) - 2) + '"', text)


def first_argument(args: str) -> str:
    """The text before the first top-level comma."""
    depth, i = 0, 0
    while i < len(args):
        c = args[i]
        if c == '"':
            i += 1
            while i < len(args) and args[i] != '"':
                i += 2 if args[i] == "\\" else 1
        elif c in "([{":
            depth += 1
        elif c in ")]}":
            depth -= 1
        elif c == "," and depth == 0:
            return args[:i]
        i += 1
    return args


def scan(path: Path) -> list[str]:
    rel = path.relative_to(ROOT).as_posix()
    raw = path.read_text(encoding="utf-8", errors="replace")
    masked = mask(raw)
    code = strip_strings(masked)
    problems = []

    def line_of(pos: int) -> int:
        return raw.count("\n", 0, pos) + 1

    for call in ([] if rel in ALLOWED_SHOW_DEBUG else HEADER_CALL_RE.finditer(code)):
        depth, i = 0, call.end() - 1
        while i < len(masked):
            if masked[i] == '"':
                i += 1
                while i < len(masked) and masked[i] != '"':
                    i += 2 if masked[i] == "\\" else 1
            elif masked[i] == "(":
                depth += 1
            elif masked[i] == ")":
                depth -= 1
                if depth == 0:
                    break
            i += 1
        if DEBUG_TITLE_RE.search(first_argument(masked[call.end() : i])):
            problems.append(
                f"{rel}:{line_of(call.start())}: hand-rolled Debug header; use `Util::DebugSection section; if (!section) return;`"
            )

    if rel not in ALLOWED_SHOW_DEBUG:
        for call in SHOW_DEBUG_RE.finditer(code):
            problems.append(
                f"{rel}:{line_of(call.start())}: ShowDebugSections() called directly; Util::DebugSection already checks it"
            )

    return problems


def main() -> int:
    problems = []
    for path in sorted(SRC_DIR.rglob("*")):
        if path.suffix in (".cpp", ".h"):
            problems.extend(scan(path))
    if problems:
        print("\n".join(problems))
        print(
            f"\n{len(problems)} Debug-section problem(s). See CLAUDE.md (Feature Debug sections): override "
            "HasDebugSection()/DrawDebugSection() and open the body with Util::DebugSection."
        )
        return 1
    print("OK: all Debug UI uses Util::DebugSection.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
