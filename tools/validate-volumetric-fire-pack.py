#!/usr/bin/env python3
"""Check a Volumetric Fire pack before publishing it (docs/volumetric-fire/packs.md).

    python tools/validate-volumetric-fire-pack.py <Data folder, or a pack's Shaders/VolumetricFire>

Given a Data folder, every pack (Packs/<Pack>/manifest.json), the default pack and the *_VFIRE.ini / *_VFIRE.json
drop-ins are checked together, and the merge is reported: per key, the row that wins, the rows it beats and the
patches on it.

    python tools/validate-volumetric-fire-pack.py <pack>\\Shaders\\VolumetricFire

Reports what the game would log and skip: kinds that will not load, missing or wrong frames, table rows that are skipped,
values the reader clamps, and Detection.ini values that are not numbers. Exit code 1 when anything would be skipped,
0 when the pack loads whole (warnings only). Standard library only.
"""

import configparser
import json
import math
import struct
import sys
from pathlib import Path

TABLE_FORMAT = 1
errors, warnings = [], []


def err(msg):
    errors.append(msg)


def warn(msg):
    warnings.append(msg)


def num(v):
    return isinstance(v, (int, float)) and not isinstance(v, bool) and math.isfinite(v)


def jbool(obj, key, default):
    """the game's GetBool: a JSON true / false, anything else (a string, a number) is the default"""
    v = obj.get(key) if isinstance(obj, dict) else None
    return v if isinstance(v, bool) else default


def nums(obj, key, n):
    v = obj.get(key) if isinstance(obj, dict) else None
    return isinstance(v, list) and len(v) >= n and all(num(x) for x in v[:n])


def dds_info(path):
    """(is 3D, fourcc or dxgi format, width, height, depth, mips) of a DDS file, or None."""
    try:
        with path.open("rb") as f:
            data = f.read(148)
    except OSError:
        return None
    if len(data) < 128 or data[:4] != b"DDS ":
        return None
    height, width = struct.unpack_from("<II", data, 12)
    depth, mips = struct.unpack_from("<II", data, 24)
    fourcc = data[84:88]
    caps2 = struct.unpack_from("<I", data, 112)[0]
    fmt = fourcc.decode("latin-1")
    is3d = bool(caps2 & 0x200000)
    if fourcc == b"DX10" and len(data) >= 148:
        dxgi, dim = struct.unpack_from("<II", data, 128)
        fmt = f"DXGI {dxgi}"
        is3d = dim == 4
    return is3d, fmt, width, height, depth, mips


