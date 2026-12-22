#!/usr/bin/env python3
"""Compile every shader the plugin builds at runtime through Util::CompileShader or the standalone queue.

A runtime compile failure only disables its feature and logs an error, so this runs the same compiles offline:
each shader with no global defines, with Linear Lighting, and with Linear Lighting plus ACEScg, the
global defines Util::CompileShader can add (LinearLighting::GetCommonShaderDefines).
Variants whose defines C++ builds dynamically come from .github/configs/runtime-shader-variants.json.
A shader that C++ names but no job compiles (a path built from a constant, a lazy wrapper) is reported
as UNSWEPT and fails the run until its entries are added there.

Usage:
  python tools/validate-runtime-shaders.py [--shader-dir build/ALL/aio/Shaders | --from-source] [--fxc PATH] [--jobs N]
"""

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
VARIANTS_FILE = ROOT / ".github/configs/runtime-shader-variants.json"

STAGE_DEFINES = {"ps": "PSHADER", "vs": "VSHADER", "hs": "HULLSHADER", "ds": "DOMAINSHADER", "cs": "COMPUTESHADER"}
GLOBAL_VARIANTS = {
    "base": [],
    "ll": ["ENABLE_LL", "CS_GAME_GAMMA=1.6"],
    "ll+acescg": ["ENABLE_LL", "CS_GAME_GAMMA=1.6", "ENABLE_ACESCG"],
}
SUFFIX_PROFILES = [
    (".cs.hlsl", "cs_5_0"), ("CS.hlsl", "cs_5_0"),
    (".ps.hlsl", "ps_5_0"), ("PS.hlsl", "ps_5_0"),
    (".vs.hlsl", "vs_5_0"), ("VS.hlsl", "vs_5_0"),
    ("HS.hlsl", "hs_5_0"), ("DS.hlsl", "ds_5_0"),
]

CALL_RE = re.compile(
    r'CompileShader\s*\(\s*L"Data(?:/|\\\\)Shaders(?:/|\\\\)([^"]+)"\s*,\s*(\{[^;]*?\}\s*\}|\{\s*\}|[A-Za-z_][\w.()]*)\s*,\s*"(\w+)"(?:\s*,\s*"(\w+)")?'
)
PAIR_RE = re.compile(r'\{\s*(?:"(\w+)"|[^{},]*\?\s*"(\w+)"\s*:\s*"(\w+)")\s*,\s*(?:nullptr|"([^"]*)")\s*\}')
# PostProcessFeature::Compile{Compute,Raster}ShadersAsync descriptor lists (std::vector or std::array): each
# `{ &program, "file.hlsl", { defines }, "Entry" }` entry is one job, its stage taken from the list's element
# type or the entry's own `XShaderCompileInfo{...}` type, and its directory from the queue call.
QUEUE_LIST_RE = re.compile(
    r"std::(?:vector<(Compute|Vertex|Pixel)ShaderCompileInfo>|array(?:<[^>]*>)?)\s+(\w+)\s*(?:=?\s*\{(.*?)\}\s*)?;", re.S
)
QUEUE_ENTRY_RE = re.compile(
    r'(?:(Compute|Vertex|Pixel)ShaderCompileInfo\s*)?'
    r'\{\s*&[^,{}]+,\s*"([^"]+\.hlsl)"\s*(?:,\s*(\{(?:\s*\{[^{}]*\}(?:\s*,)?)*\s*\}))?\s*(?:,\s*"(\w+)")?\s*\}'
)
QUEUE_CALL_RE = re.compile(r'Compile(Compute|Raster)ShadersAsync\s*\(\s*L"Data(?:/|\\\\)Shaders(?:/|\\\\)([^"]+)"\s*,([^;]*)\);')
QUEUE_PROFILES = {"Compute": "cs_5_0", "Vertex": "vs_5_0", "Pixel": "ps_5_0"}
CS_ENTRY_RE = re.compile(r'\[\s*numthreads[^\]]*\]\s*(?:\[[^\]]*\]\s*)*void\s+(\w+)\s*\(')
PS_ENTRY_RE = re.compile(r'^\s*[\w:]+\s+(\w+)\s*\([^)]*\)\s*:\s*SV_TARGET', re.I | re.M)


def find_fxc(explicit):
    if explicit:
        return explicit
    found = shutil.which("fxc") or shutil.which("fxc.exe")
    if found:
        return found
    sdk = Path(r"C:\Program Files (x86)\Windows Kits\10\bin")
    for version in sorted(sdk.glob("10.*"), reverse=True):
        candidate = version / "x64" / "fxc.exe"
        if candidate.exists():
            return str(candidate)
    sys.exit("fxc.exe not found: pass --fxc")


