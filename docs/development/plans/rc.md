# R-C: snapshot live-read gaps (2026-12-01)

Lead `rc`, branch `fix/rc-live-reads` from org_integration 9dc2b8c38. Items from FOLLOWUPS L90, L203, L236-238, L327-330
(`D:\Dev\engine-re`). Survey corrections are on `re/rc` in `D:\Dev\engine-re-rc`.

## Findings

### 1. The values the survey called live reads

Ambient specular, shader timers 0/2/3/4, the UV-scroll index, the character light, fog `w` and `invFrameBufferRange` are
already taken on the game side in native. The survey was out of date. Where each one is taken:

| Value | Where native takes it (game side) |
|---|---|
| Ambient specular (+0xFC), DALC | DCLF's frame ticket: `FrameGlobals::Capture` -> `GeometryPort::SamplePipelineFrame` (native) and `MaterialPort::SampleFrame` -> `SampleVanillaFrame` |
| UV-scroll index (+0x120) | the frame ticket: `SampleVanillaFrame`, `SampleHookFrame`; TextureTransforms reads it from the ticket |
| Character light (+0x46, +0x10C) | the frame ticket (`SampleVanillaFrame`, `SampleHookFrame`). SSS writes it on the game side (`SideEffects`) |
| Timer 0 | the ticket (`CaptureExtrasInputs`), the water port's `ReadGame` (snapshot), the ImageSpace block (get hit) |
| Timer 1 (delta) | Grass's fade clock (ticket slot), fades, the ImageSpace block |
| Timer 3 (real delta) | `SunCamera::RealDelta` in the game half |
| Timer 4 (wind) | Grass's frame-globals slot |
| Timer 2 | no CS reader |
| Fog `w` / `invFrameBufferRange` (+0x9C) | the ticket's technique inputs, Grass's slot, the sky ticket (`SkyGlobals`), the water port's `ReadGame`, the ImageSpace block |

Several of these were read by address (`Engine::Global`, `memcpy` from `REL::Offset`), so the live-read detector could not see
them. Commit 21ff2795f marks them (`CS_ENGINE_READ_MARK` / `CS_ENGINE_READ`). With the marks, native's render half reads none of
them: "render-half reads (record) ... of game-mutated objects record-time 0.00, other 0.00" in every native run below.

The detector lists two kinds of live reads that remain:

- **The menu scene's samples.** `ConstantEvaluator.cpp:95`, `GeometryPort.cpp:150`, `MaterialPortVanilla.cpp:483` and
  `MaterialHookFrame.cpp:30` are live on the thread that began the frame: 744 times in loading frames, 10 in main menu frames and 53
  in world frames (nvq-det). The four sites are exactly `SampleSceneInputs`, and the loading counts match each other, so this is
  the loading screen's model (MistMenu scene). It samples at its draw, on the frame's one thread, while the game is loading. This
  is decision 147's design, not a race.
- **ShadowBuild's UV-scroll index** (`ShadowBuild.cpp:62`, live on DCLF's scene pass: 68-884 reads per run, 0.2-0.55 per world
  frame). I left it live on purpose. The shadow build reads the index and both texcoord sides of each material in the same build,
  off the game thread. Each update flips the index, and its controllers write the other side. While the scene pass runs during
  the next update, the ticket's captured index names the side that update is writing. The live index names the side the last
  update finished. Moving only the index would make the build read half-written values. The index has to move together with the
  texcoords, when phase 3 captures the materials, as TextureTransforms does for the main path in the frame ticket.

### 2. DoF "INI values"

AE 415121-415127 are not DoF INI settings. `TESWaterSystem::Update` writes them each update from the current water type
(Ghidra AE 0x140521c80: 0x14338ca90-98 colour times the kept multiplier, 9c the multiplier's w, a0/a4/a8 the form's +0x164,
+0x160, +0x15C fog far, near and amount, ac 0). Native already reads them in the snapshot capture (the ImageSpace block), which
runs after native's `WaterEffects::Capture` calls the update. So they are that update's own values, and the render side holds no
pointer to them. Guest reads them at the post chain's entry, after `RenderWaterEffects` on the same thread. Change: renamed to
`underwaterFog` (5884af383).

### 3. FOV offset

`Main::SetWorldFOV` (SE 100409 / AE 107127) applies `worldFOV + fovOffset` and stores it at `SceneGraph +0x13C`
(SE 0x1412c3310 / AE 0x1414aade0 `SceneGraph::SetFOV`).