def check_kind(d):
    name = d.name
    jp = d / f"{name}.json"
    if not jp.exists():
        return None
    try:
        j = json.loads(jp.read_text(encoding="utf-8-sig"))
    except Exception as e:  # noqa: BLE001 - any parse failure is the pack's
        err(f"kind {name}: {jp.name} is not valid JSON ({e}): skipped")
        return None
    if not isinstance(j, dict):
        err(f"kind {name}: {jp.name} is not a JSON object: skipped")
        return None
    look = j.get("look", {})
    if not isinstance(look, dict):
        warn(f"kind {name}: look is not an object: the defaults used")
        look = {}
    if j.get("translated") is True:
        for k in ("Emission", "Absorb", "CoolAbsorb", "Taper", "SecondLayer"):
            if k in look and not num(look[k]):
                warn(f"kind {name}: look.{k} is not a number: default used")
        if num(look.get("Taper")) and not 0 <= look["Taper"] <= 0.9:
            warn(f"kind {name}: look.Taper {look['Taper']} clamped to 0..0.9")
        return ("translated", name)
    if j.get("format") != 2:
        err(f"kind {name}: format {j.get('format', 1)} is not supported (2 = BC1 frames, blended): skipped")
        return None
    frames = j.get("frames")
    if not isinstance(frames, int) or frames <= 0:
        err(f"kind {name}: 'frames' must be a positive integer: skipped")
        return None
    if frames > 4096:
        warn(f"kind {name}: frames {frames} clamped to 4096")
        frames = 4096
    for k in ("fps", "refFlameRadius", "refFlameHeight", "refWidth", "flameBase", "flameTop", "flamePeak", "densityPeak", "voxelCm", "anchorDrop"):
        if k in j and not num(j[k]):
            warn(f"kind {name}: {k} is not a number: default used")
    for k in ("sizeUnits", "originUnits", "resolution"):
        if k in j and not nums(j, k, 3):
            warn(f"kind {name}: {k} is not three numbers: default used")
    if num(j.get("fps")) and not 1 <= j["fps"] <= 240:
        warn(f"kind {name}: fps {j['fps']} clamped to 1..240")
    for k, hi in (("ShadowSteps", 8), ("ScatterMip", 8), ("SharpMip", 8)):
        if num(look.get(k)) and not 0 <= look[k] <= hi:
            warn(f"kind {name}: look.{k} {look[k]} clamped to 0..{hi}")
    grad = look.get("Gradient", [])
    if not isinstance(grad, list) or any(not (isinstance(g, list) and len(g) == 4 and all(num(x) for x in g)) for g in grad):
        warn(f"kind {name}: look.Gradient has stops that are not [t, r, g, b] numbers: those stops are skipped")
    elif len(grad) > 16:
        warn(f"kind {name}: look.Gradient has {len(grad)} stops: the first 16 are used")
    first = None
    for i in range(frames):
        fp = d / f"frame_{i:03d}.dds"
        if not fp.exists():
            err(f"kind {name}: {fp.name} missing: the kind will not load")
            break
        info = dds_info(fp)
        if not info or not info[0]:
            err(f"kind {name}: {fp.name} is not a 3D DDS texture: the kind will not load")
            break
        if first is None:
            first = info
            if info[1] not in ("DXT1", "DXGI 71", "DXGI 72"):
                warn(f"kind {name}: frames are {info[1]}, not BC1: they load, at more video memory")
            if nums(j, "resolution", 3) and list(j["resolution"]) != [info[2], info[3], info[4]]:
                warn(f"kind {name}: resolution {j['resolution']} but frame_000 is {info[2]} x {info[3]} x {info[4]}")
            if info[5] <= 1:
                warn(f"kind {name}: frames have no mips: far fires alias and cost more")
        elif info[2:5] != first[2:5]:
            err(f"kind {name}: {fp.name} is {info[2]} x {info[3]} x {info[4]}, frame_000 {first[2]} x {first[3]} x {first[4]}")
            break
    for flag, prefix in (("aux", "aux"), ("colour", "colour")):
        if jbool(j, flag, jbool(j, "color", False) if flag == "colour" else False):
            have = [i for i in range(frames) if (d / f"{prefix}_{i:03d}.dds").exists()]
            if 0 not in have:  # the game checks frame 0 when the kinds are read
                warn(f"kind {name}: '{flag}' declared but no {prefix}_000.dds: drawn without it")
            elif len(have) < frames:
                err(f"kind {name}: {len(have)} of {frames} {prefix}_###.dds: the {flag} channel is dropped (the kind draws without it)")
            else:
                for i in have:
                    info = dds_info(d / f"{prefix}_{i:03d}.dds")
                    if not info or not info[0]:
                        err(f"kind {name}: {prefix}_{i:03d}.dds is not a 3D DDS texture: the {flag} channel is dropped (the kind draws without it)")
                        break
    if jbool(j, "aux", False) and not num(j.get("velocityMax")):
        warn(f"kind {name}: aux without velocityMax: the velocity is not used (fuel only)")
    colour = str(look.get("Colour", look.get("Color", "gradient"))).lower()
    if colour not in ("gradient", "blackbody"):
        warn(f"kind {name}: look.Colour {colour!r} unknown (gradient or blackbody): gradient")
    for k, lo, hi in (("Turbulence", 0, 16), ("TurbulenceScale", 1, 128), ("Softness", 0, 1), ("FlowPeriod", 0.1, 20), ("FuelGlow", 0, 16), ("ColourMix", 0, 1)):
        if k in look and (not num(look[k]) or not lo <= look[k] <= hi):
            warn(f"kind {name}: look.{k} {look[k]!r} outside {lo}..{hi}: clamped (or the default)")
    return ("baked", name)