def assemble_from_source(target):
    shutil.copytree(ROOT / "package/Shaders", target, dirs_exist_ok=True)
    for feature in sorted((ROOT / "features").iterdir()):
        if (feature / "Shaders").is_dir():
            shutil.copytree(feature / "Shaders", target, dirs_exist_ok=True)


def parse_literal_defines(text):
    """Returns one define list per ternary branch found in a literal initializer."""
    sets = [[]]
    for name, left, right, value in PAIR_RE.findall(text):
        names = [name] if name else [left, right]
        options = [f"{key}={value}" if value else key for key in names]
        sets = [s + [option] for option in options for s in sets]
    return sets


def collect_queued(text, calls):
    """Adds the jobs of every PostProcessFeature queue call whose descriptor lists have literal initializers.

    Lists filled at runtime (push_back loops) have no initializer; build_jobs still suffix-scans queued
    files so their entries are compiled too.
    """
    # Different features in one file can each declare a local shaderInfos.
    lists = {}
    declarations = iter(QUEUE_LIST_RE.finditer(text))
    declaration = next(declarations, None)
    for call in QUEUE_CALL_RE.finditer(text):
        while declaration and declaration.start() < call.start():
            kind, name, body = declaration.groups()
            if body is None:
                lists.pop(name, None)
            else:
                lists[name] = kind, body
            declaration = next(declarations, None)
        _, directory, args = call.groups()
        directory = directory.replace("\\\\", "/").rstrip("/")
        for arg in (a.strip() for a in args.split(",")):
            if arg not in lists:
                continue
            list_kind, body = lists[arg]
            for entry_kind, filename, defines, entry in QUEUE_ENTRY_RE.findall(body):
                kind = entry_kind or list_kind
                if not kind:
                    continue
                filename = filename.replace("\\\\", "/")
                literal = parse_literal_defines(defines) if defines else [[]]
                for d in literal:
                    calls.setdefault((f"{directory}/{filename}", QUEUE_PROFILES[kind], entry or "main"), set()).add(tuple(d))


# Keep quoted paths, character literals and raw strings when stripping comments.
CPP_TOKENS = re.compile(
    r'R"(?P<delimiter>[^()\s\\]{0,16})\(.*?\)(?P=delimiter)"'
    r'|"(?:[^"\\\n]|\\.)*"'
    r"|'(?:[^'\\\n]|\\.)*'"
    r"|(?P<comment>//[^\n]*|/\*.*?\*/)",
    re.S,
)


def source_texts():
    """Yields the text of every C++ source and header under src/."""
    for path in (ROOT / "src").rglob("*"):
        if path.suffix in (".cpp", ".h"):
            text = path.read_text(encoding="utf-8", errors="ignore")
            text = text.replace("\\\n", "")
            yield CPP_TOKENS.sub(lambda m: " " if m.group("comment") else m[0], text)


def collect_calls():
    """Returns (direct, queued): Util::CompileShader jobs and PostProcessFeature queue jobs."""
    calls, queued = {}, {}
    for text in source_texts():
        for m in CALL_RE.finditer(text):
            shader, defines, profile, entry = m.group(1).replace("\\\\", "/"), m.group(2), m.group(3), m.group(4) or "main"
            literal = parse_literal_defines(defines) if defines.startswith("{") else [[]]
            for d in literal:
                calls.setdefault((shader, profile, entry), set()).add(tuple(d))
        collect_queued(text, queued)
    return calls, queued


def discover_entries(source, profile):
    if profile.startswith("cs"):
        # A compute shader can expose other kernels alongside main.
        code = re.sub(r"//[^\n]*|/\*.*?\*/", " ", source, flags=re.S)
        entries = dict.fromkeys(CS_ENTRY_RE.findall(code))
        if re.search(r"\bvoid\s+main\s*\(", code):
            entries["main"] = None
        return list(entries) or ["main"]
    if re.search(r"\bmain\s*\(", source):
        return ["main"]
    if profile.startswith("ps"):
        return PS_ENTRY_RE.findall(source) or ["main"]
    return ["main"]


