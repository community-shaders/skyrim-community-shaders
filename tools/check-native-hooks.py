#!/usr/bin/env python3
"""
check-native-hooks.py — Every hook on the engine's rendering is a known one that runs.

CS drives the frame itself, so most of the engine's render functions, Main::RenderScene and what it calls among them, are never
entered. A hook on one of those installs without an error and never runs: port its work and don't install it.

The functions come from the table the game's check for other plugins' hooks uses (src/EnginePorts/ForeignHooks/NeverRun.cpp), which also has those
that are not entered because none of their callers is. PARTLY_RUN adds the functions CS enters or that run in part.

This check fails on a hook that RUNS does not name, on a shader, shader property's passes, image effect, accumulator, culling
process, shadow light or cube camera vtable, or inside or on one of these functions. It also fails on a name in RUNS that no such
hook has, on a function in both lists, and on a function in the table that SceneWriterFramework hooks, since its hooks have to run.
Add a hook to RUNS once a log line in its thunk has shown that it runs.

It sees a hook only when the install statement itself names the vtable or the RelocationID, not one kept in a variable first.

Usage:
    python tools/check-native-hooks.py          # CI mode: exit 1 on any violation
"""

import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent / "re"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import address_audit  # noqa: E402
from cpp_code import sources  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent

# The ports themselves: what they hook is their own entry.
EXCLUDED = (
    "src/EnginePorts/",
    "src/RenderGraph/",
    "src/SceneRenderer/",
    "src/Snapshot/",
    "src/Simulation/",
)

RENDER_VTABLE_RE = re.compile(
    r"VTABLE_(?:BS\w*Shader|BSShaderAccumulator|BSCullingProcess|BSCubeMapCamera|BSShadow\w*Light|BSImagespaceShader\w*|ImageSpaceEffect\w*)\["
)
# The shader properties' render pass slots; their other slots are loading.
PASS_SLOTS = {"0x27", "0x2a", "0x2b", "0x2c", "0x2d"}
PROPERTY_VTABLE_RE = re.compile(r"VTABLE_BS\w*ShaderProperty\[")

NEVER_RUN = "src/EnginePorts/ForeignHooks/NeverRun.cpp"
NEVER_RUN_ROW = re.compile(r'^\s*\{ (\d+), (\d+), (\d+), Area::\w+, "([^"]*)"', re.M)

# (SE, AE) Address Library ids.
PARTLY_RUN = {
    (75570, 77371): "Renderer::SetPerFrameBuffers",
    (75580, 77386): "BSGraphics::SetDirtyStates",
    (79947, 82084): "MenuManager::DrawInterface",
    (100458, 107175): "BSShaderRenderTargets::Create",
    (101339, 108326): "BSShader::LoadShaders",
}

# The hooks on the engine's rendering that run, and when.
RUNS = {
    "AppendVirtual": "a cull by the engine or a plugin",
    "BSLightingShaderProperty_SetupGeometry": "as an object's 3D loads",
    "BSShaderRenderTargets_Create": "startup",
    "BSShader_LoadShaders": "startup",
    "CreateCubemapRenderTarget_Reflections": "startup",
    "CreateDepthStencil_PrecipitationMask": "startup",
    "CreateDepthStencil_Reflections": "startup",
    "CreateDepthStencil_VolumetricLighting": "startup",
    "CreateRenderTarget_Main": "startup",
    "CreateRenderTarget_MotionVectors": "startup",
    "CreateRenderTarget_Normals": "startup",
    "CreateRenderTarget_NormalsSwap": "startup",
    "CreateRenderTarget_RefractionNormals": "startup",
    "CreateRenderTarget_SnowSwap": "startup",
    "CreateRenderTarget_UnderwaterMask": "startup",
    "LocalMapRender": "the local map",
    "Main_Precipitation_RenderOcclusion": "each world frame",
    "Main_RenderFirstPersonView": "each world frame in first person",
    "Main_RenderShadowMaps": "each world frame",
    "Main_RenderWorld": "each world frame",
    "Menu3DRender": "a menu's 3D scene",
}

INSTALL_RE = re.compile(r"\bstl::(write_vfunc|write_thunk_call|write_thunk_jmp|detour_thunk)\s*<")