def load_json(path, what):
    """a JSON object, duplicate keys reported (the game keeps the last one)"""
    def pairs(items):
        seen = {}
        for k, v in items:
            if k in seen:
                warn(f"{what}: key {k!r} appears twice: the second one is used")
            seen[k] = v
        return seen
    try:
        j = json.loads(path.read_text(encoding="utf-8-sig"), object_pairs_hook=pairs)
    except Exception as e:  # noqa: BLE001
        err(f"{what} is not valid JSON ({e}): ignored")
        return None
    if not isinstance(j, dict):
        err(f"{what}: the top is not an object: ignored")
        return None
    return j


def check_row(row, where, kinds, patch_default=False, anchor_default="table"):
    """False = the game skips the row; the defaults are the table's (a drop-in's rows patch unless they say not to)"""
    if not isinstance(row, dict):
        err(f"{where}: a row is not an object: skipped")
        return False
    if "signature" in row:
        s = row["signature"]
        try:
            ok = isinstance(s, str) and len(s) > 0 and int(s, 16) >= 0
        except ValueError:
            ok = False
        if not ok:
            err(f"{where}: signature {s!r} is not hex digits: row skipped")
            return False
    patch = jbool(row, "patch", patch_default)
    fire = str(row.get("fire", "translated")).lower()
    if fire not in ("translated", "defaultfire"):
        warn(f"{where}: fire {row.get('fire')!r} unknown (translated or defaultfire): translated")
    kind = row.get("kind")
    if kind is not None and (not isinstance(kind, str) or kind.lower() not in {k.lower() for _, k in kinds}):
        warn(f"{where}: kind {kind!r} is not installed (in any pack checked): the first fitting kind is used")
    if "gain" in row and not (num(row["gain"]) and 0 <= row["gain"] <= 8):
        warn(f"{where}: gain {row['gain']!r} is not a number in 0..8: clamped / 1 used")
    if "cells" in row and not (isinstance(row["cells"], list) and all(isinstance(c, str) and c for c in row["cells"])):
        warn(f"{where}: cells is not a list of editor IDs: anywhere")
    if "blend" in row and not (num(row["blend"]) and 0 <= row["blend"] <= 2):
        warn(f"{where}: blend {row['blend']!r} is not a number in 0..2: clamped / the pack's default")
    anchor = row.get("anchor")
    if anchor is not None and str(anchor).lower() not in ("table", "fuel"):
        warn(f"{where}: anchor {anchor!r} unknown (table or fuel): the pack's default")
        anchor = None
    if anchor is None:
        anchor = anchor_default
    if "fuelNames" in row and not (isinstance(row["fuelNames"], list) and all(isinstance(n, str) and n for n in row["fuelNames"])):
        warn(f"{where}: fuelNames is not a list of names: Detection.ini FuelNames used")
    vols = row.get("volumes", [])
    if not isinstance(vols, list):
        warn(f"{where}: volumes is not a list: none")
        vols = []
    if len(vols) > 12:
        warn(f"{where}: {len(vols)} volumes: more than 12 copies of one fire cost a lot")
    for i, v in enumerate(vols):
        if not nums(v, "size", 3) or v["size"][2] <= 0 or min(v["size"][:2]) < 0 or max(v["size"][:3]) > 2048:
            err(f"{where}: volume {i}: size must be [w, d, h] with w, d >= 0, 0 < h and each <= 2048: skipped")
        for k in ("offset",):
            if isinstance(v, dict) and k in v and not nums(v, k, 3):
                warn(f"{where}: volume {i}: {k} is not three numbers: [0, 0, 0]")
            elif isinstance(v, dict) and k in v and any(abs(x) >= 100000 for x in v[k][:3]):
                err(f"{where}: volume {i}: {k} {v[k]} is 100000 or more units out: skipped")
        for k in ("yaw", "gain", "phase"):
            if isinstance(v, dict) and k in v and not num(v[k]):
                warn(f"{where}: volume {i}: {k} is not a number: default used")
    if not patch and not vols and not row.get("measure") and not row.get("suppress") and str(anchor).lower() != "fuel":
        warn(f"{where}: no volumes, not measure, not suppress: draws nothing")
    look = row.get("look")
    if look is not None:
        layers = [("look", look)] + ([("look.second", look["second"])] if isinstance(look, dict) and "second" in look else [])
        for name, layer in layers:
            if not isinstance(layer, dict) or not isinstance(layer.get("tex"), str) or not isinstance(layer.get("pal"), str):
                warn(f"{where}: {name} needs tex and pal (strings): not used")
                continue
            for k, n in (("u", 2), ("v", 2), ("alpha", 4), ("red", 4), ("base", 4)):
                if k in layer and not nums(layer, k, n):
                    warn(f"{where}: {name}.{k} is not {n} numbers: default used")
            if num(layer.get("aspect")) and not 0.2 <= layer["aspect"] <= 3:
                warn(f"{where}: {name}.aspect {layer['aspect']} clamped to 0.2..3")
            if num(layer.get("period")) and abs(layer["period"]) < 0.05:
                warn(f"{where}: {name}.period {layer['period']} too short: 4.267 used")
        if fire == "translated" and not any(t == "translated" for t, _ in kinds):
            warn(f"{where}: a translated look, but no translated kind installed")
    return True


