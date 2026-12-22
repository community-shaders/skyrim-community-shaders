#!/usr/bin/env python3
"""Turns the machine code in an Intel GPU capture into assembly.

    python tools/intel-isa.py CS-Capture-....zip [--out DIR] [--platform xehpg|xe2|xelp]

An Intel GPU capture (docs/dclf-test-build.md) holds, for a few pipelines, the data of a Vulkan pipeline cache with only that pipeline in
it (intel/isa/*.bin). Intel's driver stores the machine code there as is, in a layout it does not document. Each stage's code is found by
its length: the capture's log has the driver's instruction count of every stage (the PipelineStats lines), and only a run of that many
valid instructions with the marks of a whole stage is taken.

The disassembler is Intel's own, iga64.dll, which every Intel graphics driver for Windows installs. This runs on any PC with one; pass
--iga for a copy elsewhere. The platform is that of the GPU the capture came from: xehpg for Arc A-series and Core Ultra series 1 and 2
(H and U), xe2 for Arc B-series.
"""

import argparse
import collections
import csv
import ctypes
import glob
import io
import pathlib
import re
import sys
import zipfile

# iga.h: IGA_GEN(major, minor) is major << 24 | minor.
PLATFORMS = {"xelp": 1 << 24 | 0, "xehpg": 1 << 24 | 2, "xe2": 2 << 24 | 0}
DRIVER_STORE = r"C:\Windows\System32\DriverStore\FileRepository\iigd_dch*\iga64.dll"


class ContextOptions(ctypes.Structure):
    _fields_ = [("cb", ctypes.c_size_t), ("gen", ctypes.c_uint32)]


class DisassembleOptions(ctypes.Structure):
    _fields_ = [(name, ctypes.c_uint32) for name in ("cb", "formatting", "reserved0", "reserved1", "decoder", "base_pc")]


class Disassembler:
    def __init__(self, library: str, platform: int):
        self.dll = ctypes.CDLL(library)
        self.context = ctypes.c_void_p()
        options = ContextOptions(ctypes.sizeof(ContextOptions), platform)
        if status := self.dll.iga_context_create(ctypes.byref(options), ctypes.byref(self.context)):
            sys.exit(f"{library} refused the platform (status {status})")

    def text(self, code: bytes) -> tuple[int, str]:
        options = DisassembleOptions(ctypes.sizeof(DisassembleOptions), 1, 0, 0, 0, 0)
        out = ctypes.c_char_p()
        status = self.dll.iga_context_disassemble(self.context, ctypes.byref(options), code, len(code), None, None, ctypes.byref(out))
        return status, (out.value or b"").decode("latin1")

    def stage(self, data: bytes, instructions: int) -> list[tuple[int, str]]:
        """Where a stage of this many instructions starts, and its assembly. Code read from the wrong place can look valid for a long way,
        so everything known of a stage must hold: it starts 12 bytes into a 64 byte line, after a header that ends in zeroes, every
        instruction is valid, and one of the last ends the thread (the driver counts the few after it too)."""
        found = []
        for start in range(12, len(data), 64):
            if any(data[start - 4 : start]):
                continue
            end = start
            for _ in range(instructions):
                if end + 16 > len(data) or data[end] & 0x7F == 0:
                    break
                end += 8 if data[end + 3] & 0x20 else 16  # the compaction bit
            else:
                status, text = self.text(data[start:end])
                if status == 0 and "illegal" not in text and any("EOT" in line for line in text.splitlines()[-16:]):
                    found.append((start, text))
        return found


def statistics(log: str) -> dict[str, dict[str, int]]:
    """Per pipeline, each compiled stage's instruction count."""
    found: dict[str, dict[str, int]] = collections.defaultdict(dict)
    for name, stage, count in re.findall(r"PipelineStats: (.*?) \| (.*?): Instruction Count=(\d+)", log):
        found[name][stage] = int(count)
    return found


def summary(text: str) -> str:
    instructions = [line for line in text.splitlines() if re.match(r"\s*(\([^)]*\)\s*)?[a-z]", line)]
    messages = collections.Counter(
        "scratch read" if "scratch block read" in line else "scratch write" if "scratch block write" in line else "other send"
        for line in instructions if re.search(r"\bsendc?\.", line)
    )
    return f"{len(instructions)} instructions; " + (", ".join(f"{n} {kind}s" for kind, n in messages.most_common()) or "no sends")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("capture", type=pathlib.Path)
    parser.add_argument("--out", type=pathlib.Path, help="default: a folder beside the capture")
    parser.add_argument("--platform", choices=PLATFORMS, default="xehpg")
    parser.add_argument("--iga", help="iga64.dll, when not the installed driver's")
    args = parser.parse_args()

    library = args.iga or next(iter(sorted(glob.glob(DRIVER_STORE), reverse=True)), None)
    if not library:
        sys.exit("no Intel graphics driver on this PC: pass --iga with a copy of iga64.dll")
    disassembler = Disassembler(library, PLATFORMS[args.platform])
    out = args.out or args.capture.with_name(args.capture.stem + "-isa")

    missing = 0
    with zipfile.ZipFile(args.capture) as capture:
        names = capture.namelist()
        index = next((name for name in names if name.endswith("intel/isa/index.csv")), None)
        if not index:
            sys.exit("the capture has no intel/isa: it was taken without the Intel GPU capture, or the pipelines gave no code")
        stats: dict[str, dict[str, int]] = {}
        for name in names:
            if name.endswith(".log"):
                for pipeline, stages in statistics(capture.read(name).decode("utf-8", "replace")).items():
                    stats.setdefault(pipeline, {}).update(stages)
        out.mkdir(parents=True, exist_ok=True)
        for row in csv.DictReader(io.StringIO(capture.read(index).decode("utf-8"))):
            data = capture.read(index.rsplit("/", 1)[0] + "/" + row["file"])
            print(f"{row['file']}: {row['pipeline']} ({row['objects']} objects, {len(data)} bytes)")
            stages = stats.get(row["pipeline"], {})
            if not stages:
                missing += 1
                print("  no PipelineStats line in the log")
            for stage, count in stages.items():
                found = disassembler.stage(data, count)
                if len(found) != 1:
                    missing += 1
                    print(f"  {stage}: not in the data ({len(found)} matches for {count} instructions)")
                    continue
                start, text = found[0]
                path = out / f"{pathlib.Path(row['file']).stem}-{re.sub(r'[^A-Za-z0-9]+', '-', stage)}.asm"
                path.write_text(f"// {row['pipeline']}\n// {stage}, {count} instructions, at byte {start:#x} of {row['file']}\n{text}", encoding="utf-8")
                print(f"  {stage}: {summary(text)} -> {path}")
    if missing:
        print(f"{missing} not disassembled. The cache data can lack a pixel shader's wider SIMD versions; if every stage is missing, the driver's layout has changed.")
    return 1 if missing else 0


if __name__ == "__main__":
    sys.exit(main())
