"""Compiles each case of EqualityGuards.hlsl and NonUniformStores.hlsl with DXC and compares shader-check's result with the case's comment.

    python tools/shader-check/tests/run_tests.py [--tool <shader-check.exe>] [--dxc <dxc.exe>]
"""

import argparse
import pathlib
import re
import subprocess
import sys
import tempfile

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parents[2]
sys.path.insert(0, str(ROOT / "tools"))
from dxc import find_dxc, spirv_flags  # noqa: E402

CASE = re.compile(r"^#(?:el)?if defined\((\w+)\)\s*// (\w+)(?:, (\w+))?")


def compile_case(dxc, source, stage, name, folder):
    out = folder / f"{name}.spv"
    # The game's flags. The guard cases bind their own buffers, so the driver oracle can run them.
    command = [str(dxc), "-E", "main", "-T", f"{stage}_6_6", "-HV", "2021", "-Zi", *spirv_flags(), "-D", name, "-Fo", str(out), str(source)]
    result = subprocess.run(command, capture_output=True, text=True)
    if result.returncode != 0:
        sys.exit(f"{name} does not compile:\n{result.stderr}")
    return out


def reported(tool, module, hazard):
    """What shader-check says of a module: error, warning or none. Anything else is a text that no case expects."""
    result = subprocess.run([str(tool), str(module)], capture_output=True, text=True)
    lines = result.stdout.splitlines()[:-1]
    found = [match.groups() for match in (re.search(r": (error|warning) ([\w-]+) ", line) for line in lines) if match]
    levels = {level for level, _ in found}
    got = next((level for level in ("error", "warning") if level in levels), "none")
    # The exit code is what a caller sees. A crash has one of its own.
    if result.returncode != (1 if got == "error" else 0):
        return f"{got} with exit code {result.returncode}", lines
    if others := {name for _, name in found} - {hazard}:
        return f"{got} of {', '.join(sorted(others))}", lines
    return got, lines


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--tool", type=pathlib.Path, default=ROOT / "build/shader-check/shader-check.exe")
    parser.add_argument("--dxc")
    args = parser.parse_args()
    dxc = find_dxc(args.dxc)

    failed = 0
    with tempfile.TemporaryDirectory() as temporary:
        folder = pathlib.Path(temporary)
        total = 0
        for file, stage, hazard in (("EqualityGuards.hlsl", "cs", "equality-guard"), ("NonUniformStores.hlsl", "ps", "nonuniform-store")):
            cases = [match.groups() for match in map(CASE.match, (HERE / file).read_text().splitlines()) if match]
            if not cases:
                sys.exit(f"no cases in {file}")
            for name, expected, _ in cases:
                module = compile_case(dxc, HERE / file, stage, name, folder)
                got, lines = reported(args.tool, module, hazard)
                total += 1
                if got != expected:
                    failed += 1
                    print(f"FAILED {name}: expected {expected}, got {got}")
                    print("\n".join("    " + line for line in lines))
        print(f"{total} cases, {failed} failed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