def strip_comments(text: str) -> str:
    """Blank comments, keeping strings and newlines (length-preserving)."""

    def blank(match: re.Match) -> str:
        found = match.group(0)
        return found if found.startswith('"') else re.sub(r"[^\n]", " ", found)

    return re.sub(r'"(?:[^"\\\n]|\\.)*"|//[^\n]*|/\*.*?\*/', blank, text, flags=re.S)


def template_args(text: str, start: int) -> tuple[list[str], int]:
    """The template arguments that begin after the '<' at start - 1, and the position after the closing '>'."""
    args, depth, begin, i = [], 1, start, start
    while i < len(text):
        c = text[i]
        if c in "<(":
            depth += 1
        elif c in ">)":
            depth -= 1
        if depth == 0 or (c == "," and depth == 1):
            args.append(re.sub(r"\s+", "", text[begin:i]))
            begin = i + 1
            if depth == 0:
                return args, i + 1
        i += 1
    return args, i


def short(name: str) -> str:
    """The hook's own name: without the scopes before it, and without template arguments."""
    return name.split("<", 1)[0].rsplit("::", 1)[-1]


def statement(text: str, start: int) -> str:
    end = text.find(";", start)
    return text[start : end if end >= 0 else len(text)]


def never_run() -> list[tuple[dict[str, int], str]]:
    """The table's rows: the id of each game version that has the function, and its name."""
    rows = NEVER_RUN_ROW.findall((ROOT / NEVER_RUN).read_text(encoding="utf-8"))
    return [({runtime: int(i) for runtime, i in zip(("se", "ae", "ae17"), row[:3]) if int(i)}, row[3]) for row in rows]


def table_failures(table: list[tuple[dict[str, int], str]]) -> list[str]:
    failures = [] if table else [f"{NEVER_RUN}: no rows read"]
    uses, problems = address_audit.swf_uses(ROOT)
    failures += [f"{file}:{line}: {text}" for file, line, text in problems]
    swf = {(runtime, i) for use in uses for runtime, i in use.ids.items()}
    partly = {(runtime, i) for pair in PARTLY_RUN for runtime, i in zip(("se", "ae"), pair)}
    seen = set()
    for ids, name in table:
        for key in ids.items():
            if key in seen:
                failures.append(f"{NEVER_RUN}: {key[0]} id {key[1]} ({name}) is in the table twice")
            if key in swf:
                failures.append(f"{NEVER_RUN}: {key[0]} id {key[1]} ({name}) has a hook of SceneWriterFramework, which has to run")
            if key in partly:
                failures.append(f"{NEVER_RUN}: {key[0]} id {key[1]} ({name}) is also in PARTLY_RUN")
            seen.add(key)
    return failures


def draws(kind: str, args: list[str], call: str, functions: set[tuple[str, int]]) -> bool:
    if kind == "write_vfunc":
        return bool(RENDER_VTABLE_RE.search(call)) or (args[0].lower() in PASS_SLOTS and bool(PROPERTY_VTABLE_RE.search(call)))
    found = re.search(r"\b(?:RelocationID|RELOCATION_ID)\s*[({]\s*(\d[\d']*)\s*,\s*(\d[\d']*)", call)
    return bool(found) and any((runtime, int(i.replace("'", ""))) in functions for runtime, i in zip(("se", "ae"), found.groups()))


def main() -> int:
    table = never_run()
    failures = table_failures(table)
    functions = {key for ids, _ in table for key in ids.items()} | {(runtime, i) for pair in PARTLY_RUN for runtime, i in zip(("se", "ae"), pair)}
    found = set()
    for name, text in sources(ROOT, "src"):
        if "stl::" not in text or name.startswith(EXCLUDED):
            continue
        text = strip_comments(text)
        for match in INSTALL_RE.finditer(text):
            args, end = template_args(text, match.end())
            if not draws(match.group(1), args, statement(text, end), functions):
                continue
            hook = short(args[-1] if match.group(1) == "write_vfunc" else args[0])
            found.add(hook)
            if hook not in RUNS:
                line = text.count("\n", 0, match.start()) + 1
                failures.append(f"{name}:{line}: {hook} hooks the engine's rendering and is not in RUNS")
    failures += [f"RUNS names {hook}, but no hook on the engine's rendering has that name" for hook in RUNS if hook not in found]
    for failure in failures:
        print(failure)
    if failures:
        print(f"\n{len(failures)} problem(s). CS never enters most of these functions, and a hook on one never runs. See tools/check-native-hooks.py.")
        return 1
    print(f"{len(found)} hooks on the engine's rendering are known to run; {len(table)} functions never do.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
