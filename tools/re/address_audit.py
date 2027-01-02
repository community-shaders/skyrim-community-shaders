"""Check every Address Library id the source uses against each runtime's Address Library.

A plugin that asks CommonLib for an id its runtime's library lacks stops the game (CommonLib's report_and_fail). This tool finds
every id the source names, works out which runtimes look it up, and checks it against SE 1.5.97's, AE 1.6.1170's, AE 1.7.104's
and the GOG build 1.6.1179's libraries before anyone runs the game.

Usage:
  python tools/re/address_audit.py --library-dir "<MO2>/mods/Address Library for SKSE Plugins/SKSE/Plugins"
  python tools/re/address_audit.py --se version-1-5-97-0.bin --ae versionlib-1-6-1170-0.bin --ae17 versionlib-1-7-104-0.bin \
      --gog versionlib-1-6-1179-0.bin
  python tools/re/address_audit.py --forms-only        # no libraries: only check that every id use is in a form this tool reads
  python tools/re/address_audit.py --skip-missing      # the libraries from CS_ADDRESS_LIBRARY if set, else --forms-only
  python tools/re/address_audit.py --list ...          # also print every id use found
  python tools/re/address_audit.py --source <tree> ... # check another source tree than this checkout

Libraries: --se/--ae/--ae17/--gog name files; --library-dir (repeatable) and the CS_ADDRESS_LIBRARY environment variable (directories,
separated by os.pathsep) are searched for the standard file names. A runtime whose library is not found is skipped with a note;
--require se,ae,ae17,gog makes a missing one an error.

Exit status: 0 no misses, 1 misses or id uses in a form this tool does not read, 2 no library found (unless --skip-missing) or a
bad argument.

Forms read, and the runtimes each id is looked up on (Engine::Offset and REL::RelocationID give AE 1.7.104 the AE id unless a
1.7.104 id is given, because CommonLib treats 1.7.104 as AE):
  - REL::RelocationID(se, ae[, vr]) and RELOCATION_ID(se, ae), with AE_CHECK(version, older, newer) taking the newer id on AE;
  - REL::VariantID(se, ae, vrOffset);
  - DCLF's Engine::Offset { {ae[, at]}, {se[, at]}, {ae17[, at]} } in any initializer of a declaration typed Offset, an id
    written as a literal or as one of the file's constexpr constants;
  - Util::VersionedRelocation::ResolveID(se, ae, ae17);
  - the id tables listed in TABLES (struct arrays whose columns hold ids);
  - bare REL::ID(n), whose runtimes come from BARE_IDS (each is behind a runtime branch the tool cannot read);
  - every id AE looks up is looked up on the GOG build too (CommonLib treats 1.6.1179 as AE before 1.7.99), unless GOG_RENAMED
    names the id the GOG build's library has for it;
  - SceneWriterFramework's per-runtime hook id tables (extern/SceneWriterFramework/src/tables/*_Hooks.cpp). SWF resolves them
    itself and leaves a family off for an id its library lacks (a lost family, not a stop), but a miss is still reported.
An id use the tool cannot read (RelocationID/ResolveID/REL::ID/VariantID with a non-literal argument outside a listed table, a
bare REL::ID not in BARE_IDS, an Engine::Offset id that is neither a literal nor a constant) is reported as unread, so a new form
fails here until the tool reads it.
"""
from __future__ import annotations

import argparse
import bisect
import dataclasses
import os
import re
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from cpp_code import matching, sources as files_of, split_top, strip_code  # noqa: E402

RUNTIMES = ("se", "ae", "ae17", "gog")
RUNTIME_NAMES = {"se": "SE 1.5.97", "ae": "AE 1.6.1170", "ae17": "AE 1.7.104", "gog": "AE 1.6.1179 GOG"}
LIBRARY_FILES = {
    "se": "version-1-5-97-0.bin",
    "ae": "versionlib-1-6-1170-0.bin",
    "ae17": "versionlib-1-7-104-0.bin",
    "gog": "versionlib-1-6-1179-0.bin",
}
LIBRARY_VERSIONS = {"se": (1, 5, 97, 0), "ae": (1, 6, 1170, 0), "ae17": (1, 7, 104, 0), "gog": (1, 6, 1179, 0)}
ENV_LIBRARIES = "CS_ADDRESS_LIBRARY"

REPO = Path(__file__).resolve().parents[2]
SOURCE_DIRS = ("src", "include")
SWF_TABLES = "extern/SceneWriterFramework/src/tables"

