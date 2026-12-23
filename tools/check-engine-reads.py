#!/usr/bin/env python3
"""
check-engine-reads.py: keep reads of engine memory where the live-read detector sees them.

Native runs the game update and the render half on two threads, so a render-side read of memory the game writes is a race.
CS_ENGINE_READ (src/Snapshot/EngineReads.h) counts a read at its call site and development builds check it against the thread
that makes it. A raw read is invisible to both. This check counts, per file, the raw ways into engine memory:

  - Global<T>(...) of an address, an engine singleton's GetSingleton(), RE::Main::WorldRootCamera(), and globals::game::<pointer>
  - Field<T>(...), a read at an offset

unless the read is:

  1. inside the arguments of CS_ENGINE_READ(...), or
  2. in a block, or below one, that has a CS_ENGINE_READ_MARK, a CaptureScope or a ThreadSide::ExpectGame (for Field<T> also a
     CS_ENGINE_READ, which counted the read of its base), or
  3. on a line marked `// engine-read: <reason>`.

What the tree still has is in tools/engine-reads-baseline.json. A file's count may only fall.

Usage:
    python tools/check-engine-reads.py                # CI mode: exit 1 when a file has more raw reads than its baseline
    python tools/check-engine-reads.py --update       # rewrite the baseline from the tree
    python tools/check-engine-reads.py --list [path]  # print the raw reads, all or those whose path contains the text
"""

import bisect
import importlib.util
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SRC_DIR = ROOT / "src"
BASELINE = ROOT / "tools" / "engine-reads-baseline.json"

_spec = importlib.util.spec_from_file_location("check_game_writes", ROOT / "tools" / "check-game-writes.py")
_game_writes = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(_game_writes)
mask = _game_writes.mask

# The files that define the ways in.
SKIPPED = {
    "src/Globals.cpp",
    "src/Globals.h",
    "src/Snapshot/EngineReads.cpp",
    "src/Snapshot/EngineReads.h",
}

SINGLETONS = (
    r"BGSGrassManager|BSGraphics::Renderer|BSGraphics::RendererShadowState|BSGraphics::State|BSShaderManager::State|Calendar|"
    r"DrawWorld|ImageSpaceManager|Main|MenuTopicManager|PlayerCamera|PlayerCharacter|ProcessLists|Sky|TES|TESDataHandler|"
    r"TESWaterSystem|UI"
)
READS = re.compile(
    rf"\bGlobal<|\bRE::(?:{SINGLETONS})::GetSingleton\s*\(|\bRE::Main::WorldRootCamera\s*\(|\bglobals::game::\w+"
)
FIELDS = re.compile(r"\bField<")
READ_ARGS = re.compile(r"\bCS_ENGINE_READ\s*\(")
COVERS_BLOCK = re.compile(r"\bCS_ENGINE_READ_MARK\s*\(|\bCaptureScope\s+\w+\s*[;({]|\bThreadSide::ExpectGame\s*\(")
MARKER = "// engine-read:"


def blocks_of(masked: str):
    """Every brace pair as (open, close), by its open brace."""
    stack, pairs = [], []
    for m in re.finditer(r"[{}]", masked):
        if m.group() == "{":
            stack.append(m.start())
        elif stack:
            pairs.append((stack.pop(), m.start()))
    return sorted(pairs)


def block_around(pairs, pos: int):
    """The innermost brace pair around pos, or None."""
    for i in range(bisect.bisect_left(pairs, (pos,)) - 1, -1, -1):
        if pairs[i][1] > pos:
            return pairs[i]
    return None


def raw_reads(path: Path):
    """The raw reads of a file as (line number, line)."""
    text = path.read_text(encoding="utf-8", errors="replace")
    if not (READS.search(text) or FIELDS.search(text)):
        return []
    masked = mask(text)
    lines = text.split("\n")
    pairs = blocks_of(masked)
    counted = [(m.end() - 1, _game_writes.close_of(masked, m.end() - 1, "(", ")")) for m in READ_ARGS.finditer(masked)]
    covered = [b for m in COVERS_BLOCK.finditer(masked) if (b := block_around(pairs, m.start()))]
    based = [b for a, _ in counted if (b := block_around(pairs, a))]
    found = set()
    for pattern, spans in ((READS, counted + covered), (FIELDS, counted + covered + based)):
        for m in pattern.finditer(masked):
            if any(a <= m.start() <= b for a, b in spans):
                continue
            line = masked.count("\n", 0, m.start()) + 1
            if MARKER not in lines[line - 1]:
                found.add((line, lines[line - 1].strip()))
    return sorted(found)


def main() -> int:
    reads = {}
    for path in sorted(SRC_DIR.rglob("*")):
        if path.suffix not in {".cpp", ".h", ".hpp", ".inl"}:
            continue
        rel = path.relative_to(ROOT).as_posix()
        if rel not in SKIPPED and (found := raw_reads(path)):
            reads[rel] = found
    if "--list" in sys.argv:
        wanted = sys.argv[sys.argv.index("--list") + 1] if sys.argv[-1] != "--list" else ""
        for rel, found in reads.items():
            if wanted in rel:
                for line, text in found:
                    print(f"{rel}:{line}: {text}")
        return 0
    counts = {rel: len(found) for rel, found in reads.items()}
    if "--update" in sys.argv:
        BASELINE.write_text(json.dumps(counts, indent=2, sort_keys=True) + "\n", encoding="utf-8", newline="\n")
        print(f"Engine reads: baseline of {sum(counts.values())} raw reads in {len(counts)} files")
        return 0
    baseline = json.loads(BASELINE.read_text(encoding="utf-8"))
    more = {rel: n for rel, n in counts.items() if n > baseline.get(rel, 0)}
    fewer = [rel for rel, n in baseline.items() if counts.get(rel, 0) < n]
    if fewer:
        print(f"Engine reads: {len(fewer)} file(s) have fewer raw reads than the baseline; lower it with --update")
    if more:
        print("Raw reads of engine memory added (see src/Snapshot/EngineReads.h):")
        for rel, n in more.items():
            print(f"  {rel}: {n}, baseline {baseline.get(rel, 0)} (list them with --list {rel})")
        print(
            "Render-side code takes the value from the snapshot or a ticket part. A capture on the game thread reads it through "
            "CS_ENGINE_READ. A read that needs neither says why with `// engine-read: <reason>`."
        )
        return 1
    print(f"Engine reads: OK ({sum(counts.values())} raw reads left in {len(counts)} files)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
