# Engine threading map: render-side state that game code writes

Mapper: map-render (re-readwindow round, 2026-11-29). Area: lights and shadows, sky, weather, precipitation and clouds, water,
particles, effect shaders and hit effects, decals and blood, grass, ImageSpace modifiers, the camera, the UI inputs, and the
`BSGraphics` state the game thread changes. Read-only study: Ghidra over HTTP (AE 1.6.1170 and SE 1.5.97 programs), CS source at
`org_integration` d1c48b7c6, and the existing docs. No code changed.

> **CS's side has changed since this map.** It describes CS at org_integration d1c48b7c6. Stage A replaced the engine-read
> window, its leases, `WindowWriters` and the close's wait with one copy group per update that starts at the render-safe
> barrier and whose end signals stages 5-9 (`Snapshot::CopyGroup`, [../plans/rw-stagea.md](../plans/rw-stagea.md), decision
> 295). The post-render list's Sky, Shared particles and Update grass jobs run on the main thread at the frame-job wait
> ([../plans/rw-b2.md](../plans/rw-b2.md)), and the simulation lane splits Main::Update into passes
> ([../plans/rw-b5.md](../plans/rw-b5.md)). The engine's side is unchanged.

Conventions:

- Ids are address-library ids, written SE / AE. Addresses are AE unless marked SE.
- **Verified** means seen in a Ghidra decompile or disassembly in this round (or in a named earlier doc that says verified).
  **Inferred** says what it rests on.
- "Event N" is a job stage event: `SetJobTaskEvent(N)` (SE 68165 / AE 69514) sets it, `WaitForJobTask(1, N)` (AE 0x140cfd410)
  waits for it.
- "The render-unsafe mask" is the global AE 0x14319aec0 (AE id 404075). Section 2 says what it means.

## 1. Summary

- The engine runs its frame as a pipeline. The serving thread's job lists wait for stage events that DrawFrame raises after each
  render stage: 5 after the shadow casters, 6 after the world, 7 after first person, 8 after the interface, 9 after unlock. Each list
  changes only what that stage has finished reading. "Non render-safe AI" (actor and player 3D) runs after event 7 and holds the
  render-unsafe mask (AE 0x14319aec0) so other threads queue their 3D edits. `Main::Update` joins every list at `WaitForFrameJobs`
  before the next update. That join is the lockstep (section 2; main-loop.md 1.4 has the mask in depth).
