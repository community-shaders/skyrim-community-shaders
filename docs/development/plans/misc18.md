# misc18: sync batch 18, chunk C8 and small items

Lead misc18, branch `port/misc18`, based on org_integration `6ce57542e` (sync batch 18 merged, plus B4). Build: /O2
(`Dev-Fast` preset in `build\Opt`, `-DSC_DEVFAST_OPTS=OFF -DAFTERMATH=OFF -DTRACY_SUPPORT=OFF`). Stage `misc18` (base AIO
`CS AB nfg`, the DXVK and Streamline DLLs copied in, every `features/*/SKSE` folder copied so the default preset packs apply).

## Items

### 1. #3233 Grass Collision walk guards (mirror): done by the merge, checked

The merge already gave ORG's body cache upstream's guards (decision 297): `Walk` uses `Util::TraverseCollision` (null root, a
reference on each visited node, the child-storage guard), `StillOf` holds each node it climbs and checks a null root, node and
collision object, and `BodiesOf` returns nothing for a null root. Nothing was left to apply.

Bit-identity check (rw-b2.md's method, rerun because the walk changed): a temporary build compared each actor's shapes from the
cache with a fresh `Util::TraverseCollision` + `Util::GetShapeBound` walk, bit for bit (`CS_GRASS_VERIFY`, removed after).

| Run | Actor captures | Different |
| --- | --- | --- |
| native-vulkan+ragdolls | 4,000+ | 0 |
| native-vulkan+stall-walk | 22,000+ | 0 |

### 2. #3251 flowmap clamp and load watchdog (mirror): done by the merge, checked

`Flowmap::GenerateFlowmap` (ORG's CPU compose) has the `kMaxCellRadius` clamp with its warning before the probe loop, and the
watchdog steps: clearing, loading the texture, reading flow textures and saving. The D3D11 device-lock step is dropped and the
save step names the file write only, since ORG's path has neither the lock nor a GPU readback. `UnifiedWater::DataLoaded` holds
the `LoadWatchdog`. In `native-vulkan+river` the log shows each step and "Generated in 280 ms from 641 tiles, 91x53 cells".

The watchdog's `std::jthread` is a one-shot thread that sleeps on a condition variable during the data load. It is mostly blocked
and outside the worker budget, like the hang watchdog in cpu-scheduling.md's table, so it stays.

### 3. #3289 feature-shader compile progress (port): done

- `RenderGraph::Programs::PendingBuilds()` (any thread) counts the builds queued through CS's program service that have not
  finished. Each build function queued through `Detail::Queue` holds a counter. The slot drops the build function after it ran
  or when the pool refused it, which ends the count. The fixed-program `Queue` now goes through `Detail::Queue` too (the same
  steps as OMS's `QueueDesc`), so every CS program build is counted without an OMS pin change.
- The overlay's "Compiling Feature Shaders" bar adds that count to `ShaderCache::GetStandalonePending()`, and so does
  `ShouldSkipRendering`. DCLF's pipeline precompile keeps its own bar in the same card (it has its own skip text), as the
  triage asked.
- No new UI strings.
- Check (temporary log of the bar's count, removed after): cold store, native-vulkan: the bar rose to 47 graph programs at the
  first world build and counted down to 0 in 2 s. Later builds of new program keys showed 1-5 pending for 0.1-0.5 s each. On a
  warm store only two builds of 2 programs showed at the main menu, each under 0.2 s.

### 4. Q1 SSS face rect: documented

`docs/development/dclf-open-defects.md`, "Graph-mode port gaps": what the rect is (the padded screen rect around this frame's
facegen world bounds, from the D3D11 `SetupSkin` hook), why the graph has none (DCLF and native draw skin indirectly, so the hook
never fires and the graph dispatches the whole area in every graph mode), and the planned fix (DCLF publishes facegen world bounds
from its node records; the ORG commit projects them with the snapshot frame camera and sets `PerFrameSSS.DispatchOrigin`).

### 5. #3243 Physical Sky water sampler hooks: checked, no fix needed

Upstream moved the s13 swap from SetupGeometry/RestoreGeometry to SetupTechnique/RestoreTechnique. The graph water path (native
and DCLF's water in guest) never read the D3D11 s13 bind: `Water.hlsl` under `DCLF_BINDLESS` takes `ApSampler` from
`WaterDraw.PhysSky.Samplers.y`, which `PhysicalSkyIntegration::ResolveOrgHandles` fills from `ORGPhysicalSky`'s sky-view sampler,
itself made from `sampSv`. So native water still gets the right sampler. Only a comment in `WaterPort.h` named the old hook; it
was updated. Nothing in Physical Sky's files changed, so lead psky18 was not involved.

### 6. Q2 FXC skip-optimization for Lighting PS (#3196): kept, temporary switch removed

A temporary switch (`CS_FXC_LIGHTING_O3=1`) forced Lighting PS back to `/O3`. Both variants were warmed first (the `/O3` one
needed a 10-minute cold FXC compile). `perf-quick` with `cs.gpu_event_timers=1000000`, one sample each, 900-frame GPU window:

| Mode | Variant | GPU frame | World | World colour accumulate |
| --- | --- | --- | --- | --- |
| guest | skip-opt (upstream) | 6.78 ms | 3.67 | 3.19 |
| guest | /O3 | 6.80 ms | 3.67 | 3.19 |
| d3d11 (DXVK, no graph) | skip-opt (upstream) | 32.33 ms | 4.14 | 3.40 |
| d3d11 (DXVK, no graph) | /O3 | 33.46 ms | 4.40 | 3.65 |

- Guest: identical. Guest's world is DCLF's DXC programs, so FXC Lighting pixel shaders draw almost nothing there. Guest cannot
  run with DCLF off (fatal by design), so this is the only guest measurement.
- d3d11 on DXVK, the one mode where FXC Lighting PS draws the world through dxbc-spirv: skip-optimization is not slower. The
  colour pass was 0.25 ms (7%) faster, but the `/O3` run was also 5-10% slower in passes that use no Lighting PS (depth,
  shadow maps), and both runs had other leads' builds saturating the CPUs. So the difference is within noise.
- Decision: guest is not slower with skip-optimization, so per the user's decision (Q2, B) the upstream flag stays everywhere
  and the temporary switch is gone.

### 7. Tree Wind bend data builds: fixed

The merge (`4bd5df43f`) put the builds on a `JobLane` with `Executor::Streaming`, which is the blocking lane for file and lock
work, at the lowest priority and outside the worker budget. The builds are long CPU work, which cpu-scheduling.md puts in the
background arena. The lane now uses `Executor::Background`. It is still a lane on the shared executor (no thread pool of its
own), one job at a time in post order. Commit `23a436e5c`.

## Decisions

1. #3289: count CS program builds in CS's own wrappers (`ProgramService.cpp`), not in OMS, so the OMS pin stays. The fixed-program
   queue repeats OMS's three-step `QueueDesc` to get the slot.
2. #3289: DCLF's pipeline precompile stays a separate bar (its own skip text), not merged into the feature-shader count.
3. #3289: no debounce for short program builds. Warm stores show the bar for under 0.2 s at the main menu, as upstream's D3D11
   standalone compiles do.
4. #3196: keep skip-optimization under DXVK (not slower in guest or d3d11-on-DXVK); no permanent switch.
5. Tree Wind: background arena, not the blocking lane.
6. #3243: no change beyond a comment; the graph water reads ORG's sampler.

## Runs

All `CS_TEST_BACKGROUND=1`, stage `misc18`. Shots were checked by eye against d3d11 on the same build.

| Run | Outcome | Notes |
| --- | --- | --- |
| native-vulkan+quick, cold store | shot not saved (cold programs, as in sync18) | bar 47 -> 0 |
| native-vulkan+ragdolls, verify | passed | 0 different |
| native-vulkan+stall-walk, verify | failed: route stuck (`signal:1` timed out) | 22k captures, 0 different; route stuck at (-3044,-14558), CPUs saturated by builds |
| guest+quick | failed: lightness 145.4 vs 124.2 | default packs; matches d3d11 but the black far field (fog defect) |
| guest+quick, /O3 | passed | same image |
| guest+quick, /O3 (first) | crashed in ORG's graph build | see risks |
| d3d11+quick | passed | reference look |
| native-vulkan+quick | failed: lightness 147.1 vs 124.8 | default packs; matches d3d11 but the black far field |
| native-d3d12+quick | passed | matches d3d11, but also a black far field top right now |
| native-vulkan+river, d3d11+river | passed | flowmap regenerated with the watchdog steps; graph water brighter as before |
| guest/d3d11 perf-quick pairs | passed | table above |
| final build (`0e6175955`, also clean with `-DSC_UNITY_BUILD=OFF`): native-vulkan+stall-walk | passed | grass collision through cell loads |
| final build: native-vulkan+quick, guest+quick | lightness only (default packs) | match d3d11 but the black far field |

## Open items and risks

- Crash once in guest at the compiling phase (`m18-gq-A2`, crash log in that run folder): ORG's graph build on the staged-builds
  lane (`StagedBuilds::Impl::Build` -> `GraphHost::MakeGraph` -> `CreateECSMemorySnapshotProvider`) faulted in a flecs query
  (`MemoryIntrospectionBackend.cpp:19/131`). It looks like a flecs world used from two threads. It has nothing to do with this
  branch. It did not repeat in the rerun.
- The black far field now also shows in native-d3d12's quick shot (sync18 saw it only on Vulkan). Lead fog-vl owns it.
- stall-walk's route got stuck once with the CPUs saturated by builds (the verify had already passed 22k captures). On the final
  build it passed.

## Proposed decision-log line

Sync 18 C8 and small items (misc18): the Grass Collision cache already had #3233's guards and still matches a fresh walk bit for
bit (26k actor captures); the flowmap clamp and load watchdog (#3251) are in ORG's CPU compose; the feature-shader bar (#3289)
also counts the graph's program builds (`Programs::PendingBuilds`, counted in CS's wrappers, no OMS change), with DCLF's pipeline
bar kept apart; the graph water reads ORG's sky-view sampler, so #3243's hook move needs nothing there; FXC skip-optimization for
Lighting PS (#3196) stays under DXVK (guest unchanged, d3d11-on-DXVK not slower); Tree Wind's bend builds run in the background
arena; the SSS face rect is recorded as a graph-mode port gap.
