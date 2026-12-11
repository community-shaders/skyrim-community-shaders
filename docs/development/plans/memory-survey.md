# memory-survey: where the process's memory goes, in every mode

Lead `memsurvey`, 2026-12-10, branch `feat/memory-survey` (feat/render-camera 2dfe755951), worktree
`org-port-worktrees/cellfly`, stage `memsurvey`. Config `flight-mem-quick` (two legs of cellfly seed 1 at 9000 u/s, marks
`fly-start` after the load, `fly-1`, `fly-end`, `held-15`), 1080p, RTX 5080. The graph modes' excess over D3D11 and its
growth over a flight are lead `memgap`'s ([flight-memory.md](flight-memory.md)). This survey covers what every mode
holds.

## Method

The diagnostic build is not committed. It extends memflight's `AllocProbe` (`_notes/memdiag`):

- **Region census** at every mark. A `VirtualQuery` walk over the process gives committed private, mapped and image memory.
  Private regions are split into those the `NtAllocateVirtualMemory` hooks saw and those they did not. Unseen regions are
  grouped by size, protection and `QueryVirtualMemoryInformation` flags, with page residency (`QueryWorkingSetEx`) and the
  first bytes of samples. `HeapSummary` reports every NT heap.
- **D3DKMT hooks** on win32u's `NtGdiDdDDI*` entry points, keyed by the first frame outside the drivers. Each call records
  the commit charge it added. This finds who makes the regions the kernel maps.
- **Process heap probe**: `RtlAllocateHeap`/`RtlFreeHeap`/`RtlReAllocateHeap` on `GetProcessHeap()`. Live blocks of 256 B
  or more are kept by their 14-frame call stack. It overcounts by about 0.4 GB against `HeapSummary`, and its own nodes add
  memory, so its runs are only for attribution.

Engine Fixes sends the game's allocator, its scrap heap, Scaleform, Havok and the render pass cache to tbbmalloc, which is
statically linked in `EngineFixes.dll`. SkyrimSE.exe's CRT imports go there too. Every other DLL's `malloc`/`new` (CS,
DXVK, drivers) uses the process heap through the UCRT.

## Survey

Held still 15 s after the flight (`held-15`). The d3d11 column is run `ms-d11-tracy`. The native-vulkan column is run
`ms-vk-tracy`, with the heap split from `ms-vk-heap`. Private (commit) MiB.

