# dxvk-memory: what DXVK holds in d3d11 and guest, and what it no longer needs to

Lead `dxvkmem`, 2026-12-10, branch `perf/dxvk-memory` (feat/render-camera 4c69b77ad5), worktree `org-port-worktrees/wt-a`,
stage `dxvkmem`. DXVK fork commit `37696e69` on submodule branch `perf/dxvk-memory` (from d05d1ec9cf). Follows
[memory-survey.md](memory-survey.md) (decision 516), which listed four DXVK items: dxbc-spirv IR builders (260 MB),
the shader cache LUT and loaded shaders (310 MB), pipeline libraries (190 MB) and hang checkpoints (72 MB). Config
`flight-mem-quick`, 1080p, RTX 5080.

## Method

memsurvey's probe (`_notes/memdiag/memsurvey-*`), uncommitted, with one change: the heap probe skips CS's and the
system's frames at the top of a stack, so DXVK's frames are recorded for large blocks too (memsurvey's large-block stacks
stopped at `malloc`). Sites were symbolised with `llvm-symbolizer` against the PDB of the DXVK build each run used. The
census (`HeapSummary`) gives the process heap's allocated and committed bytes. Before/after numbers come from runs without
the probe (`CS-AB-memory.csv`: private bytes and working set at each mark), three per variant and mode.

DXVK's own heap at `held-15` in d3d11 (`dm-diag-base-d11`, base DLL, heap probe):

| Owner | MiB | Blocks | Needed? |
|---|---|---|---|
| `DxvkShaderPipelineLibrary` objects (13.1 KB each) | ~110 | 6,500 + | the object yes, its size no: 12.6 KB of it is `DxvkPipelineBindings`' embedded lists |
| Shader cache LUT (`parseLut`: 134,560 entries, 408 B keys) | ~60 | 134,560 | the index yes; 336 B of each key is embedded stream-output storage, empty for all but stream-output GS |
| Loaded shaders' serialized IR (`loadCachedShaderLocked`) | ~130 | 7,500 | yes: every later pipeline variant is built from it (below) |
| `DxvkIrShader` objects (7.6 KB each) | ~45 | 6,500 | yes; 6.2 KB of it is four 32-entry I/O lists and the stream-output storage |
| Hang checkpoints (`DXVK_DEBUG=hang`) | 72 | 1 | test builds only (below) |
| dxbc-spirv passes in flight (`CsePass`, `SsaConstructionPass`) | 15-30 | | transient: background pipeline compiles still running |

## 1. dxbc-spirv IR builders: nothing is retained

memsurvey's 260 MB came from the commit probe, which keys each `NtAllocateVirtualMemory(MEM_COMMIT)` by its first caller.
DXVK links the static CRT, so its `malloc` is the process heap, and a commit at `Builder::Builder` is the process heap
growing a segment while a builder takes its first 754 KB layer (4096 x 184-byte `OpMetadata`, under the heap's 1016 KB
direct-allocation threshold). Every `dxbc_spv::ir::Builder` is a local: `DxvkIrShader::convertShader` builds the IR,
serializes it into `m_ir` and drops the DXBC converter (`m_baseIr = nullptr`); `getCode` deserializes `m_ir` into a fresh
builder per SPIR-V build. Held still, no builder or `Container` layer site is among the heap probe's 40 largest live
sites (all of 2 MiB or more). The pages those commits made hold
other blocks now or are the heap's free slack (the whole process heap: 1,320 MiB allocated, 1,461 committed). So the
IR builders are not a saving; the survey row double-counted heap commit under `dxvk_d3d11 VirtualAlloc`.

The serialized IR (`m_ir`) is what a later recompile needs: `getCode` lowers it per linkage (flat shading, GS topology,
dual-source blend, output swizzles, mismatched I/O, sample-rate shading) and per binding map, for pipeline libraries and
for every optimized pipeline. It stays.

## 2. Hang checkpoints: already off in shipping builds

