# cleanup-open: open defects the sync 18 and rw leads left

Lead cleanup-open, branch `cleanup/open` from org_integration `d26d59d75`. Build: /O2 (`Dev-Fast` preset in `build\Opt`,
`-DSC_DEVFAST_OPTS=OFF -DAFTERMATH=OFF -DTRACY_SUPPORT=OFF`), also clean with `-DSC_UNITY_BUILD=OFF` (`build\NoUnity`). Stage
`cleanup-open` (base AIO `CS AB nfg`, the DXVK and Streamline DLLs and every `features/*/SKSE` folder copied in), deleted at
the end. No strings changed, so no i18n regeneration.

## Commits

| Commit | Component | What |
| --- | --- | --- |
| `1523086f7` | cs-test | Stop only a dead lab run's leftover game (item 10) |
| `f4a740128` | scene settings | Game hour from the frame snapshot's context block (item 3) |
| `15945ea72` | DCLF | Clear the precipitation mask before DCLF's draw (item 9) |
| `7cb2da32e` | native | A null class linkage for FX11 (item 2) |
| `6ac61cf54` | ORG pin | OpenRenderGraph `e855446`: the tracking query is released with the world owned (item 4) |
| `3fab7e361` | cs-test | cadence-still: free camera off for the coc (item 5) |
| `9a9c30635` | cs-test | `game.data_files`, the `storm-tamriel` data and config, the `fx-adapt` preset for `effects11.toml` (items 1, 6) |
| `a13658e43` | docs | Native sun glare in dclf-open-defects.md's port gaps (item 7) |
| `4d5bc6177` | cs-test | `river-sunset.toml` (item 8) |
| `da997c11a` | ORG ports | The game's tonemap group stays described under Effects11 (item 1) |

ORG submodule: branch `fix/memory-query-owner` in `extern/OpenRenderGraph`, commit `e855446` on `5b33157`. Not pushed: push
that branch before org_integration takes the pin.

## Items

### 1. guest+effects11 sat in the main menu: not 56c2f62b7; a cold cache, then a tonemap fatal (fixed)

- 56c2f62b7 (the adaptation publish) is ruled out. pp-fx's two runs and my first one compiled about 1,800 shaders cold
  (4-6.5 min; Effects11 on changes the guest variants), and a cold guest then needs another 4-6 min of pipeline work before
  the main menu (other cold guest runs today: 8 s to 310 s). The 420 s limit ran out first. The cache never warmed, because
  the harness merges a slot's shader cache back only after a clean run, and each of these ended in a timeout kill. One run with
  `--set run.timeout_s=1200` warmed it; the next normal run had the main menu at 30 s and world-ready at 39 s.
- Behind the stall was a real fatal, in guest and in native: "post step ISHDRTonemapBlendCinematic is drawn, and the frame's
  description at Begin has its group off" (ChainSteps.inl). With Effects11 owning the tonemap, `ChainGroupsOn` turned the game's
  tonemap group off, but a frame whose FX chain lags (no held schedule yet, right after the load) draws the game's tonemap, as
  `Effects11::RenderTonemap` falls back. `da997c11a` keeps the group on and gated, so frames where the chain runs skip it. After
  it, guest+effects11 and native-vulkan+effects11 pass with all 9 shots.
- New, not fixed: **the graph modes' Effects11 image is far darker than D3D11's.** Mean lightness of the effects11 shots: D3D11
  44 (172 with adaptation off; pp-fx's runs), guest 2-25, native 2-11 (11 with adaptation off). A guest build without the
  publish (`inputs.adapted = {}`, stage `cleanup-open-np`) is as dark (2-12), so 56c2f62b7 is not involved here either. The
  adaptation-off shot is dark too, so the input colour is the first suspect: pre-exposure, or the chain reading another target
  than D3D11's `TextureColor`. pp-fx never saw a graph Effects11 image (guest stalled, native could not load FX11), so this is
  older than sync 18.
- `effects11.toml` now brings the plain test preset itself (`game.data_files = ["fx-adapt"]`, in `tools/cs-test/data`). Do not
  leave a loose `enbseries.ini` in a stage's Data: Effects11 then loads it in every run and changes the image (my first quick
  and sunset runs were about 30% darker in every mode until I removed it, and were rerun).

### 2. Native FX11: a null class linkage is enough (done)

