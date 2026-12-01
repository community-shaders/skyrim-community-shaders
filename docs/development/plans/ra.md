# ra: ORG engine buffers (phase 2, R-A)

Lead notes, 2026-12-01. Item from the engine RE survey's FOLLOWUPS.md (L20, L61, L125-127, L139, L304): five engine buffer
creators were not hooked, so their buffers stayed out of ORG memory; and a thread census of buffer creation and release.

## Cause

`src/RenderGraph/Engine/Buffers/EngineBuffers.cpp` detoured three creators (SE 75473/75476/75481, AE 77259/77262/77268). The
device's `CreateBuffer` serves a VB/IB on ORG only on a thread inside one of them. The survey found five more functions that call
the device's `CreateBuffer` (vtable `+0x18` on `Renderer+0x48`) for a DEFAULT vertex or index buffer with initial data. Checked in
Ghidra on AE (decompiles, xrefs) and SE (signatures, call sites); the Address Library ids match the addresses:

| Creator | SE / AE | Args | Callers (AE) |
| --- | --- | --- | --- |
| `CreateTriShapeFromMemory` | 75474 / 77260 | 6 | `Utility::CreateTriShape` (77465), `FUN_1404a3ec0`, `FUN_140e52980` |
| `CreateTriShapeWithIndexBuffer` | 75475 / 77261 | 5 | `TESObjectLAND::CreateQuadGeometry` |
| `CreateDynamicTriShapeDataFromMemory` | 75482 / 77269 | 7 | `Utility::CreateDynamicTriShape` (77466) |
| `CreateSharedVertexBuffer` | 75502 / 77293 | 6 from the facade thunk (`0x1415158f0`) | skin partition load, `BlendWeightMorph` helpers, legacy skinned converter |
| `CreateIndexBuffer` | 75503 / 77294 | 3 | land, and two effect particle geometry functions (`FUN_1414c7c30`, `FUN_1414c7fb0`) |

`Utility::CreateTriShape` / `CreateDynamicTriShape` (75659/75660, 77465/77466) need no detour: each calls its FromMemory creator
directly on SE and AE. All callers reach the function entries (no inlined copies), so entry detours cover them.

## Changes

- `EngineBuffers.cpp`: one detour template over the engine function's own signature, and all eight creators detoured. The thread
  marker is now the creator, and the ORG buffer is named after it (`Engine::Skin VB`, `Engine::Land VB`, `Engine::Built VB`,
  `Engine::Partition IB`, `Engine::Shared IB`, ...), so VRAM dumps separate them. Per-creator served counters.
- `BufferCensus.cpp`, switch `CS_ORG_BUFFER_CENSUS=1` (cs-test key `org.buffer_census`): counts per thread the creator calls,
  buffers served or fallen back, and the engine's releases (`ReleaseTriShape` 75480/77267, `ReleaseDynamicTriShapeData`
  75492/77280, `ReleaseSharedVertexBuffer` 75506/77297, detoured only with the switch) and which of them drop the last reference
  of a shape whose buffers ORG owns. Threads without a description are named by start address. Logs every 600 frames when changed.
- Docs: p4.5-buffers.md (the eight creators; the static path is device-local memory through the upload service, not GPUUpload),
  render-graph.md (the switch), switches.json and the switch registry.

## Evidence

guest+vram-loads (Riverwood, Dragonsreach, Riverwood x2), census on: 15,801 ORG engine buffers, 210 MB, **0 fallbacks**. Newly
served: `CreateSharedVertexBuffer` 2,421 (skinned VBs, ~13 MB live), `CreateTriShapeFromMemory` 442, land VBs 220 (1.3 MB), the
shared land IB 1. Native Vulkan and native D3D12 the same (15,812 / 15,788, 212 MB, 0 fallbacks). The two dynamic creators
(75481/75482) had no calls in any scene run here.

VRAM, guest+vram-loads, second dump after each load (one run each):

