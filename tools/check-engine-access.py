#!/usr/bin/env python3
"""
check-engine-access.py: keep CS's reads and writes of engine memory, and its references to engine objects, where something checks them.

Each rule below finds lines of code that go around such a place. A rule says what to use instead. A line that is right as it is ends with the
rule's marker and a reason, such as `// engine-read: <reason>`.

What the tree still has is in tools/engine-access-baseline.json, by rule and file. A count may only fall.

Usage:
    python tools/check-engine-access.py                 # CI mode: exit 1 when a file has more or fewer such lines than its baseline
    python tools/check-engine-access.py --update        # rewrite the baseline from the tree
    python tools/check-engine-access.py --list [text]   # print the lines, all or those whose rule or path contains the text
"""

import argparse
import json
import re
import sys
from pathlib import Path
from typing import Callable, NamedTuple

sys.path.insert(0, str(Path(__file__).resolve().parent))
from cpp_code import block_around, blocks_of, matching, sources, strip_code  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
BASELINE = ROOT / "tools" / "engine-access-baseline.json"


class Rule(NamedTuple):
    marker: str
    hint: str
    find: Callable  # the numbers of the lines, from the code without its comments and literals
    skipped: frozenset = frozenset()  # the files that implement the checked way
    folders: tuple = ("src/",)
    baseline: bool = True  # without one, no line is allowed


def lines_of(code: str, places):
    return {code.count("\n", 0, at) + 1 for at in places}


def calls(pattern: re.Pattern, code: str):
    """The spans of the arguments of each call the pattern ends in."""
    return [(m.end() - 1, matching(code, m.end() - 1) - 1) for m in pattern.finditer(code)]


def blocks_with(pattern: re.Pattern, code: str):
    """The innermost block around each match."""
    pairs = blocks_of(code)
    return [block for m in pattern.finditer(code) if (block := block_around(pairs, m.start()))]


def outside(pattern: re.Pattern, code: str, spans):
    return lines_of(code, (m.start() for m in pattern.finditer(code) if not any(a <= m.start() <= b for a, b in spans)))


# Native runs the game update and the render half on two threads, so a render-side read of memory the game writes is a race. CS_ENGINE_READ
# (src/Snapshot/EngineReads.h) counts a read at its call site, and development builds check it against the thread that makes it. A raw read is
# invisible to both. A read counts as seen in the arguments of CS_ENGINE_READ, and in a block, or below one, with a CS_ENGINE_READ_MARK, a
# CaptureScope or a ThreadSide::ExpectGame. Field<T> also is in a block with a CS_ENGINE_READ, which counted the read of its base.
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


def raw_reads(code: str):
    if not (READS.search(code) or FIELDS.search(code)):
        return set()
    seen = calls(READ_ARGS, code) + blocks_with(COVERS_BLOCK, code)
    return outside(READS, code, seen) | outside(FIELDS, code, seen + blocks_with(READ_ARGS, code))


# CS writes engine and game state only through GameThread::Queue and Write (src/Utils/GameThread.h). A direct call to an engine mutator can run on the render
# thread, beside the frame's jobs. A setter may instead check its caller with GameThread::ExpectWritable. The marker is for the engine's own call
# that passes through a CS hook, and for engine events. Extend the list when CS starts writing another kind of engine state.
MUTATORS = re.compile(
    r"(?:->|\.)(?:ForceWeather|SetWeather|ResetWeather|ReleaseWeatherOverride)\s*\(|\bUtil::ForceWeather\s*\(|\bConsole::ExecuteCommand\s*\(|"
    # The parentheses before an incremented member are closed: inside an open call, the member is an argument and only read.
    r"\b(?:gameHour|timeScale|daysPassed)->value\s*(?:[-+*/]?=(?!=)|\+\+|--)|(?:\+\+|--)\(*(?:[\w:>.-]|\((?:[^()]|\([^()]*\))*\))*\b(?:gameHour|timeScale|daysPassed)->value\b|"
    r"\bGetSoundHandle\s*\(|->ShowMenus\s*\("
)
WRITE = re.compile(r"\bGameThread::(?:Queue|Write)\s*\(")
EXPECT = re.compile(r"\bGameThread::ExpectWritable\s*\(")


def direct_writes(code: str):
    if not MUTATORS.search(code):
        return set()
    # The check covers what follows it in its block.
    pairs = blocks_of(code)
    checked = [(m.start(), block[1]) for m in EXPECT.finditer(code) if (block := block_around(pairs, m.start()))]
    return outside(MUTATORS, code, calls(WRITE, code) + checked)