FX11 calls `CreateClassLinkage` once per effect, passes the linkage to every shader it creates and uses it only for HLSL class
instances, which ENB presets do not use. The native device returned `E_FAIL`, so effect creation failed.
`DeviceHandle::CreateClassLinkage` now answers a `NullClassLinkage` in native: reference counted, holds the device, accepts and
drops names, and `GetClassInstance`/`CreateClassInstance` return `E_NOTIMPL`. Native shaders already ignore the linkage; guest
still forwards to DXVK. Native now logs "Successfully loaded FX file" for both preset files and builds the FX chain, and
native-vulkan+effects11 passes (with item 1's tonemap fix). The image is dark, as in guest (item 1).

### 3. Scene resolver game hour (done)

`ContextBlock` gets `gameHour`, captured at the capture point from the calendar (the sky's hour without one) and normalized to
[0, 24) as before. `GetCurrentGameHour` reads the adopted block in the graph modes, and the main tick's published view in D3D11
and before the first adoption. Its UI and debug callers run on the render owner, where the block is valid.

### 4. Guest crash in flecs during a staged build (fixed in ORG)

The memory snapshot provider (`MemoryIntrospectionBackend.cpp`) built its flecs query under `ECSManager::Access`, but the
query's destructor (`~query_base` calls `ecs_query_fini`, which frees into the world's block allocators) ran without that
ownership whenever a graph died. Graphs are torn down on other threads (the deleter thread, the render thread) while the
staged-builds lane makes a new graph's provider and its query (`ecs_query_init`, `flecs_bcalloc`). Two threads in one block
allocator: the crash's `flecs_balloc` followed a free-list pointer that was string data (`0x165637375`). ORG `e855446` keeps
the query in an `std::optional` and resets it inside `Access` (a host's own world keeps its host's rule). No other flecs object
in ORG lives outside that ownership. It was seen once and not reproduced; no run here faulted in a graph build.

### 5. cadence-still's Dragonsreach shot was empty: test config (done)

The config kept the free camera on through `coc WhiterunDragonsreach`, and the free camera keeps its position through a coc:
the shot looked from the exterior's coordinates (37251, -16192) at Dragonsreach's cell, where nothing is (the 11-26 runs show
the same). The config now turns tfc off before the coc and on again 30 frames after world-ready. native-vulkan+cadence-still
passed with Dragonsreach's hall in the shot (camera at the player, -448 -128).

### 6. Storms in game (done, with a Tamriel test instance)

`coc RavenRock` loads nothing in the lab, so the run brings its own storm instances. `game.data_files` (new) copies
`tools/cs-test/data/storm-tamriel` into the slot's Data for one run; the next slot build deletes it. It holds a volcanic plume
(Red Mountain's settings without its core maps or replacement) and a "Supercell" instance, both in Tamriel south-west of
Save91. The default pack's stormy weathers (0010A23C, 0010A241) select "Supercell". `storm-tamriel.toml`: pinned scene, a shot
under the save's weather (the plume is on in any weather), then 0010A23C locked and a shot after 900 frames.
- d3d11, native-vulkan and guest pass. The plume shots match (RGB means 120-122 / 123-125 / 113-114 in all three) and the plume
  column draws in each.
- Under the supercell weather both graph modes are warmer than D3D11 (blue mean 102 native, 104 guest, 112 D3D11; red and green
  equal). One sample each, and builds saturated the CPUs during the D3D11 run. Worth a rerun before calling it a defect.
- The view faces a tree; a shot aimed at the storm would show more. Left as is.

### 7. Native sun glare (noted)

Not moderate work: the glare's vertex stage cannot go through the sky family's vertex pull (DXC 1.9 emits invalid SPIR-V,
VUID-10684, which is why `SkyDraws.cpp` leaves it out), the glare node is outside the sky batch and has no place in the
snapshot, and first person's glare draw was dropped too. The game side is in place (`SunQuery.cpp` writes the sun's
visibility, so `Sun::Update` sets the glare node). Entry under "Graph-mode port gaps" in dclf-open-defects.md.

### 8. Guest water at Riverwood (cause not pinned; sunset compared)

- The wheel's mirror image is SSR (`Water.hlsl` mixes kSSR/kSSR_RAW over the cube by `ssr.w * distanceFactor`); the cube holds
  only LOD and sky. Guest shows the ripple pattern with no mirror, so guest's SSR share is near zero at the water. Guest and
  native differ there in two places (no run has proved either):
  - `WaterPortCapture.cpp`: guest reads the camera's near/far from the engine's current effect camera at the water batch, the
    fog from the shadow scene node and SSR on/off live; native uses the snapshot's planes (with the depth-shift window rule).
  - The water mask's normals target (`WaterDraw.cpp` `MaskVariant`) and the SSR pass's (`EngineNormalsParity`) both follow the
    live frame parity in guest. If they disagree, the ray march reads a mask the water did not write.
  **Next:** a guest RenderDoc capture (`renderdoc.capture`) of river-flicker, and kSSR_RAW's alpha over the wheel at the water
  draw. Near zero: the SSR pass (parity or view). Fine: compare the water's camera and fog constants with a D3D11 capture.
- Sunset (`river-sunset.toml`, 19:30, new): mean RGB of the water crop is D3D11 (26, 22, 22), guest (25, 22, 23), native
  (49, 47, 55). Native's water is milky white, about twice D3D11's: its reflection fog is far too strong at dusk (at noon it
  matched). Guest's mean matches, but not its look: rippled specular, no haze, as at noon. So the history weight (#3275) is not
  guest's problem, and native has a dusk-only excess. Runs `1130-081806` (d3d11), `1130-072859` (guest), `1130-073446` (native).
- Native's player stands elsewhere than D3D11's and guest's after the same `setpos`/`setangle` steps, in river-sunset and rain
  (and in gi-va's native river-flicker run). That is also why native-vulkan+rain fails its 11-27 reference. Not from this branch.

### 9. Precipitation occlusion map in DCLF (fixed)

Nothing cleared it. DCLF's shadow-epoch pass loads the depth (`LoadOp::Load`, on the GPU path in `ShadowEpochPasses.cpp` and
the CPU path in `ShadowSite.cpp`); its comment assumed RenderMask's clear, which graph mode drops (`DropArmedOcclusionClear`,
vl-toggle). So every frame drew the occluders over the last ones while the map's camera moved with the player. Skylighting's
sky map is in Skylighting's own texture, which it clears (`TakeOcclusionCleared` or its D3D11 clear). Fix: a map in the
engine's mask target (`Api::OcclusionTarget::EngineMask`, `Extensions::ClearsOcclusionMap`) is cleared to the far plane by its
pass's load op, on both pipelines, native included. Rain runs: guest passes its reference and matches D3D11 (RGB 113/110/87 vs
113/111/89); native fails its 11-27 reference only by the player position above, with no visible rain or occlusion defect.