| Owner | d3d11 | native-vulkan | Resident? | Needed? |
|---|---|---|---|---|
| **Total committed private** | 10,836 (working set 5,892) | 23,280 (working set 18,444) | | |
| NVIDIA Vulkan driver: commit charged for device-local memory (32 MB write-combined regions the kernel maps, one per device-local block) | 4,160 (130) | 3,392 (106) | almost none (0-1 of 64 sampled pages) | driver-imposed: see below |
| Other kernel-mapped GPU memory (64-85 MB write-combined regions with data, host-visible chunks) | ~700 | ~700 | yes | yes |
| Process heap (`HeapSummary`, allocated) | 1,325 | 12,804 | yes | see below |
| - DXVK (pipeline libraries 190, shader cache LUT and loaded shaders 310, hang checkpoints 72) | ~610 | ~70 | | partly: below |
| - CS: SIE shader cache blobs | 181 | 186 | | blobs back the "compiled" state; see recommendations |
| - CS: ImGui font files (`ImFileLoadToMemory`, 4 files) | 54 | 54 | | yes: 1.92's dynamic fonts rasterise from them |
| - CS: ORG shader store index | 43 | 43 | | yes |
| - Tracy's symbol tables (dbghelp: SymInitialize plus every module's PDB) | 212-268 | ~200 | | **no**: fixed |
| - DCLF scene, water captures, graph shader copies (memgap's) | ~0 | ~10,000 | | memgap |
| Engine Fixes tbbmalloc (game heap: forms, Havok, Scaleform, audio, BSResource) | 1,722 | 2,115 | yes | game-owned |
| nvoglv64 user-mode (driver heap, compiler) | 1,340 | 1,695 | mostly | driver |
| dxvk_d3d11 VirtualAlloc (dxbc-spirv IR builders' 4096-op metadata layers, 260 MB at one site) | 584 | - | yes | see recommendations |
| CommunityShaders.dll direct VirtualAlloc | 172 (806 before the Tracy fix) | (in the heap above) | | |
| Tracy's per-thread queue producers | 0 (634 before) | 0 (~600 before) | | **no**: fixed |
| nvapi, nvgpucomp, D3DCompiler, Steam tier0, nvcuda | ~350 | ~500 | | other modules |
| Mapped files (`nvph` 256 MB is NVIDIA's pipeline cache) | 150-405 | 143-399 | shared | |
| Images (not private) | 884 | 901 | | |

Other mods' DLLs (HDT-SMP, skee, JContainers, ...) allocate through tbbmalloc or the process heap. Each is under 15 MB of
heap blocks, except `hdtsmp64.dll` at about 4 MB of large blocks. Audio (XAudio2, dsound, bink) has its own NT heaps of
under 6 MB. BSA read buffers and BSResource streams are inside tbbmalloc. `bLoadArchiveInMemory=1` keeps
`Skyrim - Animations.bsa` (vanilla, about 30 MB) in memory.

### The 32 MB write-combined regions (3.4-5 GB)

These are the "32 MB regions the old probe never saw being committed" from flight-memory.md. They are not the game heap.
The D3DKMT hooks show that the kernel makes them during `NtGdiDdDDICreateAllocation`, called by `nvoglv64.dll`
(`dxcore.dll+29cd1`), for every device-local block:

- d3d11: DXVK's `DxvkMemoryAllocator::allocateDeviceMemory` from `allocateChunkInPool`/`createImageResource`
  (`ms-d11-heap`: 195 calls, 6.2 GB created, 3.0 GB destroyed).
- native-vulkan: BasicRHI's `VkAllocateDeviceMemory` from `rhi::ma::BlockVector::CreateBlock` (`ms-vk-heap`: 98 calls,
  3.6 GB).

They are private, `PAGE_READWRITE | PAGE_WRITECOMBINE`, and nearly all their pages were never touched. Their total follows
the device-local memory allocated: about 0.7-0.8 of it in both Vulkan modes. So the NVIDIA Vulkan driver charges process
commit for system-memory backing of device-local allocations. They are commit, not RAM. They count in private bytes (what
`CS-AB-memory.csv` and memgap's baselines measure) and in the system commit limit, but not in the working set or in Task
Manager's memory column. DXVK enables `VK_EXT_pageable_device_local_memory`; BasicRHI does not, and the regions are the
same, so that extension is not the cause. Native D3D12 shows fewer (1.6 GB of 32 MB regions in d12mem's `dm-d12p`).
Nothing on our side frees them except allocating less device-local memory.

## Texture data in CPU memory

Nothing keeps a texture's initial data after it is uploaded:

- **Native modes** (`EngineTextureHooks.cpp` -> `EngineTextures::MakeNative`, `NativeDeviceResources.cpp`). Engine textures
  are copied into ORG's producer batch (`UploadInstance::StageProducer`, 4 MB persistently mapped pages), and the batch
  is reused or dropped. Exempt textures use one Upload buffer each, kept in the immediate slot's keep list until the
  timeline passes. `UpdateSubresource` uses a temporary upload buffer. Images are device-local, and no game texture is
  made in host memory. Host-visible GPU memory in native-vulkan totals 640-916 MiB (`ms-vk-tracy` VRAM json:
  "ORG allocated" 527-654 MiB in system memory, live resources 110-290 MiB, `org.staged-uploads` 32-48 MiB, the rest
  allocator blocks, the upload page ring capped at 128 MB, and frame arenas).
- **DXVK** (d3d11, guest). DEFAULT/IMMUTABLE textures have map mode NONE, and the initializer's staging slice is freed when
  the GPU is done (at most 3x48 MB in flight). DXVK's system-memory heap holds 176 MiB allocated and 29-47 MiB used
  (`ms-d11-tracy`).
- **Game**. CS's `LoadDDS`/`CreateD3DResources`/`LoadTextureFromStream` hooks only pass pointers. TextureStreaming's window
  reads are freed after creation.

Two retained copies exist by design. In native modes, a DYNAMIC texture keeps a full-size Upload staging copy (Bink only),
and buffers created with initial data outside the engine's geometry path live in Upload memory for their lifetime. Both are
small here (`CS/DrawcallLimitFix` 9 MiB of system-memory buffers).

## Savings made

Both are in the Tracy port (`cmake/ports/tracy`). ORG and BasicTelemetry link Tracy with `TRACY_ENABLE` in every build that
does not set `CS_NO_TRACY` (no preset sets it), shipping builds included. With `TRACY_ON_DEMAND`, an unconnected profiler
records nothing, yet it held:

1. **Per-thread queue producers, 600-630 MiB.** Tracy's `thread_local` producer token made a moodycamel producer, with its
   first block from rpmalloc, for every thread at thread attach. The new `delayed-init` port feature (`TRACY_DELAYED_INIT`;
   Tracy's CMake has no option for it, so the portfile adds one) makes a thread's producer on its first enqueue. On demand,
   enqueues happen only while a profiler is connected. The define is part of the client's mangled names, so it is a public
   define of `TracyClient`.
2. **Symbol tables, 230-270 MiB.** Tracy's symbol worker ran `InitCallstack` at startup: `SymInitialize(invade)` and every
   module's PDB, CS's own included. On demand, the patched worker waits for the first connection before loading them, and
   symbols are only resolved for a connected profiler. Without a connection, shutdown returns as the unconnected loop does.

| Run (diagnostic build, same probes in each pair) | fly-start | fly-1 | fly-end | held-15 |
|---|---|---|---|---|
| d3d11 before (`ms-d11-census`) | 11,416 | 11,404 | 12,666 | 11,838 |
| d3d11, delayed init (`ms-d11-tracy`) | 10,853 | 10,869 | 11,965 | 11,052 |
| native-vulkan before (`ms-vk-census`) | 12,599 | 16,435 | 18,321 | 24,313 |
| native-vulkan, delayed init (`ms-vk-tracy`) | 11,975 | 15,699 | 17,673 | 23,547 |
| d3d11 with heap probe, delayed init only (`ms-d11-tt`, run deleted) | 10,928 | 10,855 | 11,989 | 11,001 |
| d3d11 with heap probe, plus deferred symbols (`ms-d11-sym`) | 10,607 | 10,409 | 12,200 | 11,222 |

Private MiB. Delayed init: CS's committed memory went from 806 to 172 MiB (d3d11, AllocProbe by module), and private bytes
fell 0.55-0.79 GB in d3d11 and 0.62-0.77 GB in native-vulkan. Deferred symbols: dbghelp's 234-268 MiB of heap at
`fly-start` are gone (d3d11 fly-start -321 MiB, fly-1 -446 MiB). From `fly-end` on, the test's own `vram-json` steps load
symbols for VRAM attribution (`Vram::Debug::DescribeFrame`), so later marks still carry them in test runs. In play,
nothing loads them unless the VRAM debug page attributes unowned resources.

Tracy still profiles on demand. `tracy-capture` connected to the running game 7 s after launch and recorded 8 s. Native-vulkan
(`ms-vk-tt7`) gave an 8.7 MB trace with 127 zone kinds (ORG's graph, persistent tickets and uploads, from the render,
worker and copy threads). d3d11 (`ms-d11-tt6`, ORG off) connected and recorded the few zones that mode emits.

## Recommendations (user decisions, not code)

- **Judge RAM by working set, and commit separately.** In the Vulkan modes, 3.4-4.2 GB of private bytes is the NVIDIA
  driver's untouched commit for device-local memory. Private bytes over-state RAM by that much, in d3d11 too (working set
  5.9 GB against 11 GB private). The baselines would read more truly with both columns.
- **Shader bytecode copies.** CS keeps every compiled shader's blob in `ShaderCache::shaderMap` (181 MiB). The native
  graphs keep more copies of the same bytecode (memgap's area, measured at `fly-start` in native-vulkan):
  `org::services::ShaderArtifact` 353 MiB, `Tripwire::CreatePixelShader` 230 MiB, `Pipeline::ShaderDescription`
  230 MiB, DCLF `ShaderPrograms` 308 MiB. The map's non-null blob is also what marks a shader compiled
  (`ShaderCache.cpp:3582`), and native consumers read blobs later (`:3659`). Dropping or sharing them changes when
  shaders recompile, so it needs its own design. It is not a safe local change.
- **DXVK (d3d11 and guest).** dxbc-spirv's IR builders hold 260 MiB of 4096-entry `OpMetadata` layers
  (`Builder::Builder` from `DxvkIrShader::getCode`). DXVK's shader cache LUT and loaded shaders take 310 MiB, its pipeline
  libraries 190 MiB. These are in the DXVK fork; whether the IR should be dropped after compilation is a DXVK change for its
  owner.
- **DXVK hang checkpoints, 72 MiB.** `DXVK_DEBUG=hang` (base.toml, and release-profile test builds by default) allocates a
  `DxvkCheckpointBuffer`. Keep it for test builds; check that shipping builds leave it off.
- **Game settings the user may tune:** `bLoadArchiveInMemory`/`sArchiveToLoadInMemoryList` (Animations.bsa, small),
  `uExterior Cell Buffer=36` (cells kept loaded: the game heap's share), and grass and LOD distances, which drive both the
  game heap and device-local memory, and with it the driver's commit.

## Decisions taken without the user

- The diagnostics stay uncommitted (archived as `org-port-worktrees/_notes/memdiag/memsurvey-AllocProbe.h`, `memsurvey-hooks.diff` and `memsurvey-heapsum.py`; `CS_AB_PROBE=1` turns them on): the heap probe costs CPU and memory,
  and the D3DKMT and census parts only serve surveys.
- Tracy's fixes are port-level and only take effect with `TRACY_ON_DEMAND`; the always-on profile (no on-demand) is unchanged.
- No change to `ShaderCache`'s blob retention, DXVK, or ORG's upload pools. The pools are bounded (warm ring 128 MB,
  producer batches over 32 MB dropped at the next staging) and measured small held still (`org.staged-uploads` 32-48 MiB).