# A NiPointer or BSTSmartPointer in a class member or a static outlives the function that took it, so something must let it go at the end of its scope
# (a frame, a load, a world). The holder table (src/Snapshot/Holders.h) counts every such holder and checks that its World and Load rows read zero
# after the scope ends. The marker names the table's row, which must be registered in src/ as `.name = "<row name>"`.
HOLDING = re.compile(r"\b(?:NiPointer|BSTSmartPointer)\s*<")
ROW_NAME = re.compile(r"\.name\s*=\s*\"([^\"]+)\"")
# A scope whose braces hold declarations that live past one call: a namespace, class, struct or union body.
SCOPE_OPEN = re.compile(r"\b(?:namespace|class|struct|union)\b[^;{}()]*$")
ALIGNMENT = re.compile(r"\balignas\s*\([^()]*(?:\([^()]*\))?\)")
STATIC = re.compile(r"\s*(?:(?:thread_local|constinit|const|inline)\s+)*static\b")
# A declaration statement: type, name, optional initializer, semicolon. Excludes functions (a parameter list
# before the end) and using/typedef aliases, and an engine function whose signature names the type.
DECLARATION = re.compile(r"^[^()]*;\s*$|^[^;]*\b\w+\s*(?:\{[^}]*\}|=[^;]*)\s*;\s*$")
ALIAS = re.compile(r"^\s*(?:(?:using|typedef|friend|return)\b|(?:static\s+)?(?:const\s+)?REL::Relocation<)")


def stored_lines(code: str):
    """Yields the lines that start directly in namespace or class scope, and the statics of functions."""
    stack = []  # True for a namespace/class/struct/union body, False for any other block
    pending = ""  # code since the last brace or semicolon, to classify the next opening brace
    for number, line in enumerate(code.splitlines(), 1):
        at_scope = all(stack)
        if at_scope or STATIC.match(line):
            yield number, line
        for ch in line:
            if ch == "{":
                stack.append(bool(SCOPE_OPEN.search(ALIGNMENT.sub("", pending))) and all(stack))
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


def holders(code: str):
    if not HOLDING.search(code):
        return set()
    return {number for number, line in stored_lines(code) if HOLDING.search(line) and not ALIAS.search(line) and DECLARATION.search(line)}