### 10. cs-test killed-run detection (done)

`kill_orphans` stopped any game running from the slot's exe once the slot lock was free. Now the runner records its owner in
the slot's `slot.json` (`owner`: cs-test PID, run id, command) before the launch and clears it once the game is gone.
`kill_orphans` stops a game only when that owner is gone and the record or the lab helper's marker names it; a live owner's
game is never stopped, and a game no lab run is recorded to have started is left alone (the run does not start). `take_slots`
skips a slot whose game has a live owner. Tests in `test_lab.py` (161 pass). Other worktrees keep the old code until they rebase.

## Runs

Stage `cleanup-open`, `CS_TEST_BACKGROUND=1`, shared lab. Runs labelled `co-a` and the first d3d11 `co-sun` run had the test
preset in the stage's Data and were rerun (`co-c`).

| Run | Result |
| --- | --- |
| guest+effects11, native-vulkan+effects11 (`co-fx1`) | timeout at shaders-ready: cold compiles of 6 min |
| both with `run.timeout_s=1200` (`co-fxwarm`) | reached the world, then the tonemap fatal (item 1) in both modes |
| native-vulkan+effects11 (`co-fx2`), guest+effects11 (`co-fx3` long, `co-fx4` normal) | passed, 9 shots each; warm guest: main menu 30 s, world 39 s. Images dark |
| guest+effects11 on `cleanup-open-np` (no publish) | passed, as dark |
| quick (`co-c`): d3d11, native-vulkan, native-d3d12; guest (`co-a`) | all passed |
| native-vulkan+cadence-still | passed; Dragonsreach shot shows the hall |
| storm-tamriel: d3d11, native-vulkan, guest | passed; plume matches; supercell warmer in the graph modes |
| river-sunset: d3d11 (`co-c`), guest, native-vulkan | passed; native water over-hazed, guest without haze |
| rain: d3d11, guest | passed |
| native-vulkan+rain | failed on its reference: native's player position (item 8) |

## Decisions

1. The game's tonemap group stays on (gated) when Effects11 owns the tonemap, rather than drawing nothing on a lagging frame:
   it matches Effects11's own fallback and the other gated groups.
2. FX11 in native gets a null class linkage, not a real one: no preset uses HLSL classes, and native shaders take no linkage.
3. DCLF's pass clears the engine's precipitation mask with its load op, rather than running the engine's armed clear, so one
   place serves guest and native and the skeleton needs no clear spec.
4. Storms are checked with a test-only Tamriel instance in `tools/cs-test/data`, not in the feature's package.
5. Orphan games are tied to the cs-test that launched them (`slot.json` owner), and an unknown game blocks the run instead of
   being stopped.
6. Item 8's cause needs a RenderDoc capture; I stopped at the code leads and the sunset comparison.

## Open items

- Effects11 in the graph modes is much darker than D3D11 (item 1).
- Native water over-hazed at dusk; guest water without SSR mirror or haze (item 8).
- Native's player lands elsewhere after `setpos`/`setangle` steps (item 8).
- Storm weather warmer in the graph modes than D3D11, one sample (item 6).
- Native sun glare (item 7, in dclf-open-defects.md).
- Push ORG branch `fix/memory-query-owner`.
- The harness drops a timed-out run's shader cache, so a config that turns on a feature with many new variants (Effects11)
  needs one long run first. A cs-test warm-up mode could do that by itself.

## Proposed decision-log line

cleanup-open: Effects11 runs in native (FX11 gets a null class linkage), and both graph modes keep the game's tonemap group
described and gated under Effects11, since a lagging FX chain falls back to it; guest+effects11's "main menu" stall was a cold
shader cache plus that fatal, not the adaptation publish. DCLF clears the engine's precipitation mask in its own pass. ORG's
memory snapshot query is released under the tracking world's ownership. The scene resolver's game hour comes from the frame
snapshot. cs-test stops only a dead lab run's game, adds test-only Data files to a run, and checks storms with a Tamriel test
instance.