def form_key(key):
    plugin, _, fid = key.partition("|")
    try:
        value = int(fid, 16)
    except ValueError:
        return None
    if not plugin or "." not in plugin:
        return None
    return f"{plugin.lower()}|{value & 0xFFFFFF:06x}"


# every row read, for the merge report: (section, key) -> [(priority, pack, patch, source)]
merged = {}


def check_table(j, source, pack, priority, patch, anchor, kinds):
    fmt = j.get("format", 1)
    if not isinstance(fmt, int) or fmt > TABLE_FORMAT:
        warn(f"{source}: format {fmt!r} is newer than this validator reads ({TABLE_FORMAT})")
    rows = 0

    def add(section, key, row, where):
        nonlocal rows
        if not check_row(row, f"{source} {where}", kinds, patch, anchor):
            return
        rows += 1
        is_patch = jbool(row, "patch", patch)
        if str(row.get("anchor", anchor)).lower() == "fuel" and not row.get("volumes") and not is_patch:
            warn(f"{source} {where}: anchor fuel with no volumes: the core flame is sized from the logs, and a mesh with no log draws nothing")
        merged.setdefault((section, key), []).append((priority, pack, is_patch, source))

    def section_items(section):
        if section not in j:
            return []
        value = j[section]
        if not isinstance(value, dict):
            err(f"{source}: {section} is not an object: skipped")
            return []
        return value.items()

    for model, r in section_items("meshes"):
        if "/" in model and "\\" in model:
            warn(f"{source} mesh '{model}': mixes / and \\ (both work)")
        if model.lower().startswith("meshes"):
            warn(f"{source} mesh '{model}': paths are relative to meshes\\ (as the base form names them)")
        for row in r if isinstance(r, list) else [r]:
            sig = row.get("signature", "*") if isinstance(row, dict) else "*"
            add("mesh", f"{model.lower().replace('/', chr(92))}|{str(sig).lower()}", row, f"mesh '{model}'")
    for section in ("references", "bases"):
        for key, r in section_items(section):
            fk = form_key(key)
            if not fk:
                err(f"{source} {section} '{key}': not 'Plugin.esp|formid': skipped")
                continue
            add(section, fk, r, f"{section[:-1]} '{key}'")
    for section in ("keywords", "editorids"):
        for key, r in section_items(section):
            add(section, key.lower(), r, f"{section[:-1]} '{key}'")
    for k in j:
        if k not in ("format", "meshes", "references", "bases", "keywords", "editorids", "name", "priority", "patch", "comment", "note"):
            warn(f"{source}: top-level key {k!r} is not read")
    return rows