AE_BOTH = ("ae", "ae17")

# Bare REL::ID(n) uses: (file, id) -> the runtimes that reach the lookup, read from the branch around it.
BARE_IDS = {
    ("src/EngineFixes/CellFreeDeferFix.cpp", 18437): ("se",),  # ClearDataSE, written only when not IsAE()
    ("src/EngineFixes/IdleTimersLockFix.cpp", 39004): AE_BOTH,  # inside if (ae)
    ("src/EngineFixes/IdleTimersLockFix.cpp", 24603): AE_BOTH,  # inside if (ae)
    ("src/EngineFixes/IdleTimersLockFix.cpp", 10854): AE_BOTH,  # inside if (ae)
    ("src/EngineFixes/IdleTimersLockFix.cpp", 68163): AE_BOTH,  # inside if (ae)
    ("src/EngineFixes/IdleTimersLockFix.cpp", 38049): ("se",),  # the else of if (ae)
    ("src/EngineFixes/ReferencesMapLockFix.cpp", 18243): AE_BOTH,  # inside IsAE()
    ("src/EngineFixes/ReferencesMapLockFix.cpp", 35570): AE_BOTH,  # inside IsAE()
    ("src/EngineFixes/ReferencesMapLockFix.cpp", 35604): AE_BOTH,  # inside IsAE()
    ("src/EngineFixes/ReferencesMapLockFix.cpp", 34710): ("se",),  # the else of IsAE()
    ("src/EngineFixes/ScaleformTargetReleaseFix.cpp", 84469): ("ae17", "gog"),  # Install returns unless IsAtLeastAE1799 or IsGog
    ("src/EngineFixes/TextureDoubleReleaseFix.cpp", 77322): ("ae17", "gog"),  # Install returns unless IsAtLeastAE1799 or IsGog
    ("src/Features/UnifiedWater.cpp", 564236): ("ae17",),  # inside IsAE() && IsAtLeast(1.7.99)
    ("src/Utils/Game.cpp", 564236): ("ae17",),  # inside IsAE() && IsAtLeast(1.7.99)
    ("src/Utils/Game.cpp", 15443): AE_BOTH,  # inside IsAE()
    ("src/Utils/Game.cpp", 25746): ("se",),  # the else of IsAE()
}

# AE ids the GOG build's library names otherwise, where the source picks the GOG id itself: (file, AE id) -> GOG id.
GOG_RENAMED = {}

@dataclasses.dataclass(frozen=True)
class Table:
    """An array of structs whose columns hold ids: column index -> the runtimes that look that column up."""

    file: str
    name: str
    columns: dict
    reads: tuple  # the non-literal id expressions that resolve this table's entries

TABLES = (
    Table("src/EnginePorts/ForeignHooks/NeverRun.cpp", "kFunctions", {0: ("se",), 1: ("ae", "gog"), 2: ("ae17",)}, ()),
    Table("src/Simulation/Lane/LaneTailReads.cpp", "kReadSites", {0: ("se",), 1: AE_BOTH}, ("REL::RelocationID(a_se, a_ae)",)),
)

# Lookups of an id that is read elsewhere.
OTHER_READS = {
    ("src/SceneRenderer/EngineAccess/EngineAccess.h", "REL::ID(a_id)"),  # Engine::Offset's resolve: its initializers are read
    ("src/Utils/VersionedRelocation.h", "REL::ID(a_ae1799)"),  # ResolveID: its calls are read
    ("src/Utils/VersionedRelocation.h", "REL::RelocationID(a_se, a_ae)"),
    ("src/EnginePorts/ImageSpace/NativePost.h", "REL::ID(a_first.id() + i)"),  # SevenAt: the first id is read
    ("src/EnginePorts/ForeignHooks/ForeignHooks.cpp", "REL::ID(id)"),  # NeverRun's rows are read
}

@dataclasses.dataclass
class Use:
    file: str
    line: int
    form: str
    ids: dict  # runtime -> id; a runtime absent from it does not look the use up