# DCLF keeps engine objects past the engine's own use of them. Some of their fields are raw pointers that the engine neither clears nor holds, so
# following one can read freed memory. The accessors in src/SceneRenderer/EngineAccess/Lifetime.h check what makes each read safe. The names also match
# DCLF's own records, which are in the baseline. A line that only uses the pointer's value is not counted: a null test, a comparison with == or !=,
# a subscript, or a cast passed straight to a find or contains.
LIFETIMES = {
    "fadeNode": (
        re.compile(r"(?:->|\.)fadeNode\b"),
        "a shader property's fade node: use Engine::Lifetime::FadeNodeOf (or FadeNodeKeyOf for a key)",
    ),
    "userData": (
        re.compile(r"\bGetUserData\s*\(\s*\)"),
        "a node's user data: use Engine::Lifetime::ReferenceOf",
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
    "keyCast": (
        re.compile(r"\b(?:static_cast|reinterpret_cast)\s*<\s*(?:const\s+)?RE::\w+\s*\*\s*>\s*\("),
        "a cast to an engine pointer: a stored key cast back may name a freed object; store const void* or hold it",
    ),
}


# What stands before a field: the postfix expression that names its object, such as `leaf.property->`.
OWNER = re.compile(r"(?:(?:\b[\w:]+(?:\([^()]*\)|\[[^\[\]]*\])*|\)|\])(?:->|\.))+$")
NULL_TEST_BEFORE = re.compile(r"(?:&&|\|\||(?<!\w)(?:if|while)(?:\s+constexpr)?\s*\()$")
LOOKUP_BEFORE = re.compile(r"(?:(?:\.|->)(?:find|contains)\(|\bstd::ranges::(?:find|contains|binary_search)\([^()]*,)$")


def close_of(code: str, opening: int) -> int:
    """The index past the parenthesis that closes the one at `opening`, or -1 when it closes on another line."""
    depth = 0
    for at in range(opening, len(code)):
        depth += {"(": 1, ")": -1}.get(code[at], 0)
        if depth == 0:
            return at + 1
    return -1


def value_only(rule: str, code: str, match: re.Match) -> bool:
    """Whether this use tests, compares or hashes the pointer and never follows it. Unsure means no."""
    end = close_of(code, match.end() - 1) if rule == "keyCast" else match.end()
    if end < 0:
        return False
    before = code[: match.start()]
    if rule != "keyCast":
        # The match may start at the arrow itself; the owner expression then ends with it.
        before = code[: match.start() + len(re.match(r"->|\.|", match.group()).group())]
        before = OWNER.sub("", before)
    before, after = before.rstrip(), code[end:].lstrip()
    if before.endswith("*") or before.endswith(("->", ".")):
        return False
    if after.startswith(("==", "!=")):
        return True
    if before.endswith(("==", "!=")):
        return after.startswith((")", ";", ",", "&&", "||", "?", ":", "}"))
    if rule == "keyCast" and LOOKUP_BEFORE.search(before):
        return after.startswith((")", ","))
    if before.endswith("[") and after.startswith("]"):
        return True
    if after.startswith(("&&", "||", "?")):
        return True
    return after.startswith((")", ";")) and (before.endswith("!") or bool(NULL_TEST_BEFORE.search(before)))


def followed(rule: str, code: str):
    """The lines that follow or keep the pointer of a rule of LIFETIMES."""
    pattern = LIFETIMES[rule][0]
    return {number for number, line in enumerate(code.splitlines(), 1) if any(not value_only(rule, line, match) for match in pattern.finditer(line))}


RULES = {
    "reads": Rule(
        "engine-read",
        "a raw read of engine memory: render-side code takes the value from the snapshot or a ticket part, and a capture on the game thread reads it "
        "through CS_ENGINE_READ (src/Snapshot/EngineReads.h)",
        raw_reads,
        frozenset({"src/Globals.cpp", "src/Globals.h", "src/Snapshot/EngineReads.cpp", "src/Snapshot/EngineReads.h"}),
    ),
    "writes": Rule(
        "game-write",
        "engine state written outside GameThread::Queue or Write (src/Utils/GameThread.h): wrap it, or call GameThread::ExpectWritable "
        "first in a setter",
        direct_writes,
        frozenset({"src/Utils/GameThread.cpp", "src/Utils/GameThread.h"}),
        baseline=False,
    ),
    "holders": Rule(
        "holder",
        "a stored engine reference without a row in the holder table: register one (src/Snapshot/Holders.h) and end the line with `// holder: <row name>`",
        holders,
    ),
} | {
    name: Rule(
        "lifetime-ok",
        hint,
        lambda code, name=name: followed(name, code),
        frozenset({"src/SceneRenderer/EngineAccess/Lifetime.h", "src/SceneRenderer/EngineAccess/Lifetime.cpp"}),
        ("src/SceneRenderer/", "src/Features/DrawcallLimitFix/"),
    )
    for name, (_, hint) in LIFETIMES.items()
}


def scan():
    """The lines without a marker as {rule: {file: [(line number, text)]}}, and those whose marker names no row of the holder table."""
    found, rows, names = {rule: {} for rule in RULES}, [], set()
    for path, raw in sources(ROOT, "src"):
        code, lines = strip_code(raw), raw.split("\n")
        names.update(ROW_NAME.findall(raw))
        for name, rule in RULES.items():
            if path in rule.skipped or not path.startswith(rule.folders):
                continue
            for number in sorted(rule.find(code)):
                text = lines[number - 1].strip()
                if marked := re.search(rf"//\s*{rule.marker}:\s*(\S+)", text):
                    if name == "holders":
                        rows.append((path, number, marked.group(1)))
                else:
                    found[name].setdefault(path, []).append((number, text))
    return found, [row for row in rows if row[2] not in names]


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--update", action="store_true")
    parser.add_argument("--list", metavar="text", nargs="?", const="")
    args = parser.parse_args(argv)
    found, unknown = scan()
    counts = {rule: {path: len(lines) for path, lines in files.items()} for rule, files in found.items() if RULES[rule].baseline}
    total = sum(sum(files.values()) for files in counts.values())
    if args.list is not None:
        for rule, files in found.items():
            for path, lines in files.items():
                if args.list in rule or args.list in path:
                    print("\n".join(f"{path}:{number}: [{rule}] {text}" for number, text in lines))
        return 0
    if args.update:
        BASELINE.write_text(json.dumps(counts, indent=4) + "\n", encoding="utf-8", newline="\n")
        print(f"Engine access: baseline of {total} lines")
        return 0
    baseline = json.loads(BASELINE.read_text(encoding="utf-8"))
    failed = bool(unknown)
    for path, number, row in unknown:
        print(f"{path}:{number}: `// holder: {row}` names no registered row")
    for name, rule in RULES.items():
        files, allowed = found[name], baseline.get(name, {})
        for path in sorted({*files, *allowed}):
            count, most = len(files.get(path, ())), allowed.get(path, 0)
            if count == most:
                continue
            failed = True
            if count < most:
                print(f"{path}: [{name}] {count}, baseline {most}. Lower it with --update, or later changes can add as many")
                continue
            print(f"{path}: [{name}] {count}, baseline {most}: {rule.hint}")
            if name != "holders":
                print(f"  or end a line that is right with `// {rule.marker}: <reason>`:")
            print("\n".join(f"    {number}: {text}" for number, text in files[path]))
    if not failed:
        print(f"Engine access: OK ({total} lines left in the baseline)")
    return failed


if __name__ == "__main__":
    sys.exit(main())