INI_TYPES = {"mesh": "meshes", "ref": "references", "base": "bases", "keyword": "keywords", "editorid": "editorids"}


def ini_dropin(path):
    """a _VFIRE.ini as (name, priority, patch, table)"""
    general, rows, section = {}, {s: {} for s in INI_TYPES.values()}, None
    seen = set()
    for n, line in enumerate(path.read_text(encoding="utf-8-sig").splitlines(), 1):
        line = line.strip()
        if not line or line[0] in ";#":
            continue
        if line.startswith("[") and line.endswith("]"):
            section = line[1:-1].strip().lower()
            continue
        key, eq, value = line.partition("=")
        key, value = key.strip(), value.strip()
        if not eq:
            err(f"{path.name} line {n}: no '=': skipped")
            continue
        if section == "general":
            general[key.lower()] = value
            continue
        if section != "rows":
            warn(f"{path.name} line {n}: outside [General] / [Rows]: not read")
            continue
        kind, colon, target = key.partition(":")
        if kind.lower() not in INI_TYPES or not target:
            err(f"{path.name} line {n}: '{key}' is not '<mesh|ref|base|keyword|editorid>:<key>': skipped")
            continue
        if key.lower() in seen:
            warn(f"{path.name} line {n}: '{key}' appears again: the game reads the first row for a key, this one is ignored")
            continue
        seen.add(key.lower())
        row, ok = {}, True
        for item in (x.strip() for x in value.split(",")):
            if not item:
                continue
            name, _, v = item.partition(":")
            name = name.strip().lower()
            if name in ("suppress", "measure"):
                row[name] = v.strip().lower() in ("", "true")
            elif name in ("fire", "kind"):
                row[name] = v.strip()
            elif name == "gain":
                try:
                    row["gain"] = float(v)
                except ValueError:
                    ok = False
            elif name == "cells":
                row["cells"] = [c for c in v.split(";") if c]
            else:
                ok = False
        if not ok:
            err(f"{path.name} line {n}: '{value}' is not 'fire:..., kind:..., gain:..., suppress, measure, cells:A;B': skipped")
            continue
        rows[INI_TYPES[kind.lower()]][target] = row
    try:
        priority = int(general.get("priority", "1000"))
    except ValueError:
        warn(f"{path.name}: [General] Priority {general.get('priority')!r} is not a whole number: 1000")
        priority = 1000
    patch = general.get("patch", "true").lower() not in ("false", "0", "no")
    return general.get("name", path.name[: path.name.lower().rfind("_vfire")]), priority, patch, rows


def check_detection(path):
    ini = configparser.ConfigParser(inline_comment_prefixes=None, strict=False, interpolation=None)
    ini.optionxform = str
    try:
        ini.read(path, encoding="utf-8-sig")
    except configparser.Error as e:
        err(f"Detection.ini unreadable ({e}): built-in detection used")
        return
    numbers = {"Detection": ("MinFlameHeight", "TileRatio", "MaxTiles", "CoverOverlap"), "Kinds": ("HearthRatio", "SmallHeightPerRadius")}
    for section, keys in numbers.items():
        for k in keys:
            if ini.has_option(section, k):
                try:
                    float(ini.get(section, k))
                except ValueError:
                    err(f"Detection.ini [{section}] {k} = {ini.get(section, k)!r} is not a number (a comment after a value is part of it)")
    if ini.has_section("Overrides"):
        for k, v in ini.items("Overrides"):
            for part in v.split(",")[:2]:
                try:
                    float(part)
                except ValueError:
                    warn(f"Detection.ini [Overrides] {k} = {v!r}: {part.strip()!r} is not a number: 1 used")