def load_library(path):
    """An Address Library bin (format 1: SE, 2: AE 1.6, 5: AE 1.7) as (version, {id: offset})."""
    data = Path(path).read_bytes()
    pos = 0

    def read(fmt):
        nonlocal pos
        value = struct.unpack_from(fmt, data, pos)[0]
        pos += struct.calcsize(fmt)
        return value

    form = read("<i")
    if form not in (1, 2, 5):
        raise ValueError(f"{path}: Address Library format {form}, expected 1 (SE), 2 (AE) or 5 (AE 1.7.99 and later)")
    version = tuple(read("<i") for _ in range(4))
    if form == 5:
        # A fixed 64-byte name, the pointer size, a data-format word, the count, then a u32 offset per id. CommonLib's lookup
        # fails for an id past the end or whose offset is 0 (IDDB::id2offset).
        pos += 64 + 8
        count = read("<I")
        offsets = struct.unpack_from(f"<{count}I", data, pos)
        return version, {i: o for i, o in enumerate(offsets) if o}
    name_length = read("<i")
    pos += name_length  # the module name
    pointer_size = read("<i")
    count = read("<i")
    ids = {}
    previous_id = previous_offset = 0

    def number(kind, previous):
        """An id or an offset: 1 to 5 state it by its difference to the one before."""
        if kind == 1:
            return previous + 1
        value = read({0: "<Q", 2: "<B", 3: "<B", 4: "<H", 5: "<H", 6: "<H", 7: "<I"}[kind])
        return previous + value if kind in (2, 4) else previous - value if kind in (3, 5) else value

    for _ in range(count):
        tag = read("<B")
        if tag & 0xF > 7:
            raise ValueError(f"{path}: bad id encoding {tag & 0xF}")
        previous_id = number(tag & 0xF, previous_id)
        # The high bit: the offset counts pointers.
        unit = pointer_size if tag & 0x80 else 1
        previous_offset = number(tag >> 4 & 7, previous_offset // unit) * unit
        ids[previous_id] = previous_offset
    return version, ids

def find_libraries(args):
    """runtime -> library path, from --se/--ae/--ae17/--gog, then --library-dir, then CS_ADDRESS_LIBRARY."""
    found = {}
    for runtime in RUNTIMES:
        given = getattr(args, runtime)
        if given:
            if not Path(given).is_file():
                raise SystemExit(f"address_audit: --{runtime} {given}: no such file")
            found[runtime] = Path(given)
    for directory in (args.library_dir or []) + [d for d in os.environ.get(ENV_LIBRARIES, "").split(os.pathsep) if d]:
        for runtime in RUNTIMES:
            candidate = Path(directory) / LIBRARY_FILES[runtime]
            if runtime not in found and candidate.is_file():
                found[runtime] = candidate
    return found

class Source:
    def __init__(self, rel, text):
        self.rel = rel
        self.code = strip_code(text)
        self.starts = [0] + [m.end() for m in re.finditer("\n", text)]

    def line(self, offset):
        return bisect.bisect_right(self.starts, offset)

INT = re.compile(r"^(0[xX][0-9a-fA-F']+|\d[\d']*)[uUlL]*$")

def literal(text):
    """An integer literal's value, else None."""
    m = INT.match(text.strip())
    return int(m.group(1).replace("'", ""), 0) if m else None

def id_value(text):
    """An id argument's value: a literal, or AE_CHECK(version, older, newer)'s newer id (CS's AE runtimes are all newer than it)."""
    value = literal(text)
    if value is not None:
        return value
    m = re.match(r"^AE_CHECK\s*\((.*)\)$", text.strip(), re.S)
    parts = split_top(m.group(1)) if m else []
    return literal(parts[2]) if len(parts) == 3 else None

# A call, a temporary or a named object: RelocationID(se, ae), RelocationID{ se, ae }, RelocationID name(se, ae).
# ResolveID's own declaration starts with a type, not an id.
CALL_FORMS = re.compile(r"\b(?:REL::)?(RelocationID|VariantID|RELOCATION_ID|ResolveID)(?:\s+const)?(?:\s+\w+)?\s*[({](?!\s*std::)")
BARE_ID = re.compile(r"\bREL::ID(?:\s+const)?(?:\s+\w+)?\s*[({]")

def relocation_uses(source, unread):
    """REL::RelocationID / RELOCATION_ID / REL::VariantID / ResolveID and bare REL::ID calls."""
    uses = []
    code = source.code

    def call(m):
        """A call's arguments and its text."""
        end = matching(code, m.end() - 1)
        return split_top(code[m.end() : end - 1]), " ".join(code[m.start() : end].split())

    def not_read(m, expression):
        if not acknowledged(source.rel, expression):
            unread.append((source.rel, source.line(m.start()), expression))

    for m in CALL_FORMS.finditer(code):
        args, expression = call(m)
        if len(args) < 2 or not args[0]:
            continue  # a declaration (RelocationID a_id) or a default construction
        se, ae = id_value(args[0]), id_value(args[1])
        ae17 = ae if m.group(1) != "ResolveID" else id_value(args[2]) if len(args) == 3 else None
        if se is None or ae is None or ae17 is None:
            not_read(m, expression)
            continue
        ids = {runtime: value for runtime, value in (("se", se), ("ae", ae), ("ae17", ae17)) if value}
        uses.append(Use(source.rel, source.line(m.start()), m.group(1), ids))
    for m in BARE_ID.finditer(code):
        args, expression = call(m)
        value = literal(args[0]) if len(args) == 1 else None
        if value is None:
            not_read(m, expression)
            continue
        runtimes = BARE_IDS.get((source.rel, value))
        if runtimes is None:
            unread.append((source.rel, source.line(m.start()), expression + "  (a bare id: add its runtimes to BARE_IDS)"))
            continue
        uses.append(Use(source.rel, source.line(m.start()), "REL::ID", {r: value for r in runtimes}))
    return uses

def acknowledged(rel, expression):
    return (rel, expression) in OTHER_READS or any(t.file == rel and expression in t.reads for t in TABLES)

OFFSET_TYPE = re.compile(r"\bOffset\b")
OFFSET_DECLARATOR = re.compile(r"\s*>?\s*(?:,\s*\d+\s*>)?\s*(?:\w+)?\s*(?:\[\s*\d*\s*\])?\s*=?\s*\{")

def group_children(code, start, end):
    """The children of the brace group code[start:end] (start at '{'): ('group', s, e) or ('text', str)."""
    children, at = [], start + 1

    def text(stop):
        if found := code[at:stop].strip(" \t\r\n,"):
            children.append(("text", found))

    while (group := code.find("{", at, end - 1)) >= 0:
        text(group)
        at = matching(code, group)
        children.append(("group", group, at))
    text(end - 1)
    return children

CONSTANT = re.compile(r"\bconstexpr\b[^;{}()]*;")
CONSTANT_VALUE = re.compile(r"(\w+)\s*=\s*([^,;]+)")

def constants(code):
    """The file's integer constexpr constants (name -> value), for ids written by name. None for a name that two scopes give different values,
    so that its use is reported."""
    out = {}
    for statement in CONSTANT.finditer(code):
        for m in CONSTANT_VALUE.finditer(statement.group(0)):
            name, value = m.group(1), literal(m.group(2))
            out[name] = value if out.get(name, value) == value else None
    return out

def offset_groups(code, start, end, named, out):
    """The Engine::Offset initializers inside a brace group: groups of one to three {id[, at]} groups. A slot whose id is neither a
    literal nor one of the file's constants gives None."""
    children = group_children(code, start, end)
    groups = [c for c in children if c[0] == "group"]
    if groups and groups == children and len(groups) <= 3:
        slots = []
        for _, s, e in groups:
            inner = code[s + 1 : e - 1]
            parts = [p for p in split_top(inner) if p]
            if "{" in inner or len(parts) > 2:
                break
            if not parts:
                slots.append(0)
                continue
            value = literal(parts[0])
            slots.append(value if value is not None else named.get(parts[0]))
        else:
            out.append((start, slots))
            return
    for _, s, e in groups:
        offset_groups(code, s, e, named, out)

NEXT_DECLARATOR = re.compile(r"\s*,\s*\w+\s*\{")

def offset_uses(source, unread):
    """Engine::Offset initializers: { {ae}, {se}, {ae17} }, AE 1.7.104 falling back to the AE id (Offset::Get)."""
    uses, seen = [], set()
    code = source.code
    if not OFFSET_TYPE.search(code):
        return uses
    named = constants(code)
    for m in OFFSET_TYPE.finditer(code):
        declarator = OFFSET_DECLARATOR.match(code, m.end())
        found = []
        while declarator:  # Offset a{ ... }, b{ ... };
            open_at = declarator.end() - 1
            end = matching(code, open_at)
            offset_groups(code, open_at, end, named, found)
            declarator = NEXT_DECLARATOR.match(code, end)
        for at, slots in found:
            if at in seen:
                continue
            seen.add(at)
            if None in slots:
                expression = " ".join(code[at : matching(code, at)].split())
                unread.append((source.rel, source.line(at), f"Engine::Offset {expression}: an id that is not a literal or a constant"))
                continue
            ae, se, ae17 = (slots + [0, 0, 0])[:3]
            if ids := {runtime: value for runtime, value in (("se", se), ("ae", ae), ("ae17", ae17 or ae)) if value}:
                uses.append(Use(source.rel, source.line(at), "Engine::Offset", ids))
    return uses

def table_uses(root, sources_by_rel):
    uses, problems = [], []
    for table in TABLES:
        source = sources_by_rel.get(table.file)
        if source is None:
            problems.append((table.file, 0, f"table {table.name}: file not found"))
            continue
        m = re.search(r"\b" + re.escape(table.name) + r"\s*(?:\[\s*\]\s*)?=?\s*\{", source.code)
        if not m:
            problems.append((table.file, 0, f"table {table.name}: not found"))
            continue
        open_at = m.end() - 1
        end = matching(source.code, open_at)
        rows = []

        def collect(start, stop):
            for kind, *rest in group_children(source.code, start, stop):
                if kind != "group":
                    continue
                s, e = rest
                children = group_children(source.code, s, e)
                if any(c[0] == "text" for c in children):
                    rows.append((s, e))
                else:
                    collect(s, e)

        collect(open_at, end)
        if not rows:
            problems.append((table.file, source.line(open_at), f"table {table.name}: no rows"))
        for s, e in rows:
            columns = split_top(source.code[s + 1 : e - 1])
            for index, runtimes in table.columns.items():
                value = literal(columns[index]) if index < len(columns) else None
                if value is None:
                    problems.append((table.file, source.line(s), f"table {table.name}: column {index} is not an id"))
                elif value:
                    uses.append(Use(table.file, source.line(s), f"table {table.name} column {index}", {r: value for r in runtimes}))
    return uses, problems

SWF_FILES = {"se": "Se_1_5_97_Hooks.cpp", "ae": "Ae_1_6_1170_Hooks.cpp", "ae17": "Ae_1_7_104_Hooks.cpp"}
SWF_ID = re.compile(r"(?<![\w.])([1-9]\d{3,})(?![\w.])")  # decimal; the tables' counts are single digits and offsets hex
SWF_KEY = re.compile(r"\b(?:([sf])\[\s*(\w+)\s*\]|\.(\w+)\s*=)")

def swf_ids(source):
    """(line, id, key) for every id in a SWF hook table; key names the HookIds member that holds it."""
    out = []
    keys = [(m.start(), ("callSites" if m.group(1) == "s" else "functions") + f"[{m.group(2)}]" if m.group(1) else m.group(3))
            for m in SWF_KEY.finditer(source.code)]
    starts = [k[0] for k in keys]
    for m in SWF_ID.finditer(source.code):
        index = bisect.bisect_right(starts, m.start()) - 1
        out.append((source.line(m.start()), int(m.group(1)), keys[index][1] if index >= 0 else None))
    return out

def swf_uses(root):
    """SWF's per-runtime hook ids. The 1.7.104 table copies AE's and replaces some members (i.callSites[...] = ...)."""
    directory = root / SWF_TABLES
    if not directory.is_dir():
        return [], []
    uses, problems = [], []
    sources = {}
    for runtime, name in SWF_FILES.items():
        path = directory / name
        if not path.is_file():
            problems.append((f"{SWF_TABLES}/{name}", 0, "SWF hook table not found"))
            continue
        sources[runtime] = Source(f"{SWF_TABLES}/{name}", path.read_text(encoding="utf-8", errors="replace"))
    for runtime in ("se", "ae"):
        if runtime in sources:
            for line, value, _ in swf_ids(sources[runtime]):
                uses.append(Use(sources[runtime].rel, line, "SWF hook table", {runtime: value}))
    if "ae17" in sources:
        ae17 = sources["ae17"]
        for line, value, _ in swf_ids(ae17):
            uses.append(Use(ae17.rel, line, "SWF hook table", {"ae17": value}))
        if "ae" in sources and "ae_1_6_1170::Ids()" in ae17.code:
            replaced = {f"{m.group(1)}[{m.group(2)}]" if m.group(2) else m.group(1)
                        for m in re.finditer(r"\bi\.(\w+)(?:\[\s*(\w+)\s*\])?\s*=", ae17.code)}
            for line, value, key in swf_ids(sources["ae"]):
                if key not in replaced:
                    uses.append(Use(sources["ae"].rel, line, "SWF hook table (1.7.104 keeps AE's)", {"ae17": value}))
    return uses, problems

def read_sources(root, dirs):
    return [Source(rel, text) for directory in dirs for rel, text in files_of(root, directory)]

def collect(root):
    """(uses, unread) for the source tree at root."""
    sources = read_sources(root, SOURCE_DIRS)
    unread = []
    uses = []
    for source in sources:
        uses += relocation_uses(source, unread)
        uses += offset_uses(source, unread)
    table, problems = table_uses(root, {s.rel: s for s in sources})
    uses += table
    unread += problems
    swf, problems = swf_uses(root)
    uses += swf
    unread += problems
    for use in uses:
        if "ae" in use.ids:
            use.ids["gog"] = GOG_RENAMED.get((use.file, use.ids["ae"]), use.ids["ae"])
    return uses, sorted(set(unread))

def misses(uses, libraries):
    """(use, runtime, id) for each id a loaded library lacks."""
    out = []
    for use in uses:
        for runtime, value in use.ids.items():
            if runtime in libraries and value not in libraries[runtime]:
                out.append((use, runtime, value))
    return out

def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0], formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--source", type=Path, default=REPO, help="the source tree (default: this checkout)")
    parser.add_argument("--library-dir", action="append", help="a directory holding Address Library bins under their standard names")
    for runtime in RUNTIMES:
        parser.add_argument(f"--{runtime}", help=f"{RUNTIME_NAMES[runtime]}'s Address Library bin ({LIBRARY_FILES[runtime]})")
    parser.add_argument("--require", default="", help="runtimes whose library must be found (comma separated: se,ae,ae17,gog)")
    parser.add_argument("--forms-only", action="store_true", help="only check that every id use is in a form this tool reads")
    parser.add_argument("--skip-missing", action="store_true",
                        help="with no library found, check the forms only and say so, instead of failing (the pre-commit hook)")
    parser.add_argument("--list", action="store_true", help="print every id use found")
    args = parser.parse_args(argv)

    root = args.source.resolve()
    uses, unread = collect(root)
    if args.list:
        for use in sorted(uses, key=lambda u: (u.file, u.line)):
            ids = " ".join(f"{r}={use.ids[r]}" for r in RUNTIMES if r in use.ids)
            print(f"{use.file}:{use.line}: {use.form}: {ids}")
    print(f"address_audit: {len(uses)} id uses ({sum(len(u.ids) for u in uses)} runtime lookups) in {root}")
    for file, line, what in unread:
        print(f"{file}:{line}: unread id use: {what}")

    if args.forms_only:
        return 1 if unread else 0

    try:
        paths = find_libraries(args)
    except SystemExit as error:
        print(error, file=sys.stderr)
        return 2
    required = [r for r in args.require.split(",") if r]
    for runtime in required:
        if runtime not in RUNTIMES:
            print(f"address_audit: --require {runtime}: not one of {', '.join(RUNTIMES)}", file=sys.stderr)
            return 2
    absent = [r for r in RUNTIMES if r not in paths]
    if not paths and args.skip_missing and not required:
        print(f"address_audit: no Address Library found ({ENV_LIBRARIES} unset); checked the forms only")
        return 1 if unread else 0
    if not paths or any(r in absent for r in required):
        missing = [r for r in (required or RUNTIMES) if r not in paths]
        print(f"address_audit: no Address Library for {', '.join(RUNTIME_NAMES[r] for r in missing)}. Pass --library-dir (a folder "
              f"holding {', '.join(LIBRARY_FILES[r] for r in missing)}, e.g. an MO2 instance's 'mods/Address Library for SKSE "
              f"Plugins/SKSE/Plugins'), --se/--ae/--ae17/--gog, or set {ENV_LIBRARIES}.", file=sys.stderr)
        return 2
    libraries = {}
    for runtime, path in paths.items():
        version, ids = load_library(path)
        if version != LIBRARY_VERSIONS[runtime]:
            print(f"address_audit: {path} is version {'.'.join(map(str, version))}, not {RUNTIME_NAMES[runtime]}", file=sys.stderr)
            return 2
        libraries[runtime] = ids
        print(f"address_audit: {RUNTIME_NAMES[runtime]}: {path} ({len(ids)} ids)")
    for runtime in absent:
        print(f"address_audit: {RUNTIME_NAMES[runtime]}: no library, not checked")

    found = misses(uses, libraries)
    for use, runtime, value in sorted(found, key=lambda x: (x[0].file, x[0].line, x[1])):
        print(f"{use.file}:{use.line}: {RUNTIME_NAMES[runtime]} has no id {value} ({use.form})")
    print(f"address_audit: {len(found)} missing, {len(unread)} unread")
    return 1 if found or unread else 0

if __name__ == "__main__":
    sys.exit(main())