- Render-side writers in this area fall into three groups (section 3):
  1. **Main thread, before the capture, once per iteration:** the camera (`PlayerCamera::Update`, port, FOV), the ImageSpace blend
     (`ISM+0xC8`), the temp effects (shader and model reference effects, decals' fades, weapon blood: SE 40376 / AE 41390), the
     decal manager (SE 15033 / AE 15207). These already run at the main rate and need no change.
  2. **Job threads after CS's game half, joined before the next capture:** Cell animations (controllers, emitters, effect colours),
     Particles (list 10), Non render-safe AI (actor 3D, lights on actors), Animated cell object update, and the post-render list:
     `Sky::Update` (weather, clouds, sun, moons, precipitation, aurora, the ImageSpace base, wind), Shared particles, Update grass,
     Post reset (master particles). Their next capture reads finished values only because of the join.
  3. **Render-half functions with game-visible effects that CS now runs in its capture:** `TESWaterSystem::Update` (SE 31383 /
     AE 32174, only called from RenderWaterEffects), `ProcessAllQueuedLights` (SE 99703 / AE 106337), the shadow caster selection,
     the flow-map ring drain, the decal acceptance, the world camera globals and the frame counter. They run at the capture rate.
- CS's render thread is already decoupled from all of it: it reads only snapshot blocks, the payload and the `LightSet`. DCLF's
  particles are already decoupled on the write side too (`ParticleSnapshots`: a triple buffer filled by a thunk after each update
  slot).
- To let the main thread iterate without joining the heavy lists (section 5): split per-iteration side effects from per-capture
  ones (5.1, cheap, needed first); run `Sky::Update`, grass fade and shared particles on the main thread per iteration, since
  `Sky::Update` already has nine main-thread callers (5.4); publish values on the writer side only where that is not possible
  (master particle removal, controller outputs, actor-attached lights; 5.2). The render-unsafe mask is the blocker this area
  inherits: a main iteration overlapping "Non render-safe AI" sends both threads' 3D edits to the task queue (5.5, inferred).
- Correction for another doc: Main::UpdatePlayer is SE 35578 / AE 36581. SE 35581 is the ImageSpace and ScreenSplatter helper
  (decoupled-input-streaming.md 2.1 pairs it wrongly).

## 2. The lockstep the engine relies on: job stages and the render-unsafe mask

### 2.1 The frame job table (verified, both runtimes)

The serving thread runs one static table of `{function, name}` pairs per update: AE 0x142011970.., SE 0x141dee210... The SE and
AE tables have the same entries in the same order. `JobListEnd` entries close each list; each one waits for a stage event. The
lists in this area, in order (AE function addresses, SE in brackets):

| List (closing wait) | Jobs | Relevance here |
|---|---|---|
| "Main render scene" (ends `WaitForJobTask(1, 6)`, or 8 when `UI` reports a freeze menu: AE 0x1406d2e80) | **Wait For Shadow Culling** 0x1406d2800 [SE 0x140640130] = `WaitForJobTask(1, 5)`; Shadow Culling sync; **Cell animations** 0x1406d29d0 [0x140640300]; Ragdoll post physics; World update sync; Reset Low list helper; Low messages; VM render-safe; **IO** 0x1406d3060 [0x140640970] | Cell animations write controller transforms, effect falloff and base colour while the engine renders (skyrim-engine-notes "Where the engine imports the world") |
| post-world (ends `WaitForJobTask(1, 7)`: AE 0x1406d3640 [SE 0x140640e90]) | Garbage; Ref movement; Path update; Bounds manager; Avoidance manager; Sleep manager; AI sync; Havok reset; Havok sync; **Post swap** 0x1406d3160 [0x140640a70] (music and sound update only: AE 0x140644270); **Particles** 0x1406d31a0 [0x140640ab0]; Pathing and nav-mesh | Particles: the particle system manager and the temporary effects' 3D |
| post-first-person (ends `WaitForJobTask(1, 8)` then `(1, 9)`: AE 0x1406d3660 [SE 0x140640eb0]) | **Non render-safe AI** 0x1406d3210 [0x140640b20]; Anim SG sync; **Animated cell object update** 0x1406d3770 [0x140640fc0]; Cell update sync; **Post process** 0x1406d34b0 [0x140640db0]; **Poll controls** 0x1406d3490 [0x140640d90] | actor 3D and the task-queue drain; input poll |
| post-render (no closing wait; `End signal/sync`) | **Face morphing** 0x1406d36b0 [0x140640f00]; **Sky** 0x1406d3180 [0x140640a90]; **Shared particles** 0x1406d3720 [0x140640f70]; **Update grass** 0x1406d3730 [0x140640f80]; End signal/sync; **Post reset** 0x1406d3750 [0x140640fa0] | sky, weather, precipitation, shared particles, grass fade, master particle creation |

So in the engine the frame is a pipeline: the serving thread's lists wait for DrawFrame's stage events (S1 in
[render-side-effects.md](../plans/render-side-effects.md)): 5 after shadow caster culling, 6 after the world draw, 7 after the
first-person draw, 8 after the interface, 9 after `Renderer::Unlock`. Each list mutates only what that render stage has finished
reading. `Main::Update` (SE 35565 / AE 36564) joins everything at `WaitForFrameJobs` (SE 34554 / AE 35409, at +0xAAD) after
`Main::DrawFrame` (+0xA97).

### 2.2 The render-unsafe mask (verified, AE)

- Global AE 0x14319aec0 (id 404075): a bit set of threads. Each thread's bit is allocated lazily in its TLS block at `+0x688`
  (`1 << ++counter`, counter at AE 0x142013ae0).
- `TaskQueueInterface::ShouldUseTaskQueue` (AE 0x1406d1ee0; a second copy at 0x1406d1f00) returns true when job lists are running
  (`FUN_1405fc020(1)`) and **any other thread's bit is set** (`(mask & ~myBit) != 0`). True means "defer this scene-graph
  edit to the task queue". Around 130 call sites (attach into live parents, Havok add/remove, `AIProcess::Update3DModel`).
- Setters: `Main::Update` sets the main thread's bit at its start (AE 39034 with 1). `RenderPlayerView` clears it after the
  world draw (39034 with 0; SE 38080). The helper is `FUN_1406d1f90(bool)` (AE): set or clear this thread's bit, atomically.
- **Non render-safe AI** (AE 0x1406d3210) takes its own bit, signals event 0x13, runs job list 9 (ProcessLists' actor 3D work,
  `FUN_140771220`), then the player's 3D (`FUN_1407394b0(player)`, `FUN_14070e250(player+0xF8)`), signals 0x17, restores its bit,
  calls `Main::PostAIJobUpdate`, signals 0x14, and restores again.
- **Post process** (AE 0x1406d34b0) waits for 0x14, takes its own bit, drains the task queue (`FUN_1406479e0`:
  `TaskQueueInterface` drains AE 0x140654710 / 0x140654880 and `BSTaskPool`), restores its bit, runs the VM's list 1, signals 0x16.

Meaning: a bit in the mask says "this thread is changing the scene graph, or the renderer is reading it, so no one else may change
it directly". While the main thread holds its bit (from the update's start to the end of the world draw), job threads queue their
3D edits instead of making them. "Non render-safe AI" is the actor 3D update that may run only once the world draw is done; it
holds the mask itself so that other jobs defer to it. **This is the engine's lockstep between game updates and rendering: the
heavy actor 3D work is scheduled after the render stage reads the scene, inside the same frame, and the main thread joins it before
its next update.**

What native does today: DrawFrame is not called on routed updates. CS signals events 5-9 and clears the main thread's bit on the
game thread right after its game half (`SideEffects::AfterRenderHalf`, decision 14; handoff section 3 step 5). The render thread
reads only the snapshot. So in native the stage jobs already run as soon as the capture is taken, not when the GPU work is
recorded. The coupling that remains is that `Main::Update` still joins all frame jobs (including list 9's actor work and the
post-render list) before the next update starts, so the main thread's rate is the slowest of: its own work, the actor 3D jobs,
and CS's game half.

### 2.3 Where each render-side writer sits in one update (verified, AE; SE checked where noted)

Order inside `Main::Update` (AE 0x140645ea0; SE 35565 at 0x1405b2ff0). Main thread unless noted.

1. Not in a menu: **ImageSpace modifiers** (2.3.1). SE has this in its own helper SE 35581 (0x1405b4330); AE inlines it.
2. SE only, unpaused: `ScreenSplatter` update (SE 16173, 0x1401fa360) after the frame-job start; SE 35581 also calls a
   ScreenSplatter function (SE 0x140247160). AE: not found inline in Main::Update (inferred: inlined into another helper; open).
3. Temp effects of the previous kind, `ProcessLists` (SE 40377 / AE 41391): the interface effects (`ProcessLists+0x128`).
4. The TES grid update (SE 13148 / AE 13288): cell attach and detach (map-scenegraph's area).
5. `SetJobTaskEvent(1..3)`, then **BGSDecalManager** (SE 15033 / AE 15207): decal placement from last frame's occlusion test
   results (S17), then `SetJobTaskEvent(4)`.
6. **World camera viewport and FOV**: the world root camera's port (`NiCamera+0x174..+0x180`) from the global port (AE
   0x14203301f..0x14203302c; SE 0x141e0de88..), the scene graph's camera (`FUN_1414cafd0()+0x28` = world root), then
   `SceneGraph::SetFOV(worldFOV)` through AE 107127 (0x1414cb5e0) / SE 100409 (0x1412e20b0) with `PlayerCamera+0x13C` (worldFOV),
   unless 0x14338c910 is set.
7. `WaitForJobTask(0, 1)` when job lists run.
8. Unpaused, or paused with 0x1431872b0: **temp effects** `ProcessLists` (SE 40376 / AE 41390, 0x140772150): under the
   `globalEffectsLock` (+0x100) and `magicEffectsLock` (+0x120) spinlocks, every `globalTempEffects` (+0xE8) and `magicEffects`
   (+0x108) entry's update (`FUN_140777220`, the `BSTempEffect` vfunc). This is where `ShaderReferenceEffect`,
   `ModelReferenceEffect`, `BSTempEffectSimpleDecal` and the hit effects age, fade and move their 3D. Then the projectile manager
   and TES (AE 13292).
9. The engine's scene cull with the world camera (AE 13409, `NiCullingProcess::SetFrustum`, AE 13408); CS's portal walk.
10. **Main::DrawFrame** (+0xA97): CS's capture and game half (native), or the engine's render (D3D11, guest).
11. `WaitForFrameJobs` (+0xAAD) joins the serving thread's lists, which ran from `StartFrameJobs` (+0x29F) on, gated by the stage
    events: the post-render list (Sky, Shared particles, Update grass, Post reset) is the last to run.

#### 2.3.1 ImageSpace modifiers (verified, both runtimes)

- `ImageSpaceManager` begin, AE 105687 (0x141482ba0) / SE 99036 (0x141298260): under the read lock AE 0x14332a6a8, resets the
  blended data at `ISM+0xC8` (`FUN_1414cab10`) and copies the base from `ISM+0xB0` (override) or `ISM+0xA8` (base) into it
  (`FUN_1414cab40`).
- Then each `ImageSpaceModifierInstance` in `TES+0x108` (a linked list): vfunc `+0x128` (update; false means finished: vfunc
  `+0x130` when 0x141fd87f0 is set, then unlinked and released), else applied into `ISM+0xC8`.
- `ImageSpaceManager` end, AE 105690 (0x141482c90) / SE 99039 (0x141298350): `FUN_1414cabb0(ISM+0xC8)` (finalise).
- The base pointer `ISM+0xA8` is set by AE 105683 (0x141482a80, a plain store) from `Sky::Update` (the weather's or the
  lighting template's ImageSpace, lerped through 0x1431377e0 when `Sky+0x38 > 0`), from AE 40744 and from AE 18647.
- So the blended data CS captures (`ImageSpace::GameInputs::data`, `ISM+0xC8..+0x15C`) is written on the main thread early in
  `Main::Update`, from the base `Sky::Update` set in the previous update's post-render list. Readers: the engine's ImageSpace effects
  (render half) and CS's capture (`NativePost::CaptureBlock`, `ImageSpace.cpp:2743`).

#### 2.3.2 Sky::Update (verified, AE 26229 at 0x14040ab40; SE 25682 at 0x1403b1670)

- Caller in steady play: the "Sky" job (AE 0x1406d3180 -> AE 0x140647830; SE 0x140640a90) in the post-render list, so on the
  serving thread's job thread after events 8 and 9. It runs when not in menu mode (or 0x1431872b0 is set), `Main+0x16` is clear
  and `TES+0x100` (the sky) exists, with `Main::QFrameAnimTime`. Nine other callers (save load AE 0x1406130b0, cell and weather
  changes, AE 0x140988ea0/0x140988c80) run it inline on the main thread.
- What it writes (Sky offsets from CommonLib `RE/S/Sky.h`): the ImageSpace base (`ISM+0xA8`, above); `Sky::UpdateWeather`; the
  wind (`windSpeed` +0x18C from the weather's +0x664, `windAngle` +0x190 random walk from +0x675/+0x676) and their copies in the
  globals AE 0x142032fd4 and 0x14332a320 with flag `+0x1DC` bit 20; each sky object's `Update` (vfunc +0x18): `atmosphere` +0x70,
  `stars` +0x78, `clouds` +0x88, `sun` +0x80, `masser` +0x90, `secunda` +0x98 (moon phase when the calendar day changed);
  `NiAVObject::Update` of `auroraRoot` +0x18; `Precipitation` +0xA0 update (`FUN_140407b60(precip, time)`); the lightning
  `flash` timer +0x1C8; a sky colour (`skyColor` at +0x138/+0x140) scaled into globals AE 0x14332a470/0x14332a478.
- `Sky::SetColor` (SE 25691 / AE 26238) is a scene writer SWF hooks (`SWF_HOOK_SKY_SET_COLOR`).
- `Sun::Update` (AE 26352) reads the sun occlusion result (S19): glare scale +0x48 and the glare node's scale and hidden bit.

#### 2.3.3 The post-render list's other jobs (verified, AE)

- **Shared particles** (AE 0x1406d3720 -> 0x1402678e0): every child of the node at AE 0x1430fd7e8 (the shared particle root): a
  child whose `+0x128` object has `+0x160 == 0` and refcount 1 is detached (vfunc +0x1D0), else `FUN_1414c7360` on it; then
  `NiAVObject::Update` of the root. Job thread.
- **Update grass** (AE 0x1406d3730 -> 0x1401a2e20): for each loaded cell of the TES grid (`TES+0x78`, dimension 0x141fd6eb0) in
  state 7 (attached), `TESObjectCELL::UpdateGrassFade`. Job thread.
- **Post reset** (AE 0x1406d3750): `FUN_1402c74e0` (finished master particle system loads attached under
  `BSParticleSystemManager`; skyrim-engine-notes "master particle systems") and a `ProcessLists` reset.
- **Face morphing** (AE 0x1406d36b0): job list 12 (`FUN_140432f90`).

#### 2.3.4 The post-world list's particle job (verified, AE)

- **Particles** (AE 0x1406d31a0, AE id 39088): job list 10. `FUN_140e2a4e0` takes the particle manager's read lock (AE
  0x143284b90), `FUN_140648950` (AE 36593) sets the particle density (`UpdateMaxParticleDensity`) and `FUN_1402c76c0` (AE 19210)
  queues, under the spinlock AE 0x1431374f8, one job per entry of the array AE 0x1431374b0 (count 0x1431374c0; each job
  `LAB_1402c7460`: `NiAVObject::Update` of a temporary effect's 3D) and one `UpdateParticleSystemManagerJob` (0x1402c7470) per
  `BSParticleSystemManager` slot below `+0x122`. It runs the list, then releases the lock (`FUN_140e2a500`).
- It runs after event 6 (the world draw) and beside the first-person draw (the list's end waits for event 7). The particle data
  (`NiParticlesData` positions, colours, sizes, the model bound) is rewritten every update on worker threads, whatever the cull.
- A reference's own emitters (a candle flame, fire smoke) update with the reference's 3D in "Cell animations" (gated by the root's
  `kAccumulated`), not here.

## 3. State table

"Phase" names the step in 2.3 or the job list in 2.1. "CS reads" is native unless noted. "Rate coupling" says what happens if
the main thread iterates at a different rate from the writer (the user's goal), and, where it differs, from rendering (native
already renders at its own rate: it repeats or skips snapshots).

### 3.1 Lights and shadows

| State | Writer (id SE / AE, thread, phase) | Readers | Sync today | Rate coupling |
|---|---|---|---|---|
| `NiLight` world transform of reference, actor and magic lights | the owner's 3D update: `NiAVObject::Update` from reference attach, "Cell animations" (jobs, after event 5), "Non render-safe AI" list 9 (actor 3D, jobs, after event 7), `PlayerCharacter::Update` (main) | engine light walk; LLF `CaptureLights` (game half, `RenderScene.cpp` PrepareFrame); DCLF light cull; stealth sums (S12/S13) | native: the job lists start only after `AfterRenderHalf` raises events 5-9, which runs after the engine-read window closes, and `Main::Update` joins them at `WaitForFrameJobs` before the next capture | today the capture sees the previous update's job writes, complete. If the main thread stops joining list 9 or "Cell animations", the next capture reads light positions mid-write (a torn `NiTransform`) and the light set no longer matches the drawn bodies |
| `ShadowSceneNode` `activeLights` +0x130, `activeShadowLights` +0x148, queues `lightQueueAdd` +0x160 / `lightQueueRemove` +0x178 | `AddLight` (AE 106327) queues from game code; `ProcessAllQueuedLights` (SE 99703 / AE 106337) applies them | engine render; stealth light level (AE 39946 player branch) | native: CS calls 106337 itself in the game half (`RenderScene.cpp` `ProcessQueuedLights`, first-person root shown as RenderPlayerView does). S12 is resolved this way | per capture. A light added in an iteration without a capture waits for the next one; harmless |
| Per-geometry light lists `lightData->lights` | the light-attach walk AE 106342 / SE 99708 inside 106335 | engine; NPC stealth branch AE 107776 | LLF attach gate (`LightAttach.cpp`), game half | as above |
| Shadow caster selection, light cameras, descriptor bookkeeping (S25b) | CS's port of the selection at the `CalculateAndDrawShadowCasterLights` point (SE 100414 / AE 107132, RenderPlayerView +0x1C4) in the game half; it makes the `LightSet` (`Features/Shadows/Native/LightSet.h`) | the render half reads only the published `LightSet` (decisions 204, 227) | immutable value set in the payload | none: per capture, the render side reads values |
| Focus-shadow flag `BSShadowLight+0x558`, the sun's smoothing in its light camera's port | the selection (game half) | the next selection | game thread only | the smoothing steps per capture, not per second (inferred from `LightSelection.h` and `LightSet.h`) |

### 3.2 Sky, weather, precipitation, clouds

| State | Writer | Readers | Sync today | Rate coupling |
|---|---|---|---|---|
| `Sky` objects (atmosphere +0x70, stars +0x78, sun +0x80, clouds +0x88, moons +0x90/+0x98), `auroraRoot` +0x18, wind +0x18C/+0x190, sky colours | `Sky::Update` (SE 25682 / AE 26229) on a job thread in the post-render list (after events 8, 9); inline on the main thread for loads and weather changes | engine sky draws; CS `SkyNative` (capture point `SkyNative.cpp:1106` reads `globals::game::sky` and walks the sky passes), `SkySync`, `PhysicalSky`, `CoreFrame` (sun, DALC, sky flags), ticket part `SkyRoot` | native: the post-render list runs after `AfterRenderHalf` and is joined before the next capture. So the capture of update N sees `Sky::Update` of update N-1 (the engine draws with the same lag) | if the post-render list overlaps the next capture, the sky nodes' world transforms and pass lists are read mid-update. If the main thread iterates faster than `Sky::Update` runs, the sky holds between runs (acceptable). The wind angle is a random walk per call (four random draws per call), so its jitter scales with the call rate |
| Precipitation particles; the occlusion projection | `Precipitation` update (`FUN_140407b60`, from `Sky::Update`); the occlusion map is CS's (`Snapshot/PrecipitationOcclusion`, decision 220) | engine precipitation draw; DCLF `Features/Precipitation` | as the sky | as the sky; particle positions are read at the capture |
| Sun occlusion result, accumulator +0x68 (S19) | engine: `Sun::UpdateOcclusionQueries` (SE 25801 / AE 26355) inside RenderWorld; native: CS's `SunQuery` block (`Features/Sky/SunQuery.cpp`) | `Sun::Update` (AE 26352): glare | CS writes the result from its readback | the glare follows the readback's age, not the update |
| Lightning `flash` +0x1C8, `currentWeatherPct` +0x1B8 | `Sky::Update` | engine sky, the ImageSpace base, CS sky features | as the sky | the flash is timed against a tick counter: rate independent |

### 3.3 Water

| State | Writer | Readers | Sync today | Rate coupling |
|---|---|---|---|---|
| `TESWaterSystem`: underwater +0xB8, height +0xC0, water objects' visible bits, the ripple queue, the water normal textures (AE 32170) | `TESWaterSystem::Update` (SE 31383 / AE 32174), called **only** from `Main::RenderWaterEffects` (SE 35561 / AE 36560 at 0x140644f60, verified: one call at 0x140645049), itself called from `Main::Draw` (render half, 0x140644622). It also runs `TESWaterReflections::Update` (SE 31373 / AE 32160) and sets `BSShaderManager::State+0x219` to 1 around the call | player water state (`PlayerCharacter::ProcessInWater` via AE 32216), audio, water shaders, CS's water port | native: `WaterEffects::Capture` runs the game half on the game thread at the capture, with the reflection faces recorded, `RenderDisplacement` ported and a frustum water test (`RenderGraph/Engine/Native/WaterEffects.cpp`); the draws come from `BlockId::WaterPort` on the render side | a game-visible update the engine runs inside the render half, once per drawn frame. Native runs it once per capture. If captures and main iterations separate, keep this call per main iteration, or the player's water state steps at the capture rate |
| BGSAutoWater flow-map ring (+0x1008, 256 slots; read index +0x1808, write index +0x1810) (S16) | producer: cell attach (AE 32031); consumer: `RenderWaterEffects` (render half; verified, the ring pop inlined at 0x1406450xx) | the cell loader spins on `Sleep` when its pool is empty | native: CS drains the ring on the game thread and queues the tile copies for the render side | must drain at the loader's rate whatever the capture rate, or cell loading hangs after about 128 flow-map cells |

### 3.4 Particles, effect shaders and hit effects

| State | Writer | Readers | Sync today | Rate coupling |
|---|---|---|---|---|
| `NiParticlesData` of manager-owned systems and temporary effects | the "Particles" job (AE 39088 at 0x1406d31a0), list 10, worker threads, after event 6 | the engine draw (`FUN_1414f2ad0` builds quads at draw time from the data); DCLF | DCLF: `ParticleSnapshots` thunks after each update slot copy what DCLF needs into a per-system triple buffer on the writer's thread; FrameValues' producer takes the newest copy. Neither side waits | **already decoupled** for DCLF: any writer rate, any reader rate. The engine's own draw is not |
| Emitters attached to references (flames, smoke) | "Cell animations" (jobs, gated by `kAccumulated`) | as above | as above | as above; their update also depends on S7 (`kAccumulated` from CS's visibility readback) |
| Shared particle root (AE 0x1430fd7e8) | the "Shared particles" job, post-render list | engine, DCLF | joined by `WaitForFrameJobs` | as the sky |
| Master particle systems: creation and removal | "Post reset" creates (AE 0x1406d3750 -> `FUN_1402c74e0`); removal is a plain array store at 0x140e2a589 on the particle job thread (no vfunc) | DCLF `MasterParticles.cpp` | DCLF follows the array; the join orders it | a capture that overlaps the particle job could read a master being removed. Needs the join, or a writer hook on the store |
| `BSTempEffect` lists: `ProcessLists::globalTempEffects` +0xE8 and `magicEffects` +0x108 (shader and model reference effects, simple decals, weapon blood) | `ProcessLists` temp effects update (SE 40376 / AE 41390 at 0x140772150), main thread, after event 4 and `WaitForJobTask(0, 1)`, under the spinlocks +0x100 / +0x120 | the effects' 3D (`BSEffectShaderProperty` alpha and material colours through controllers); DCLF effect rows (`Features/Effects`); SWF effect controller hooks (`SWF_HOOK_EFFECT_COLOR_CONTROLLER_UPDATE`, `SWF_HOOK_EFFECT_FLOAT_CONTROLLER_UPDATE`) | main thread, before the capture | per main iteration, ages are time-based: fine at any rate |
| `ProcessLists::interfaceEffects` +0x128 | `ProcessLists` (SE 40377 / AE 41391 at 0x140772290) | menu 3D | main thread | as above |
| Weapon blood globals AE 0x1433dccf0 / 0x1433dccf4 and alpha thresholds | `BSTempEffectWeaponBlood` start and update (`FUN_1414ec2a0`, `FUN_1414a92a0`) from the temp effects update; SWF `SWF_HOOK_WEAPON_BLOOD_GEOMETRY` (SE 99822 / AE 106472) | `BSEffectShader::SetupGeometry`'s Blood | main thread | per iteration |

### 3.5 Decals and blood splatter

| State | Writer | Readers | Sync today | Rate coupling |
|---|---|---|---|---|
| `BGSDecalManager` pending tests +0x60, decal state +0x50 (S17) | the decal manager update (SE 15033 / AE 15207 -> AE 15220), main thread, between events 3 and 4 (verified on both runtimes); the test `Main::DecalTest` (SE 35563 / AE 36562) in DrawFrame | the next update's placement | native: `SideEffects::AcceptQueuedDecals` after the capture moves every queued decal to state 5 | per capture today. A main iteration that publishes no capture must still run this, or decals wait |
| Decal geometry under `BGSDecalNode` (`AttachDecal` 0x1401fdc30); skinned decals (`BSTempEffectGeometryDecal`) | the decal manager and the temp effects update, main thread | engine; DCLF `Features/Decals`; SWF `SWF_HOOK_DECAL_ARRAY_EDIT` | main thread | per iteration |
| Screen blood: `ScreenSplatter` root children, alpha, flare position | `ScreenSplatter` update (SE 16173 at 0x1401fa360, main thread, unpaused; SE 35581 calls another ScreenSplatter function; AE inlined, not located) and RenderWorld's light flare setup | engine `Main::RenderScreenSplatter` (SE 100429 / AE 107147) | native: the capture runs the flare setup on the game thread and copies the results into `BlockId::ScreenBlood` (`BloodSplatterNative.cpp`) | per capture |

### 3.6 Grass

| State | Writer | Readers | Sync today | Rate coupling |
|---|---|---|---|---|
| Grass fade per cell | "Update grass" (AE 0x1406d3730 -> 0x1401a2e20: `TESObjectCELL::UpdateGrassFade` per attached grid cell), post-render list | engine grass draw; DCLF `GrassTables.cpp` (capture points: `smState`, the world camera, the renderer) | joined before the next capture | as the sky |
| Grass instance groups (`SWF_HOOK_INSTANCE_ADD_GROUP` / `_REMOVE_GROUP`) | cell attach (loader and main thread) | DCLF grass mirror | SWF hooks | map-scenegraph's area |

### 3.7 ImageSpace

| State | Writer | Readers | Sync today | Rate coupling |
|---|---|---|---|---|
| Blended data `ISM+0xC8..+0x15C` | Main::Update, main thread, before the grid update (2.3.1) | engine effects; CS `NativePost::CaptureBlock` -> `BlockId::ImageSpace` | the read lock AE 0x14332a6a8 inside the blend only | per main iteration; modifier timers are time-based: fine |
| Base pointer `ISM+0xA8`, override `+0xB0` | `Sky::Update` (post-render list), AE 40744, AE 18647 | the blend | none (a pointer store) | one update of lag, as in the engine |
| Save screenshot handshake `ISM+0x211` / `+0x218` (S15) | DrawFrame (AE 36859) | the save pump AE 35772 | native: CS produces it | per capture |
| End-of-frame switches (AE 414573, `gEnableEOFImageSpace` AE 391055), SAO helper `ISM+0x1D0`, TAA water history `ISM+0x1F0 -> +0x38` | console, settings, water | the post chain | captured into `Scene::Prepared` in the game half | per capture |

### 3.8 Camera

| State | Writer | Readers | Sync today | Rate coupling |
|---|---|---|---|---|
| `PlayerCamera` state and camera node transform | `PlayerCamera::Update` (SE 49852 / AE 50784) from `PlayerCharacter::Update`, main thread, early in Main::Update | the world root `NiCamera`'s world transform; CS `FrameCamera::Capture` and `CaptureMainCamera` at DrawFrame | main thread | per main iteration. It is the state the user wants at the main rate, and it is cheap |
| World `NiCamera` port +0x174 and FOV (frustum) | Main::Update (2.3 step 6), main thread | culls, CS's capture | main thread | per iteration |
| Player 3D root position | "Non render-safe AI" (AE 40522), after event 7, so after the capture in native | DCLF rows sampled at the capture | the camera is built from the root before the root moves (decision 280) | the drawn body is one job pass behind its own camera in every mode; decoupling does not change that |
| World camera globals `worldToCamMatrix` (SE 519579 / AE 406126), `viewPort` (SE 519618 / AE 406160) (S14) | engine: AE 51639 / SE 50744 in DrawFrame; native: CS writes them on the game thread | HUD floating quest markers, SKSE HUD mods | a spinlock in the engine's writer | per capture today; must be per main iteration if HUD mods are to track the camera at the main rate |
| Late look correction | CS's render thread (`Features/CameraLatencyFix/LateLook.cpp`, `BlockId::LookCamera`) | `FrameCamera::BeginRender` | a snapshot block plus render-side input | the render rate (decision 281) |

### 3.9 UI and BSGraphics state

| State | Writer | Readers | Sync today | Rate coupling |
|---|---|---|---|---|
| Scaleform movies (`Advance`) | `UI::ProcessMessages`, main thread, before DrawFrame | `MenuManager::DrawInterface` | native: `ProduceUi` records every GRenderer call into the snapshot's UI stream in the game frame; the render side replays it (`Scaleform::ReplaySnapshotUi`) | per capture; the stream is a value |
| Menu 3D (`Inventory3DManager::Render`, `UI3DSceneManager::Render`, TweenMenu's `PlayerCamera::Update`) (S23) | DrawInterface's PostDisplay calls | menus | native: unrouted frames (Main::DrawFrame on the game thread, render thread parked) | menus still tie the render to the main thread (D-4, open) |
| `BSGraphics::State` frame counter (S2), `gIsInMenuMode2` (S3), fade enables (S5) | engine: Renderer::End and DrawFrame; native: CS on the game thread | the animation rate test, Papyrus timers, fades | game thread | S2 is compared against per-actor stamps (`Actor::ModifyAnimationUpdateData` AE 38054): it must step once per main iteration that runs actor updates, not once per render |
| `BSShaderManager::State+0x219` | `RenderWaterEffects` around the water update (verified) | water shaders | game thread | per water update |
| Sky colours the lighting shader keeps; SAO and snow helpers | engine: RenderPlayerView; native: `CopySkyColours` in the game half | shaders | game half | per capture |
| Render targets, jitter, dynamic resolution, camera data (S25a) | the render side only (CS) | the renderer | render side | none |

## 4. Call-order map relative to Main::Update (native, routed update)

Main thread unless marked [job]. "N" is this update, "N+1" the next. The stage events and job lists are in
[main-loop.md](main-loop.md) section 1 in more depth; this map keeps only the render-side writers and CS's reads.

```
Main::Update N (SE 35565 / AE 36564)
  +0x29F StartFrameJobs ............................ serving thread starts the job table; lists gated by events
  +0x2A7 Main::UpdatePlayer (SE 35578 / AE 36581)
           PlayerCharacter::Update -> PlayerCamera::Update (SE 49852 / AE 50784)      camera state, camera node
  ...    ImageSpace blend: ISM begin (SE 99036 / AE 105687), modifier instances (TES+0x108), end (SE 99039 / AE 105690)
                                                     ISM+0xC8 from base ISM+0xA8 (set by Sky::Update of N-1)
  ...    SE: ScreenSplatter update (SE 16173)       screen blood
  +0x741 ProcessLists interface effects (AE 41391)
  +0x825 TES grid update (SE 13148 / AE 13288)      cell attach, flow-map producer (S16)
  +0x82F SetJobTaskEvent 1, 2, 3
         BGSDecalManager (SE 15033 / AE 15207)      places decals CS accepted at N-1's capture (S17)
         SetJobTaskEvent 4
         world camera port +0x174, SetFOV (SE 100409 / AE 107127)
         WaitForJobTask(0, 1)
  +0x8E6 ProcessLists temp effects (SE 40376 / AE 41390)    shader/model reference effects, decals' fade, weapon blood
         Projectile manager, TES (AE 13292)
  +0x951 scene cull with the world camera; CS PortalViews::Build
  +0xA97 Main::DrawFrame -> CS MainUpdate_DrawFrame
           capture: CoreFrame (sun, DALC, sky flags), cameras, feature blocks (Sky*, PhysicalSky, ImageSpace,
                    ScreenBlood, SunQuery, WaterPort, VolumetricLighting, ...), WaterEffects::Capture
                    (TESWaterSystem::Update SE 31383 / AE 32174 runs here in native)
           SideEffects::AfterCapture: CS engine writes, decal acceptance (S17), actor pre-cull
           RenderThread::GameFrame: DCLF GameFrameStart (ticket; engine-read window opens),
                    list process cameras, ProcessAllQueuedLights (SE 99703 / AE 106337),
                    shadow caster selection -> LightSet, LLF CaptureLights, first-person shift and camera,
                    CopySkyColours, Prepared values, frame jobs + UI jobs wait, ProduceUi (UI stream)
           engine-read window closes (waits for the frame values sampling, decision 292)
           SideEffects::AfterRenderHalf: events 5..9, render-unsafe bit cleared, fades
           publish; PaceGameUpdate (the update-rate cap wait)
             [job] list "Main render scene": wait 5; Cell animations (controllers, emitters, effect colours);
                   Ragdoll post physics; IO (3D finishes); end waits 6
             [job] list post-world: Havok; Particles (list 10: manager systems, temp effect 3D) -> ParticleSnapshots;
                   end waits 7
             [job] list post-first-person: Non render-safe AI (list 9: actor 3D, player 3D root, lights on actors);
                   Animated cell object update; Post process (task queue drain); Poll controls; end waits 8, 9
             [job] post-render: Face morphing; Sky (Sky::Update SE 25682 / AE 26229: weather, clouds, sun, moons,
                   precipitation, aurora, ISM base, wind); Shared particles; Update grass; Post reset (master particles)
  +0xAA8 UpdateTimeManager
  +0xAAD WaitForFrameJobs (SE 34554 / AE 35409)     joins everything above; CS MainTick (retire queue engine lane)
Main::Update N+1: its capture reads the sky, grass, particles and actor 3D that N's jobs wrote

render thread, any time: adopts the newest snapshot and payload; reads only them (handoff rule 4)
```

What the map shows for this area:

- Every render-side writer that runs on job threads (Cell animations, Particles, Non render-safe AI, Animated cell object update,
  Sky, Shared particles, Update grass, Post reset) starts after CS's game half in native, because CS raises events 5-9 after the
  window closes. They finish before the next capture because `WaitForFrameJobs` joins them. **That join is the only thing that
  makes the next capture read finished values.**
- The writers on the main thread (camera, ImageSpace blend, temp effects, decal manager, FOV and port) run before the capture in
  the same iteration. They need no join.
- The water update and the queued-light processing are render-half functions in the engine that CS now runs in the capture. They
  have game-visible effects and run at the capture rate.
- The render thread is already decoupled from all of it.

## 5. Decoupling options

The goal: the main thread iterates (input, camera, publish) without waiting for the heavy job lists. For this area that means the
capture of iteration N+1 can start while some of iteration N's job lists still run. Then the join no longer guarantees finished
values, and each writer in section 3 needs its own answer.

### 5.1 Split "per main iteration" from "per capture" side effects (needed by every option)

Today one capture happens per main iteration, so CS runs these per capture. If the two rates separate, these must run every main
iteration whether or not a snapshot is published:

| Item | Why per iteration |
|---|---|
| Decal acceptance (S17) | the decal manager runs every iteration; unaccepted decals wait |
| Flow-map ring drain (S16) | the cell loader spins when the pool is empty |
| `TESWaterSystem::Update`'s game half (S20, underwater state) | player water state and audio |
| Frame counter (S2) | the animation rate test compares per-actor stamps against it |
| World camera globals (S14) | HUD markers and HUD mods follow the camera |
| Stage events 5-9 and the render-unsafe clear (S1, S4) | the job lists wait on them; see 5.4 |

Cost: low. Risk: low. Blockers: none in this area; the split is CS code only (`SideEffects`, `WaterEffects::Capture`).

### 5.2 Writer-side publication (the ParticleSnapshots pattern)

Make each job-thread writer publish a value copy when it finishes, and make the capture read the newest copy instead of live
engine memory. DCLF's particles already work this way (3.4): a thunk after each update slot fills a triple buffer, the reader
takes the newest, neither waits.

| Writer | What to publish | Hook point | Cost / risk |
|---|---|---|---|
| `Sky::Update` (post-render) | what SkyNative, SkySync, PhysicalSky, CoreFrame and the ImageSpace base read: sky node world transforms and pass lists, colours, wind, weather percent, cloud layer values, precipitation particles | a detour on the Sky job thunk (AE 0x1406d3180 / SE 0x140640a90) after `Sky::Update` returns; the inline callers on the main thread publish too | medium: the sky capture walks scene nodes today (`SkyNative.cpp:1106`); it would walk them at the end of `Sky::Update` instead. The sky runs once per job pass, so between passes the capture reuses the last publication |
| Update grass, Shared particles, Post reset | grass fades per cell; the shared particle root's children; master particle arrival | after each job | low each; master removal needs a hook on the plain store at 0x140e2a589 (no vfunc), or DCLF must hold its own reference |
| Cell animations, Animated cell object update | controller outputs (effect falloff and colours, transforms) | SWF's writer hooks already see these writes (`SWF_HOOK_EFFECT_*_CONTROLLER_UPDATE`, `SWF_HOOK_HAVOK_NODE_TRANSFORM`) | map-scenegraph / map-animation's area; DCLF's frame values sampling is the reader today and needs the window (decision 292) |
| Non render-safe AI (actor 3D, lights on actors, the player's root) | transforms and palettes, light world positions | map-animation's area | high; the light transforms ride with it |

Blocker: every capture that walks engine nodes would have to be rewritten to read publications. The largest are DCLF's (cs-engine-reads.md
covers them), then SkyNative, GrassTables and the water port.

### 5.3 CS owns the visual step (render-side or capture-side computation)

Some writers produce only visuals that are cheap to compute from a few game inputs. CS can compute them itself from values the
capture takes on the main thread, at the main rate or the render rate, and stop reading the engine's result:

- **Sky motion and colours:** PhysicalSky already computes the sun and sky from game time. Cloud scrolling, star rotation and moon
  phase are functions of game time and the weather pair. Wind can be taken from the weather and stepped by game time instead of the
  engine's per-call random walk. Visual-only animation already steps by `VisualDelta()` (handoff rule 8).
- **ImageSpace:** the blended data is a main-thread value (2.3.1); it can also be interpolated between two snapshots on repeats.
- **Particles:** already sampled into CS rows; extrapolating by velocity per render is possible (the velocities are in
  `NiPSysData::particleInfo`).

Cost: medium to high per subsystem (a port). Risk: parity drift with mods that edit sky objects (SkySync, Lightning, Effects11,
ProceduralAurora, WeatherTransition and Unified Water write sky and water objects at `Sky::Update` and the water update; see
render-side-effects.md section 11). Benefit: the sky and weather stop depending on the post-render list entirely.

### 5.4 Run the cheap post-render writers on the main thread, per iteration

`Sky::Update` already has nine inline callers on the main thread (2.3.2), so it is safe there. Grass fade and the shared particles
are short loops. CS could run them itself at the start of each main iteration (or right before the capture) and turn their job
thunks into no-ops. The capture would then always read finished sky and grass values, at the main rate, with no publication layer.

Cost: low. Risk: medium: the post-render list's order relative to `Face morphing` and `Post reset` changes; mods that hook
`Sky::Update` would see it on the main thread (they see that already for weather changes). Cost on the main thread: `Sky::Update`
is small (measure; not measured here). Blocker: the job table is static; skipping a job means patching its thunk (rule 18: check the
original bytes).

### 5.5 What does not decouple in this area

- **The render-unsafe mask (2.2).** If the main thread iterates while "Non render-safe AI" runs, both threads hold a bit, so each
  sees the other's bit and `ShouldUseTaskQueue` sends both their 3D edits to the task queue, which only "Post process" and the
  end of Main::Update drain. That is safe but changes timing for every 3D edit (inferred from the mask code in 2.2; not run). This is map-mainloop's and map-animation's
  blocker; the render-side state here inherits it through light transforms and actor-attached effects.
- **Menus and the map** (3.9): unrouted frames still draw on the main thread (handoff D-4).
- **The player body versus its camera** (3.8): one job pass apart in every mode (decision 280). Decoupling does not fix or worsen it.

### 5.6 Recommendation for this area

1. 5.1 first: it is needed by any change of the iteration/capture ratio and is cheap.
2. 5.4 for the sky, grass and shared particles: the cheapest way to make their capture independent of the job pipeline.
3. 5.2 only where 5.4 is not possible (master particle removal, Cell animations' controller outputs), sharing the mechanism with
   map-animation and map-scenegraph.
4. 5.3 as a later quality step for sky and weather once 5.4 has removed the coupling.

### SE and AE differences

- The job tables are identical in content and order (verified: AE 0x142011970.., SE 0x141dee210..; the function addresses differ).
- SE keeps the ImageSpace blend and a ScreenSplatter call in a helper, SE 35581 (0x1405b4330); AE inlines the blend into
  Main::Update. **SE 35581 is not Main::UpdatePlayer.** Main::UpdatePlayer is SE 35578 (0x1405b3fd0) / AE 36581 (0x1406474c0), the
  same body (verified: both open with the `PlayerCamera+0x28 == +0xD0` test). decoupled-input-streaming.md 2.1 pairs SE 35581 with
  AE 36581; that pair is wrong.
- SE calls a `ScreenSplatter` update (SE 16173) from Main::Update; on AE the matching call was not found inline (open).
- All offsets used in section 3 (Sky, ProcessLists, ISM, TESWaterSystem, BGSAutoWater) match on both runtimes where CS uses them
  through `RelocationID` pairs; no SE/AE layout difference was found in this area.

## 6. Open questions

1. Where AE updates `ScreenSplatter` (SE 16173's AE twin). Search AE Main::Update's helpers for the `ScreenSplatter` singleton.
2. How long `Sky::Update`, "Update grass" and "Shared particles" take per update (for 5.4). Measure with the stall probe or Tracy
   on the job thunks.
3. Whether any SKSE plugin reads `Sky` objects or the grass fade on another thread and relies on the post-render list's timing.
4. The sun shadow smoothing in the light camera's port (3.1): confirm it steps per selection call, and whether it should step by
   game time when captures and iterations separate.
5. Whether the "Combat and magic" job (list "Actors Update" side) adds `magicEffects` entries concurrently with the main thread's
   temp effects update; the spinlock +0x120 suggests yes (inferred).
6. Whether `FUN_1402c74e0` (master particle creation, Post reset) can run safely on the main thread for 5.4.

## Appendix: raw notes

Ghidra reads this round (read-only; AE program `/skyrim/ae/SkyrimSE.exe.unpacked.exe`, SE `/skyrim/se/...`):

- Job table dump: AE 0x142011970-0x142011db0 and SE 0x141dee210-0x141dee6a0 (`{function, name}` pairs; scratch script read the
  pairs with `read_memory`).
- Small thunks disassembled with capstone from `read_memory`: AE 0x1406d2800 (`mov edx,5; lea ecx,[rdx-4]; jmp 0x140cfd410` =
  `WaitForJobTask(1,5)`), 0x1406d3640 (`(1,7)`), 0x1406d29b0 (`(1,4)`), 0x1406d3660 (`(1,8)` then `(1,9)`), 0x1406d3180 (`mov
  rcx,[Main]; jmp 0x140647830`), 0x1406d3720 (`jmp 0x1402678e0`), 0x1406d3730 (`mov rcx,[TES]; jmp 0x1401a2e20`), 0x1406d3160
  (`jmp 0x140644270`, music and sound), 0x1406d3490 (`jmp 0x140647410`, poll).
- Decompiled (AE): 0x1406d31a0 Job_Particles; 0x1406d34b0 Job_Post_process; 0x1406d3210 Job_Non_render_safe_AI (events 0x13, 0x17,
  0x14; job list 9; `FUN_1407394b0(player)`, `FUN_14070e250(player+0xF8)`, `Main::PostAIJobUpdate`); 0x1406d3750 Job_Post_reset;
  0x1406d1ee0 / 0x1406d1f00 ShouldUseTaskQueue; 0x1406d1f90 the mask set/clear helper; 0x1406479e0 the task-queue drain;
  0x140647830 the Sky job body; 0x14040ab40 Sky::Update; 0x1402678e0 shared particles; 0x1401a2e20 grass fade; 0x140644270 post
  swap; 0x140648950 / 0x1402c76c0 particle queueing; 0x141482a80 / 0x141482ba0 / 0x141482c90 ISM; 0x1414cb5e0 FOV;
  0x140772150 / 0x140772290 ProcessLists temp effects; 0x14076b220 / 0x14076b360 (sync position queues, not effects);
  0x140644f60 Main::RenderWaterEffects (calls `TESWaterSystem::Update` at 0x140645049, drains BGSAutoWater's ring); 0x140645ea0
  Main::Update; 0x1406474c0 Main::UpdatePlayer.
- Decompiled (SE): 0x1405b2ff0 Main::Update; 0x1405b4330 (SE 35581, ImageSpace helper); 0x1405b3fd0 (SE 35578, UpdatePlayer).
- Xrefs (AE): `TESWaterSystem::Update` 0x140521c80 <- 0x140645049 (RenderWaterEffects) only, plus a data ref; RenderWaterEffects
  0x140644f60 <- Main::Draw 0x140644622; `Sky::Update` 0x14040ab40 <- 0x140647863 (Sky job), 0x1406137aa (save load), 0x1406106d8,
  0x140736b21, 0x1404115eb, 0x14040d917, 0x140988f99, 0x140988dc9, 0x140410f0c; ISM base setter 0x141482a80 <- Sky::Update
  0x14040ae52, 0x14074c7dc (AE 40744), 0x1402a1330 (AE 18647).
- Ids from addresses with the Address Library bins (`BethesdaGhidraScripts/addresslibrary/sse`): AE 0x1406d31a0 = 39088,
  0x140648950 = 36593, 0x1402c76c0 = 19210, 0x141482ba0 = 105687, 0x141482c90 = 105690, 0x141482a80 = 105683, 0x1414cb5e0 =
  107127, 0x140772150 = 41390, 0x140772290 = 41391, 0x14076b360 = 41315, 0x14076b220 = 41314, 0x14074c0d0 = 40744, 0x1402a1270 =
  18647, 0x1406474c0 = 36581; SE 0x1405b4330 = 35581, 0x1405b3fd0 = 35578, 0x1406dd530 = 40376, 0x1406dd670 = 40377, 0x1412e20b0 =
  100409, 0x1401ad900 = 15033, 0x1401fa360 = 16173, 0x141298260 = 99036, 0x141298350 = 99039.
- No measurements were taken this round.