- **CinematicCamera is right.** It writes `worldFOV`, the base the engine adds the offset to, as the FOV setting and the console do.
- **Effects11 was wrong.** It read `worldFOV` without the offset.
- **`Util::GetWorldFOVDegrees` was worse.** It feeds `CoreFrame::fovDegrees` and Streamline's `cameraFOV`, and it read
  `RelocationID(513786, 388785)`, which is two different globals:
  - AE 388785 is `fDefaultWorldFOV:Display`.
  - SE 513786 (0x141e10750) is the particle shader's FOV term, `tan(fov * k) * k2`, which `Main::SetWorldFOV` sets through
    SE 0x141296790.

  A temporary log showed `old source 1.0935348` against 80 degrees on SE (run rc-se-guest-quick-se-fov). On SE, DLSS and
  frame generation got about 1 degree as the camera FOV.
- **Fix (27b97d753).** Both read the world scene graph's +0x13C (SE 528087 / AE 415032, the graph `SetWorldFOV` passes) in the
  capture. VR reads `fDefaultWorldFOV`.

### 4. Menu sinks

ScreenSpaceGI, DynamicCubemaps, InteriorSun and Skylighting already use atomics (fixed in earlier rounds, e.g. 3e2056d17), so
the survey was out of date there too.

- **UnifiedWater** called `UpdateWaterLODCull()` from its sink, a scene write (`WriteHidden`) on the UI job beside the game
  thread's update. The sink now only stores `mapMenuOpen`. The snapshot capture already sets the cull flag once per update
  (5f39ec0c0). VR, which makes no snapshots, keeps the sink's call.
- **CSEditor's** two plain bools are touched only by its sink, one event at a time, so I only fixed their comment (290d07cfb).
  Its timescale write from the UI job is what vanilla menus do.

## Commits (CS)

- 21ff2795f chore(dclf): count engine-global reads in the detector
- 27b97d753 fix: take the drawn world FOV from the scene graph
- 5f39ec0c0 fix(unified-water): no scene write from the menu sink
- 5884af383 refactor(imagespace): name underwater fog globals
- 290d07cfb style(cs-editor): name the menu flags' thread

No submodule changes. Standalone compiles: Game.cpp, Effects11.cpp, UnifiedWater.cpp and CoreFrame.cpp build as their own
objects in build\Opt. GeometryPort, LightingConstants, MaterialPortVanilla, SunCamera, SkyNative and ImageSpace (with
NativePost.inl) compiled standalone with cl and the unity flags: all OK.

## Runs (stage `rc`, Opt; the DLL also carried a temporary FOV log, since removed)

| Run | Result |
|---|---|
| native-vulkan+quick (detect) | passed, ref corr 0.972, 0 wrong tiles; render half game-mutated reads 0.01 (Grass INI, unrelated) |
| native-d3d12+quick (detect) | passed, corr 0.924, 1 wrong tile; the shot looks right |
| guest+quick | passed, corr 0.936, 1 tile |
| d3d11+quick | passed, no ref; start shot dark as in other leads' d3d11 runs at that frame |
| native-vulkan+native-river (detect) | passed, river 0.984 / river-east 0.965, 0 tiles; burst 0 flickering tiles |
| native-d3d12+native-d3d12-river (detect) | passed, no refs; shots look right (UV-scroll water, mill) |
| native-vulkan+ui-menus (detect) | passed: hud 0.998, inventory 0.999, map 0.989, console 0.999 |
| native-d3d12+ui-menus (detect) | passed, no refs; map and inventory look right |
| SE guest-quick (stage rc-se, SETest) | passed; FOV log: new 80, old source 1.0935 |

The river and menu runs ran beside other leads' builds (CPU saturation lines); none were timing runs. No underwater DoF scene ran:
the change to the underwater fog is a rename, and native's capture order was checked in code (Publication.cpp `Build`).

## Left

- ShadowBuild's UV-scroll index and the shadow material texcoords, together, in phase 3's material capture (see item 1).
- The loading model's samples are live by design (decision 147); phase 3 can take them into the loading frame's snapshot if
  the loading screen ever renders beside a running update.

## Proposed decision-log line

rc: the R-C live reads (ambient specular, timers, UV-scroll index, character light, fog w) were already game-side captures; the
detector now sees them, and native's render half reads none. ShadowBuild's UV-scroll index stays live until phase 3 captures the
shadow materials with it. The drawn world FOV is `SceneGraph+0x13C` for the core block, Streamline and Effects11 (SE read a
tan term before). UnifiedWater's menu sink no longer writes the scene.