def build_jobs(shader_dir, config):
    variants, skip = config.get("variants", {}), config.get("skip", {})
    jobs = {}
    direct, queued = collect_calls()
    for found in (direct, queued):
        for key, define_sets in found.items():
            jobs.setdefault(key, set()).update(define_sets)
    # A direct call names every entry the file is compiled with. A queued file can also be compiled from
    # runtime-filled lists the parser cannot read, so it is still suffix-scanned for further entries.
    covered = {shader.lower() for shader, _, _ in direct}
    scanned = set()
    for path in shader_dir.rglob("*.hlsl"):
        rel = path.relative_to(shader_dir).as_posix()
        if "/" not in rel or rel.lower() in covered:
            continue
        profile = next((p for suffix, p in SUFFIX_PROFILES if rel.endswith(suffix)), None)
        if not profile:
            continue
        for entry in discover_entries(path.read_text(encoding="utf-8", errors="ignore"), profile):
            jobs.setdefault((rel, profile, entry), set()).add(())
            scanned.add((rel, profile, entry))

    for shader, overrides in variants.items():
        # An override without "profile" takes the stage the shader was discovered with, else its suffix's stage.
        default_profile = next((p for (s, p, _) in jobs if s == shader), None)
        if not default_profile:
            default_profile = next((p for suffix, p in SUFFIX_PROFILES if shader.endswith(suffix)), "cs_5_0")
        keyed = [((o.get("profile", default_profile), o.get("entry", "main")), tuple(o["defines"])) for o in overrides]
        listed = {k for k, _ in keyed}
        for key in [k for k in scanned if k[0] == shader and k[2] == "main" and k[1:] not in listed]:
            jobs.pop(key, None)  # the scan's fallback guess, for a file whose entries the variants name
        for key in {k for k, _ in keyed}:
            jobs[(shader, *key)] = {d for k, d in keyed if k == key}

    return {k: v for k, v in jobs.items() if k[0] not in skip}, skip


def find_unswept(shader_dir, jobs, skip):
    """Returns shaders that C++ names but no job compiles, such as ones compiled through a path constant.

    A file name only counts as named when no identifier character touches it, so aces.hlsl is not matched
    inside a mention of ColorSpaces.hlsli.
    """
    sources = "\n".join(source_texts())
    swept = {shader.lower() for shader, _, _ in jobs} | {shader.lower() for shader in skip}
    found = (path.relative_to(shader_dir).as_posix() for path in shader_dir.rglob("*.hlsl"))

    def named(rel):
        return re.search(rf"(?<!\w){re.escape(rel.rsplit('/', 1)[1])}(?!\w)", sources) is not None

    return sorted(r for r in found if "/" in r and r.lower() not in swept and named(r))


def compile_one(fxc, shader_dir, job):
    (shader, profile, entry), defines, variant = job
    source = shader_dir / shader
    if not source.exists():
        return job, False, f"missing source {shader}"
    args = [fxc, "-nologo", "-T", profile, "-E", entry, "-I", str(shader_dir), "-Fo", os.devnull]
    for d in dict.fromkeys([STAGE_DEFINES[profile[:2]], *defines, *GLOBAL_VARIANTS[variant]]):
        args.append("-D" + d)
    result = subprocess.run(args + [str(source)], capture_output=True, text=True)
    errors = [line for line in (result.stdout + result.stderr).splitlines() if "error" in line.lower()]
    return job, result.returncode == 0, "\n".join(errors[:5])


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--shader-dir", type=Path, default=ROOT / "build/ALL/aio/Shaders")
    parser.add_argument("--from-source", action="store_true", help="assemble package/ and features/ shaders into a temp dir")
    parser.add_argument("--fxc")
    parser.add_argument("--jobs", type=int, default=os.cpu_count())
    args = parser.parse_args()

    fxc = find_fxc(args.fxc)
    config = json.loads(VARIANTS_FILE.read_text(encoding="utf-8"))
    with tempfile.TemporaryDirectory() as temp:
        shader_dir = args.shader_dir
        if args.from_source:
            shader_dir = Path(temp)
            assemble_from_source(shader_dir)
        elif not shader_dir.is_dir():
            sys.exit(f"{shader_dir} does not exist: run the prepare_shaders target or pass --from-source")

        jobs, skip = build_jobs(shader_dir, config)
        tasks = [(key, d, v) for key, sets in sorted(jobs.items()) for d in sorted(sets) for v in GLOBAL_VARIANTS]
        unswept = find_unswept(shader_dir, jobs, skip)
        with ThreadPoolExecutor(args.jobs) as pool:
            results = list(pool.map(lambda t: compile_one(fxc, shader_dir, t), tasks))

    failures = [(job, err) for job, ok, err in results if not ok]
    for ((shader, profile, entry), defines, variant), err in failures:
        print(f"FAIL {shader} [{profile} {entry}] defines={list(defines)} globals={variant}\n  {err}")
    for shader, reason in skip.items():
        print(f"SKIP {shader}: {reason}")
    for shader in unswept:
        print(f"UNSWEPT {shader}: add its entries to {VARIANTS_FILE.name}")
    print(f"{len(results)} compiles across {len(jobs)} shader entries, {len(failures)} failed")
    return 1 if failures or unswept else 0


if __name__ == "__main__":
    sys.exit(main())
