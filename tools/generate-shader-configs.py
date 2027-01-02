#!/usr/bin/env python3
"""Adds the shader variants a running game built to .github/configs/shader-validation.yaml, from diagnostic captures' stages.csv.

usage: python tools/generate-shader-configs.py [capture.zip, capture folder or stages.csv]... [--config FILE] [--dry-run]
   or: cmake --build build/ALL --target generate_shader_configs

Without a path it reads the ones in the environment variable STAGES_CSV (separated by ";"), or else the newest capture in the game's SKSE
folder. Several captures add up.

A stage's defines are the draw's technique, the features' defines and what the renderer adds:
- A technique the config lacks becomes an entry.
- A feature's define becomes a common define, so every variant of that stage is then compiled with the feature on.
- The renderer's own defines are left out: tools/validate-shaders.py adds them.

Nothing is removed, because one session draws only some of the variants. stages.csv has only the scene renderer's stages, so Sky.hlsl and
BloodSplatter.hlsl, which are render graph passes, are still edited by hand.

The captures come from strangers: only defines of the usual form are read, and nothing is unpacked or run.
"""
import argparse
import csv
import io
import os
import re
import sys
import zipfile
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CONFIG = ROOT / ".github/configs/shader-validation.yaml"
MOST_BYTES = 64 << 20
DEFINE = re.compile(r"[A-Z][A-Z0-9_]{0,63}(?:=\w{1,32}(?:\.\d{1,16})?)?")
SHADER = re.compile(r"Data/Shaders/(\w+\.hlsl)")
# A compute stage that shades foliage has the defines of the pixel or vertex stage it stands for, which draws build too.
STAGES = {"ps": "PSHADER", "vs": "VSHADER"}
# What ShaderPrograms.cpp adds to a stage. EM_VT_BAKE is a view's define (ViewKeyRule::pixelDefine).
RENDERER = re.compile(r"(?:DCLF_|DEVICE_REF_)\w+|EM_VT_BAKE")
# Not made common: the terrain virtual texture has a config of its own, which also has Linear Lighting on, so this one keeps both off.
SEPARATE = {"EM_TERRAIN_VT", "EM_LOD_TERRAIN_LAYERS", "ENABLE_LL", "ENABLE_ACESCG", "CS_GAME_GAMMA"}

FILE_LINE, STAGE_LINE = re.compile(r"    - file: (\S+)"), re.compile(r"          ([PVC]SHADER):")
ENTRY_LINE = re.compile(r"                  - entry: (\S+)")


class Stage:
    """One stage of one file: its common defines, and its entries as a name and a list of defines each."""

    def __init__(self):
        self.common, self.entries = [], []


def name_of(define):
    return define.partition("=")[0]


def parse(text):
    """The config as {file: {stage: Stage}}. It is read by lines, so this needs no YAML package."""
    config, stages, stage = {}, None, None
    for line in text.splitlines():
        if match := FILE_LINE.fullmatch(line):
            stages = config.setdefault(match[1], {})
        elif match := STAGE_LINE.fullmatch(line):
            stage = stages.setdefault(match[1], Stage())
        elif match := ENTRY_LINE.fullmatch(line):
            stage.entries.append((match[1], []))
        elif line.startswith("                        - "):
            stage.entries[-1][1].append(line.split("- ", 1)[1])
        elif line.startswith("                  - "):
            stage.common.append(line.split("- ", 1)[1])
    return config


def render(config):
    lines = ["shaders:"]
    for file, stages in config.items():
        lines += [f"    - file: {file}", "      configs:"]
        for name, stage in stages.items():
            lines += [f"          {name}:", "              common_defines:", *(f"                  - {define}" for define in stage.common), "              entries:"]
            for entry, defines in stage.entries:
                lines += [f"                  - entry: {entry}", "                    defines:" + ("" if defines else " []")]
                lines += [f"                        - {define}" for define in defines]
    return "\n".join(lines) + "\n"


def feature_defines(source):
    """The defines features add to the engine's shaders, by the getters that name them."""
    found = set()
    for path in sorted(source.rglob("*")):
        if path.suffix in (".h", ".cpp"):
            text = path.read_text(encoding="utf-8", errors="ignore")
            for body in re.findall(r"GetShaderDefineName\(\)[^{;]*\{([^}]*)\}", text):
                found.update(re.findall(r'"([A-Z][A-Z0-9_]*)"', body))
            for body in re.findall(r"^[^\n]*::GetShaderDefineOptions\(\)\n\{\n(.*?)^\}", text, re.M | re.S):
                found.update(re.findall(r'"([A-Z][A-Z0-9_]*)"', body))
    return found


def read_stages(path):
    """The text of a capture's stages.csv."""
    if path.is_dir():
        path = path / "stages.csv"
    if not zipfile.is_zipfile(path):
        if path.stat().st_size > MOST_BYTES:
            raise ValueError("too large")
        return path.read_text(encoding="utf-8", errors="replace")
    with zipfile.ZipFile(path) as archive:
        for info in archive.infolist():
            if info.filename.replace("\\", "/").rpartition("/")[2] == "stages.csv" and info.file_size <= MOST_BYTES:
                return archive.read(info).decode("utf-8", errors="replace")
    raise ValueError("no stages.csv")