`DxvkCheckpointBuffer` allocates its 72 MB ring (2^18 x 288 B) only with `DxvkDebugFlag::Hang`, which DXVK sets from
`DXVK_DEBUG=hang`. Nothing in DXVK defaults it. CS sets it only under `CS_RELEASE_PROFILE` (`XSEPlugin.cpp`, the
`Release` preset that `BuildReleaseProfile.bat` builds), and the lab's `base.toml` sets `dxvk.debug = "hang"` for every
run. The shipping build is the `ALL` preset (`BuildRelease.bat`, the release workflows), which has no
`CS_RELEASE_PROFILE`, and the package ships no `dxvk.conf` or `CommunityShaders.env`. No change was needed. (The
`CS_RELEASE_PROFILE` option's description calls itself "Shipping defaults"; the preset's description, "the release
profile ... the test builds' crash diagnostics", is the accurate one.)

## 3. Shader cache, loaded shaders and pipeline libraries: worst-case inline storage

What was held past need is embedded `small_vector` capacity in objects that live for the session:

- **`DxvkPipelineBindings`** (`dxvk_pipelayout.h`): 23 binding lists of 32 embedded descriptors, 12.6 KB, in every shader
  pipeline library (one per shader) and every graphics and compute pipeline. Most lists are empty or short. Embedded
  capacity 4: 2.3 KB; a longer list is allocated once when the pipeline is created and read through the same pointer.
- **`DxvkIrShaderCreateInfo::xfbEntries`** (`dxvk_shader_ir.h`): eight embedded stream-output entries, 336 B, in every LUT
  key (134,560 in the lab's cache) and every shader. Now a `std::vector` (24 B); only stream-output geometry shaders have
  entries. The cache file format and the key's hash and equality are unchanged.
- **`DxvkShaderIo`** (`dxvk_shader_io.h`): 32 embedded variables (1.5 KB); each shader holds four (inputs and outputs in
  the IR shader's metadata and in `DxvkShader`'s cached copy). Sixteen cover most interfaces.

Object sizes (PDB): pipeline library 13,104 -> 2,800 B, `DxvkPipelineBindings` 12,648 -> 2,344 B, `DxvkIrShader` 7,560 ->
4,176 B, `DxvkShaderMetadata` 3,168 -> 1,632 B, LUT key 408 -> 96 B.

Pipeline libraries are kept after the linked pipelines are built, and that is needed: a new render-state combination
fast-links from them. Their `VkPipeline`s live in the driver, not here.

## Results

Process heap held still in d3d11 with the first two changes (probe runs `dm-diag-base-d11` / `dm-diag-v1-d11`):
allocated 1,320 -> 1,215 MiB, committed 1,461 -> 1,343 MiB.

Without the probe, means of three runs each (private / working set MiB):

| Mode | Variant | fly-start | fly-1 | fly-end | held-15 |
|---|---|---|---|---|---|
| d3d11 | base | 10,302 / 4,665 | 10,575 / 5,386 | 11,933 / 5,993 | 11,015 / 5,881 |
| d3d11 | shrink | 10,404 / 4,671 | 10,409 / 5,314 | 11,732 / 5,897 | 10,974 / 5,856 |
| guest | base | 11,962 / 7,704 | 13,252 / 8,697 | 13,898 / 9,292 | 13,690 / 9,124 |
| guest | shrink | 11,949 / 7,691 | 13,188 / 8,589 | 13,809 / 9,090 | 13,610 / 8,998 |

From `fly-1` on, both modes are 40-200 MiB lower in private bytes and 25-200 MiB in working set; `fly-start` lands while
shaders still load and varies by 700 MiB between runs. The saving is the heap's 105-120 MiB; the rest of the 0.6 GB
memsurvey attributed to DXVK is needed (the IR), test-only (checkpoints) or was heap commit counted twice (the builders).
Load time (load start to world ready) is unchanged: d3d11 7.2-9.6 s before, 7.4-9.0 s after; guest 8.4-9.0 s before,
7.6-8.9 s after. `quick` passes in d3d11 and guest.

## Recommendations (trade-offs, not changed)

- **Read cached shaders' IR from the cache file on demand.** Shaders loaded from the cache keep a copy of the bytes the
  `.dxvk.bin` holds at a known offset: about 130 MiB in d3d11. `getCode` could read them back per SPIR-V build instead.
  The cost is a file read and checksum on every pipeline library and optimized pipeline compile, and a fallback when the
  cache is reopened write-only (which truncates it). Worth it only if compile-time reads stay in the OS file cache.
- **Prune the shader cache.** The lab's cache holds 134,560 shaders (1.9 GB on disk); a run loads about 7,500. Every
  CS shader change adds entries and none leave, so the LUT and the file grow for every user across updates. A compaction
  that drops entries unused for some sessions would bound both; the price is a recompile when an old variant comes back.
- **Checkpoint ring size in test builds.** 72 MB for 2^18 checkpoints of 280-character text. A smaller ring or shorter
  text would cut it for release-profile builds; the price is less history in a hang report.

## Decisions taken without the user

- The diagnostics stay uncommitted (the probe's frame-skip change is in this note's Method).
- Embedded capacities 4 (binding lists) and 16 (shader I/O): small enough that a held object is near its contents, large
  enough that common lists don't allocate.
- No change for the hang checkpoints: shipping already leaves them off.