| | dump 1 | dump 2 | dump 3 | DXVK allocated |
| --- | --- | --- | --- | --- |
| before (63d7b46d7) | 4687 MB | 4649 MB | 4649 MB | 152 MB |
| after | 4768 MB | 4578 MB | 4770 MB | 104 MB |

DXVK's chunks drop by 48 MB; device-local usage is within run-to-run noise. Native Vulkan: 4108/4068/4241 before, 4174/4132/4306
after, +64 MB at every dump (see What is left).

Thread census (guest+vram-loads; native the same within a few percent):

- Creators: the IO loader thread (a BSThread, start AE 68268) made 13,879 of the 15,801 buffers. The main thread made 1,189,
  among them 200 of the 220 land VBs and 764 skinned VBs (actor weight blending at attach). CS host workers made 43 skinned VBs,
  and in lane-combat 141 runtime shapes (`CreateTriShapeFromMemory`, hit decals by the look of it). The render thread made one;
  the startup movie thread (`MoviePlayer::PlaySequenceThread`, AE 90265) made 40 and released them.
- Last references of ORG-owned shapes: main thread 3,562 (cell and model unloads), the movie thread 40, every other thread 0.
  The IO and job threads release only references that are not the last (partition shapes at skin load, set sources).
- Safety: whichever thread drops the last D3D11 reference, the ORG buffer goes to the tripwire retire queue (a lock), and only the
  render thread drains it into `ReleaseAfterD3D11`. The upload service takes off-thread producers. So no release frees GPU
  memory or touches the graph off the render thread. Nothing needed fixing. DXVK's private-data store has no lock, but engine
  buffers get their tag before they are shared and are only read afterwards.

## Runs (stage `ra`, baseline stage `ra-base` = 63d7b46d7)

guest-quick, d3d11+quick, native-quick, native-d3d12-quick (reference match 0 wrong tiles); guest/native-vulkan/native-d3d12
+vram-loads with the census; guest+vram-loads before/after; native-vulkan+vram-loads before; guest and native-vulkan
+lane-combat with the census. SE 1.5.97 (`game.save=SETest`, TressFXSSE off, shot references off, `*TerrainHelper.esp` added to the SE profile and removed after): guest-quick and guest+vram-loads with the census, both passed. Every SE detour installed (no detour failures); vram-loads served 7,557 buffers (67 MB) with 0 fallbacks, all eight creators but the two dynamic ones called. On SE a CS host worker dropped 3 last references of ORG-owned shapes, which the retire queue covers like any other thread. All passed; shots checked by eye (quick shots match each mode's earlier runs; d3d11's start shot is
as dark as other leads' at that frame; Riverwood's weather varies by run). No crash or hang. The pre-existing `[ORG] engine draws`
errors (5-7 per guest run) appear in other leads' guest runs too.

## What is left

- Native Vulkan holds about 64 MB more device-local memory with the change at every dump, while ORG resources grow only 10-20
  MB; it looks like one more allocator block (slack). Native engine buffers were already ORG-allocator memory there (placed
  buffers, owner "Native engine buffers"); the change moves the new creators' buffers to `org::Buffer`, which allocates
  elsewhere. Next step: compare the two allocation paths' pools in `GpuBufferBacking::CreateUnique` and `MakePlacedBuffer`, or
  serve small native engine buffers through the placed path. Worth up to 64 MB in native only.
- RaceMenu-style body morphs that write a skinned VB with `UpdateSubresource` would now write an ORG buffer noted immutable
  (only the `UndeclaredAccess` check would notice). Not seen in the lab load order.

## Decisions

- No detour on `Utility::CreateTriShape` / `CreateDynamicTriShape`: the FromMemory creators cover them.
- The census stays behind a switch; the release detours exist only with it.

Proposed decision-log line: ra: the engine's eight VB/IB creators are served on ORG (skinned, land, runtime-built buffers too;
0 fallbacks, DXVK -48 MB in guest); the thread census shows last references drop on the main thread and the startup movie thread,
and the retire queue keeps every GPU free on the render thread, so no release fix was needed; native +64 MB allocator slack open.
