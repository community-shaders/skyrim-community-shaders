# psocache: D3D12 pipeline caching and warm start-up (2026-12-02)

The question: does native D3D12 recompile its pipelines on every launch, and can BasicRHI's pipeline cache work on both
backends? D3D12's pipeline setup looked slower than Vulkan's after the first run.

## Findings

**D3D12 does not recompile.** BasicRHI already has one cross-backend cache interface (`Device::OpenPipelineCache`,
`SavePipelineCache`, `GetPipelineCacheStats`, file format in `rhi_pipeline_cache.h`). On D3D12 it is an
`ID3D12PipelineLibrary1`, keyed by a hash of the whole PSO stream (shader bytecode, root signature hash, every state),
stored in `Data/ShaderCache/v3/pipelines-d3d12.bin` beside `pipelines-vulkan.bin`, rejected on another adapter or driver
(header identity, and the runtime's own `D3D12_ERROR_DRIVER_VERSION_MISMATCH` / `ADAPTER_NOT_FOUND`) or a damaged file
(payload hash). Warm D3D12 starts load it and serve every pipeline from it:

| warm start (RTX 5080) | pipelines served / built | driver time served | per pipeline | BasicRHI create total |
|---|---|---|---|---|
| native D3D12 | 5468 / 4 | 607-706 ms | 0.11-0.13 ms | ~0.16 ms a call (key hash included) |
| native Vulkan | 8567 / 1076 (driver feedback; module identifiers, 0 lowered) | 277 ms + 6857 ms "built" | 0.03 / 6.4 ms | |

The 4 D3D12 misses repeat every run: their keys are in the library but `LoadPipeline` refuses them, so they compile
(1.5-1.9 ms each). Harmless.

**Where D3D12's warm start-up is slower.** Milestones from warm `quick` runs, same build:

| | data-loaded | shaders-ready | DCLF precompile | main menu | world-ready |
|---|---|---|---|---|---|
| native D3D12 (warm1 / warm2) | 14.2 / 14.8 s | 19.3 / 19.3 s | 6.5 / 6.7 s after shaders-ready | 26.3 / 26.3 s | 37.2 / 37.5 s |
| native Vulkan | 20.0 s | 20.0 s | 1.3 s | 21.6 s | 31.9 s |

1. **DCLF's pipeline builds, not the driver.** DCLF's build pump (`CS_DCLF_STATS=1`): D3D12 1044 pipeline-build tasks, run
   p50 27.8 ms (26.1 s CPU, 4 at once); Vulkan 1573 tasks, p50 3.0 ms (9.6 s). Driver and BasicRHI time is under 1 s of
   that on D3D12. One part found: each build reads its pulled DXIL stages' bindings through DXC
   (`ShaderReflection::Parse` -> `IDxcUtils::CreateReflection`, ~1 ms a stage), ~5,600 reads for ~600 distinct modules.
   Kept per module now (below): the precompile went 6.3-6.7 s -> 5.0 s. The rest of the ~22 ms a task is not attributed yet.
2. **24 CS shaders recompile on every D3D12 start** ("Shader store after shader compilation: ... 24 absorbed, 24 compiled,
   48 dependency changed", first changed file `shaders/extendedmaterials/extendedmaterialsterrain.hlsli`), about 4-5 s from
   data-loaded to shaders-ready; every native-d3d12 run in the lab shows it (dir3, f10gpu, d3p-base), no Vulkan or guest run
   does. They do not go through `ShaderCache::CompileShader`'s FXC path (a log there saw none), so likely `Util::CompileShader`
   (`src/Utils/D3D.cpp`, feature compute shaders built with FXC on D3D12 where Vulkan builds them with DXC). Not chased.
3. Vulkan's own warm cost, for comparison: `pipelines-vulkan.bin` is 3.6 GB and takes 6.2 s to read at device creation
   (and is rewritten on each save); D3D12's file is 100-135 MB. Vulkan reaches data-loaded 6 s later than D3D12, which
   makes up the difference.

## Changes

- BasicRHI `feat/pipeline-cache-timing` (16a74ff, from e3ce6c8): `PipelineCacheStats` gains `hitNanoseconds`,
  `missNanoseconds`, `slowestNanoseconds` (driver time through the cache, both backends). D3D12's save serializes under the
  exclusive lock and writes the file after dropping it (a `saveMutex` keeps one save at a time), so pipeline creation waits
  only for `Serialize`, not the 100+ MB write.
- CS `67c8f48f6` feat(org): pin bump; the `[ORG] pipeline cache saved` line reports driver time, and a save asked for after
  the precompile with nothing new still logs what the cache served.
- CS `7e1cebe78` perf(dclf): `DCLF::SpirvReflection::Parse` keeps DXIL reflection results for the session by module content
  (wyhash, size, container digest). SPIR-V still parses directly.

## Runs

- Before: `1202-174708-psocache-native-d3d12-quick-d3d12-warm1`, `1202-175443-...-d3d12-warm2`,
  `1202-174805-...-native-vulkan-quick-vk-warm1`, stats: `1202-181732-...-d3d12-diag`, `1202-...-vk-diag`.
- Reflection kept: `...-d3d12-refl` (precompile 5029 ms; 600 reflection misses 553 ms, 5000+ hits).
- Final checks at 7e1cebe78, all passed (`1202-1844..`-`1848..`, labels `fin-*`): native-d3d12 quick twice (precompile
  5029 / 4939 ms; 5472 served, 0 built, 0.16 ms each), native-vulkan quick (precompile 1619 ms, cache as before), guest quick,
  d3d11 quick, native-d3d12 menu-scenes (inventory, journal, loading model, stats shots; precompile 5020 ms, nothing new to save).

## What is left

- The rest of D3D12's DCLF build cost (~22 ms a task against Vulkan's 3 ms). Next step: time the parts of
  `DrawPipelines::Impl::Build` on D3D12 (stage programs from `DxilStages`, `CheckPulledBindings`, `PipelineDesc::Create`).
- The 24 FXC recompiles on every D3D12 start (item 2).
- Vulkan's 3.6 GB pipeline cache (item 3): reading it costs 6 s a warm start.

## Proposed decision-log line

psocache (2026-12-02): D3D12 already caches pipelines across launches (ID3D12PipelineLibrary behind BasicRHI's one cache
interface; warm starts serve 5468 of 5472, 0.12 ms each); its slower warm start is DCLF's per-pipeline CPU work (DXIL
reflection through DXC now kept per module, precompile 6.5 -> 5.0 s) and 24 FXC shaders recompiled every D3D12 start; the
cache reports driver time on both backends and D3D12 writes its file outside the lock.
