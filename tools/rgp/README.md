# RGP capture analysis

Scripts that read a Radeon GPU Profiler capture (`.rgp`) without RGP's UI: the DCLF capture's `amd/profile-1.rgp`, or one
taken with `RadeonDeveloperPanelCLI.exe -m profiling`. They answer "which labelled pass, which pipeline, and why", with
the shader's register, scratch and depth-test setup from the driver's own pipeline metadata.

They sit on top of [OpenRGP](https://github.com/FireBurn/OpenRGP), an open-source SQTT decoder, with `openrgp-cs.patch`
applied: it adds the `regs`, `trace`, `codeobjects` and `gfxwaves` commands, runs disassembly, decoding and matching on every
hardware thread (caching llvm-objdump's output in `%TEMP%/openrgp-isa-cache`), keeps each code object's RDF header (its hash), and lets
the kernel matcher run `llvm-objdump` on Windows.

## Setup

- OpenRGP CLI. It needs GCC or Clang (`__int128`, POSIX headers); MSVC does not build it. With MSYS2's UCRT64 toolchain:

  ```sh
  git clone https://github.com/FireBurn/OpenRGP && cd OpenRGP
  git checkout 655a855 && git apply <this repo>/tools/rgp/openrgp-cs.patch
  PATH=/c/msys64/ucrt64/bin:$PATH g++ -O2 -std=c++17 -pthread -Icore/include -DOPENRGP_HAVE_ZSTD core/src/*.cpp cli/src/main.cpp \
      -o build-ucrt/openrgp.exe -static -lzstd
  ```

  Point `OPENRGP` at the exe (`rgp_extract.py --openrgp` also takes it).
- `llvm-readobj` for the PAL metadata: any recent LLVM (`winget install LLVM.LLVM`) or the tool suite's
  `RadeonDeveloperToolSuite\utils\lc\opencl\bin\llvm-readobj.exe`. Override with `AMD_LLVM_READOBJ`.
- For disassembly, an `llvm-objdump` with the amdgcn target. The LLVM release build does not have it; the tool suite's
  copy (same folder as above) does. Set `OPENRGP_OBJDUMP` to it for OpenRGP's `kernels`/`cycles`/`dispatches`.
- Python with PyYAML. Run the scripts without `python -I`, which hides user site-packages.

## Use

```sh
python tools/rgp/rgp_extract.py <capture.rgp> <out-dir>            # minutes: one decode per shader engine, in parallel
python tools/rgp/rgp_report.py <out-dir> labels --top 40           # the longest debug-label sections
python tools/rgp/rgp_report.py <out-dir> binds --label cs.dclf.main-opaque
python tools/rgp/rgp_report.py <out-dir> shaders --label cs.dclf.colour.main --top 20
python tools/rgp/rgp_report.py <out-dir> occupancy --label cs.dclf.main-opaque
```

- `labels`: debug-label sections at command-processor time. The ORG render graph's pass names and DCLF's sub-ranges
  (`cs.dclf.colour.main`, ...) arrive as debug labels when the capture was taken with labels on.
- `binds`: the pixel and geometry shader bound for each draw inside a label, with the code object's VGPR/SGPR count,
  wave size, scratch (spills), and the pixel stage's `z_order` (0 late Z, 1 early Z then late Z, 2 re-Z, 3 early Z then
  re-Z) and `kill` (the shader can discard). The `cp-ms` column is how long the command processor waited before its next
  draw: a long wait means the GPU was behind, usually on that draw or the ones just before it.
- `shaders`: the traced waves in a label, by shader, with exec/wait/stall. One SIMD per shader engine is traced at
  instruction level, so this is a sample.
- `occupancy`: resident waves and launches over time, all waves.

`rgp_markers.py <seN.regs>` prints the raw marker timeline (draws, barriers, pipeline binds, labels) with label paths.

### Graphics shaders on RDNA3 (GFX11)

A GFX11 trace gives a graphics wave the last compute program's start address, so `shaders` above lists compute shaders inside
graphics passes, and their instruction counts are walks of the wrong code. `rgp_gfx.py` uses OpenRGP's `gfxwaves` instead,
which matches each traced wave against the pixel and NGG programs bound just before it began:

```sh
python tools/rgp/rgp_extract.py <capture.rgp> <out-dir> --se 0,1,2      # the RX 7800 XT has three shader engines
python tools/rgp/rgp_gfx.py match <capture.rgp> <out-dir>               # OPENRGP set; OPENRGP_MCPU defaults to gfx1101
python tools/rgp/rgp_gfx.py label <out-dir> cs.dclf.z.depth             # waves by code object and entry point
python tools/rgp/rgp_gfx.py insts <out-dir> 941 --entry 1360            # that entry's hottest ISA lines
```

`binds` names the pixel shader of each draw on GFX11 too (register 0x2C08); its geometry column reads GFX12's register and
shows nothing there.

### The capture's pipeline tables

A DCLF diagnostic capture lists every pipeline and stage DCLF made (`pipelines.csv`, `stages.csv`), and an AMD profile capture
also logs each pipeline's driver statistics (`DXVK_PIPELINE_STATS`). `dclf_pipelines.py` joins them:

```sh
python tools/rgp/dclf_pipelines.py <unzipped-capture> findings      # depth-test defects and advisories, by kind
python tools/rgp/dclf_pipelines.py <unzipped-capture> stats --grep "Lighting main"   # highest VGPRs first, with spills
python tools/rgp/dclf_pipelines.py <unzipped-capture> stage --module <ps_module>      # the DXC line that compiles it
```

- `findings`: `late-depth` (the stage writes memory without `[earlydepthstencil]` where early tests are safe: the pipeline
  writes no depth or stencil, or the stage drops no fragment and exports no depth), `early-depth-write` (early tests in a
  pipeline that writes depth or stencil for fragments the stage drops), `early-depth-export`, and the advisory
  `no-early-tests` (early tests are safe and the stage lacks them). The advisory matters on AMD: its driver treated DCLF's
  bindless stages as writing memory although their SPIR-V stores nothing, and tested them after shading, the water surface
  included. `binds` shows the result as `z_order` 0.
- The colour pass labels each plain bucket `cs.dclf.colour.bucket N: <name>` and each device-generated call
  `cs.dclf.colour.class N`, so `labels` and `binds --label` reach one pipeline, and its name is a row of `pipelines.csv`.

## What to keep in mind

- Times are shader-clock cycles (2.46 GHz on an RX 9070 XT). Label times are when the command processor reached the
  marker, not when the work ran; the CP queues ahead until its FIFOs fill, then stalls behind the GPU.
- AMD's Windows driver captures are AMD_RDF files. Their SQTT carries the driver's markers as user-data register writes
  (0xC342/0xC343) and the bound shaders as program-address register writes (GFX12: `0x2C08` pixel, `0x2C89` geometry),
  which `rgp_report.py` maps to code objects through the loader events.
- The driver names pipelines only if the application names them (`VK_EXT_debug_utils`); CS does not, so code objects are
  identified by index and hash. `binds` ties them to the labels and draws that used them, and the colour pass's bucket labels
  name the pipeline each draw used.
- An AMD capture in "Profile with instruction tracing" mode has every graphics wave's instructions, so `shaders` names graphics
  shaders too (without it they group as `gfx?`).
