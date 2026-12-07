#!/usr/bin/env python3
"""
check-engine-lifetimes.py: keep DCLF's reads of unowned engine pointers behind Engine::Lifetime.

DCLF keeps engine objects past the engine's own use of them. Some engine fields are raw pointers the engine
never clears and does not hold: a shader property's fade node, a skin's bones, a lighting property's emissive
colour, a node's user data. Following one from a kept object can read freed memory. The accessors in
src/Features/DrawcallLimitFix/Core/Engine/Lifetime.h check what makes each read safe; Lifetime.h describes
the rules.

This check counts, per file, the lines that touch those fields directly, and the casts that turn a stored key
(const void*) back into an engine pointer. The counts may not grow past tools/engine-lifetimes-baseline.json:
- Read the field through Engine::Lifetime instead, or
- end the line with `// lifetime-ok: <why the object is alive>` when the read is safe (for example inside the
  engine hook that passed the object, or on a mirror record whose field has the same name).

Two more rules keep the mirror-only rule (docs/development/engine-mirror.md) from eroding: a parent chain walk
(`->parent`), which outside a write hook can reach a freed node, and a new live-read census site
(`LiveReads::Note(`), a value read from the engine instead of from a record. Both are legitimate inside hooks
and on the lane-absent path, where the copy group's gate holds the engine.

The names also match DCLF's own records (a mirror PropertyRecord has a fadeNode key too), which is why this
is a ratchet over today's counts and not an outright ban. When a file's count drops, run with --update to
lower the baseline, so the old allowance cannot be spent again.

Usage:
    python tools/check-engine-lifetimes.py            # CI mode: exit 1 when a count grew
    python tools/check-engine-lifetimes.py --update   # rewrite the baseline from the tree
    python tools/check-engine-lifetimes.py --list     # print every counted line
"""

import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SCOPE = ROOT / "src" / "Features" / "DrawcallLimitFix"
BASELINE = ROOT / "tools" / "engine-lifetimes-baseline.json"

# The accessors themselves.
EXEMPT_FILES = {
    "src/Features/DrawcallLimitFix/Core/Engine/Lifetime.h",
    "src/Features/DrawcallLimitFix/Core/Engine/Lifetime.cpp",
}

OK_MARK = re.compile(r"//\s*lifetime-ok:\s*\S")

RULES = {
    "fadeNode": (
        re.compile(r"(?:->|\.)fadeNode\b"),
        "a shader property's fade node: use Engine::Lifetime::FadeNodeOf (or FadeNodeKeyOf for a key)",
    ),
    "userData": (
        re.compile(r"\bGetUserData\s*\("),
        "a node's user data: use Engine::Lifetime::ReferenceOf (attached) or ReferenceAtHook (in the hook)",
    ),
    "bones": (
        re.compile(r"\bboneWorldTransforms\b|->bones\s*\["),
        "a skin's bone pointers: check Engine::Lifetime::SkinBonesReadable first",
    ),
    "emissiveColor": (
        re.compile(r"\bemissiveColor\b"),
        "a lighting property's emissive colour pointer: it can name another object's colour",
    ),
    "parent": (
        re.compile(r"->parent\b"),
        "a parent chain walk: the chain can name a freed node outside the write hook; read the mirror's chain (ScenePublish) instead",
    ),
    "liveRead": (
        re.compile(r"\bLiveReads::Note\s*\("),
        "a new live engine read site outside the write hooks: give the value a record written in its hook (docs/development/engine-mirror.md)",
    ),
    "keyCast": (
        re.compile(r"\b(?:static_cast|reinterpret_cast)\s*<\s*(?:const\s+)?RE::\w+\s*\*\s*>\s*\("),
        "a cast to an engine pointer: a stored key cast back may name a freed object; store EngineKey or hold it",
    ),
}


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
                # Unclosed on this line (a digit separator such as 10'000): blank to the line's end, keep the newline.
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


def scan():
    """Returns {rule: {file: [(line number, text)]}} over the scope."""
    found = {rule: {} for rule in RULES}
    for path in sorted(SCOPE.rglob("*")):
        if path.suffix not in (".cpp", ".h", ".inl", ".hpp"):
            continue
        rel = path.relative_to(ROOT).as_posix()
        if rel in EXEMPT_FILES:
            continue
        raw = path.read_text(encoding="utf-8", errors="replace")
        raw_lines = raw.splitlines()
        code_lines = mask(raw).splitlines()
        for number, code in enumerate(code_lines, 1):
            original = raw_lines[number - 1] if number <= len(raw_lines) else ""
            if OK_MARK.search(original):
                continue
            for rule, (pattern, _) in RULES.items():
                if pattern.search(code):
                    found[rule].setdefault(rel, []).append((number, original.strip()))
    return found


def counts(found):
    return {rule: {f: len(lines) for f, lines in files.items()} for rule, files in found.items()}


def main(argv):
    found = scan()
    now = counts(found)
    if "--list" in argv:
        for rule, files in found.items():
            for f, lines in files.items():
                for number, text in lines:
                    print(f"{f}:{number}: [{rule}] {text}")
        return 0
    if "--update" in argv:
        data = {rule: dict(sorted(files.items())) for rule, files in now.items()}
        BASELINE.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
        print(f"Wrote {BASELINE.relative_to(ROOT).as_posix()}: {sum(sum(f.values()) for f in now.values())} counted lines")
        return 0
    baseline = json.loads(BASELINE.read_text(encoding="utf-8")) if BASELINE.exists() else {}
    grew, shrank = [], []
    for rule, files in now.items():
        allowed = baseline.get(rule, {})
        for f, count in files.items():
            if count > allowed.get(f, 0):
                grew.append((rule, f, count, allowed.get(f, 0)))
        for f, count in allowed.items():
            if files.get(f, 0) < count:
                shrank.append((rule, f, files.get(f, 0), count))
    if shrank:
        print("Counts below the baseline (run with --update to lower it):")
        for rule, f, count, allowed in shrank:
            print(f"  {f} [{rule}]: {count}, baseline {allowed}")
    if not grew:
        print("Engine lifetime check passed.")
        return 0
    print("New raw reads of unowned engine pointers in DCLF:")
    for rule, f, count, allowed in grew:
        print(f"  {f} [{rule}]: {count}, baseline {allowed}. {RULES[rule][1]}")
        for number, text in found[rule][f]:
            print(f"    {number}: {text}")
    print()
    print("Read these through src/Features/DrawcallLimitFix/Core/Engine/Lifetime.h, or end a safe line with")
    print("`// lifetime-ok: <why the object is alive>`. Lifetime.h describes the rules.")
    return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