def main():
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    arg = Path(sys.argv[1])
    data = None  # the Data folder (drop-ins), when given
    root = arg
    if (arg / "Shaders" / "VolumetricFire").is_dir():
        data, root = arg, arg / "Shaders" / "VolumetricFire"
    elif arg.name.lower() == "volumetricfire" and arg.parent.name.lower() == "shaders":
        data = arg.parent.parent
    if not root.is_dir():
        print(f"{root}: not a folder")
        return 2
    # the packs: the default (files directly here) and Packs\<folder> with a manifest
    packs = []
    packs_dir = next((p for p in root.iterdir() if p.is_dir() and p.name.lower() == "packs"), None)
    if packs_dir:
        for d in sorted(p for p in packs_dir.iterdir() if p.is_dir()):
            info = {"name": d.name, "version": "", "priority": 0, "anchor": "table"}
            mp = d / "manifest.json"
            if mp.exists():
                m = load_json(mp, f"Packs\\{d.name}\\manifest.json")
                if m is not None:
                    for k, v in m.items():
                        if k not in ("name", "version", "format", "priority", "anchor", "blend", "description", "author", "comment"):
                            warn(f"Packs\\{d.name}\\manifest.json: key {k!r} is not read")
                        elif k == "blend" and not (num(v) and 0 <= v <= 2):
                            warn(f"Packs\\{d.name}\\manifest.json: blend {v!r} is not a number in 0..2: clamped / 0.3")

                    if "name" in m and not (isinstance(m["name"], str) and m["name"]):
                        warn(f"Packs\\{d.name}\\manifest.json: name is not a string: the folder name")
                    else:
                        info["name"] = m.get("name", d.name)
                    if "priority" in m and not (isinstance(m["priority"], int) and not isinstance(m["priority"], bool)):
                        err(f"Packs\\{d.name}\\manifest.json: priority {m['priority']!r} is not a whole number: 0 used")
                    else:
                        info["priority"] = m.get("priority", 0)
                    fmt = m.get("format", 1)
                    if not isinstance(fmt, int) or fmt > TABLE_FORMAT:
                        warn(f"Packs\\{d.name}\\manifest.json: format {fmt!r} is newer than this validator reads ({TABLE_FORMAT})")
                    if str(m.get("anchor", "table")).lower() not in ("table", "fuel"):
                        warn(f"Packs\\{d.name}\\manifest.json: anchor {m['anchor']!r} unknown (table or fuel): table")
                    else:
                        info["anchor"] = str(m.get("anchor", "table")).lower()
                    info["version"] = str(m.get("version", ""))
            else:
                warn(f"Packs\\{d.name}: no manifest.json: named '{d.name}', priority 0")
            packs.append((d, info))
    names = {}
    for d, info in packs:
        names.setdefault(info["name"].lower(), []).append(d.name)
    for n, folders in names.items():
        if len(folders) > 1:
            warn(f"packs in folders {', '.join(folders)} share the name '{n}': the tie rule cannot tell them apart")
    # kinds: the default pack's folders (not Packs), then each pack's; same name: the higher priority (then the name sorting last)
    kinds, kind_owner = [], {}

    def add_kinds(folder, pack, priority):
        for d in sorted(p for p in folder.iterdir() if p.is_dir() and p.name.lower() != "packs"):
            k = check_kind(d)
            if not k:
                continue
            key = k[1].lower()
            if key in kind_owner:
                prio, other = kind_owner[key]
                wins = priority > prio or (priority == prio and pack > other)
                warn(f"kind {k[1]}: in pack '{pack}' ({priority}) and '{other}' ({prio}): '{pack if wins else other}' is used")
                if wins:
                    kind_owner[key] = (priority, pack)
                    # the whole kind is replaced (a baked kind by a translated one too)
                    kinds[:] = [k if n.lower() == key else (t, n) for t, n in kinds]
                continue
            kind_owner[key] = (priority, pack)
            kinds.append(k)

    add_kinds(root, "(default)", 0)
    for d, info in packs:
        add_kinds(d, info["name"], info["priority"])
    if not kinds:
        err("no kind installed (a <Kind>\\<Kind>.json): the feature does nothing with this pack alone")
    rows = 0
    sources = []
    if (root / "FireMeshes.json").exists():
        j = load_json(root / "FireMeshes.json", "FireMeshes.json")
        if j is not None:
            if "format" not in j:
                warn(f"FireMeshes.json: no \"format\": {TABLE_FORMAT} - add it so a later reader knows what it reads")
            rows += check_table(j, "FireMeshes.json", "(default)", 0, False, "table", kinds)
            sources.append("FireMeshes.json")
    for d, info in packs:
        tp = d / "FireMeshes.json"
        if tp.exists():
            src = f"Packs\\{d.name}\\FireMeshes.json"
            j = load_json(tp, src)
            if j is not None:
                rows += check_table(j, src, info["name"], info["priority"], False, info["anchor"], kinds)
                sources.append(f"{src} ({info['name']} {info['version']}, priority {info['priority']})")
    if data:
        for f in sorted(p for p in data.iterdir() if p.is_file() and p.name.lower().endswith(("_vfire.json", "_vfire.ini"))):
            if f.name.lower().endswith(".json"):
                j = load_json(f, f.name)
                if j is None:
                    continue
                stem = f.name[: f.name.lower().rfind("_vfire")]
                name, priority, patch = j.get("name", stem), j.get("priority", 1000), jbool(j, "patch", True)
                if not isinstance(name, str):
                    warn(f"{f.name}: name {name!r} is not a string: '{stem}' used")
                    name = stem
                if not isinstance(priority, int) or isinstance(priority, bool):
                    err(f"{f.name}: priority {priority!r} is not a whole number: 1000 used")
                    priority = 1000
            else:
                name, priority, patch, j = ini_dropin(f)
            rows += check_table(j, f.name, name, priority, bool(patch), "table", kinds)
            sources.append(f"{f.name} ({name}, priority {priority}{', patches' if patch else ''})")
    if (root / "Detection.ini").exists():
        check_detection(root / "Detection.ini")
    # the merge: per key, which full row wins and what patches it
    overlaps = []
    for (section, key), entries in sorted(merged.items()):
        # the game's order: priority, then the pack name sorting last (case-sensitive, as it compares them)
        full = sorted((e for e in entries if not e[2]), key=lambda e: (e[0], e[1]), reverse=True)
        patches = [e for e in entries if e[2]]
        for a, b in zip(full, full[1:]):
            if a[0] == b[0] and a[1] == b[1]:
                warn(f"{section} '{key}': two full rows from '{a[1]}' at priority {a[0]} ({a[3]}, {b[3]}): the one read last is ignored")
        if len(full) > 1 or (full and patches):
            text = f"{section} '{key}': " + (f"'{full[0][1]}' ({full[0][0]})" if full else "no full row")
            if len(full) > 1:
                text += " over " + ", ".join(f"'{e[1]}' ({e[0]})" for e in full[1:])
            if patches:
                text += "; patched by " + ", ".join(f"'{e[1]}' ({e[0]})" for e in sorted(patches))
            overlaps.append(text)
    print(f"{root}: {len(kinds)} kind(s) ({', '.join(f'{n} ({t})' for t, n in kinds) or 'none'}), {rows} table row(s)")
    for s in sources:
        print(f"  read    {s}")
    for o in overlaps:
        print(f"  merge   {o}")
    for m in errors:
        print(f"  ERROR   {m}")
    for m in warnings:
        print(f"  warning {m}")
    print("  skipped parts: see ERROR lines" if errors else "  loads whole")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
