# defrebuild: graph programs follow Shader Defines changes

Lead defrebuild, 2026-12-03, branch `fix/graph-defines-rebuild` from org_integration 12a18546c. Follows lead llfdefines
([llfdefines.md](llfdefines.md)).

## Cause

In guest and native, a Shader Defines change (the Advanced field, or a feature define such as LLF's `LLFDEBUG` through
`State::SetFeatureDefine`) did not reach the graph's programs:

- DCLF's Lighting, Utility and family programs (`ShaderPrograms`) read `GetCompileDefines` when a stage is requested, and keep
  their stages and pipelines until the pipeline registry's sources generation moves. Only a shader reload moves it.
  `ShaderCache::Clear(Lighting)` (LLF's toggle) clears D3D11 shaders only. The full `Clear()` (the Advanced field) did ask for a
  reload of every pipeline through `DrawcallLimitFix::ClearShaderCache`, so the field reached DCLF but not the rest.
- Every OMS program (ORG feature passes, post-processing, ImageSpace, engine draw programs) resolves its defines once, where it
  is queued (`ResolveProgramDefines`, or `WithCommonDefines` by hand in SSGI, SSS, subsurface scattering and sun rays), and a
  reload rebuilds it with those same defines. So even a reload left them on the old defines.

Half Precision and Avoid Flow Control are FXC flags only (`FxcShaderStore`); DXC graph compiles never read them, so they need no
rebuild.

## Changes

- `State`: a defines revision that moves only when the published define list changes (`GetDefinesRevision`), and each revision's
  list (`GetDefinesAt`). `Shader Defines compiled: ...` is logged only on a change, with the revision.
- `RenderGraphRuntime::ServicePipelineReload` (render thread, frame end) sees the revision move and calls
  `RequestDefinesReload`. That finds the changed names, and on the Streaming executor reads the shader files and asks the registry
  to reload the files that name a changed define as an identifier, plus the files that `#include` them. The registry rebuilds every
  entry when a file is no entry's source (an include). A define no shader reads rebuilds nothing. This is the shader hot reload
  path: rebuilds run off the render thread, the new versions are published at the next registry generation, every graph is built
  again off the render thread, and the frame revision carrying the new ShaderGeneration adopts them. Frames draw the old pipelines
  until then; nothing waits.
- `ProgramBuild::WithCommonDefines` tags its result with the revision it was made at (`CS_ORG_DEFINES_REVISION`).
  `ProgramBuild::RefreshDefines` (any thread) swaps that revision's State defines for the current ones and drops the tag. It is
  OMS's new `ProgramEnvironment::refreshDefines`, which `program_build::MakeRequest` applies to every stage request. So an OMS
  program queued before a change and loaded or rebuilt after compiles with the new defines, and the tag never reaches the
  compiler or the store keys. A stage's own define equal to one of the old State defines is dropped with them (rare; noted in the
  code).
- OMS `PipelineRegistry::Idle()` and `Running()`. A running reload logs `shader reload running N s: X of Y rebuilds in; waiting
  on <ids>` every 10 s. Test wait `defines` (`RenderGraphRuntime::DefinesReloadSettled`): no scan pending, registry idle, and the
  frames bind the newest generation.
- `llf-vis-defines`: `wait = "defines"` before the `vis` and `off-again` shots, a shot 120 frames after each (`vis-later`,
  `off-later`), and a long wait and timeout for the cold compile (below).

OMS commit `8c84e82` on branch `fix/refresh-defines` in `extern/ORGModuleServices` (not pushed).

## Runs (C:/Modding/CS-AB/runs, stage `defrebuild`, `llf-vis-defines`)

Before: llfdefines' 1203-154654 (native Vulkan) and 1203-154839 (guest) show no visualisation.

| run | mode | result |
| --- | --- | --- |
| 1203-162401 `defr-nvk` (first build) | native Vulkan | reload of every pipeline asked; not finished in the 10 s before the shot, no visualisation |
| 1203-163805 `defr2-nvk` | native Vulkan | narrowed: `LLFDEBUG`: Effect.hlsl, Lighting.hlsl, RunGrass.hlsl; 1605 pipelines, not done within 10 s |
| 1203-170327 `defr4-nvk` | native Vulkan | progress lines: 312 of 1605 after 120 s (wait timed out) |
| 1203-170702 `defr5-nvk-cold` | native Vulkan | 1287 of 1605 rebuilt (318 unchanged) in 506 s, adopted; `vis` shows the visualisation; back: 1294 rebuilt in 16 s; `off-again` normal |
| 1203-171722 `defr-guest` | guest | 1488 of 1605 after 851 s; the 900 s wait timed out |
| 1203-173342 `defr-d3d12` | native D3D12 | 803 of 1059 rebuilt in 200 s; `vis` taken on the adopting frame still normal |
| 1203-173924 `defr-d3d12b` | native D3D12 | 803 rebuilt in 104 s; `vis-later` shows the visualisation; back 814 in 6.5 s; `off-again` normal |
| 1203-174449 `defr-d3d11` | d3d11 | passed; `vis`/`vis-later` grey (visualisation), `off-later` normal; `off-again` still grey (on-demand compiles) |
| 1203-174550 `defr-guest2` | guest | passed: 1287 of 1605 rebuilt in 342 s, adopted; `vis-later` shows the visualisation (`vis` on the adopting frame still normal); back 1292 in 11.4 s; `off-again` and `off-later` normal |

All runs had other leads' builds on the CPUs (the harness counted 9-12 of 16 CPUs busy for most of each run).
`shader-reload-resize` (1203-162933 `defr-reload`, native Vulkan) passed: a forced reload of 4632 pipelines from the store in
3.4 s, so the reload path itself is unchanged.

No change without a define change: the revision moves only when the list differs (`SetDefines` with the same text or a repeated
`SetFeatureDefine` publishes nothing), and no run logged a reload before its setting step.

## Left

- **A define change compiles the whole DCLF Lighting set.** Every Lighting pipeline registered this session (1605 in the Whiterun
  save) is rebuilt with the new define, and the registry publishes them together, so the new look arrives only once all are in:
  104-506 s cold on this machine (guest 342-900+ s) with other builds running, seconds when the store has them. D3D11 compiles only the drawn
  permutations on demand. In the first 4 minutes almost nothing completed (304-318 of 1605) while DCLF's build pump ran the
  stage compiles ahead of every pipeline build (`BuildKind::Stage` before `Pipeline`). Making it shorter means fewer rebuilds
  (only the keys drawn recently, or publishing part of a reload), not reordering, which the user ruled out. Needs a decision.
- Native Vulkan and D3D12 draw the visualisation darker than D3D11 (dark brown-grey against D3D11's near white). Not checked
  further: the define reaches the stages; the difference is in what the graph composites from `psout.Diffuse`.
- Feature common defines (Linear Lighting's `GetCommonShaderDefines`) are not part of the State revision. A Linear Lighting
  setting change still leaves ORG programs on the old defines.

## Decision line (proposed)

A Shader Defines change (State's defines revision) reloads, through the pipeline registry, the live pipelines built from the
shader files that name a changed define, found off the render thread; ORG programs refresh their resolved State defines at every
stage request (OMS `refreshDefines`), and the frames keep the old pipelines until a frame revision adopts the new generation.