def read_variants(text, features):
    """{(file, stage): (the techniques, the features' defines)}, and how many rows were not of the usual form. A technique is a tuple."""
    found, bad = {}, 0
    rows = csv.DictReader(io.StringIO(text))
    if not {"source", "target", "defines"} <= set(rows.fieldnames or ()):
        raise ValueError("not a stages.csv")
    for row in rows:
        source, target, words = row["source"] or "", row["target"] or "", (row["defines"] or "").split()
        stage, defines = STAGES.get(target[:2]), words[1::2]
        if not stage or not (match := SHADER.fullmatch(source)):
            continue
        if len(words) % 2 or set(words[::2]) != {"-D"} or not all(map(DEFINE.fullmatch, defines)) or defines[0] != stage:
            bad += 1
            continue
        own = [define for define in dict.fromkeys(defines[1:]) if not RENDERER.fullmatch(name_of(define))]
        techniques, on = found.setdefault((match[1], stage), ({}, {}))
        techniques[tuple(define for define in own if name_of(define) not in features)] = None
        on.update(dict.fromkeys(define for define in own if name_of(define) in features and name_of(define) not in SEPARATE))
    return found, bad


def add_variants(stage_define, stage, techniques, on, features, prefix):
    """Adds what the stage lacks. Returns the new entries' names, the new common defines and the common defines no capture has."""
    new_common = [define for define in on if define not in stage.common]
    stage.common += new_common
    drawn = {define for technique in techniques for define in technique}
    unseen = [define for define in stage.common if name_of(define) not in features and define not in drawn and define != stage_define]
    ignored = {*unseen, stage_define}

    def technique_of(defines):
        return frozenset(define for define in (*stage.common, *defines) if name_of(define) not in features and define not in ignored)

    known = {technique_of(defines) for _, defines in stage.entries}
    missing = []
    for technique in sorted(techniques):
        if frozenset(technique) not in known:
            known.add(frozenset(technique))
            missing.append(technique)
    # A common define that a new variant lacks goes to the entries that have it.
    moved = [define for define in stage.common if define in drawn and any(define not in technique for technique in missing)]
    stage.common = [define for define in stage.common if define not in moved]
    stage.entries = [(name, [*moved, *(define for define in defines if define not in moved)]) for name, defines in stage.entries]
    added = []
    for technique in missing:
        name = f"{prefix}:{'+'.join(technique) or 'NONE'}"
        stage.entries.append((name, [define for define in technique if define not in stage.common]))
        added.append(name)
    return added, new_common, unseen


def documents():
    try:
        import winreg

        with winreg.OpenKey(winreg.HKEY_CURRENT_USER, r"Software\Microsoft\Windows\CurrentVersion\Explorer\User Shell Folders") as key:
            return Path(os.path.expandvars(winreg.QueryValueEx(key, "Personal")[0]))
    except (ImportError, OSError):
        return Path.home() / "Documents"


def default_captures():
    if listed := os.environ.get("STAGES_CSV"):
        return [Path(path) for path in listed.split(";") if path]
    folder = documents() / "My Games/Skyrim Special Edition/SKSE"
    captures = sorted(folder.glob("CS-Capture-*"), key=lambda path: path.stat().st_mtime)
    if not captures:
        sys.exit(f"No CS-Capture-* in {folder}. Take a diagnostic capture in the game, or name one: an argument, or the environment variable STAGES_CSV")
    return captures[-1:]


def main(arguments=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("captures", type=Path, nargs="*")
    parser.add_argument("--config", type=Path, default=CONFIG)
    parser.add_argument("--features", type=Path, default=ROOT / "src/Features", help=argparse.SUPPRESS)
    parser.add_argument("--dry-run", action="store_true", help="only print what is missing")
    options = parser.parse_args(arguments)

    text = options.config.read_text(encoding="utf-8")
    config = parse(text)
    if render(config) != text:
        sys.exit(f"{options.config} has lines this tool would lose, such as comments. Give it the layout of the other entries")
    features = feature_defines(options.features)
    if not features:
        sys.exit(f"No feature's define found in {options.features}")

    variants = {}
    for path in options.captures or default_captures():
        try:
            found, bad = read_variants(read_stages(path), features)
        except (OSError, ValueError, csv.Error, zipfile.BadZipFile, zlib.error, NotImplementedError, RuntimeError) as error:
            sys.exit(f"{path} cannot be read: {error}")
        print(f"{path}: {sum(len(techniques) for techniques, _ in found.values())} variants" + (f", {bad} rows of another form left out" if bad else ""))
        for key, (techniques, on) in found.items():
            entry = variants.setdefault(key, ({}, {}))
            entry[0].update(techniques)
            entry[1].update(on)
    if not variants:
        sys.exit("The captures have no stage of an engine shader")

    total = 0
    for (file, stage_define), (techniques, on) in sorted(variants.items()):
        stage = config.get(file, {}).get(stage_define)
        if not stage or not stage.entries:
            print(f"{file} {stage_define}: not in the config. Add it by hand with one entry first; tools/validate-shaders.py must know the file too")
            continue
        prefix = stage.entries[0][0].rpartition(":")[0]
        added, new_common, unseen = add_variants(stage_define, stage, techniques, on, features, prefix)
        total += len(added) + len(new_common)
        print(f"{file} {stage_define}: {len(techniques)} drawn, {len(added)} new")
        for name in added:
            print(f"  + {name}")
        if new_common:
            print(f"  features now on: {' '.join(new_common)}")
        if unseen:
            print(f"  common defines no capture has: {' '.join(unseen)}")
    if not total:
        print("The config has every variant")
    elif options.dry_run:
        print("Not written (--dry-run)")
    else:
        options.config.write_text(render(config), encoding="utf-8", newline="\n")
        print(f"Wrote {options.config}. Check it with: python tools/validate-shaders.py game --from-source")


if __name__ == "__main__":
    main()
