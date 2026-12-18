"""Extract what the analysis scripts need from an RGP capture (AMD_RDF or radv .rgp) into a directory.

Writes, into <out>:
  se<N>.regs, se<N>.waves.csv   one OpenRGP `trace` decode per shader engine (run in parallel; each takes minutes)
  se<N>.markers.csv             the driver's SQTT markers of that SE, decoded (see rgp_markers.py)
  co/                           code object ELFs, objects.csv, loader.csv, pso.csv (OpenRGP `codeobjects`)
  shaders.json                  per code object: hash, load addresses, entry symbols and PAL metadata per hardware stage

Needs an OpenRGP build with the `trace` and `codeobjects` commands (see README.md), and AMD's llvm-readobj (shipped
with the Radeon Developer Tool Suite under utils/lc/opencl/bin) for the PAL metadata.

usage: rgp_extract.py <capture.rgp> <out-dir> [--openrgp EXE] [--readobj EXE] [--se 0,1,2,3] [--skip-trace]
"""
import argparse
import concurrent.futures as cf
import csv
import json
import os
import struct
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rgp_markers  # noqa: E402

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "cs-test"))
from cstest.paths import DEFAULT_ROOT  # noqa: E402

# OpenRGP built under the lab root (CS_TEST_ROOT), unless OPENRGP names it.
DEFAULT_OPENRGP = os.environ.get("OPENRGP", os.path.join(os.environ.get("CS_TEST_ROOT", str(DEFAULT_ROOT)), "OpenRGP", "build-ucrt", "openrgp.exe"))
# Any llvm-readobj decodes the PAL metadata notes (the LLVM release and AMD's tool-suite copy both do).
READOBJ_CANDIDATES = [os.environ.get("AMD_LLVM_READOBJ", ""), r"C:\Program Files\LLVM\bin\llvm-readobj.exe",
                      os.path.expandvars(r"%USERPROFILE%\Downloads\RadeonDeveloperToolSuite\utils\lc\opencl\bin\llvm-readobj.exe")]
DEFAULT_READOBJ = next((c for c in READOBJ_CANDIDATES if c and os.path.exists(c)), "llvm-readobj")


