#!/usr/bin/env python3
"""Compile every shader the plugin builds at runtime through Util::CompileShader or the standalone queue.

A runtime compile failure only disables its feature and logs an error, so this runs the same compiles offline:
each shader with no global defines, with Linear Lighting, and with Linear Lighting plus ACEScg, the
global defines Util::CompileShader can add (LinearLighting::GetCommonShaderDefines).
Variants whose defines C++ builds dynamically come from .github/configs/runtime-shader-variants.json.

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
    r'CompileShader\(\s*L"Data\\\\Shaders\\\\([^"]+)"\s*,\s*(\{[^;]*?\}\s*\}|\{\s*\}|[A-Za-z_][\w.()]*)\s*,\s*"(\w+)"(?:\s*,\s*"(\w+)")?'
)
PAIR_RE = re.compile(r'\{\s*(?:"(\w+)"|[^{},]*\?\s*"(\w+)"\s*:\s*"(\w+)")\s*,\s*(?:nullptr|"([^"]*)")\s*\}')
CS_ENTRY_RE = re.compile(r'\[numthreads[^\]]*\]\s*(?:\[[^\]]*\]\s*)*void\s+(\w+)\s*\(')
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
        if name:
            for s in sets:
                s.append(f"{name}={value}" if value else name)
        else:
            sets = [s + [left] for s in sets] + [s + [right] for s in sets]
    return sets


def collect_calls():
    calls = {}
    for path in (ROOT / "src").rglob("*"):
        if path.suffix not in (".cpp", ".h"):
            continue
        for m in CALL_RE.finditer(path.read_text(encoding="utf-8", errors="ignore")):
            shader, defines, profile, entry = m.group(1).replace("\\\\", "/"), m.group(2), m.group(3), m.group(4) or "main"
            literal = parse_literal_defines(defines) if defines.startswith("{") else [[]]
            for d in literal:
                calls.setdefault((shader, profile, entry), set()).add(tuple(d))
    return calls


def discover_entries(source, profile):
    if re.search(r"\bmain\s*\(", source):
        return ["main"]
    if profile.startswith("cs"):
        return CS_ENTRY_RE.findall(source) or ["main"]
    if profile.startswith("ps"):
        return PS_ENTRY_RE.findall(source) or ["main"]
    return ["main"]


def build_jobs(shader_dir, config):
    variants, skip = config.get("variants", {}), config.get("skip", {})
    jobs = {}
    for (shader, profile, entry), define_sets in collect_calls().items():
        jobs.setdefault((shader, profile, entry), set()).update(define_sets)
    covered = {shader.lower() for shader, _, _ in jobs}
    for path in shader_dir.rglob("*.hlsl"):
        rel = path.relative_to(shader_dir).as_posix()
        if "/" not in rel or rel.lower() in covered:
            continue
        profile = next((p for suffix, p in SUFFIX_PROFILES if rel.endswith(suffix)), None)
        if not profile:
            continue
        for entry in discover_entries(path.read_text(encoding="utf-8", errors="ignore"), profile):
            jobs.setdefault((rel, profile, entry), set()).add(())

    for shader, overrides in variants.items():
        profile = next((p for (s, p, _) in jobs if s == shader), None)
        if not profile:
            profile = next((p for suffix, p in SUFFIX_PROFILES if shader.endswith(suffix)), "cs_5_0")
        for entry in {o.get("entry", "main") for o in overrides}:
            jobs[(shader, profile, entry)] = {tuple(o["defines"]) for o in overrides if o.get("entry", "main") == entry}

    return {k: v for k, v in jobs.items() if k[0] not in skip}, skip


def compile_one(fxc, shader_dir, job):
    (shader, profile, entry), defines, variant = job
    source = shader_dir / shader
    if not source.exists():
        return job, False, f"missing source {shader}"
    args = [fxc, "-nologo", "-T", profile, "-E", entry, "-I", str(shader_dir), "-Fo", os.devnull]
    for d in [STAGE_DEFINES[profile[:2]], *defines, *GLOBAL_VARIANTS[variant]]:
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
        with ThreadPoolExecutor(args.jobs) as pool:
            results = list(pool.map(lambda t: compile_one(fxc, shader_dir, t), tasks))

    failures = [(job, err) for job, ok, err in results if not ok]
    for ((shader, profile, entry), defines, variant), err in failures:
        print(f"FAIL {shader} [{profile} {entry}] defines={list(defines)} globals={variant}\n  {err}")
    for shader, reason in skip.items():
        print(f"SKIP {shader}: {reason}")
    print(f"{len(results)} compiles across {len(jobs)} shader entries, {len(failures)} failed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
