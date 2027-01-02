#!/usr/bin/env python3
"""Prove that an HLSL refactor changes nothing: compile a shader from a base revision and from the working tree, and compare the outputs.

Each permutation is built with DXC to SPIR-V and to DXIL, as the render graph builds its programs (CS_ORG_BINDLESS). The base revision
compiles against its own copy of every include, the shader library's (extern/ORGModuleServices) too, so a refactor that also edits a shared
.hlsli is compared correctly.
The same bytes are the same GPU program. When they differ, the lines of the disassembly that differ are printed, to review a change that
only moves instructions.

Exit code 0: all identical. 2: some differ. 1: a build failed.

  python tools/verify-shader-refactor.py package/Shaders/ISTemporalAA.hlsl --hlsl-version 2018
  python tools/verify-shader-refactor.py "features/IBL/Shaders/IBL/DiffuseIBLCS.hlsl" --base HEAD~1
  python tools/verify-shader-refactor.py package/Shaders/Foo.hlsl -p "PSHADER" -p "PSHADER HDR_OUTPUT SAMPLE_COUNT=4"
"""

import argparse
import difflib
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile

from dxc import STAGE_DEFINES, find_dxc, include_args, spirv_flags, stage_library_shaders

ROOT = Path(__file__).resolve().parents[1]
LIBRARY = "extern/ORGModuleServices"
SHOWN_LINES = 40


def git(*args, folder=ROOT):
    return subprocess.run(["git", "-C", str(folder), *args], capture_output=True, text=True, encoding="utf-8")


def extract(archive, target):
    with tarfile.open(archive) as tar:
        tar.extractall(target, filter="data")


def extract_shaders(revision, target):
    """The revision's shader folders. Submodules are not in it (base_library)."""
    folders = [line for line in git("ls-tree", "-r", "-d", "--name-only", "-z", revision).stdout.split("\0")
               if line == "package/Shaders" or (line.startswith("features/") and line.count("/") == 2 and line.endswith("/Shaders"))]
    archive = target / "base.tar"
    result = git("archive", "--format=tar", "-o", str(archive), revision, "--", *folders)
    if result.returncode:
        sys.exit(f"git archive {revision} failed: {result.stderr.strip()}")
    extract(archive, target)


def base_library(revision, target, working):
    """The include folder with the library shaders of the revision's submodule commit. The working tree's when the revision has no such submodule."""
    commit = git("rev-parse", "--verify", "--quiet", f"{revision}:{LIBRARY}").stdout.strip()
    if not commit:
        return working
    archive = target / "library.tar"
    result = git("archive", "--format=tar", "--prefix=ORGModuleServices/", "-o", str(archive), f"{commit}:shaders", folder=ROOT / LIBRARY)
    if result.returncode:
        sys.exit(f"{LIBRARY} lacks the commit {commit} of {revision}. Fetch it first: {result.stderr.strip()}")
    extract(archive, target / "library")
    return target / "library"


def assembly(dxc, output):
    """The disassembly without its comments, which hold the module's hash."""
    text = subprocess.run([str(dxc), "-dumpbin", *(["-spirv"] if output.suffix == ".spv" else []), str(output)], capture_output=True, text=True).stdout
    return [line for line in text.splitlines() if line.strip() and not line.startswith(";")]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("shader", type=Path)
    parser.add_argument("--base", help="the revision before the refactor (default: the merge base of HEAD and origin/dev, else HEAD)")
    parser.add_argument("-p", "--permutation", action="append", metavar="DEFINES",
                        help="a set of defines, separated by spaces (repeat for more; default: the stage's define alone, and with HDR_OUTPUT)")
    parser.add_argument("--entry", default="main")
    parser.add_argument("--stage", choices=STAGE_DEFINES, help="default: from the file name, *CS/*VS, else ps")
    parser.add_argument("--hlsl-version", default="2021", choices=["2018", "2021"],
                        help="DXC -HV: 2018 for the engine's own shaders, which are HLSL 2018 (default: 2021)")
    parser.add_argument("--dxc", help="dxc.exe (default: the Vulkan SDK's)")
    args = parser.parse_args()

    path = args.shader.resolve()
    if not path.is_relative_to(ROOT):
        sys.exit(f"{args.shader} is outside the repository")
    shader = path.relative_to(ROOT)
    base = args.base or git("merge-base", "HEAD", "origin/dev").stdout.strip() or "HEAD"
    name = shader.stem.lower()
    stage = args.stage or next((s for s in ("cs", "vs") if name.endswith(s)), "ps")
    permutations = args.permutation or [STAGE_DEFINES[stage], f"{STAGE_DEFINES[stage]} HDR_OUTPUT"]
    dxc = find_dxc(args.dxc)
    formats = {"spv": spirv_flags(), "dxil": []}

    print(f"{shader.as_posix()} against {base}, {stage}_6_6 {args.entry}")
    failed = differs = False
    with tempfile.TemporaryDirectory() as temp:
        before = Path(temp, "base")
        before.mkdir()
        extract_shaders(base, before)
        if not (before / shader).is_file():
            sys.exit(f"{shader.as_posix()} is not in {base}")
        working = stage_library_shaders(Path(temp))
        libraries = {"base": base_library(base, before, working), "work": working}
        for permutation in permutations:
            defines = [arg for define in permutation.split() for arg in ("-D", define if "=" in define else define + "=1")]
            for extension, flags in formats.items():
                label = f"  [{permutation}] {extension}"
                outputs = []
                for side, root in (("base", before), ("work", ROOT)):
                    output = Path(temp, f"{side}.{extension}")
                    result = subprocess.run([str(dxc), "-nologo", "-HV", args.hlsl_version, "-T", f"{stage}_6_6", "-E", args.entry, *flags, "-D", "CS_ORG_BINDLESS=1",
                                             *defines, *include_args(root, shader, libraries[side]), "-Fo", str(output), str(root / shader)], capture_output=True, text=True)
                    if result.returncode:
                        failed = True
                        print(f"{label}: the {side} build FAILED")
                        print("\n".join("    " + line for line in (result.stdout + result.stderr).splitlines() if "error" in line))
                        break
                    outputs.append(output)
                if len(outputs) < 2:
                    continue
                if outputs[0].read_bytes() == outputs[1].read_bytes():
                    print(f"{label}: identical")
                    continue
                differs = True
                print(f"{label}: DIFFERS")
                lines = [line for line in difflib.unified_diff(*(assembly(dxc, output) for output in outputs), "base", "work", lineterm="", n=0) if not line.startswith("@@")]
                print("\n".join("    " + line for line in lines[:SHOWN_LINES]))
                if len(lines) > SHOWN_LINES:
                    print(f"    ... {len(lines) - SHOWN_LINES} more lines")
    print("a build failed" if failed else "the outputs differ" if differs else "all identical")
    return 1 if failed else 2 if differs else 0


if __name__ == "__main__":
    sys.exit(main())