def elf_symbols(path):
    """Function symbols of an ELF64 code object: name -> (value, size), plus the end of its loadable image."""
    data = open(path, "rb").read()
    if data[:4] != b"\x7fELF" or data[4] != 2:
        return {}, 0
    shoff, = struct.unpack_from("<Q", data, 0x28)
    shentsize, shnum, shstrndx = struct.unpack_from("<HHH", data, 0x3A)
    phoff, = struct.unpack_from("<Q", data, 0x20)
    phentsize, phnum = struct.unpack_from("<HH", data, 0x36)
    image_end = 0
    for i in range(phnum):
        p_type, _flags, _off, vaddr, _paddr, _filesz, memsz, _align = struct.unpack_from("<IIQQQQQQ", data, phoff + i * phentsize)
        if p_type == 1:  # PT_LOAD
            image_end = max(image_end, vaddr + memsz)
    sections = [struct.unpack_from("<IIQQQQIIQQ", data, shoff + i * shentsize) for i in range(shnum)]
    for sh in sections:  # PAL code objects may carry no program headers: the allocated sections give the image
        if sh[2] & 0x2:  # SHF_ALLOC
            image_end = max(image_end, sh[3] + sh[5])
    syms = {}
    for sh in sections:
        if sh[1] != 2:  # SHT_SYMTAB
            continue
        strtab = sections[sh[6]]
        for k in range(sh[5] // 24):
            name_off, info, _other, _shndx, value, size = struct.unpack_from("<IBBHQQ", data, sh[4] + k * 24)
            if info & 0xF != 2:  # STT_FUNC
                continue
            end = data.index(b"\0", strtab[4] + name_off)
            syms[data[strtab[4] + name_off:end].decode()] = (value, size)
    return syms, image_end


def pal_metadata(readobj, path):
    """The amdpal.pipelines[0] metadata of a code object, through llvm-readobj --notes (YAML)."""
    try:
        import yaml
    except ImportError:
        raise SystemExit("PyYAML is needed for the PAL metadata: pip install pyyaml (and do not run with python -I)")
    out = subprocess.run([readobj, "--notes", path], capture_output=True, text=True).stdout
    start = out.find("amdpal.pipelines:")
    if start < 0:
        return {}
    end = out.find("\n...", start)
    class Loader(yaml.SafeLoader):
        pass
    Loader.add_constructor("!str", lambda loader, node: loader.construct_scalar(node))  # PAL tags some strings
    try:
        doc = yaml.load(out[start:end if end > 0 else None], Loader=Loader)
    except yaml.YAMLError:
        return {}
    pipes = doc.get("amdpal.pipelines") or []
    return pipes[0] if pipes else {}


def summarize_pipeline(meta):
    """The fields the reports use: per hardware stage register and scratch use, and the pixel stage's depth mode."""
    stages = {}
    for stage, hw in (meta.get(".hardware_stages") or {}).items():
        stages[stage.lstrip(".")] = {k.lstrip("."): hw.get(k) for k in (
            ".entry_point_symbol", ".vgpr_count", ".sgpr_count", ".scratch_memory_size", ".lds_size", ".wavefront_size",
            ".uses_uavs", ".writes_uavs", ".writes_depth", ".image_op")}
    regs = meta.get(".graphics_registers") or {}
    db = regs.get(".db_shader_control") or {}
    shaders = {}
    for api_stage, s in (meta.get(".shaders") or {}).items():
        h = s.get(".api_shader_hash") or [0, 0]
        shaders[api_stage.lstrip(".")] = {"api_hash": "%016x%016x" % (h[0], h[1]), "hw": [x.lstrip(".") for x in s.get(".hardware_mapping", [])]}
    ih = meta.get(".internal_pipeline_hash") or [0, 0]
    return {
        "type": meta.get(".type"),
        "internal_hash": "%016x%016x" % (ih[0], ih[1]),
        "stages": stages,
        "shaders": shaders,
        "z_order": db.get(".z_order"),
        "kill_enable": db.get(".kill_enable"),
        "z_export": db.get(".z_export_enable"),
        "exec_on_hier_fail": db.get(".exec_on_hier_fail"),
        "ps_wave32": (regs.get(".spi_ps_in_control") or {}).get(".ps_w32_en"),
        "num_interps": (regs.get(".spi_ps_in_control") or {}).get(".num_interps"),
        "color_formats": {k: v for k, v in (regs.get(".spi_shader_col_format") or {}).items() if v},
    }


def run_trace(openrgp, capture, out, se):
    t0 = time.time()
    prefix = os.path.join(out, f"se{se}")
    r = subprocess.run([openrgp, "trace", capture, prefix, "--se", str(se)], capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError(f"SE {se}: {r.stderr.strip()}")
    with open(prefix + ".markers.csv", "w", newline="") as f:
        rgp_markers.write_csv(rgp_markers.decode(rgp_markers.load_regs(prefix + ".regs")), f)
    return f"{r.stderr.strip()} [{time.time() - t0:.0f} s]"


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("capture")
    ap.add_argument("out")
    ap.add_argument("--openrgp", default=DEFAULT_OPENRGP)
    ap.add_argument("--readobj", default=DEFAULT_READOBJ)
    ap.add_argument("--se", default="0,1,2,3", help="shader engines to decode")
    ap.add_argument("--skip-trace", action="store_true", help="only extract code objects (the trace files exist)")
    a = ap.parse_args()
    os.makedirs(os.path.join(a.out, "co"), exist_ok=True)

    r = subprocess.run([a.openrgp, "codeobjects", a.capture, os.path.join(a.out, "co")], capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit(r.stderr)
    print(r.stdout.strip())

    pool = cf.ThreadPoolExecutor(max_workers=8)
    traces = [] if a.skip_trace else [pool.submit(run_trace, a.openrgp, a.capture, a.out, int(s)) for s in a.se.split(",")]

    co = os.path.join(a.out, "co")
    objects = list(csv.DictReader(open(os.path.join(co, "objects.csv"))))
    loads = {}
    for e in csv.DictReader(open(os.path.join(co, "loader.csv"))):
        if e["type"] == "0":
            loads.setdefault(e["hash0"] + e["hash1"], set()).add(int(e["base_address"], 16))

    def one(o):
        i = int(o["index"])
        path = os.path.join(co, f"co{i}.elf")
        hdr = bytes.fromhex(o["header"])
        h = "%016x%016x" % struct.unpack_from("<QQ", hdr, 8) if len(hdr) >= 24 else ""
        syms, image_end = elf_symbols(path)
        meta = summarize_pipeline(pal_metadata(a.readobj, path))
        return {"index": i, "hash": h, "bases": sorted("0x%x" % b for b in loads.get(h, ())), "image_size": image_end,
                "symbols": {k: list(v) for k, v in syms.items()}, **meta}

    shaders = list(pool.map(one, objects))
    with open(os.path.join(a.out, "shaders.json"), "w") as f:
        json.dump(shaders, f, indent=1)
    print(f"{len(shaders)} code objects -> shaders.json ({sum(1 for s in shaders if s['bases'])} with a load address)")
    for t in traces:
        print(t.result())


if __name__ == "__main__":
    main()
