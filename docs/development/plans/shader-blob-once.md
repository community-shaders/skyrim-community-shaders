# shader-blob-once: each shader binary held once

Lead `shaderblob`, 2026-12-10, branch `feat/shader-blob-once` (feat/render-camera c224e11fe4, decisions up to 517),
worktree `org-port-worktrees/cellfly`, stages `shaderblob0` (base plus the census below) and `shaderblob`. Config
`flight-mem-quick` (two legs of cellfly seed 1 at 9000 u/s; marks `fly-start`, `fly-1`, `fly-end`, `held-15`), 1080p,
RTX 5080. Follows decision 516's open item (`memory-survey.md`, "Shader bytecode copies") and decision 517
(`graph-memory.md`).

## Method

An uncommitted census (`ShaderBytesCensus`) counts the live bytes of every holder of shader binaries, by counters in the
holders' constructors and destructors, plus the ORG compiler's memory cache walked under its lock. The `mark` test command
logs one `[CENSUS]` line per mark. These are logical bytes (the binaries' sizes), without allocator overhead.

## Copy map (before)

Native-vulkan, `held-15`, run `sb0-vk` (D3D12 in brackets, run `sb0-d12`; D3D11 `sb0-d11`).

| Holder | Format | Made by | Read by | MB | Items |
|---|---|---|---|---|---|
| `SIE::ShaderCache::shaderMap` blob (`SharedBlob`) | DXBC (FXC; DXC-built image-space blurs carry SPIR-V for DXVK) | `AddCompletedShader`, a copy of the compile's blob | `ClaimCompilation`'s cache hit: a second descriptor with the same define set. Its presence also answered "compiled?" for `CompilationSet::Add` and `Complete` | 187 [187] (d3d11 187) | 3,267 |
| `Pipeline::ShaderDescription` | DXBC, the same bytes | the `ID3D11Device::Create*Shader` detours (graph modes), for every shader any code creates | `WrapShader` only, to hand the bytes to the Tripwire handle | 252 [252] | 19,334 |
| Tripwire shader handles (`ShaderHandle::copy`) | DXBC, the same bytes | `DeviceHandle::Create*Shader` on the native device (every CS shader in the native modes) | nothing: `Tripwire::ShaderBytecode` had no caller | 253 [253] | 19,370 |
| Tripwire input layouts (`vsBytecode`) | DXBC signature | `DeviceHandle::CreateInputLayout` | nothing | 0 | 1 |
| DCLF stage cache (`Stage::artifact`) | SPIR-V [DXIL] | each stage's compile completion | `FinishEntry`, fingerprints | 254 [117] | 3,183 [2,994] |
| DCLF programs (`Program`, `ShadowProgram`, `DrawProgram`, `ForwardProgram`) | SPIR-V [DXIL], copies of the stage cache's bytes | `FinishEntry` and `CompileProgram` | the four pipeline builders, during a build | 326 [140] | 636 [540] |
| ORG compiler memory cache | SPIR-V [DXIL] | ORG `RasterProgram`/`ComputeProgram` stage requests (`keepInMemory` defaulted on) | a later request of the same key; Loads run on build threads | 94 [50] | 2,459 |
| Engine `BSGraphics::VertexShader` (inline after the struct) | DXBC | CS's `CreateVertexShader` | the engine (input layouts) | not counted | |

Programs total more than the stages because stages are shared between programs (a family's pixel stage fills three slots,
the same pulled stage serves several programs), and each program copied each slot.

So in native Vulkan about 1.37 GB of binaries were held where about 0.25 GB is needed: the DXBC was held three times (and
no CS code read two of those copies), and each SPIR-V stage on average 2.3 times. DXBC and SPIR-V/DXIL are different
binaries of the same source; they are not duplicates of each other.

## Design

One owner per distinct binary, and no owner where nothing reads the bytes:

- **Engine DXBC (graph modes): no CS copy.** Nothing reads it: the native pipelines are built from the HLSL sources
  (DCLF's `ShaderPrograms`), and the reader of the descriptions' bytecode (the engine-state pipeline translation) was
  removed in c16928f016. `ShaderDescription`, `RecordShader`, `FindShader` and the three shader-creation detours are gone,
  Tripwire shader handles keep no bytecode (`Tripwire::ShaderBytecode` removed), and input layout handles keep only their
  elements. The D3D11 runtime (DXVK) keeps its own copy as before.
- **SIE: "compiled" is the status, not the blob.** `ShaderCacheResult::status == Completed` marks a shader compiled
  (`IsShaderCompleted`, which replaces `GetCompletedShader`; it keeps the source-modified check). The map keeps the bytes
  only when the shader store does not save them (disk cache off, `Util::ShaderStoreSaves`). Otherwise a later request for
  the same key, the only reader, takes `ClaimCompilation`'s existing "compiled, no bytes" path and reads them back from the
  store (a store hit: a pack read, no compile). The shader objects made from a compile's blob are unchanged; the engine's
  vertex shader keeps its inline copy, which it needs.
- **DCLF: the stage cache's artifact is the one copy of each stage.** `StageBinary` is an immutable, refcounted view of
  an artifact's bytes (an aliasing `shared_ptr` that keeps the artifact alive). Program structs hold `StageBinary`s, not
  vectors, so a program and every pipeline build made from it reference the stage cache's bytes. Lifetimes are unchanged
  or longer: a build holds its program, the program holds its stages' artifacts, and a sources-generation move that drops
  the stage cache leaves in-flight builds with the bytes they reference. Rebuilds (`CompileProgram`, the registry's hot
  reload) share their freshly compiled artifacts the same way.
- **ORG programs: no memory cache when the store is persistent.** `program_build::MakeRequest` sets `keepInMemory` only
  when the compiler's store does not save artifacts (new `ShaderStore::Persistent`). A later `Load` or rebuild of the same
  stage reads it back from the store, on a build thread.

Not kept on disk instead of in memory: DCLF's stage cache. Its bytes serve pipelines that new keys, new targets and format
changes build during play, on the pipeline lane; reloading each from the store would add a store read to every such
build. Dropping a stage's bytes once every program that uses it is built, and reloading on demand, is possible but is a
latency change on the lane, so it is left as an open item.

## Why four pipeline builders

All four live in one `DrawPipelines::Impl`, run on one pipeline lane, take programs from `ShaderPrograms`, and share
`PipelineDesc`, `Parse`/`Check*Bindings`, `MakeLive` (hot reload through the pipeline registry) and `RequestBuild` (the
build executor). What differs is what each builds and how its pipelines are consumed:

| Builder | Builds | Stages | Targets and state | Consumed | Rebuilt when |
|---|---|---|---|---|---|
| `MainPipelines` | Lighting and program-family keys: Z-prepass, colour, pulled (plain-draw) colour and depth, focus marks, forward and decal, deferred-range pipelines | `Program`: 8 stages (device-generated and pulled builds, depth-only and depth-texture variants) | main targets; the engine's blend, depth, stencil and raster state read from the render thread per key | indirect pipeline sets grouped by state class (device-generated commands), and handles for plain draws | targets or formats change, state contradictions, sources move |
| `ShadowPipelines` | shadow and occlusion casters per Utility technique | `ShadowProgram`: vertex, pixel | depth only (D16); the shadow views' raster states (bias, clamp) | the shadow pipeline set | depth format, raster state ids, sources move |
| `ForwardPipelines` | forward views (Lighting forward programs and draw-family forward programs) and the refraction pipeline | `ForwardProgram`, `ShadowProgram` (refraction) | each view's own targets; fixed state | by handle per view | a view's targets change, sources move |
| `FamilyPipelines` | draw families (sky, water, blood, precipitation, shadow mask, ...): depth plus one or two colour pipelines | `DrawProgram`: 4-6 stages | main targets; the family's blend | by handle | with the main set (targets), contradicted recorded states, sources move |

`PipelinePrecompile` is not a builder: it feeds manifest keys to the same request paths before play.

Recommendation: keep the four request/admit paths (their consumers differ: indirect sets with state classes for main and
shadow, handles for forward, family and refraction), but share a common core. The program kinds are now thin: each is a
fixed list of `StageBinary` roles plus a fingerprint, so one `StageSet` type with named roles could replace the four
structs and the four `ProgramEntry` instantiations. The request cycle (find program, park on its id, `MakeLive`,
`RequestBuild`, push a completion, admit, publish) is written four times and could be one template over the key and
consumer. Neither fell out of this change, so neither is done here.

## Before and after

Same census build for both: before is the base (`shaderblob0`), after is the change (`shaderblob`). Private bytes and
working set, MiB. Lab runs vary by a few hundred MiB between runs, and other leads' builds loaded the CPUs during all of
them.

| Mode | Build | fly-start private | fly-start working set | held-15 private | held-15 working set |
|---|---|---|---|---|---|
| native-vulkan | before (`sb0-vk`) | 11,155 | 7,244 | 13,496 | 8,938 |
| native-vulkan | after (`sb-vk`) | 10,057 | 6,130 | 12,327 | 7,906 |
| native-d3d12 | before (`sb0-d12`) | 10,533 | 6,665 | 12,743 | 7,973 |
| native-d3d12 | after (`sb-d12`) | 9,441 | 6,289 | 11,578 | 7,519 |
| d3d11 | before (`sb0-d11`) | 10,549 | 4,845 | 11,086 | 6,099 |
| d3d11 | after (`sb-d11`) | 10,270 | 4,600 | 11,025 | 5,747 |

Census at `held-15`, MB (before / after):

| Holder | native-vulkan | native-d3d12 | d3d11 |
|---|---|---|---|
| SIE blobs | 187 / 0 | 187 / 0 | 187 / 0 |
| ShaderDescription | 252 / 0 | 252 / 0 | - |
| Tripwire shader copies | 253 / 0 | 253 / 0 | - |
| DCLF stage cache | 254 / 255 | 117 / 118 | - |
| DCLF program copies | 326 / 0 | 140 / 0 | - |
| ORG compiler memory cache | 94 / 0 | 50 / 0 | - |
| **Total** | **1,366 / 255** | **999 / 118** | **187 / 0** |

About 1.1 GB less in native Vulkan, 0.9 GB in native D3D12 and 0.19 GB in D3D11, which matches the private-bytes
drop in both native modes (1.1-1.2 GB at both marks). D3D11's change is within run noise in private bytes; the census
shows its blobs gone.

Checks, all on the change: `quick` passes in native-vulkan (`sb-q-vk`), native-d3d12 (`sb-q-d12`) and guest
(`sb-q-gs`). `native-vulkan+shader-reload` (`sb-reload-vk`): the forced reload rebuilt 5,162 of 5,162 pipelines through
the registry's rebuild path (`CompileProgram`, now sharing its artifacts), 0 failed, and the shots match. A settings
change that recompiles shaders: `native-vulkan+native-tint-toggle` (`sb-tint-vk`, Effects11 off and on, each a shader
cache reload): each toggle moved DCLF's sources generation, its 526 program entries were dropped and made again from the
stage cache's shared artifacts, and the "on" shot matches "day" (channel means 144.6/130.5/100.1 against
145.4/131.1/100.0; "off" 109.0/101.7/81.2). No shader compile failures or new errors in any log.

## Decisions taken without the user

- Engine DXBC is not kept at all in graph modes, rather than kept once: no code reads it. A future reader should fetch it
  from the shader store by its variant key rather than keep copies.
- SIE blobs are dropped only when the store saves artifacts; with the disk cache off they are kept, since a reload would be
  a recompile.
- The census stays uncommitted (`_notes/memdiag/shaderblob-census-cs.diff`, `shaderblob-census-org.diff` and
  `shaderblob-ShaderBytesCensus.h`, against c224e11fe4): it is only for surveys.

## What is left

- DCLF's stage cache keeps every stage it compiled for the process (255 MB native Vulkan, 118 MB native D3D12),
  including precompiled stages no program uses yet. Its bytes could be dropped once every program using them is built
  and read back from the store on the next build, at the cost of a store read on the pipeline lane for each new key.
- A completion copies the artifact out of the compiler's callback (`const ShaderArtifact&`), so each compile briefly
  holds two copies until the compiler's flight ends. ORG could hand out `std::shared_ptr<const ShaderArtifact>`.
- The pipeline builders' common core (one stage-set program type, one request template), above.
