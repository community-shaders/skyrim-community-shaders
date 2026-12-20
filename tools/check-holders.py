#!/usr/bin/env python3
"""
check-holders.py: every stored engine reference names the holder-table row that counts it.

CS keeps engine objects alive through NiPointer and BSTSmartPointer. A reference stored in a class member or a
static outlives the function that took it, so something must let it go at the end of its scope (a frame, a
load, a world) or it holds the object for the whole process. The holder table (src/Snapshot/Holders.h) counts
every such holder and checks that its World and Load rows read zero after the scope ends.

This check finds members and statics (not locals or parameters) whose type stores NiPointer< or
BSTSmartPointer<. Each must end its line with `// holder: <row name>`, and the name must be registered
somewhere in src/ as `.name = "<row name>"`. Unannotated declarations are counted per file against
tools/holders-baseline.json; the counts may only fall. When a file's count drops, run with --update to lower
the baseline.

Usage:
    python tools/check-holders.py            # CI mode: exit 1 on a new unannotated holder or an unknown row
    python tools/check-holders.py --update   # rewrite the baseline from the tree
    python tools/check-holders.py --list     # print every unannotated declaration
"""

import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SRC = ROOT / "src"
BASELINE = ROOT / "tools" / "holders-baseline.json"

HOLDING = re.compile(r"\b(?:NiPointer|BSTSmartPointer)\s*<")
MARK = re.compile(r"//\s*holder:\s*([\w.<>:-]+)")
ROW_NAME = re.compile(r"\.name\s*=\s*\"([^\"]+)\"")
# A scope whose braces hold declarations that live past one call: a namespace, class, struct or union body.
SCOPE_OPEN = re.compile(r"\b(?:namespace|class|struct|union)\b[^;{}()]*$")
# A declaration statement: type, name, optional initializer, semicolon. Excludes functions (a parameter list
# before the end) and using/typedef aliases.
DECLARATION = re.compile(r"^[^()]*;\s*$|^[^;]*\b\w+\s*(?:\{[^}]*\}|=[^;]*)\s*;\s*$")
ALIAS = re.compile(r"^\s*(?:using|typedef|friend|return)\b")


def mask(text: str) -> str:
    """Blanks comments and string literals, keeping newlines, so only code is matched."""
    out, i, n = [], 0, len(text)
    while i < n:
        c = text[i]
        if c == '"' or c == "'":
            j = i + 1
            while j < n and text[j] != c and text[j] != "\n":
                j += 2 if text[j] == "\\" else 1
            if j < n and text[j] == c:
                out.append(c + " " * (j - i - 1) + c)
                i = j + 1
            else:
                j = min(j, n)
                out.append(" " * (j - i))
                i = j
        elif text.startswith("//", i):
            j = text.find("\n", i)
            j = n if j < 0 else j
            out.append(" " * (j - i))
            i = j
        elif text.startswith("/*", i):
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append("".join("\n" if ch == "\n" else " " for ch in text[i:j]))
            i = j
        else:
            out.append(c)
            i += 1
    return "".join(out)


def stored_lines(code: str):
    """Yields the numbers of lines that sit directly in namespace or class scope and start there."""
    stack = []  # True for a namespace/class/struct/union body, False for any other block
    pending = ""  # code since the last brace or semicolon, to classify the next opening brace
    for number, line in enumerate(code.splitlines(), 1):
        at_scope = all(stack)
        if at_scope:
            yield number, line
        for ch in line:
            if ch == "{":
                stack.append(bool(SCOPE_OPEN.search(pending)) and all(stack))
                pending = ""
            elif ch == "}":
                if stack:
                    stack.pop()
                pending = ""
            elif ch == ";":
                pending = ""
            else:
                pending += ch
        pending += " "


def scan():
    """Returns (unannotated {file: [(line, text)]}, marked [(file, line, row)], registered row names)."""
    unmarked, marked, names = {}, [], set()
    for path in sorted(SRC.rglob("*")):
        if path.suffix not in (".cpp", ".h", ".inl", ".hpp"):
            continue
        rel = path.relative_to(ROOT).as_posix()
        raw = path.read_text(encoding="utf-8", errors="replace")
        names.update(ROW_NAME.findall(raw))
        raw_lines = raw.splitlines()
        for number, code in stored_lines(mask(raw)):
            if not HOLDING.search(code) or ALIAS.search(code) or not DECLARATION.search(code):
                continue
            original = raw_lines[number - 1] if number <= len(raw_lines) else ""
            found = MARK.search(original)
            if found:
                marked.append((rel, number, found.group(1)))
            else:
                unmarked.setdefault(rel, []).append((number, original.strip()))
    return unmarked, marked, names


def main(argv):
    unmarked, marked, names = scan()
    now = {f: len(lines) for f, lines in unmarked.items()}
    if "--list" in argv:
        for f, lines in unmarked.items():
            for number, text in lines:
                print(f"{f}:{number}: {text}")
        return 0
    if "--update" in argv:
        BASELINE.write_text(json.dumps(dict(sorted(now.items())), indent=2) + "\n", encoding="utf-8")
        print(f"Wrote {BASELINE.relative_to(ROOT).as_posix()}: {sum(now.values())} unannotated holders")
        return 0
    baseline = json.loads(BASELINE.read_text(encoding="utf-8")) if BASELINE.exists() else {}
    grew = [(f, c, baseline.get(f, 0)) for f, c in now.items() if c > baseline.get(f, 0)]
    shrank = [(f, now.get(f, 0), c) for f, c in baseline.items() if now.get(f, 0) < c]
    unknown = [(f, n, row) for f, n, row in marked if row not in names]
    if shrank:
        print("Counts below the baseline (run with --update to lower it):")
        for f, count, allowed in shrank:
            print(f"  {f}: {count}, baseline {allowed}")
    for f, number, row in unknown:
        print(f"{f}:{number}: `// holder: {row}` names no registered row")
    if grew:
        print("New stored engine references without a holder row:")
        for f, count, allowed in grew:
            print(f"  {f}: {count}, baseline {allowed}")
            for number, text in unmarked[f]:
                print(f"    {number}: {text}")
        print()
        print("Register a row for the holder (src/Snapshot/Holders.h) and end the declaration with")
        print("`// holder: <row name>`.")
    if grew or unknown:
        return 1
    print("Holder check passed.")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
