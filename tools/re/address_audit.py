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
  - helpers whose integer parameters are named a_se / a_ae / a_ae17 / a_ae1799 (with an optional Fn, Id or ID suffix), or whose
    template parameters are named Se / Ae, and reach an id lookup, called with literal ids or a literal plus the index of an
    enclosing `for (i = A; i < B; ...)` (a_ae1799 and a_ae17 are AE 1.7.104's id; calls with other id arguments are not read);
  - the id tables listed in TABLES (struct arrays whose columns hold ids);
  - bare REL::ID(n), whose runtimes come from BARE_IDS (each is behind a runtime branch the tool cannot read);
  - every id AE looks up is looked up on the GOG build too (CommonLib treats 1.6.1179 as AE before 1.7.99), unless GOG_RENAMED
    names the id the GOG build's library has for it;
  - SceneWriterFramework's per-runtime hook id tables (extern/SceneWriterFramework/src/tables/*_Hooks.cpp). SWF resolves them
    itself and leaves a family off for an id its library lacks (a lost family, not a stop), but a miss is still reported.
An id use the tool cannot read (RelocationID/REL::ID/VariantID with a non-literal argument outside a helper or a listed table, a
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
COMMONLIB = "extern/CommonLibSSE-NG"
SOURCE_SUFFIXES = (".cpp", ".h", ".hpp", ".inl")

AE_BOTH = ("ae", "ae17")

# Bare REL::ID(n) uses: (file, id) -> the runtimes that reach the lookup, read from the branch around it.
BARE_IDS = {
    ("src/EngineFixes/CellFreeDeferFix.cpp", 18437): ("se",),  # ClearDataSE, written only when not IsAE()
    ("src/EngineFixes/ReferencesMapLockFix.cpp", 18243): AE_BOTH,  # inside IsAE()
    ("src/EngineFixes/ReferencesMapLockFix.cpp", 35570): AE_BOTH,  # inside IsAE()
    ("src/EngineFixes/ReferencesMapLockFix.cpp", 35604): AE_BOTH,  # inside IsAE()
    ("src/EngineFixes/ReferencesMapLockFix.cpp", 34710): ("se",),  # the else of IsAE()
    ("src/EngineFixes/ScaleformTargetReleaseFix.cpp", 84469): ("ae17", "gog"),  # Install returns unless IsAtLeastAE1799 or IsGog
    ("src/EngineFixes/TextureDoubleReleaseFix.cpp", 77322): ("ae17", "gog"),  # Install returns unless IsAtLeastAE1799 or IsGog
    ("src/Features/UnifiedWater.cpp", 564236): ("ae17",),  # inside IsAE() && IsAtLeast(1.7.99)
    ("src/Features/ExtendedMaterials/TerrainVTBake.cpp", 564236): ("ae17",),  # inside IsAE() && IsAtLeast(1.7.99)
    ("src/RenderGraph/Native/WaterEffects.cpp", 415082): AE_BOTH,  # IsAE() ? REL::ID : REL::Offset
    ("src/Scheduling/EngineJobs.cpp", 68058): ("se",),  # se ? REL::ID(68058) : 0
    ("src/Simulation/Lane/LaneListWatch.cpp", 41453): AE_BOTH,  # Install returns unless IsAE
    ("src/Simulation/Lane/LaneListWatch.cpp", 20122): AE_BOTH,
    ("src/Simulation/Lane/LaneListWatch.cpp", 19858): AE_BOTH,
    ("src/StallProbe.cpp", 40522): AE_BOTH,  # inside IsAE()
    ("src/Utils/Game.cpp", 15443): AE_BOTH,  # inside IsAE()
    ("src/Utils/Game.cpp", 25746): ("se",),  # the else of IsAE()
}


# AE ids the GOG build's library names otherwise, where the source picks the GOG id itself: (file, AE id) -> GOG id.
GOG_RENAMED = {
    ("src/EngineZones.cpp", 453511): 510977,  # AeCallee: BSWin32SystemUtility::GetSingleton
}


@dataclasses.dataclass(frozen=True)
class Table:
    """An array of structs whose columns hold ids: column index -> the runtimes that look that column up."""

    file: str
    name: str
    columns: dict
    reads: tuple  # the non-literal id expressions that resolve this table's entries


TABLES = (
    Table("src/EngineZones.cpp", "kSites", {0: ("se",), 2: ("se",), 3: AE_BOTH, 5: AE_BOTH}, ("REL::ID(parent)", "REL::ID(callee)")),
    Table("src/Simulation/Lane/LaneListWatch.cpp", "g_releaseSites", {0: AE_BOTH}, ("REL::ID(site.id)",)),  # Install is AE only
    Table("src/Simulation/Lane/LaneTailReads.cpp", "kReadSites", {0: ("se",), 1: AE_BOTH}, ()),
    Table("src/Simulation/Lane/LaneTailReads.cpp", "kStepReadSites", {0: ("se",), 1: AE_BOTH}, ()),
    # Compared with the id Tripwire finds for a caller, not resolved: a miss means the function is never recognised.
    Table("src/EnginePorts/Flush/Flush.cpp", "kDrawFunctions", {0: ("se",), 1: AE_BOTH}, ()),
)

# Non-literal id lookups that are not a helper passing its parameters on and not a table's read: Engine::Offset's resolve.
OTHER_READS = {
    ("src/SceneRenderer/EngineAccess/EngineAccess.h", "REL::ID(a_id)"): "Engine::Offset (read from its initializers)",
}


@dataclasses.dataclass
class Use:
    file: str
    line: int
    form: str
    ids: dict  # runtime -> id; a runtime absent from it does not look the use up


# ---- Address Library files ----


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
    for _ in range(count):
        tag = read("<B")
        low, high = tag & 0xF, tag >> 4
        if low == 0:
            id_ = read("<Q")
        elif low == 1:
            id_ = previous_id + 1
        elif low == 2:
            id_ = previous_id + read("<B")
        elif low == 3:
            id_ = previous_id - read("<B")
        elif low == 4:
            id_ = previous_id + read("<H")
        elif low == 5:
            id_ = previous_id - read("<H")
        elif low == 6:
            id_ = read("<H")
        elif low == 7:
            id_ = read("<I")
        else:
            raise ValueError(f"{path}: bad id encoding {low}")
        base = previous_offset // pointer_size if high & 8 else previous_offset
        kind = high & 7
        if kind == 0:
            offset = read("<Q")
        elif kind == 1:
            offset = base + 1
        elif kind == 2:
            offset = base + read("<B")
        elif kind == 3:
            offset = base - read("<B")
        elif kind == 4:
            offset = base + read("<H")
        elif kind == 5:
            offset = base - read("<H")
        elif kind == 6:
            offset = read("<H")
        else:
            offset = read("<I")
        if high & 8:
            offset *= pointer_size
        ids[id_] = offset
        previous_id, previous_offset = id_, offset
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
    dirs = list(args.library_dir or [])
    dirs += [d for d in os.environ.get(ENV_LIBRARIES, "").split(os.pathsep) if d]
    for directory in dirs:
        for runtime in RUNTIMES:
            candidate = Path(directory) / LIBRARY_FILES[runtime]
            if runtime not in found and candidate.is_file():
                found[runtime] = candidate
    return found


# ---- source text ----


def strip_code(text):
    """The text with comments and string and character literals blanked (newlines kept, so offsets and lines still match)."""
    out = list(text)
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        if c == "/" and i + 1 < n and text[i + 1] == "/":
            while i < n and text[i] != "\n":
                out[i] = " "
                i += 1
        elif c == "/" and i + 1 < n and text[i + 1] == "*":
            end = text.find("*/", i + 2)
            end = n if end < 0 else end + 2
            for j in range(i, end):
                if text[j] != "\n":
                    out[j] = " "
            i = end
        elif c == "R" and text.startswith('R"', i) and (i == 0 or not (text[i - 1].isalnum() or text[i - 1] == "_")):
            open_paren = text.find("(", i + 2)
            delimiter = text[i + 2 : open_paren]
            end = text.find(")" + delimiter + '"', open_paren)
            end = n if end < 0 else end + len(delimiter) + 2
            for j in range(i, end):
                if text[j] != "\n":
                    out[j] = " "
            i = end
        elif c in "\"'":
            if c == "'" and i > 0 and text[i - 1].isalnum():  # a digit separator (1'000)
                i += 1
                continue
            j = i + 1
            while j < n and text[j] != c and text[j] != "\n":
                j += 2 if text[j] == "\\" else 1
            for k in range(i, min(j + 1, n)):
                out[k] = " "
            i = j + 1
        else:
            i += 1
    return "".join(out)


class Source:
    def __init__(self, root, path):
        self.path = path
        self.rel = path.relative_to(root).as_posix()
        self.raw = path.read_text(encoding="utf-8", errors="replace")
        self.code = strip_code(self.raw)
        self.starts = [0] + [m.end() for m in re.finditer("\n", self.raw)]

    def line(self, offset):
        return bisect.bisect_right(self.starts, offset)


def matching(code, open_at):
    """The index just past the bracket closing the one at open_at."""
    pairs = {"(": ")", "{": "}", "[": "]", "<": ">"}
    opener = code[open_at]
    closer = pairs[opener]
    depth = 0
    for i in range(open_at, len(code)):
        if code[i] == opener:
            depth += 1
        elif code[i] == closer:
            depth -= 1
            if depth == 0:
                return i + 1
    return len(code)


def split_top(text):
    """text split at the commas outside any brackets."""
    parts, depth, start = [], 0, 0
    for i, c in enumerate(text):
        if c in "({[":
            depth += 1
        elif c in ")}]":
            depth -= 1
        elif c == "," and depth == 0:
            parts.append(text[start:i])
            start = i + 1
    parts.append(text[start:])
    return [p.strip() for p in parts]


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
    if m:
        parts = split_top(m.group(1))
        if len(parts) == 3:
            return literal(parts[2])
    return None


# ---- forms ----

# A call, a temporary or a named object: RelocationID(se, ae), RelocationID{ se, ae }, RelocationID name(se, ae).
CALL_FORMS = re.compile(r"\b(?:REL::)?(RelocationID|VariantID|RELOCATION_ID)(?:\s+\w+)?\s*[({]")
BARE_ID = re.compile(r"\bREL::ID(?:\s+\w+)?\s*[({]")


def relocation_uses(source, unread, helper_params):
    """REL::RelocationID / RELOCATION_ID / REL::VariantID and bare REL::ID calls."""
    uses = []
    code = source.code
    for m in CALL_FORMS.finditer(code):
        open_at = m.end() - 1
        end = matching(code, open_at)
        args = split_top(code[open_at + 1 : end - 1])
        expression = " ".join(code[m.start() : end].split())
        if len(args) < 2 or not args[0]:
            continue  # a declaration (RelocationID a_id) or a default construction
        se, ae = id_value(args[0]), id_value(args[1])
        if se is None or ae is None:
            if not passes_parameters(args[:2], helper_params) and not acknowledged(source.rel, expression):
                unread.append((source.rel, source.line(m.start()), expression))
            continue
        ids = {}
        if se:
            ids["se"] = se
        if ae:
            ids["ae"] = ids["ae17"] = ae
        uses.append(Use(source.rel, source.line(m.start()), m.group(1), ids))
    for m in BARE_ID.finditer(code):
        open_at = m.end() - 1
        end = matching(code, open_at)
        args = split_top(code[open_at + 1 : end - 1])
        expression = " ".join(code[m.start() : end].split())
        value = literal(args[0]) if len(args) == 1 else None
        if value is None:
            if not passes_parameters(args, helper_params) and not acknowledged(source.rel, expression):
                unread.append((source.rel, source.line(m.start()), expression))
            continue
        runtimes = BARE_IDS.get((source.rel, value))
        if runtimes is None:
            unread.append((source.rel, source.line(m.start()), expression + "  (a bare id: add its runtimes to BARE_IDS)"))
            continue
        uses.append(Use(source.rel, source.line(m.start()), "REL::ID", {r: value for r in runtimes}))
    return uses


def acknowledged(rel, expression):
    if (rel, expression) in OTHER_READS:
        return True
    return any(t.file == rel and expression in t.reads for t in TABLES)


def passes_parameters(args, helper_params):
    """Whether every argument is a helper's id parameter (the helper's callers are read instead)."""
    return bool(args) and all(a in helper_params for a in args)


OFFSET_TYPE = re.compile(r"\bOffset\b")
OFFSET_DECLARATOR = re.compile(r"\s*>?\s*(?:,\s*\d+\s*>)?\s*(?:\w+)?\s*(?:\[\s*\d*\s*\])?\s*=?\s*\{")


def group_children(code, start, end):
    """The children of the brace group code[start:end] (start at '{'): ('group', s, e) or ('text', str)."""
    children, i, text_start = [], start + 1, start + 1
    inner_end = end - 1
    while i < inner_end:
        c = code[i]
        if c == "{":
            j = matching(code, i)
            if code[text_start:i].strip(" \t\r\n,"):
                children.append(("text", code[text_start:i].strip(" \t\r\n,")))
            children.append(("group", i, j))
            i = text_start = j
        else:
            i += 1
    if code[text_start:inner_end].strip(" \t\r\n,"):
        children.append(("text", code[text_start:inner_end].strip(" \t\r\n,")))
    return children


CONSTANT = re.compile(r"\bconstexpr\b[^;{}()]*;")
CONSTANT_VALUE = re.compile(r"(\w+)\s*=\s*([^,;]+)")


def constants(code):
    """The file's integer constexpr constants (name -> value), for ids written by name."""
    out = {}
    for statement in CONSTANT.finditer(code):
        for m in CONSTANT_VALUE.finditer(statement.group(0)):
            value = literal(m.group(2))
            if value is not None:
                out[m.group(1)] = value
    return out


def offset_groups(code, start, end, named, out):
    """The Engine::Offset initializers inside a brace group: groups of one to three {id[, at]} groups. A slot whose id is neither a
    literal nor one of the file's constants gives None."""
    children = group_children(code, start, end)
    groups = [c for c in children if c[0] == "group"]
    texts = [c for c in children if c[0] == "text"]
    if groups and not texts and len(groups) <= 3:
        slots = []
        for _, s, e in groups:
            inner = code[s + 1 : e - 1].strip()
            parts = [p for p in split_top(inner) if p] if inner else []
            if "{" in inner or len(parts) > 2:
                slots = None
                break
            if not parts:
                slots.append(0)
                continue
            value = literal(parts[0])
            slots.append(value if value is not None else named.get(parts[0]))
        if slots is not None:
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
            ids = {}
            if se:
                ids["se"] = se
            if ae:
                ids["ae"] = ae
            if ae17 or ae:
                ids["ae17"] = ae17 or ae
            if ids:
                uses.append(Use(source.rel, source.line(at), "Engine::Offset", ids))
    return uses


# Helpers: function parameters or template parameters naming a runtime's id.
PARAM_RUNTIME = re.compile(r"^(?:a_)?(se|ae|ae17|ae1799)(?:Fn|Id|ID)?$", re.I)
INTEGER_TYPE = re.compile(r"\b(?:std::)?(?:u?int(?:64|32)_t|int|unsigned|std::size_t|size_t|long)\b")
FUNCTION_HEAD = re.compile(r"\b(?P<name>\w+)\s*\((?P<params>[^()]*)\)\s*(?:const\s*)?(?:noexcept\s*)?\{")
TEMPLATE_HEAD = re.compile(r"\btemplate\s*<(?P<tparams>[^<>]*)>[^;{(]*?\b(?P<name>\w+)\s*\(")


@dataclasses.dataclass
class Helper:
    name: str
    file: str
    header: bool
    template: bool  # ids are template arguments
    count: int  # parameters
    required: int  # parameters without a default
    positions: dict  # parameter index -> runtimes


def parameter_runtimes(names):
    """Parameter index -> runtimes, for the parameters that name an id."""
    kinds = {}
    for index, name in enumerate(names):
        m = PARAM_RUNTIME.match(name or "")
        if m:
            kinds[index] = m.group(1).lower()
    has_ae17 = any(k in ("ae17", "ae1799") for k in kinds.values())
    out = {}
    for index, kind in kinds.items():
        if kind == "se":
            out[index] = ("se",)
        elif kind == "ae":
            out[index] = ("ae",) if has_ae17 else AE_BOTH
        else:
            out[index] = ("ae17",)
    return out


def split_parameter(text):
    """(type, name, has default) of a parameter declaration."""
    default = "=" in text
    head = text.split("=")[0].strip()
    m = re.match(r"^(.*?)(\w+)\s*$", head, re.S)
    return (m.group(1).strip(), m.group(2), default) if m else (head, None, default)


def candidate_helpers(source):
    """(name, template, parameters, positions, body) for every function or function template with id-named integer parameters."""
    code = source.code
    out = []
    for m in TEMPLATE_HEAD.finditer(code):
        parts = [split_parameter(p) for p in split_top(m.group("tparams"))]
        positions = {i: r for i, r in parameter_runtimes([n for _, n, _ in parts]).items() if INTEGER_TYPE.search(parts[i][0])}
        if not positions:
            continue
        close = matching(code, m.end() - 1)
        body = re.compile(r"[^;{]*\{").match(code, close)
        if body:
            out.append((m.group("name"), True, parts, positions, code[body.end() - 1 : matching(code, body.end() - 1)]))
    for m in FUNCTION_HEAD.finditer(code):
        if m.group("name") in ("if", "for", "while", "switch", "catch", "return"):
            continue
        parts = [split_parameter(p) for p in split_top(m.group("params"))] if m.group("params").strip() else []
        positions = {i: r for i, r in parameter_runtimes([n for _, n, _ in parts]).items() if INTEGER_TYPE.search(parts[i][0])}
        if positions:
            out.append((m.group("name"), False, parts, positions, code[m.end() - 1 : matching(code, m.end() - 1)]))
    return out


LOOKUPS = ("RelocationID", "RELOCATION_ID", "VariantID", "REL::ID", "ResolveID")


def find_helpers(sources):
    """The helpers: functions whose id-named parameters reach an id lookup (directly or through another helper)."""
    candidates = [(source, c) for source in sources for c in candidate_helpers(source)]
    lookups = set(LOOKUPS)
    helpers, params, accepted = [], set(), set()
    changed = True
    while changed:
        changed = False
        call = re.compile(r"(?:" + "|".join(re.escape(n) for n in sorted(lookups, key=len, reverse=True)) + r")\s*(?:<[^<>;]*>)?\s*\(([^;]*?)\)")
        for index, (source, (name, template, parts, positions, body)) in enumerate(candidates):
            if index in accepted:
                continue
            names = {parts[i][1] for i in positions}
            if not any(names & set(re.findall(r"\w+", m.group(1))) for m in call.finditer(body)):
                continue
            accepted.add(index)
            changed = True
            lookups.add(name)
            header = source.rel.endswith((".h", ".hpp", ".inl"))
            helpers.append(Helper(name, source.rel, header, template, len(parts), sum(1 for p in parts if not p[2]), positions))
            params.update(names)
    return helpers, params


def helper_uses(sources, helpers, unread):
    """Calls of the helpers with literal ids (or a literal plus a bounded loop index). A helper declared in a .cpp is only called in
    that file."""
    by_name = {}
    for helper in helpers:
        by_name.setdefault(helper.name, []).append(helper)
    if not by_name:
        return []
    call = re.compile(r"\b(" + "|".join(map(re.escape, by_name)) + r")\b\s*(<)?")
    uses = []
    for source in sources:
        code = source.code
        for m in call.finditer(code):
            template_args = None
            after = m.end()
            if m.group(2):
                close = matching(code, m.end() - 1)
                template_args = split_top(code[m.end() : close - 1])
                after = close
            paren = re.compile(r"\s*\(").match(code, after)
            if not paren:
                continue
            open_at = paren.end() - 1
            end = matching(code, open_at)
            inner = code[open_at + 1 : end - 1]
            args = split_top(inner) if inner.strip() else []
            for helper in by_name[m.group(1)]:
                if not helper.header and helper.file != source.rel:
                    continue
                values = template_args if helper.template else args
                if values is None or not (helper.required <= len(values) <= helper.count):
                    continue
                ids = {}
                for index, runtimes in helper.positions.items():
                    if index >= len(values):
                        continue
                    found = id_values(values[index], code, m.start())
                    if found is None:
                        ids = None
                        break
                    if found == "unread":
                        unread.append((source.rel, source.line(m.start()), f"{m.group(1)}({inner.strip()}): an id over a loop this tool cannot bound"))
                        ids = None
                        break
                    for runtime in runtimes:
                        ids[runtime] = [v for v in found if v]
                if ids:
                    for k in range(max(len(v) for v in ids.values())):
                        uses.append(Use(source.rel, source.line(m.start()), f"{m.group(1)}() helper",
                                        {r: v[k] for r, v in ids.items() if k < len(v)}))
                    break
    return uses


LOOP_ID = re.compile(r"^(\d+)\s*\+\s*(\w+)$")


def id_values(text, code, at):
    """The ids an argument names: [a literal], or base + i over the enclosing `for (... i = A; i < B; ...)`; None for anything
    else, and "unread" for base + i without such a loop."""
    value = literal(text)
    if value is not None:
        return [value]
    m = LOOP_ID.match(text.strip())
    if not m:
        return None
    base, var = int(m.group(1)), m.group(2)
    loops = list(re.finditer(r"\bfor\s*\(\s*[\w:]+\s+" + var + r"\s*=\s*(\d+)\s*;\s*" + var + r"\s*<\s*(\d+)\s*;", code[max(0, at - 1000) : at]))
    if not loops:
        return "unread"
    first, stop = int(loops[-1].group(1)), int(loops[-1].group(2))
    return [base + k for k in range(first, stop)]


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
        sources[runtime] = Source(root, path)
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


# ---- the audit ----


def read_sources(root, dirs):
    sources = []
    for directory in dirs:
        base = root / directory
        if not base.is_dir():
            continue
        for path in sorted(base.rglob("*")):
            if path.suffix in SOURCE_SUFFIXES and path.is_file():
                sources.append(Source(root, path))
    return sources


def collect(root, commonlib=False):
    """(uses, unread) for the source tree at root."""
    sources = read_sources(root, SOURCE_DIRS)
    helpers, helper_params = find_helpers(sources)
    unread = []
    uses = []
    for source in sources:
        uses += relocation_uses(source, unread, helper_params)
        uses += offset_uses(source, unread)
    uses += helper_uses(sources, helpers, unread)
    table, problems = table_uses(root, {s.rel: s for s in sources})
    uses += table
    unread += problems
    swf, problems = swf_uses(root)
    uses += swf
    unread += problems
    for use in uses:
        if "ae" in use.ids:
            use.ids["gog"] = GOG_RENAMED.get((use.file, use.ids["ae"]), use.ids["ae"])
    commonlib_uses = []
    if commonlib:
        for source in read_sources(root, (f"{COMMONLIB}/include", f"{COMMONLIB}/src")):
            commonlib_uses += relocation_uses(source, [], set())
    return uses, sorted(set(unread)), commonlib_uses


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
    parser.add_argument("--commonlib", action="store_true", help="also report CommonLib's own ids (information only: most are never called)")
    args = parser.parse_args(argv)

    root = args.source.resolve()
    uses, unread, commonlib_uses = collect(root, args.commonlib)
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
    if args.commonlib:
        lib_misses = misses(commonlib_uses, libraries)
        print(f"address_audit: CommonLib (information only): {len(commonlib_uses)} id uses, {len(lib_misses)} lookups missing")
        for use, runtime, value in sorted(lib_misses, key=lambda x: (x[0].file, x[0].line, x[1])):
            print(f"  {use.file}:{use.line}: {RUNTIME_NAMES[runtime]} has no id {value}")
    print(f"address_audit: {len(found)} missing, {len(unread)} unread")
    return 1 if found or unread else 0


if __name__ == "__main__":
    sys.exit(main())
