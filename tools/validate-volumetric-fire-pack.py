#!/usr/bin/env python3
"""Check a Volumetric Fire pack before publishing it (docs/volumetric-fire/packs.md).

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


def nums(obj, key, n):
    v = obj.get(key) if isinstance(obj, dict) else None
    return isinstance(v, list) and len(v) >= n and all(num(x) for x in v[:n])


def dds_info(path):
    """(is 3D, fourcc or dxgi format, width, height, depth, mips) of a DDS file, or None."""
    data = path.read_bytes()[:148]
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
        if j.get(flag) or (flag == "colour" and j.get("color")):
            have = [i for i in range(frames) if (d / f"{prefix}_{i:03d}.dds").exists()]
            if not have:
                warn(f"kind {name}: '{flag}' declared but no {prefix}_000.dds: drawn without it")
            elif len(have) < frames:
                err(f"kind {name}: {len(have)} of {frames} {prefix}_###.dds: the kind will not load")
            else:
                info = dds_info(d / f"{prefix}_000.dds")
                if not info or not info[0]:
                    err(f"kind {name}: {prefix}_000.dds is not a 3D DDS texture: the kind will not load")
    if j.get("aux") and not num(j.get("velocityMax")):
        warn(f"kind {name}: aux without velocityMax: the velocity is not used (fuel only)")
    colour = str(look.get("Colour", look.get("Color", "gradient"))).lower()
    if colour not in ("gradient", "blackbody"):
        warn(f"kind {name}: look.Colour {colour!r} unknown (gradient or blackbody): gradient")
    for k, lo, hi in (("Turbulence", 0, 16), ("TurbulenceScale", 1, 128), ("Softness", 0, 1), ("FlowPeriod", 0.1, 20), ("FuelGlow", 0, 16), ("ColourMix", 0, 1)):
        if k in look and (not num(look[k]) or not lo <= look[k] <= hi):
            warn(f"kind {name}: look.{k} {look[k]!r} outside {lo}..{hi}: clamped (or the default)")
    return ("baked", name)



def check_row(row, where, kinds):
    if not isinstance(row, dict):
        err(f"FireMeshes.json {where}: a row is not an object: skipped")
        return
    if "signature" in row:
        s = row["signature"]
        try:
            ok = isinstance(s, str) and len(s) > 0 and int(s, 16) >= 0
        except ValueError:
            ok = False
        if not ok:
            err(f"FireMeshes.json {where}: signature {s!r} is not hex digits: row skipped")
            return
    fire = str(row.get("fire", "translated")).lower()
    if fire not in ("translated", "defaultfire"):
        warn(f"FireMeshes.json {where}: fire {row.get('fire')!r} unknown (translated or defaultfire): translated")
    kind = row.get("kind")
    if kind is not None and (not isinstance(kind, str) or kind.lower() not in {k.lower() for _, k in kinds}):
        warn(f"FireMeshes.json {where}: kind {kind!r} is not installed in this pack: the first fitting kind is used")
    vols = row.get("volumes", [])
    if not isinstance(vols, list):
        warn(f"FireMeshes.json {where}: volumes is not a list: none")
        vols = []
    if len(vols) > 12:
        warn(f"FireMeshes.json {where}: {len(vols)} volumes: more than 12 copies of one fire cost a lot")
    for i, v in enumerate(vols):
        if not nums(v, "size", 3) or v["size"][2] <= 0 or v["size"][2] > 2048:
            err(f"FireMeshes.json {where}: volume {i}: size must be [w, d, h] with 0 < h <= 2048: skipped")
        for k in ("offset",):
            if isinstance(v, dict) and k in v and not nums(v, k, 3):
                warn(f"FireMeshes.json {where}: volume {i}: {k} is not three numbers: [0, 0, 0]")
        for k in ("yaw", "gain", "phase"):
            if isinstance(v, dict) and k in v and not num(v[k]):
                warn(f"FireMeshes.json {where}: volume {i}: {k} is not a number: default used")
    if not vols and not row.get("measure") and not row.get("suppress"):
        warn(f"FireMeshes.json {where}: no volumes, not measure, not suppress: draws nothing")
    look = row.get("look")
    if look is not None:
        layers = [("look", look)] + ([("look.second", look["second"])] if isinstance(look, dict) and "second" in look else [])
        for name, layer in layers:
            if not isinstance(layer, dict) or not isinstance(layer.get("tex"), str) or not isinstance(layer.get("pal"), str):
                warn(f"FireMeshes.json {where}: {name} needs tex and pal (strings): not used")
                continue
            for k, n in (("u", 2), ("v", 2), ("alpha", 4), ("red", 4), ("base", 4)):
                if k in layer and not nums(layer, k, n):
                    warn(f"FireMeshes.json {where}: {name}.{k} is not {n} numbers: default used")
            if num(layer.get("aspect")) and not 0.2 <= layer["aspect"] <= 3:
                warn(f"FireMeshes.json {where}: {name}.aspect {layer['aspect']} clamped to 0.2..3")
            if num(layer.get("period")) and abs(layer["period"]) < 0.05:
                warn(f"FireMeshes.json {where}: {name}.period {layer['period']} too short: 4.267 used")
        if fire == "translated" and not any(t == "translated" for t, _ in kinds):
            warn(f"FireMeshes.json {where}: a translated look, but no translated kind in this pack")


def check_table(path, kinds):
    try:
        j = json.loads(path.read_text(encoding="utf-8-sig"))
    except Exception as e:  # noqa: BLE001
        err(f"FireMeshes.json is not valid JSON ({e}): ignored, every fire is measured")
        return 0
    if not isinstance(j, dict):
        err("FireMeshes.json: the top is not an object: ignored")
        return 0
    fmt = j.get("format", 1)
    if not isinstance(fmt, int) or fmt > TABLE_FORMAT:
        warn(f"FireMeshes.json: format {fmt!r} is newer than this validator reads ({TABLE_FORMAT})")
    if "format" not in j:
        warn(f"FireMeshes.json: no \"format\": {TABLE_FORMAT} - add it so a later reader knows what it reads")
    rows = 0
    for model, r in (j.get("meshes") or {}).items():
        if "/" in model and "\\" in model:
            warn(f"FireMeshes.json mesh '{model}': mixes / and \\ (both work)")
        if model.lower().startswith("meshes"):
            warn(f"FireMeshes.json mesh '{model}': paths are relative to meshes\\ (as the base form names them)")
        for row in r if isinstance(r, list) else [r]:
            check_row(row, f"mesh '{model}'", kinds)
            rows += 1
    for key, r in (j.get("references") or {}).items():
        plugin, _, fid = key.partition("|")
        try:
            int(fid, 16)
            ok = bool(plugin)
        except ValueError:
            ok = False
        if not ok:
            err(f"FireMeshes.json reference '{key}': not 'Plugin.esp|formid': skipped")
            continue
        check_row(r, f"reference '{key}'", kinds)
        rows += 1
    return rows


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
    root = Path(sys.argv[1])
    if root.name.lower() != "volumetricfire" and (root / "Shaders" / "VolumetricFire").is_dir():
        root = root / "Shaders" / "VolumetricFire"
    if not root.is_dir():
        print(f"{root}: not a folder")
        return 2
    kinds = [k for k in (check_kind(d) for d in sorted(p for p in root.iterdir() if p.is_dir())) if k]
    if not kinds:
        err("no kind installed (a <Kind>\\<Kind>.json): the feature does nothing with this pack alone")
    rows = check_table(root / "FireMeshes.json", kinds) if (root / "FireMeshes.json").exists() else 0
    if (root / "Detection.ini").exists():
        check_detection(root / "Detection.ini")
    print(f"{root}: {len(kinds)} kind(s) ({', '.join(f'{n} ({t})' for t, n in kinds) or 'none'}), {rows} table row(s)")
    for m in errors:
        print(f"  ERROR   {m}")
    for m in warnings:
        print(f"  warning {m}")
    print("  skipped parts: see ERROR lines" if errors else "  loads whole")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
