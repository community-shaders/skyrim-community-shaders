# Render thread: decision log

Decisions for the snapshot roadmap ([render-thread-snapshots.md](render-thread-snapshots.md)), newest last. Each entry
says who decided. "User" decisions are settled; "director" decisions were delegated by the user and can be revisited.
Side-effect ids (S1-S25) refer to [render-side-effects.md](render-side-effects.md).

Many entries name a lead's note (`<name>.md`). Notes of finished work were removed from this folder on 2026-12-11.
Read them with `git show 62631804a8:docs/development/plans/<name>`.

## 2026-11-25: the roadmap (user)

1. **Pacing is fully asynchronous.** The render thread renders as fast as the GPU allows. The game thread publishes when it
   has new data. Neither waits on the other.
2. **A separate update-rate cap paces the game thread** (default 60 updates per second), once the engine's Present no
   longer blocks it.
3. **Port first.** Native ignores the game's renderer. Latching engine draws, reading engine-bound GPU state or calling
   engine render functions for their side effects does not count as done.
4. **Scaleform gets a full native UI renderer**: a 1:1 port of the game's renderer, same shaders and calls, as ORG/BasicRHI
   passes.
5. **Guest mode is out of scope.** It stays on the main thread. Feature code is shared, so the snapshot model has two
   producers: native's capture from game data, guest's capture at today's hooks.
6. **Frame generation multiplies the render rate.** Snapshots carry data only and play no part in timing.
7. **Visual-only animation between snapshots, and each engine side effect's fate,** are decided per feature during its
   port.

## 2026-11-26: phase 0 results

### General rule (user)

8. **Game-side logic stays on the game thread; only rendering splits.** Running the engine's own CPU-only game logic on
   the game thread is correct and is not a "port first" violation. What moves to the render thread is rendering.

### Side-effect fates (user unless marked)

9. **S1, job stage events 5-9:** CS signals them from the game-side publish, at the points the render half did. Cadence
   drop mode already does this for skipped updates.
10. **S12/S13, stealth light lists:** rebuilt by CS from game data. The engine's queued-light processing is not run (it
    also does the renderer's light-attach walk). The `ImageSpaceManager+0xE0` sunlight-scale input still needs its writer
    found.
11. **S17, decal occlusion tests:** skipped; every queued decal is accepted. The test only decides whether a decal is
    placed or dropped. BGSDecalManager's update (AE 15220) moves a decal that needs the test from state 3 to 4 and reads
    the query: a non-zero count places it (state 5: the decal's create vfunc +0x128, then the queue finish), zero drops it
    (state 7). Nothing outside decal placement reads the result, so it is rendering only. The queue must still advance, so
    CS answers "visible" on the game thread (what a skipped test already returns) and clears the pending array. Placement
    of the decal geometry is visual and follows the decal port.
12. **S6, actor pre-cull (`kNotVisible`, `Actor+0x27C`):** decided by DCLF's existing SIMD CPU cull. The engine's culls
    stay off.
13. **S7/S8, roots DCLF does not stand in for:** the same. Extend DCLF's SIMD cull to cover them; no engine cull.
14. **S4, render-unsafe thread mask (director):** CS clears it on the game thread right after the snapshot capture, the
    last game-thread read of the scene graph in a frame. That matches the vanilla meaning (cleared after the world draw
    finished reading the scene). Once every render input comes from snapshots the mask only guards the capture.
15. **S24, PrintScreen and frame capture (director):** native keeps the vanilla key. The game side keeps its part (input
    consumed, screenshot index, INI save, HUD message, the capture toggle's fixed timer delta). The image itself is a
    snapshot event that the render thread turns into a file through CS's screenshot feature.
16. **S23, UI-driven updates (director):** `MenuManager::DrawInterface` becomes a game-side producer, not a render
    function. With CS's recorder owning every GRenderer slot (phase 4) it draws nothing: it advances GFx, runs the menus'
    PreDisplay/PostDisplay (TweenMenu's `PlayerCamera::Update`, the inventory 3D item's load and zoom, the book pages) and
    records the UI stream. In phase 7 CS calls it from the game-side publish instead of DrawFrame. Inside it, only the
    menu scene draws (`Inventory3DManager::Render`, `UI3DSceneManager::Render`) are split: their update half runs, their
    draw half becomes phase 5's native menu scene capture. The engine-render detector counts DrawInterface as a producer
    once the recorder owns every slot.

### Phase 0 choices confirmed (user: "everything else looks good")

17. **Snapshot contract:** published at Main::Update's call of Main::DrawFrame (SE 35565 +0x5D2, AE 36564 +0xA97), adopted
    at the Renderer::Begin detour. `cameras.previous` is the previous published camera; the render side keeps its own last
    rendered camera in phase 2. Settings revision from the frame revision's variable serial until phase 1 gives a game-side
    one. Cut at 512 units or 60 degrees per update; teleport at 1024 units or a cell change without a load. No Movie
    snapshots in phase 0. `DecideKind` stays until phase 7.
18. **Detectors:** `CS_ENGINE_ZONES` stays beside `CS_SNAPSHOT_DETECT` for the Tracy tooling. Read categories come from a
    name heuristic, fixed per site. Cached pointers count once per lookup. Tables log at loads, on demand and at test exit.
    A call site counts when the engine calls it, hooked or not. The live-read total varies by about 270 reads per frame
    between runs of one save, so progress is read per site.
19. **Native UI renderer:** streams are cut per present. CS keeps texgen rows in its own state. Replaying a stream depends
    on the streams before it; a per-stream state header comes before repeated or skipped snapshots (phase 2/7).

## 2026-11-26: phase 1 (the user is away; director decisions unless marked)

Process: while the user is away the director merges validated lead branches into `org_integration` locally and holds
pushes until the user is back.

20. **Core frame block (snap1-core, accepted by the director):** `Snapshot::CaptureCore` fills `BlockId::CoreFrame` first in
    every capture: sun light, DALC, sky flags, sun and moon, near/far, FOV, the interior rule, water tiles around the main
    camera, sky geometry keys. `State::UpdateSharedData` and `ModifySharedLighting` read only that block. Each `Util`
    helper serves both producers: it reads the game inside a capture scope and the block everywhere else. The settings
    revision is `CS::SettingRegistry::Serial()` (bound `CS::Setting` changes). Display size comes from the `DisplaySize`
    frame variable. VR makes no snapshots and keeps the block at defaults.
21. **Open from core:** near/far still come from the high actor culler's frustum copy, which the render half makes, so a
    change shows one frame late. Native moves to the world camera's frustum when the frame camera is ported. The
    frame-buffer camera matrices (`frameBufferCached`) wait for that frame-camera port too.
22. **One block per feature** (snap1-sky). No shared sky block: shared values come from `CoreFrame` and `SkySync::Block`.
23. **World-state clocks step once per new snapshot by `events.gameDelta`:** lightning, the cloud wind (which also drives
    the storm) and the wetness rain clock. A repeated snapshot holds them; a dropped one loses no time. The aurora keeps
    its wall-clock time. Moving visual-only clocks to render delta is decided per feature in phase 2.
24. **Game logic hooks open a capture scope** (decision 8 applied): Sky Sync's `Sky::Update` hook reads the game as game
    logic, not as record-time reads.
25. **Reads of same-frame engine render output stay record-time until phase 3** (for example Wetness's rain occlusion
    projection): capturing them a frame early would lag guest. Phase 3 replaces the engine output itself.
26. **`frameCount` in graph predicates and commits becomes `FrameClock::BeginFrame()`** (a render-frame count), since every
    use found means "render frame", not "new game frame".
27. **Visual-only post animation advances by render delta** (snap1-post): glare, lens, ENB adaptation, ENB DoF and the FX
    timer use `Snapshot::VisualDelta()` (render delta, 0 while paused). Auto exposure uses the snapshot's `realDelta`
    until phase 2 moves it to render delta.
28. **Grass collision is gathered in the capture** and its decay steps once per new snapshot. The old Main::Update hook
    after DrawFrame is gone. Colliders are now gathered one update earlier relative to the snapshot camera.
29. **The Cinematic Camera's update, including its world-FOV write, runs in the capture** (decision 8: it is game logic).
30. **Writes into engine state are not live reads:** the jitter undo, dynamic-resolution locks, dirty flags,
    `SetCameraData`, the vanilla SSAO toggle and INI writes are tagged Other in the detector. Their removal is phase 2/3
    (no render-side writes into engine objects).
31. **The frame camera is its own item** (director): the frame-buffer camera matrices (`frameBufferCached`, 53 sites) are
    what every phase 1 group still reads as bound state. Native computes them from the game camera in the capture; the
    render side keeps its own last-rendered camera per view and applies render-owned jitter. It is done together with
    phase 2's motion work, since the drop-mode smear and the repeat-mode singular Streamline matrices come from it. Light
    Limit Fix's `FrameInputs` folds into a block after it.
32. **Engine render-half output read the same frame waits for phase 3** (extends 25): Light Limit Fix's light walk and
    local shadows, Terrain Blending's depth-pass state, Skylighting's occlusion-map calls, Exponential Height Fog's engine
    local shadows.

## 2026-11-26: phase 3 game-side side effects (snap1-sidefx; director accepted)

33. **CS produces the side effects in native and patches the engine's own write out.** `Snapshot/SideEffects.cpp` runs
    on the game thread around the render half (`AfterCapture`, then the render half 0..N times, then `AfterRenderHalf`).
    Each engine patch checks the original bytes and is fatal on a mismatch. Guest installs nothing.
34. **S1 and S4 happen after the render half until phase 7** (refines 9 and 14): the render half still reads the live
    scene graph in phases 0-6, so stage events 5-9 and the render-unsafe clear wait for it. Phase 7 moves both to right
    after the capture. The cost was not measured uncapped yet.
35. **S2:** `gFrameCounter` moves once per game update (CS increments it; Renderer::End's increment is removed). Render
    code that meant "once per rendered frame" keys on the render frame, not a snapshot copy of the counter.
36. **S5:** CS counts the 20 fade-enable updates after a teleport itself, on world snapshots only.
37. **S6:** the actor pre-cull is the `org::cpu` SIMD sphere cull against the snapshot camera's frustum, on world snapshots
    only; it writes `kNotVisible`, bit 12 and Actor +0x274 (SE) / +0x27C (AE). The engine culler runs only its
    initialising call, and CS does the frustum setup the culler used to do (CS's own capture reads it). Parity: 5,009
    verdicts, 0 differences. The occluder test is not repeated (a root in view counts as not occluded). A sphere exactly on
    a plane is kept, where the engine culled it.
38. **S17:** queued decals go straight from state 3 to state 5 (placed) and the pending array is cleared.
39. **S7/S8 fades** step once per game update a snapshot stands for (0 on a repeated render); guest is unchanged.
40. **The stealth sun term needs no producer:** `ImageSpaceManager+0xE0` (sunlightScale) is written game-side in
    Main::Update. S12/S13 (light membership from game data) and S7/S8 for roots DCLF does not stand in for are still to
    build; designs are in `snap1-sidefx.md`.

## 2026-11-26: phase 2 frame camera (snap2-camera; director accepted)

41. **The frame camera (snap2-camera):** the capture stores SetCameraData's unjittered matrices per view
    (`CameraView::view/proj/viewProj`). Native builds the engine's per-frame block (b12) itself once per render frame
    (`Snapshot::FrameCamera`): `Main()` jittered for the world passes, `Post()` unjittered for the sun query and the post chain,
    with ratios of 1 once the frame is at full resolution. The previous camera is the one this render side drew last. Guest and
    D3D11 keep `frameBufferCached`. SharedConstants' Start, PreDepth and Ui segments keep the engine's block until those views get
    snapshot cameras.
42. **Render-owned jitter (snap2-camera):** native never writes `projectionPosScale` or the jitter index into
    `BSGraphics::State`; game-side picking and culling see an unjittered projection. Guest keeps today's writes.
43. **Drawn previous transforms (snap2-camera):** in native a DCLF row's previous world is the world this render
    side last drew for the same geometry in that slot (LOD and first person excepted); sky and water take the previous posAdjust
    from the frame camera. Skinned bone palettes still use the engine's previous update (open).

## 2026-11-26: phase 3 lights (snap3-lights; director accepted)

44. **Stealth light level from CS's light membership** (S12/S13, decision 10 built): in native, `CalculateLightValue`
    (SE 38900 / AE 39946) sums over the membership `ProcessQueuedLights` would leave (active and shadow lists with the
    queued adds and removes applied, and the orphan sweep), read under `lightQueueLock`, rebuilt at every call with no
    cache. The engine's own luminance function and, for shadow lights, its light pick (with its line-of-sight raycasts)
    still do the per-light work, so occlusion still counts. The engine's own mask loop has its picks thunked to "true"
    because its result is unused. Parity: 0 differences in player sums and in 5,400 membership checks, drop mode
    included.
45. **NPC light sums** use the active lights whose radius reaches the NPC's skin bound, without a portal test: a light in
    another room within range counts. Shadow lights are left out, as in the engine's geometry light lists. Parity showed
    no difference in the scenes run.
46. **S7 for roots DCLF has no verdict for** covers the attached cells' animated references, frustum-tested with the
    shared S6 SIMD cull, written after the render half. It is frustum-only (no portal or occluder test), the same trade as
    decision 37: an object the engine's portal cull hid now counts as visible (about 3.7k of 23k compared roots), never
    the reverse.
47. **The shadow light bookkeeping has no game-side readers** (Ghidra xrefs: free mask, `shadowLightsAccum`, camera data),
    so it needs no producer and goes away with the engine's shadow code.
48. **Shadow caster selection (AE 107132) moves with the scene-lists port**, not on its own: it also sets up the sun
    cascades, runs the main list-accumulation jobs and picks the local lights. S8 fades for the decision 46 roots go with
    it.

## 2026-11-26: phase 2 counters and cadence (snap2-cadence; director accepted)

49. **Render counters and game time are separate.** `FrameClock` and `frameCount` are render counters. `State::Timer()` is
    the snapshot's game time (`State::timer` is gone) and `State::Reset` only ends the render frame. World state steps by
    `Snapshot::GameStep()` (LOD blend ring, skin wetness; Dynamic Cubemaps uses game time); auto exposure adapts by render
    delta. DCLF's `SceneStep` stays a render-frame identity (its uses are same-frame checks); its scene-pump watchdog is
    time-based (30 s without a scene pass).
50. **`Snapshot::HistoryBreak()`** is true on the first render after a cut, teleport or load, merged over replaced
    snapshots, and resets histories (TAA and upscalers, water SSR, scattering, DoF, lens, SSGI, clouds). Native only, so
    guest's pictures at cuts don't change.
51. **The test harness counts game frames.** Steps and milestones count game updates (world-ready needs 30), steps run at
    the update's first Present (running them around the render half let a `coc` crash the engine's cull jobs), shots name
    the snapshot they rendered. Phase 2's proof is `tools/cs-test/cadence.py` with `configs/cadence-still.toml`: cadence
    shots pass at most twice the noise floor between two normal runs, or the floor plus 1.5.
52. **Menu flags stay a render-side read until phase 5**, since the main menu publishes no snapshots. The PCL simulation
    marker waits for phase 7.
53. **Known test-mode gap:** repeat mode with a second `coc` can crash in the engine's list cull, because the repeated
    render half reuses scene lists over unloaded cells; the load guard narrows it but is racy. It goes away when phase 3
    stops running the engine's culls.

## 2026-11-26: phase 5 ImageSpace, stage 1 (snap5-imagespace; director accepted)

54. **The post chain's game inputs are one block** (`BlockId::ImageSpace`): blended ImageSpace data, HDR/TAA/adaptation
    settings, active slots, slot inputs, SSAO and SSR settings, the sun. One set of reader functions serves both producers:
    native in the capture, guest at its old hooks. Native's frame description reads the same block. Parity: 0
    differences on every switched field over 3,037 frames. A native world frame without a snapshot main camera is fatal.
55. **The adaptation reset is a game-side count:** Sky::Update's reset flag is taken on the game thread as a count, and the
    first native HDR effect after the count moves resets, so repeated and dropped snapshots behave.
56. **Values the render half writes stay render reads until phase 3** (extends 25 and 32): refraction's and VL's activity
    and colour, depth of field steps and camera, the full-screen blur's camera test, the water blend's camera and
    posAdjust, portal fog, `saoReflections`.
57. **The engine-render detector does not count CS's own calls through an engine call site** (`EngineZones::CallTarget`).
58. **The vanilla depth of field's `IsActive` includes Post Processing's skip flag** (CS state) and is captured on the game
    thread.
59. **Detector runs are shot references again** (fixed by snap0-detfix): the dark shots came from two call sites of AE
    107221 whose seventh argument the old C++ thunk dropped. Each engine call site now jumps to a machine-code stub that
    counts and jumps on to the original target, so any signature is safe to list. Tracy zones at the sites come only with
    `CS_ENGINE_ZONES=1` in Tracy builds; their return-address swap is untested with Tracy connected.

## 2026-11-26: phase 4 finished in-frame (snap4-ui2; director accepted)

60. **Native owns every GRendererD3D1x slot except the destructor** (shutdown only, still counted). GFx textures and render
    targets are CS objects in the D3D1x field layout (vtables copied from the D3D1x ones); creation, updates and the
    render-target stack are CS ports. GFx base-class functions (change and event handlers, user data,
    MakeViewAndPersp3D) stay GFx's: they are GFx core, not the renderer. Textures go through the engine's device handles
    (CS's D3D11 layer). The census reads "the game's renderer was called for nothing" in native.
61. **Lifetime by reference:** streams hold references to the views they draw and uploads to their textures, so a texture
    GFx releases stays valid for any snapshot that names it. These are the per-snapshot references phase 6's retire queue
    takes over.
62. **Each UI stream carries its start state** (`StreamHeader`, decision 19 built): the replay depends on no earlier
    stream. Texgen rows start at zero per stream. Uploads are kept out of the replayable commands: they are queued per
    stream and applied once, in call order, before that stream's draws; a stream never replayed still has its uploads
    applied before the next.
63. **`FrameSnapshot::ui` is written once, at the end of the update's first DrawInterface** (until phase 7). Repeated
    renders replay it.
64. **DrawInterface counts as a producer, not a render call, once CS owns the renderer** (decision 16 built;
    `Role::Producer` in the engine-render detector, refreshed per frame for the call-site stubs).
65. **Loading-screen UI snapshots wait for phase 5:** they need a publish from a second producer (the serving thread),
    adoption there, and an id rule for snapshots that are not game updates. The serving thread already makes no game
    renderer call. Filters, 3D draws and GFx render targets were never observed in a run, so their parity is unproven.

## 2026-11-26: phase 3 shadow casters (snap3-scene milestone 1; director accepted)

66. **Native shadow caster selection:** in native, `SelectCasters` replaces the body of
    `CalculateAndDrawShadowCasterLights` (AE 107132) and CS's `RenderShadowMaps` the body of 107133. CS ports the lights'
    camera updates (sun cascades with smoothing and hull fit, spot, paraboloid and focus lights), the scissor, the
    lens-flare queue, light release and Accumulate's bookkeeping, and writes them into the engine's shadow-light objects,
    as ShadowMapsNative already does (decision 47 holds). Phase 6/7 moves them to render-owned memory. Parity: spot and
    point cameras identical.
67. **No cull, registration, attach walk or engine Render for shadow lights in native.** A light DCLF can't draw casts no
    shadow that frame; every light goes through ShadowMapsNative.
68. **Object creation stays engine calls:** allocation, constructors and the lights' own camera transform updates are not
    rendering.
69. **The sun port's cascade 1 is 88 units wider at its right edge** than the engine's; unexplained in the disassembly,
    accepted because it covers more, so no caster is lost.
70. **The main camera's list accumulation and registration jobs are still the engine's** (milestone 2, the scene lists).
    Native still builds sky and wading-water draws from engine-registered passes and submits CS stages at the
    accumulators' call sites; both must come from game data before the main cull stops. S8 for the decision 46 roots and
    the decision 53 test-mode crash wait for it. Engine call sites that CS hooks keep counting until CS drives Main::Draw
    itself (phase 7).

## 2026-11-26: phase 5 frame kinds (snap5-kinds; director accepted)

71. **Every render frame adopts a snapshot.** Frames with no game update (the loading screen on the serving thread, a Bink
    tick, a main-thread frame outside Main::Update such as the TES cell-change path AE 13316) publish a frame-only
    snapshot at `Renderer::Begin`: the same id with the next `sub`, the last snapshot's world data (blocks, cameras, scene,
    game time) and their own kind, menus, load epoch, events (`gameUpdates` 0) and UI stream. A new game frame still means a
    new id. The frame kind is the adopted snapshot's; `DecideKind` only maps it. Movie snapshots now exist (replaces part
    of 17).
72. **A main-thread frame's kind follows Main's own rule** (the freeze test, then player 3D); Loading is only the serving
    thread's kind. Side effects and the adaptation reset therefore run on world frames under a held loading menu, as the
    engine did. The freeze test is asked only on the main thread.
73. **Two producers never overlap:** frame-only publishes run inside `Renderer::Lock`, and the serving thread renders only
    while the main thread is in the load coordinator. An overlap is fatal (`PublishClaim`), not waited on.
74. **Menu flags come from the adopted snapshot** (`State::AdoptMenus`; replaces 52). In guest, kind and menus are taken at
    the capture.
75. **The load hold counts game snapshots and load epochs:** the first render of a game snapshot from the hold's load epoch,
    plus `gameUpdates`, not render frames. VR publishes a frame-only snapshot at every Begin (untested).

## 2026-11-26: phase 5 ImageSpace rest and screenshots (snap5-isrest; director accepted)

76. **The TAA reset is a game-side count** (`taaResets` in the ImageSpace block): only the loading menu sets the engine's
    flag, on open and close; the first native world render after the count moves resets histories through
    `State::ShouldResetHistory`. `HistoryBreak` alone missed closes that land a few frames after the load. Guest unchanged.
77. **The vanilla screenshot is a snapshot event** (15 built): the capture takes the PrintScreen request before
    Main::DrawFrame, runs the engine's screenshot function on the game thread (file name, HUD message, index, INI save) with
    its one render call redirected to record the name, and the render side saves the frame under the vanilla name in the
    Screenshot feature's format (PNG/AVIF/BMP, not the engine's). One hook covers PrintScreen, capture mode and Papyrus
    `TakeScreenshot`. PrintScreen and the capture toggle in one frame are both handled that frame.
78. **The save screenshot is a request count with a report back** (S15): the render side copies the frame and reports the
    count; the next capture completes the request on the game thread, so a save is written one game update later than
    vanilla.
79. **No-raster ImageSpace steps need no port** (ISMap and ISNoise draw nothing). The image-based lens flare port (about
    30 steps including `ISDownsampleCS`) is deferred: CS forces IBLF off unless the console turns it on.
80. **Known, older than this work:** `screenshot-clean` loses the device after its window-resize step (base build too);
    guest PrintScreen hits a fatal "ISCopy rt0->rt76 has no CS pass"; the save pump writes only the first of two saves in a
    config, in both modes.

## 2026-11-26: phase 7 preparation (snap7-prep; director accepted)

81. **ImGui input arrives only through the queue.** The game side reads UI state that the ImGui frame publishes at its end
    (`Menu::PublishInputState`: input swallowed, editor camera flying, settings window drawn); the UI's writes into game
    state (vanity-camera INI, `ClearInputState` after a focus change) run at the input poll (`Menu::UpdateGameSide`).
82. **Game-side code reads settings as adopted, never live.** GrassCollision's capture is converted; the plain fields read
    on the game thread (Sky Sync's moon settings and hook fields, Cinematic Camera, DoF) and the CS Editor's ~60 direct
    engine writes from ImGui are listed in `snap7-prep.md` for phase 7.
83. **A window resize is a snapshot event** (`Events::windowSize`, newest wins on merge), applied at the render frame's start
    (native). A resize arriving between the capture and Begin waits one game update.
84. **The update-rate cap** is the setting `State::updateRateCap` (Advanced "Update Rate Cap", default 60, 0 uncapped),
    applied by `Snapshot::PaceGameUpdate()` after the render half, and active only under the test switch
    `CS_UPDATE_RATE_CAP=1` until phase 7, so default pacing is unchanged today. The switch goes away in phase 7, when the cap
    becomes the game thread's pacing.
85. **PCL ids:** render markers use the render frame index; simulation markers use the render frame that first renders the
    snapshot. SimulationStart fires once per game update, SimulationEnd once per snapshot. Open for phase 7: once decoupled,
    the render thread learns which frame first renders a snapshot only at adoption; needs a frame-generation run on the
    split build. Win32 `SetCursor` from a non-window thread is left for phase 7.
86. **The phase 7 plan** is the eight-item list in `snap7-prep.md`: thread creation and ownership, Present as
    publish-and-wait, revision adoption, ImGui, settings, resize, PCL, harness.

## 2026-11-26: phase 3 scene lists, milestone 2 (snap3-lists; director accepted)

87. **Native's main sky comes from the sky root:** the engine's main-camera sky cull registers every sky object that isn't
    hidden, with no bound test; native builds the main sky batch and cloud layers from the sky root with the snapshot's
    main camera, sharing the reflection faces' cull and draw loop. The engine's still-registered cloud layers are detached
    at the group 13 call. Parity: 0 of 60 batches differed.
88. **Native's main water batches come from the tracked water shapes** the water epochs don't draw this frame (the wading
    mesh, unclaimed shapes), under the world root and in the frustum, with passes from the water port. The water census map
    now serves drawing as well as the report. Untracked water is missing until the walk tracks it, seen only inside load
    holds.
89. **The main registration jobs and the Z-prepass groups' prepare do not run in native;** the accumulators stay empty and
    RenderWorld's batch calls still fire CS's stage points. The engine's list culls (BuildSceneLists, the accumulation
    jobs, FirstPersonCulling) still run: they call OnVisible for every entry DCLF's PrimaryCull rejects (switch, billboard
    and ordered nodes, particle systems) and step the fades of mixed and not-yet-admitted entries. Those need native
    producers before the culls stop (milestone 3), then S8.
90. **The sky root and water shapes are read on the render thread** for now, as the reflection faces already did; phase 6/7
    moves them into the snapshot. CS-driven stage points need Main::RenderWorld replaced in native (milestone 3).

## 2026-11-26: bug fixes (snap5-bugs; director accepted)

91. **Guest screenshots take native's route** (a deliberate guest behaviour change, to fix a fatal "ISCopy rt0->rt76 has no
    CS pass"): guest already runs the snapshot capture before DrawFrame, so PrintScreen, capture mode and Papyrus
    `TakeScreenshot` go to the Screenshot feature in both graph modes and are saved in its format. The save-screenshot
    handshake stays native only.
92. **The "second save dropped" was a test-setup problem:** a hostile guard opened the Health Low tutorial, which pauses the
    game, and `Save_Impl` refuses saves while paused. Configs with hostile NPCs start with `tgm` (the standing rule);
    `window-resize` and `screenshot-clean` still lack it.
93. **Resize fixes in the ImageSpace step groups:** step render areas follow the size the next revision brings
    (`EngineTargetShapes`), kept SAO/TAA/bloom textures follow it too, reused step builds re-import the engine's own
    targets, and the start steps follow the display size. Since engine targets live in shared placed memory, a stale
    render area corrupts neighbouring resources, so these are correctness fixes, not cosmetics.
94. **Open:** an intermittent GPU hang in `cs.dclf.main-opaque` (seen again in the merge validation, 3 of 10 resize runs so far) in the ~250 ms after a resize while DCLF still draws its
    old-size scene (2 of 9 resize runs); ORG records a stage's old build against new target versions until the new build
    arrives (recordings dropped, runs pass); FSR via Streamline destroys an image view still in use when it remakes its
    context on resize.

## 2026-11-26: phase 3 list culls stopped, milestone 3 (snap3-culls; director accepted)

95. **Every value game code read from the main list culls has a native producer:** `kAccumulated` and fades of DCLF-listed
    roots (including mixed, not-yet-admitted entries and actors) come from DCLF; animated roots DCLF does not list get
    `kAccumulated` from S7; the portal map comes from DCLF's RoomVisibility. Everything else the culls did is render-only
    and stops (billboards, switches, ordered nodes, decal nodes, multibound caches, particle appends, light receivers, the
    first-person cull).
96. **S8 fades** (`SideEffects::StepFade`) step once per game update, rendered or skipped, for S7's in-view roots that DCLF
    doesn't write: the leaf/tree LOD step, BSFadeNode::OnVisible's fade part (type 6 ported, otherwise the engine's own CPU
    fade function SE 98849 / AE 105486, called on the game thread as AE 19384 does; decision 8) and the +0x13C stamp.
    Parity: 8,746 roots, 0 differences. Fade roots that are neither DCLF-listed nor animated references are no longer
    stepped: no game code reads their fade.
97. **Native skips the main list culls inside Main::Draw** (BuildSceneLists' queue, Begin and Finish, FirstPersonCulling, the
    list-clear jobs; bytes checked, mismatch fatal), and `SelectCasters` queues no list accumulation jobs. The engine function
    after the full-frustum cull (it sets culling globals) still runs. Mixed entries are stood in like whole ones. The
    decision 53 test-mode crash is gone.
98. **Main::RenderWorld is next** (about 28 of the 63 engine render calls per native world frame): CS drives its stage
    points from its own frame. A native screen-blood pass must come first (the last `BSCullingProcess::Process` is the
    screen splatter's cull inside RenderWorld), or blood disappears.

## 2026-11-26: phase 6 lifetimes, part 1 (snap6-life; director accepted)

99. **The retire queue has two lanes** (`Snapshot/Retire.{h,cpp}`). The engine lane is drained on the main thread at the
    capture, because the engine runs an object's destructor on whichever thread drops the last reference and those
    destructors touch engine state unlocked; it never drains inside the render half. The render lane (UI streams, upload
    textures; D3D11 handles release on any thread) is drained by the render side at adoption. Every entry waits until the
    GPU finished the render frame it names (graph mode), CPU-only entries included, so part 2 uses the same rule. Adopting
    a new snapshot retires the one rendered last; a snapshot never adopted retires at once.
100. **Engine objects a snapshot names are held keys** (`Snapshot::EngineRef`): a reference that is never dereferenced;
     making, copying or releasing one off the main thread is fatal. Outside DCLF no published snapshot dereferences a bare
     engine pointer at record time; the cloud layer and Secunda keys now hold references so a reused address can't match a
     different object. The player's cell is keyed by form id.
101. **Snapshot holders are never destroyed,** so nothing releases engine objects while the process exits.
102. **No in-place engine write outside DCLF reaches snapshot data:** GFx texture writes are versioned by stream order and a
     re-initialised GFx texture keeps its old version by reference.
103. **Part 2 (DCLF) folds in as designed in `snap6-life.md`:** `EngineReleases` moves into the engine lane, held detaches
     are pushed at the capture, `EngineReadWindow` opens on the main thread after the publish and closes at the start of
     the next update (the render thread never takes a lease), reported writes create a new version by keeping the old
     object in the publications that name it.

## 2026-11-26: phase 3 screen blood (snap3-world; director accepted)

104. **Native screen blood from game data** (`BlockId::ScreenBlood`): the native capture runs RenderWorld's light flare setup
     (SE 100269 / AE 106979, pure arithmetic whose outputs only the blood shader reads; decision 8) on the game thread and
     copies its outputs and ScreenSplatter::Update's globals into the block. The render side builds the draws from
     ScreenSplatter's root and camera at Main::Draw's call of RenderScreenSplatter, into `cs.blood-splatter`; RenderWorld's
     splatter cull and submit do nothing in native. Parity: 4,488 draws matched; only the order inside one technique
     differs (ScreenSplatter's child order; both blends are order-independent). The native viewport is the display size.
     Native drew no screen blood before this (its flares were refused); guest still draws none (open).
105. **The blood geometry, its property and ScreenSplatter's camera are read on the render thread** for now, like decision
     90's sky root and water shapes.
106. **The resize hang (94) needs Light Limit Fix and is not FSR:** `window-resize-stress` (six resizes) reproduces it
     within two cycles with FSR or TAA, and passes twelve resizes with LLF off. Both observed hangs follow the revision that
     adopts LLF's resized grid buffers. Leading hypothesis: a light loop reads `lightGrid` through a stale bindless index in
     an un-rewritten latch. The loop count is not clamped, which would hide the cause.
107. **Main::RenderWorld's replacement needs each CS point inside it fed from CS's frame** (the call-order inventory is in
     `snap3-world.md`): most points read engine state RenderWorld's own calls set just before them (shadow state targets,
     the accumulator, SetCameraData's camera, global 415071).

## 2026-11-26: phase 3 RenderWorld driven by CS (snap3-rworld; director accepted)

108. **Guest screen blood takes native's route** (a deliberate guest change, like 91): guest's capture fills the ScreenBlood
     block and the draws are built from ScreenSplatter's root at the same anchor, so guest's draw order is unchanged; the
     latched blood family is deleted. In guest, RenderWorld still runs the flare setup, which yields the values the capture
     already took. The `screen-blood` config raises health at world-ready and requires the blood client on the graph.
109. **CS drives Main::RenderWorld in native** (refines 98): the engine's function is not entered; CS's driver
     (`RenderGraph/Engine/Native/RenderWorld.cpp`) repeats its steps in order. RenderSSAO, the snow pass or kMAIN copy and
     the composite go through `ImageSpace::RenderWorldImageSpace`, the composite flag from call order instead of global
     415071. Not run: the flare setup (in the block), the splatter cull and submit, the blur test. Still engine functions CS
     calls: StartAccumulating (with the pre-resolve's CS points), the post-resolve, the sun's update and submit query,
     ClearItemsList and the first-person end; the pre/post-resolve points are next, then those calls go. The TLS +0x768 tag
     RenderWorld sets is not written (no rendering effect found).
110. **The full-screen blur's camera test is kept by the native post chain** once per render from the snapshot's main
     camera, its gate captured in the ImageSpace block.

## 2026-11-26: the resize GPU hang (snap3-llfhang; director accepted)

111. **The resize hang (94, 106) was a light-grid layout mismatch, now fixed:** on the frame that adopts new LightGrid and
     LightIndexList versions, the readers (DCLF's colour pass and the others) took the grid size from LLF's feature data
     block, packed in EarlyPrepasses before LLF's Prepass refreshed `clusterSize`, so they indexed the new grid with the old
     size and read entries the cull never wrote. `LightLimitFix::GetCommonBufferData` now packs `AdoptedClusterGrid`: the
     cull and every reader use one grid from the frame's start (guest too; it differs from before only on a revision's
     first frame). The stale-bindless-index hypothesis was wrong. The light loop count stays unclamped.
112. **Open: native draw families latch the engine's live viewport** (`Family::LatchViewport`,
     `RendererShadowState::viewPort`). The engine takes a new window size at once while the frame still draws into the
     adopted targets; with TAA (render size equal to display size) growing the window overruns and loses the device in
     native Vulkan. This is engine-bound state read at record time: the viewport must come from the revision the fragment is
     recorded against (the snapshot's display/render size), not the engine. Blood splatter latches it too.

## 2026-11-26: phase 3 resolve points and the sun query (snap3-resolve; director accepted)

113. **Native's sun occlusion query is CS's:** the native RenderWorld driver draws the sun's occlusion pass into a CS-owned
     query slot (`OcclusionQueries::kSunSlot`) tagged with the snapshot id; a game-side capture (`Sky/SunQuery.cpp`) ports
     `Sun::UpdateOcclusionQueries`, takes the answer without waiting, writes the accumulator's query results and captures
     `BlockId::SunQuery` (answers arrive about 1.9 snapshots after the draw). The engine's query functions are not called in
     native. The sun query geometry is read on the render thread (decision 105's rule). The glare value is unverified: no
     test scene has the sun in view.
114. **The main accumulator's end calls (ClearItemsList, RenderFirstPersonView_End) are not made in native:** its lists were
     empty at both ends of the world render over 1,800+ renders.
115. **RenderWorld's points read CS's frame (`WorldPass`)** for targets, depth target and render modes (the engine's resolve
     code uses fixed values, so they are not captured per frame); sky batch, water mask and surface, sun draw and
     StartDeferred's forward targets are converted with 0 parity differences.
116. **Not done, and what it needs:** StartAccumulating and the post-resolve are still called. Replacing them needs CS
     producers for the perFrame/camera constants (SetCameraData, AE 0x140e45680), the render-state flush and the clears it
     triggers, the pre-resolve's LOD near-plane camera tweak, and the render state RenderPostProcess still reads.
     Remaining engine-state readers: Forward's frame params z (engine 1, FrameCamera 0), DCLF's `CaptureBindings`, viewport
     and depth range in `Frame::Read` (with decision 112), the water capture's engine globals, the ImageSpace copy step's
     rows. Copying the engine bodies would still call the same engine functions, so that was not done.

## 2026-11-26: native engine-bound state (snap3-engstate; director accepted)

117. **Native viewports come from CS's frame** (fixes 112): world draws use Renderer::UpdateViewPort's rule (AE 0x140e441c0)
     applied to the adopted revision's `EngineTargetShapes` at the render frame's ratios (`Family::FrameViewport`,
     `FrameCamera::ViewportRatios`): sky, sun, water, the shadow mask (and its texel scale), precipitation. DCLF's main
     shapes take their size from the revision their recordings name (`Revision::FragmentVersions` carries its variables).
     Menu scenes, decal tests and reflection faces keep the engine's viewport for now. `window-resize-stress-taa` passes.
118. **Forward's FrameParams.z is 1 in both modes:** the post-resolve writes the per-frame block with flag 4 before both
     blended draws; FrameCamera's 0 is right only for the deferred part.
119. **The LOD depth shift is a game-side block** (`BlockId::RenderWorld`, giving `WorldPass::DepthRange`): the water points
     and DCLF's main pass are inside the shifted window, the sky and sun outside; the Z-prepass keeps the main pass's range.
120. **Native DCLF's capture reads no bound constant buffer:** the eye, previous eye (the last drawn camera) and cull camera
     come from the frame camera, viewport size from the revision, depth range from WorldPass. Its bound views (CS features'
     own textures) and targets remain read. About 11 bound-state reads per native world frame removed.
121. **Carried over from 116:** CS still calls StartAccumulating and the post-resolve; the full call order of AE 106583 and
     106584 with each CS point and what it needs is in `snap3-engstate.md`. Also left: the water capture's engine globals
     and the ImageSpace copy step's rows.

## 2026-11-26: native RenderWorld without the resolve functions (snap3-accum; director accepted)

122. **Native's RenderWorld calls no resolve function** (refines 109, 116, 121): CS runs each point of StartAccumulating
     (AE 106583) and the post-resolve (AE 106584) in the engine's order. Their clears (the mask's stencil, the TAA mask,
     kMAIN_ONLY_ALPHA) and the kMAIN copy go through skeleton calls (`ClearDepth`, `ClearColour`, `CopyMain`).
     `LeaveResolveState` writes the shadow state they leave, for the code after RenderWorld. Every reader of what they
     set reads CS's frame. Engine render calls per native world frame: quick 56 -> 33, interior 38 -> 20, tour 39 -> 20.
123. **The depth shift window is CS state:** `WorldPass::ShiftWindow` and `CameraPlanes` compute the shifted planes from
     the RenderWorld block (which gains the scene graph's near and far and the shift scale). The engine camera is not
     modified. The far distance is one snapshot late at a cell change (accepted).
124. **Engine state CS still writes, until RenderPostProcess and the first-person view are CS's:** the end shadow state
     (`LeaveResolveState`), TAA's form, the render mode (411475) and the reflections' camera globals. The accumulator's
     camera is not nulled and the first-person node is not hidden.
125. **`RenderSnowSSS` stays an engine call** (improved snow only; no test scene reaches it). It is the only direct
     engine render call left in RenderWorld's scope.
126. **The water capture's globals and the snow copy come from CS:** planes, eye, render size and raw water from the
     frame; the snow copy is a native `ISCopySubRegionCS` step. `WaterDraw.cpp`'s `SurfaceVariant` reads `RawWater`
     (reading the engine global drew the river black once the post-resolve stopped).
127. **What remains in a native world frame** (detector, tour, about 20 calls): the frame skeleton (DrawFrame,
     RenderScene, RenderPlayerView and their CS-hooked children, phase 7 per decision 70); RenderDepth's two
     StartAccumulating calls and the first-person end; RenderShadowMasks; VolumetricLighting::Render; RenderWaterEffects
     (TESWaterSystem::Update, its reflections update and RenderDisplacement); RenderPostProcess; FaceGen::UpdatePending
     and JobListManager::FrameJobs. Menu scenes and the loading frames' cube faces are phase 5.

## 2026-11-26: face tint bakes and the frame skeleton inventory (snap3-facegen; director accepted)

128. **S18 fate, face tint bakes:** the capture drains the engine's facegen tint queue under the engine's lock
     (`src/Snapshot/FaceTint.cpp`, `BlockId::FaceTint`), turns each job into a bake (mask references, ISAlphaBlend rows,
     the head, a new texture created on the game thread) and frees the job as the engine does. The render side draws one
     bake per render frame through the face tint ImageSpace client and copies it into the bake's texture the frame after.
     A later capture hands the texture to the head and releases the old one. Bakes are keyed by serial, so repeated
     snapshots draw nothing new and dropped ones lose nothing. A head keeps its old texture 2-3 updates longer than in
     vanilla (accepted).
129. **Both FaceGen::UpdatePending calls are off in native** (DrawFrame and the loading loop, AE 39039), patched with a
     byte check that is fatal on mismatch. Guest is unchanged.
130. **JobListManager::FrameJobs is bookkeeping** (it reads the serving thread's flag to decide a job wait): the detector
     counts it as a helper. Native tour: 20.0 -> 18.6 engine render calls per world frame.
131. **The frame skeleton inventory for phase 7** (every call in DrawFrame, RenderScene and RenderPlayerView, its kind
     and its phase 7 fate) is in `snap3-facegen.md`. No dead calls removed yet (AE 107018 is empty, AE 76557 resets list
     processes that no longer run).
132. **Open: purple noise on the player's face in native**, present before snap3-facegen (the old engine path shows it
     too). Vanilla NPCs use pre-built tint textures and are not affected by the bake path.

## 2026-11-26: native RenderPostProcess and Volumetric Lighting (snap3-post; director accepted)

133. **Native's RenderPostProcess body never runs** (AE 107148): `NativePost::RunNativeBody` runs its points in the
     engine's order (VL render, read-back, VL apply and blur, the engine's lens flare gather, the composites, the
     end-of-frame effects) with no flush and no target, depth-of-field plane, TLS tag or camera port writes. It still
     writes the current camera (414580) for native readers. Guest keeps the engine body.
134. **Volumetric Lighting: the render's CPU work is ported, both paths kept.** Making the CS feature the only path
     would remove nothing (its ORG path uses the same engine CPU work). Game side: activity, descriptor, sun direction
     and diffuse, the no-temporal request (a count), the noise scroll (once per game update, CS's RNG). Render side:
     `GenerateRows` from the snapshot camera and the sun light's cascades and splits; CS keeps its own VL counter. Main
     Draw's VL block (+0x2F1..+0x33A, byte-checked) is jumped over in native. Observe: 0 differences over 600 renders
     except one frame where weather arrives one game update late (accepted, like 123).
135. **Decision 124 trimmed:** the render mode (411475) is no longer written (only the engine's RenderSSAO and effect
     setup read it); RenderWorld no longer writes the reflections' camera (RenderScene writes the same value and the
     game side reads it through the radial blur modifier, AE 107753); TAA's form is CS state (`WorldPass::TaaForm`).
     `LeaveResolveState` stays until the first-person view is CS's (the engine's RenderFirstPersonView still flushes).
136. **The RenderPostProcess detector row is removed** like RenderWorld's (CS drives it); the sites inside it count, all
     0 in native. Native interior 20 -> 18, post-effects 23 -> 21 engine render calls per world frame.
137. **Left:** the lens flare gather (AE 106988) is still an engine call; the current camera's native readers should
     read the frame camera; SE and the VL-off path are unrun.

## 2026-11-26: DCLF on the retire queue (snap6-dclf, phase 6 part 2; director accepted)

138. **DCLF's engine releases go through the retire queue's engine lane:** `EngineReleases::Push`, `PushOwner` and
     `PushRetired` adapt to `Retire::AfterThisFrame(Lane::Engine, ...)`. An entry waits for the newest render frame begun
     when it was pushed; a retired batch advances `releasedThrough` only when it is let go, so `Alive()` is exact. No DCLF
     engine reference is dropped at Present. LocalLightCull's retired filters and PrimaryCull's list graveyard use the
     lane too.
139. **The engine lane drains at the frame-job wait after Main::DrawFrame** (refines 99), not at the capture: the capture
     runs beside the update's frame jobs (cell animations, Havok), and a release there corrupted the cell animation list
     (an endless loop; cadence-drop-cells hung). `Retire::LetGo` always goes through the lane. This is also the likely
     cause of the one drop-cells hang seen after snap3-facegen (main thread in WaitForFrameJobs, 1 of 3 runs): face tint
     bakes hold engine references that retire through the lane.
140. **The engine-read window is game-side:** it opens after the capture and side effects in the DrawFrame hook and
     closes at the end of that call. Until phase 7 removes the render half, a hold bit (`kHeld`) keeps it held from each
     DrawFrame call and Present to the next BeginFrame, because the engine's render half still writes the scene graph
     (decals attach before Main::Draw; the next update's jobs start after Present). Main-thread leases are counted (0 in
     every run).
141. **Held detaches are pushed at the capture in both modes** (a detach and its re-attach happen within one call).
     `FrameSnapshot::scene` stays empty: DCLF's retirement chain holds references per publication; pairing the
     publication with the snapshot is phase 7. No new mechanism for in-place writes or frame copies (SWF pointer swaps
     are versioned by the material owner blocks; the constant mirror is copied into frame rows). Per-load VRAM growth
     unchanged (branch 259 MiB over two loads, base 292).

## 2026-11-26: native RenderDepth and RenderShadowMasks (snap3-depth; director accepted)

142. **Native's RenderDepth calls no engine function:** `RenderGraph/Engine/Native/RenderDepth.cpp`, called from DCLF's
     innermost `Main_RenderDepth` thunk (Terrain Blending's still wraps it), clears the main depth, runs DCLF's Z-prepass
     (`DrawcallLimitFix::DepthPassDrawn`, shared with guest), the first-person draw point, the copy into
     kPOST_ZPREPASS_COPY, and writes the state the engine leaves (`LeaveDepthState`). The depth accumulator offered 0
     passes in observe runs.
143. **First person in native is DCLF's alone:** RenderDepth's first-person block (cull, camera and node shift, submit)
     is not made; AE 107123 in RenderPlayerView already does the camera setup and node shift, and the block undid and
     redid it with the same values.
144. **Native's shadow masks are CS's:** a call-site thunk on RenderPlayerView +0x39C runs `ShadowMask::DrawWorldMasks`
     (skeleton clear, the snapshot's frustum, the frame camera's posAdjust, constant starting modes) and CS's port of
     ReturnShadowmaps, then writes the state the engine leaves and the current camera (414580). The focus targets'
     stencil marks are not drawn (their only reader, the mask shader's focus branch, is never taken). Terrain Blending's
     SetCameraData before the depth pass is skipped in native.
145. **A refused native world batch is cleared and logged once, not fatal** (once per load, the first world frame, for a
     light whose map has no target yet). Engine render calls per world frame: interior 20 -> 16, shadows-blend 24 -> 18.5,
     quick 33 -> 30.7. Left: the masks' settings globals and shadow lights are read at record time; the state CS writes
     for engine code after these functions goes once that code is CS's.

## 2026-11-26: menu scenes, first round (snap5-menus; director accepted, unfinished)

146. **Menu scene draws are computed by CS from the scene graph** (`Features/MenuViews/MenuScenesNative.cpp`): Lighting
     and static Effect descriptors, every written constant, textures and samplers match the engine's (observe, 0
     differences apart from the items below), built on DCLF's ports plus Light Limit Fix's light rows and Linear
     Lighting's upload hooks. `UI3DSceneManager::Render`'s detour calls `Scenes::Native::Render` for an owned scheme;
     none is owned yet (the stats menu's blended draw order does not match the engine's accumulator sort).
147. **A menu scene's update half stays on the game side as engine CPU calls** (light chain, light add, root and light
     update; decision 8). The texture-streaming mark around the engine's draw (AE 106451/106452) is not made.
148. **Menu scene frame values are the scene's own:** previous-frame rows (PreviousWorld, c16, c41) come from the scene's
     own last render (the engine used whatever camera was set last); depth range 0..1 (the engine's 0.999998 is stale
     from the world frame); write mode 1 into kMAIN and 12 into the back buffer. FrameBuffer c20-c23 differ by 1 ulp
     (CS inverts the projection in double).
149. **Director's rule for switched menu schemes:** a scheme is owned only when CS computes every draw in it; a draw CS
     cannot compute inside an owned scheme is fatal, not skipped (the agent's skip-and-log is only for observe builds).
150. **Detector role `MenuScene`:** the Lockpicking, MistMenu and Stats call sites count as render until CS owns the
     scheme, then as producer. MistMenu's UI3DSceneManager::Render is about 19 of the ~22 render calls per main-menu
     frame. Observe scaffolding stays behind the diagnostic `CS_MENU_SCENES_OBSERVE` for the next lead. Found on the
     way: DCLF's world material port does not apply Linear Lighting's specular colour conversion
     (`LightingMaterialUpload`, PS 25).

## 2026-11-26: native water effects on the game thread (snap3-water; director accepted)

151. **Native skips Main::RenderWaterEffects** (Main::Draw +0x16F, byte-checked; `Native/WaterEffects.cpp`). The capture
     runs its game half on world snapshots: the S20 early-out resets, `TESWaterSystem::Update` on the game thread
     (decision 8) and the S16 flow-map ring drain. Inside the update, the reflection face render goes to a CS recorder
     (its clear-colour calls NOPed), RenderDisplacement and the displacement effect are CS ports, and the water
     visibility cull (AE 32189) is a frustum test against the snapshot camera (it can mark more water visible, never
     less). The reflection update and displacement are detector producers (`Role::WaterProducer`, decision 64's rule).
152. **Recorded water work goes through a queue keyed by snapshot id**, drawn once at DCLF's frame start (decision 62's
     pattern): faces through `ReflectionFaces::DrawRecorded`, displacement steps and flow copies through
     `ImageSpace::StageNativeWater`; the displacement restart's clear is a native ClearSimulation step. With dropped
     snapshots only the newest update's displacement steps are drawn. A face DCLF cannot draw natively is not drawn (the
     engine's draws of it were dropped by native before too).
153. **SetupSunAndSky runs in the capture** before the main camera is taken; DCLF's hook at Main::Draw +0xD3 returns the
     cached result.
154. **Native precipitation occlusion maps make no engine call:** `DrawcallLimitFix::RenderMask` computes the occlusion
     projection; the engine's SetupMask cull, shadow-state save/restore and dynamic-resolution lock write are not made in
     native (Skylighting and Upscaling too). Engine render calls per world frame: tour 20.0 -> 16.9, river 21.9 -> 17.3,
     quick 33.1 -> 25.4 (before the depth and post merges).
155. **Left for phase 7:** `WaterPort::CaptureFrame` reads engine globals (including what the water update writes) at
     record time; the water normal textures (AE 32170) need versioning; `Precipitation::UpdateProjection` and
     Skylighting's live reads are record-time. SetupSunAndSky and RenderPrecipitation are CS points behind skeleton
     calls (decision 70). The water update now runs in the capture beside the frame jobs: snap3-jobhang checks its
     ordering with the drop-cells frame-job hang.

## 2026-11-26: the player's face noise (snap3-facenoise; director accepted)

156. **Closes 132:** the noise was DCLF drawing the head's first, empty tint texture (made by PrepareHeadPartForShaders
     with `CreateRenderTexture`, no contents). DCLF captures the face material's views when the head attaches; the bake
     then swapped a new texture into the head and released the old one (as UpdatePending does), which DCLF never sees.
     The native device does not zero a texture created without contents, so it showed leftover memory; DXVK zeroes it,
     so guest draws a zero tint instead (flat dark face).
157. **A native bake copies into the head's existing texture** (no new texture, no swap, no release); a head texture that
     does not match kPLAYER_FACEGEN_TINT is fatal. The render side zeroes a new bake's head texture first, so the frames
     before the copy draw zeros.
158. **Director's decisions on the open items:** (a) the native device zeroes every texture created without initial
     contents, like DXVK and D3D11 drivers, so no texture read before its first write shows leftover memory; (b) guest's
     player face is fixed too: DCLF refreshes a material's captured views when the engine swaps a texture under it (the
     face tint swap first). Both go to the next lead.
159. **Open regression:** since the snap5-menus or snap3-water merge, native's race menu (menu over world,
     `facegen.toml`) draws the world only in the top-left 1280x720 of a 1920x1080 frame, and darker. Not caught because
     the water validation did not run the facegen config; menu-over-world configs belong in every validation set from
     now on. snap3-quarter bisects and fixes it.

## 2026-11-26: Linear Lighting colours in DCLF rows (snap3-llspec; director accepted)

160. **Linear Lighting's upload hooks are ported where DCLF makes each value:** LL rewrote colours from sRGB to its
     working space in the engine's Setup functions' Unmap calls, which DCLF's rows never pass through (guest and native
     alike). A new LL material contributor (`Integrations/LinearLighting/`) writes Lighting PS 25 SpecularColor for
     non-PBR specular passes; the effect port converts BaseColor (record and per-frame patch, via
     `MaterialFrameVariable::workingColour`) except GrayscaleToColor and Blood; the shading and geometry samples convert
     EmitColor (with `emitColorMult`), Effect PropertyColor and DirLightColor (dropping the HDR multiplier for a Sky Sync
     sun, as LL does). Capture parity with LL on: 158,300 -> 3,900 mismatched draws of about 202,000; what is left is
     older (MTLandLODBlend flags, LOD rounding). Guest's picture changes to match the engine path.
161. **Left:** lit Effect light colours (PS 8-11) are unchecked (parity compares Lighting draws only); a runtime LL
     toggle reaches already-sampled shading rows only when their property changes; the capture parity diagnostic races
     the scene work thread in `Coordinator::FindObject`; MenuScenesNative's own conversions are now duplicates
     (snap5-menus2 removes them).

## 2026-11-26: the drop-cells hang (snap3-jobhang; director accepted)

162. **The drop-cells hang was cs-test's coc running inside a frame job, not a job-list fault:** the runner queued its
     console command through SKSE's task interface, which runs in frame job list 5 ("Main render end",
     Job_Post_process); `CenterOnCell_Impl` loads the cell right there, and `SetLoadingScreenActive` only switches the
     serving thread to the loading screen when it is idle, so a slow load showed no loading screen and tripped the 15 s
     watchdog. Face tint was not the cause (an earlier hang predates it); slow loads came from a busy machine.
163. **cs-test runs its commands' game work at MainTick, after the frame-job wait** (`Testing::InstallTaskTick`, test runs
     only; a failed install ends the run): console, cast, mouse, camera, draw, place, morph, move and turn. Non-test runs
     are unchanged. Six consecutive drop-cells passes.
164. **Open: CS's executor workers spin while idle:** in a slow-phase dump all 14 spun in tbb's `micro_queue::pop`
     (about 27 s of CPU each, mostly SwitchToThread). Idle workers must block, not spin; snap3-spin fixes it.

## 2026-11-26: texture zero-init and the guest face (snap3-texinit; director accepted)

165. **Closes 158a:** the native device zeroes every texture made without contents inside its existing creation
     submission (no extra submit or wait): depth and stencil clear, RTV clear, UAV clear, otherwise copies from one 4 MB
     zero upload buffer in row bands; the texture returns to its resting state in the same submission. `ZeroWrapped` and
     FaceTint's render-side head clear are gone. Startup cost: 256 textures (1.6 GB, nearly all clears) in about 0.4 s
     (Dev-Fast); GPU time not measured. Staging textures are still not zeroed.
166. **Closes 158b:** in guest, DCLF hooks FaceGen::UpdatePending (beside Upscaling's hook), reads the queued heads under
     the queue's lock, and afterwards a main-thread task recaptures the player's materials that name one of those heads
     (`NoteTexturesReplaced` -> `NoteWritten`). Found by walking the player's 3D (a tint job names only its head
     texture). NPC tint jobs (NPCs without FaceGen files) are not refreshed yet. Native installs no hook.

## 2026-11-26: the stats menu scene is native (snap5-menus2; director accepted)

167. **The stats menu (scheme 6) is CS's:** the blended list modelled as the engine builds it (hint-1 passes in cull order,
     the GetRenderPasses hint rule, a stable far-to-near merge sort by bound centre along camera column 0 less the radius
     with `sortByClosestPoint`, `BSOrderedNode` groups interleaved by depth); billboards turned by the engine's CPU
     rotation (SE 69681 / AE 71061) on the game side, as 147; a scene light reaches a geometry by bound distance (the
     engine's geometry light lists are empty for menu geometry); permutation words as Linear Lighting's hooks set them
     (RenderToUI, BaseTextureIsWorking, SourceAlphaBlend). Its site reads producer; shots match the engine-drawn native.
168. **Every menu scene takes the non-TAA branch:** CS's UI::Render hook turns the engine's TAA off, so no TAA mask fill or
     TAA UI form is needed.
169. **A menu draw whose program is still building is left out of that render** and logged once (as the engine draw
     families already do; the manifest prebuilds it next session). Any other draw CS cannot compute in an owned scheme is
     fatal (149). Left: MistMenu (smoke particles, shadow-light rule, loading model shadow maps and mask, menu HDR chain
     with RenderEndOfFrameEffects), inventory (membrane glows, skinned Effects, particles), lockpick, book (Scaleform
     page render target), journal, local map. Main menu frames: 20 engine render calls, unchanged.

## 2026-11-26: native's code after RenderWorld (snap3-fpv; director accepted)

170. **Native's post-RenderWorld path calls no engine function apart from the skeleton:** `Native::RenderFirstPersonView`
     runs only DCLF's first-person colour point (`FirstPerson::ColourDrawPoint`, shared with guest); the first-person
     accumulator render, its blended groups, depth-range and target writes, the first-person sun glare and the second
     sun query are not made; Main::ClearMasks is skipped. AE 107123/107124 (first-person root shift and back) stay: DCLF
     reads the camera 107123 builds (phase 7 skeleton).
171. **The leave-state writes are deleted** (`LeaveResolveState`, `LeaveDepthState`, `LeaveMaskState`; RenderWorld's
     414748/9 writes): an observe run showed no engine reader left in native.
172. **The current camera (414580) is written only on the game side**, as the world camera in
     `SideEffects::AfterRenderHalf`, for the DOF modifier instances (AE 0x141482cd0); native readers use the frame camera
     (reflection faces keep the face camera).
173. **The lens flare gather (AE 106988) is CS's port** (`ImageSpace/LensFlares.inl`): game inputs in the ImageSpace block,
     the caster selection fills a CS-owned queue whose references retire through the queue; history counts render frames.
     The visibility pass writes the engine's rotating output channel (5..8) in native; guest still writes channel 5 (open,
     fixing it changes guest output).
174. **Closes 145:** RenderShadowMaps records which lights it drew; the masks leave out a kept light it did not draw (no
     shadow that frame), and a refused world mask batch is fatal again. Engine render calls per world frame: post-effects
     21 -> 13.9, lens 24 -> 14.9, shadows-blend 18.5 -> 14.5, upscalers 24 -> 14.0, quick 30.7 -> 27.2. Left:
     Main::RenderSaoCs with bSAO_CS_Enable; `gensites2.py` still lists the removed detector rows.

## 2026-11-26: the quarter-frame regression (snap3-quarter; director accepted)

175. **Fixes a regression from 154:** native unlocks dynamic resolution after RenderPrecipitation again (the
     `Main_RenderPrecipitation` call-site hook's native branch skipped both lock writes; with FaceTint's UpdatePending
     calls off it was the only unlock). With the lock left at 1, native readers of the engine's lock (ImageSpace
     `ReadEndOfFrame`, `BlurRatios`, vertex rows, `Util::ConvertToDynamic`, LegacyGraphicsCompatibility) treated
     the render-size world as full size: every native world frame drew in the 1280x720 corner, darker (eye adaptation
     averaged the empty rest). It was in origin/org_integration 830623810. In phase 7 these readers take full
     resolution from FrameCamera instead of the engine's lock.
176. **cs-test passes runs whose shots are wrong:** nothing compares shots against a reference. A kept reference with a
     tolerance in the basic configs is needed (next lead).
177. **Open regression: native world frames are about a quarter as bright since 3f5b50150** (mean luma of quick's
     start shot about 64 before and in each of snap3/post, snap6/dclf and snap3/depth alone; 17.5 after the three
     merges, still about 18 at 245ec15e5 with the quarter fix). An interaction between merges, likely exposure or
     tonemap; it is in origin/org_integration. snap3-dark bisects the three merges and fixes it; native shot references
     wait for the fix.

## 2026-11-26: executor queues block instead of spinning (snap3-spin; director accepted)

178. **CS's executor and pump queues use OMS's `InboxQueue`, not `tbb::concurrent_queue`:** a tbb pop claims a ticket and
     then spins (pause, then unbounded SwitchToThread) on the earlier popper and its pusher; with workers at mixed
     priorities (below normal, raised by WaitBoost, frame-critical jobs and ParallelFor helpers), raised workers spin on a
     preempted lower-priority holder that SwitchToThread will not run. `InboxQueue` (OMS
     `Async/InboxQueue.h`): lock-free CAS push that never waits, mutex pop that blocks. Used by the executor's ring and
     frame-critical queues, DCLF's BuildPump, the batch StoragePool free list and the ComputeSubmitter batches. Benchmark
     under contention: 331 jobs / 17.3 s kernel (tbb) vs 91,000 jobs / 0.30 s. Frame times unchanged (Dev-Fast).
     OMS's StateGraph tbb queues (single serialized pump each) stay.
179. **Slow lab phases are mostly machine contention** (builds starving the driver and startup: Streamline init, device
     creation, pipeline cache load); the spin made them worse. Worker priorities are left as they are (a frame-time
     trade-off).

## 2026-11-26: reference shot checks in cs-test (snap3-shotref; director accepted, merge after snap3-dark)

180. **cs-test checks shots against kept references:** configs opt in with `expect.shot_refs` (quick, facegen,
     native-interior, menu-scenes except the random loading model); `tools/cs-test/refs.json` holds hashes and sources,
     PNGs live in `C:\Modding\CS-AB\refs`; `ref accept <run>` by hand only (passed runs), `ref check`, `ref list`. A
     coarse tile check on square-root luma (16x9 tiles of a 96x54 grid) fails a run when more than 23% of tiles move by
     more than 56 or turn flat or busy, the mean moves by more than 20, or the frame is black or white; calibrated on
     741 good and 525 quarter-frame pairs from 2026-11-26 (no bad pair passes). A missing reference only logs. Native
     references are taken from before the 3f5b50150 darkness; the branch merges after snap3-dark's fix, then native
     references are re-accepted from a fixed run. Open: a native-vs-guest cross-check would have caught the darkness;
     `quick` has no `tgm` (a death puts a loading screen in the shot).

## 2026-11-26: the darkness regression (snap3-dark; director accepted)

181. **Closes 177:** native's shared constants take the permutation block from CS's state (`permutationData`) at each
     upload. They used `permutationDataPrevious`, the block `permutationCB` last uploaded, which only `State::Draw`
     refreshes from the engine's state flush hook; `State::Reset` sets it to all ones each frame. Each of snap3-post
     and snap3-depth alone left one engine flush before the world (VL's block, or RenderDepth and DCLF's depth-capture
     `ApplyPendingState`); merged, none was left, so world segments uploaded all ones (every extra-descriptor bit,
     RenderToUI set) and native frames came out a quarter as bright. Guest keeps the uploaded block. Open: any other CS
     state that only `State::Draw` refreshes is stale the same way in native world frames.
182. **Open: cadence-drop-cells' riverwood shot is black since snap3-jobhang:** steps count frames from the coc and
     loading-screen frames now count, so the shot lands in the load. snap3-cocwait makes steps after a load wait for
     the next world-ready.

## 2026-11-26: the main menu scene is native (snap5-menus3; director accepted)

183. **The main menu (MistMenu, scheme 4) is CS's** when the render has no depth pass and the frame is not a loading
     frame (`Owns(scheme, keepDepth)`): smoke through DCLF's particle expansion (shared slot fill; Effect.hlsl's ORG
     build reads the quads from the draw's latch), the menu HDR chain staged by `ImageSpace::MenuSceneHdr` from the
     menu's ImageSpace override (no engine call; framebuffer range 1), menu lights on `shadowSceneNode[1]`, fog from the
     menu scene node, the sun colour from the override's HDR value, kMAIN cleared. Shadow lights add their bits only when
     the render has shadow maps; owned renders draw none, only the dimmers (a port of the shadow-light camera update).
     The update half sets the menu culler's camera and frustum (engine CPU call, as 147). Main-menu frames: 20 -> 1
     engine render call (Main::DrawFrame).
184. **Menu geometry with no renderer buffers yet is skipped in that render** (it streams in), like 169's building
     programs. The loading model and loading frames stay the engine's: CS drawing a loading screen's early renders
     crashed DCLF's shadow-mask path once (vertex shader dirty with none bound), cause not found. Left: loading model
     (depth pass, shadow maps and mask), inventory (membrane pass, skinned Effects; `menu-items` config shows Chillrend
     and Savior's Hide), lockpick, journal, book, local map; the light fade-distance swap is not ported.

## 2026-11-26: cs-test steps wait for each load (snap3-cocwait; director accepted)

185. **Closes 182:** cs-test records every load again, including a coc with no loading menu, seen as a player jump of
     more than 1024 units between two Presents (the snapshot's teleport distance; logged as `[TEST] teleport at frame
     ...`); `held-frame` counts as a load milestone. Steps after a coc or `load` anchor at `world-ready` (39 configs;
     shots 400 rendered frames after it: 120 fell inside the post-load fade at full frame rate), and a step whose milestone never comes in a ready, non-loading world fails after
     `wait_s` / `step_wait` with a clear reason. `quick` starts with `tgm`. Limits: a coc to where the player stands is
     not seen (the step fails after 60 s). An exact signal (counting `SetLoadingScreenActive(false)` in
     Snapshot/Publication) was not added: the lead's edit outside its boundary was refused by the permission system;
     left for the user to decide.
186. **Refines 185 (user):** cs-test sees every load by counting ServingThread::SetLoadingScreenActive calls
     (`LoadingScreen::Calls()`, both halves; a coc nearby makes only the false call). The 1024-unit jump test is gone, so
     a `player.setpos` is no longer a load and a coc to the player's own spot is seen.

## 2026-11-26: the inventory scenes are native (snap5-menus4; director accepted)

187. **The inventory (schemes 1 and 2) is CS's:** enchantment glows (the membrane pass of a Lighting property with effect
     data) are computed by CS (descriptor from property flags and effect data, technique rows, textures, geometry rows
     with Linear Lighting's PropertyColor conversion, the exe's alpha-test constants, the membrane group's states: blend
     from the effect data, depth test without write, depth bias 10 through `Family::DepthBiasViewportOffset`, write mode
     11), drawn after the batches and before the blended list (FinishAccumulating's order); every menu glow is hint 3 (all
     76 observed). Skinned Effect draws are allowed. A draw whose texture is still streaming in is left out of that render
     (as 169 and 184). World frames with the inventory open: 20.6 -> 9.0 engine render calls.
188. **MistMenu renders without a depth pass are CS's in loading frames too.** The menus3 crash was the menu mask hook
     applying the engine's pending state with "vertex layout changed" set and no vertex shader ever bound (the first
     engine-drawn menu render after only CS renders); the hook clears the flag when no vertex shader is bound. Left: the
     loading model (scheme 4 with a depth pass: needs a menu-geometry shadow depth path, then masks and shadow bits;
     about 20 engine calls per loading-model render), lockpick (no cs-test step opens it), book (Scaleform page target
     import), journal (no 3D scene seen), local map.

## 2026-11-26: loading model and lockpicking are native (snap5-menus5; director accepted)

189. **The loading model is CS's** (MistMenu owned whatever the depth-pass flag): `MenuScenesShadows.cpp` runs the menu's
     shadow-light loop (FUN_140973210) with the native shadow ports; `Shadows::Engine::RenderMenuLight` does the world
     Render bookkeeping without the camera-state tail; shadow maps and the depth pass are Utility draws CS computes (a
     port of BSUtilityShader's three Setup functions); `ShadowMask::DrawMenuMasks` builds the menu masks (cleared to
     white); Lighting gets its shadow bits, ShadowLightMaskSelect and t14. Paraboloid lights draw every caster in the
     sphere on both hemispheres (the clip drops the far side); shadow maps use write mode 0; the portal light call
     FUN_1414a2530 is not made. Alpha-test reference is threshold x 0x3B808081 (as the engine). Loading frames: 11.8 ->
     0.0 engine render calls.
190. **Lockpicking (scheme 7) is CS's** (observe 0 differences). cs-test gains `lockpick` and `book` commands and the
     `menu-loading` and `menu-lockpick` configs.
191. **Open bug: opening a book in native mode is fatal** (independent of menu scene ownership): BookMenu's ImageSpace copy
     into kBOOK_TEXT_0 (rt105) has no CS pass (frame tap error). Needs that copy as a UI-stage step, the native Scaleform
     renderer drawing into kBOOK_TEXT_n, and an import of that target. The journal has no 3D scene. Left: the local map;
     deleting `CS_MENU_SCENES_OBSERVE` waits for the book.

## 2026-11-26: CS drives the native frame skeleton; phase 3's goal met (snap3-skeleton; director accepted)

192. **Decision 70 built:** in native, a call-site thunk on DrawFrame's world call of RenderScene (SE 35556 +0x2DC, AE
     36555 +0x4C8; byte-checked, native only) runs `Native/RenderScene.cpp` instead of Main::RenderScene and
     RenderPlayerView. It calls CS's points in the engine's order through each call site's hook chain
     (`EngineZones::CallTarget`, so every feature's wrapper still runs). Game-side work stays in place in engine order:
     the reflections camera 415299, the list processes' camera and frustum with ProcessAllQueuedLights (106337), the
     first-person root's hidden bits and the sky node around the casters, the first-person shift (40573 with
     107123/107124, whose camera DCLF reads), sky colours copied into the lighting shader and the SAO and snow helpers,
     the first-person camera port, Main::Draw's tail (107143). The three clears before RenderWorld go through the
     skeleton. Dropped: SetCameraData and the State camera cache, clear colours, viewport and target binds, dirty bits,
     eye writes, 107122, the 76557 resets, the map-menu flag, 107018, the refraction group count and clears,
     GetFirstPersonNodePosition, stage events 6/7 and 39034 (CS does them). Observe: only the shadow state's binds and
     viewport differed, which every native reader takes from `WorldPass::Current()` or sets itself.
193. **Native SSR takes the snapshot camera's view** (the State camera cache entry it read is no longer filled). Guest
     keeps the old lookup.
194. **Phase 3's detector goal is met:** native world frames make 1 engine render call (Main::DrawFrame, CS's hook; was
     9-17), loading frames 0 (189), main-menu frames 1. What remains in DrawFrame (Renderer Lock/Begin/End, UI and
     input helpers, 51639's camera globals for WorldPtToScreenPt3, 107698/107646/107502 for engine-drawn menu scenes) goes
     with phase 7. Open: after a pov switch from third person, native never runs the first-person block (the root stays
     hidden since ClearMasks is skipped; pre-existing, an engine-only build shows the same); first person still draws
     through DCLF's Z-prepass.

## 2026-11-26: first person after a pov switch (snap3-pov; director accepted)

195. **Closes 194's open item:** native's first-person test takes the root's hidden bit before the water update. The
     reflection cube update (AE 32160, inside the water update AE 32174) hides the player's current 3D (the first-person
     root in first person) and leaves RenderPlayerView's first-person block to show it again; native runs that update in
     the capture, so the skeleton driver read the bit already hidden and the block never ran. The core snapshot takes it
     first (`FrameSnapshot::firstPersonShown`, set in `FillCore` before the water capture); the skeleton driver's
     `ReadBranches` and DCLF's `FirstPersonLatch` read it (guest too: same value). New config `first-person-switch`.
196. **Open:** after a switch to first person, the third-person root is hidden in native but shown in guest (narrowed to
     the SWF-patched store at 0x140736237 in PlayerCharacter::SetFirstPerson, AE 40476); it decides whether the player's
     body casts a shadow in first person.

## 2026-11-26: phase 7 prerequisites: game-thread queue, UI events, adopted settings (snap7-prep2; director accepted)

197. **A game-thread queue** (`Utils/GameThread.{h,cpp}`): `Post` runs a task on the main thread at the next main tick
     (decision 163's point); `Run` runs at once on the main thread outside the ImGui frame, otherwise posts.
     `UiFrameScope` marks the ImGui frame; the live-read detector counts UI-frame reads separately, and
     `NoteEngineWrite` catches a direct engine write from the ImGui frame (logged once, fatal in test runs). Every
     ImGui-driven engine write found is queued: CS Editor time, timescale, pause, weather lock/picker/reinit, widget
     applies (`Widget::RequestApply`), free-camera console commands, `UI::ShowMenus`, Scene Manager hour, test conditions,
     light editor scripts and edits, `bAllowScreenShot`/`bLensFlare` INI writes.
198. **ImGui is ready for the render thread:** `Menu::PostUiTask` and `Menu::RequestOpen` are queued UI events (cs-test's
     `cs-menu` and the native menu's "Open CS menu" row use them); `ImGuiConfigFlags_NoMouseCursorChange` is set; the
     menu reads the game clock and sky from `EditorWindow::GameView`, published each main tick (one game update behind).
     `CSEditor::DrawOverlay`'s and `EditorWindow::CanBeOpen`'s every-frame reads stay live (the main tick does not run
     during loads). For the split, `RequestApply` should capture a copy of the widget's settings.
199. **Settings game-side code reads are bound `CS::Setting`s read with `.Adopted()`:** Sky Sync (15 scalars; its
     worldspace list reaches the game side as a copy through the queue), Physical Sky's `forceEnableAllInteriorCells`,
     Cinematic Camera, DoF `consoleSelection`/`targetFocus`. New cs-test commands `cs-ui`/`cs-ui-expect` and config
     `menu-ui`. Open: remaining UI-frame reads (light editor scene walk, weather picker sky reads, Scene Manager location,
     Skin editor actor pick, `PostProcessing::Capture`'s tonemap owner) are listed in `snap7-prep2.md`.

## 2026-11-26: the first-person body difference was the test setup (snap3-fpbody; director accepted)

200. **Closes 196:** native runs turn Improved Camera SE off (documented incompatible with native) and guest runs kept it
     on; its SetFirstPerson detour (SE 39401 / AE 40476) skips the third-person hide and shows the body. Without it guest
     hides the root as native does, and neither draws a player shadow in first person. The first-person configs turn the
     plugin off in every mode; `first-person-switch` gains sun and interior shadow shots. Open: native draws no
     first-person body while Improved Camera is installed, until a plugin's D3D11 draws are ported (the extension API's
     "draw family a plugin adds geometry to").

## 2026-11-27: phase 7 groundwork: reads before the thread (snap7-split, partial; director accepted)

201. **Reads first, thread last:** every native frame point still read game-mutated engine state while recording, so a
     render thread now would race the next update or wait for a read window (forbidden). The skeleton driver is split
     into `PrepareFrame` (the game half, in engine order) and `RecordFrame` (from the shadow maps on), handing over
     `Native::Scene::Prepared` (the first-person camera for DCLF's first-person depth epoch and the post chain's depth of
     field). Screen blood's draws are taken in the capture (geometries as `EngineRef`s), `WorldPass::NormalsTarget` in
     the game half, the water port's ~25 engine values once per update (`BlockId::WaterPort`). SetupSunAndSky (DCLF's
     frame start) and the shadow casters stay in the game half until split. Non-world frame kinds stay on their producing
     thread, with the render thread parked, until their ports land. New configs `update-cap30` and `update-cap240`.
     Remaining steps (in `snap7-split.md`): split DCLF's BeginFrame with a per-update game ticket; a captured shadow light
     set; the other points' and features' record-time reads; Present as publish; create the thread; revision adoption and
     resize on it; the harness split.

## 2026-11-27: books work in native; the book scene is native (snap5-book; director accepted)

202. **Closes 191:** BookMenu::PreDisplay (AE 51052 / SE 50121), called from DrawFrame's offscreen-menus loop before any CS
     stage is open, is delayed to the start of DrawInterface in graph mode (native and guest; guest hit the same fatal
     tap error), under the engine loop's movie lock, restoring target and depth after. The page copy is a UI-stage
     ImageSpace client (`cs.engine.imagespace.book`, an ISCopy reading the page texture through a latched heap index,
     `ORG_LOADED_SOURCE` permutation). The book scene (scheme 3) is CS's: kBOOK_TEXT_0..3 as inputs, single-partition
     skinned shapes without renderer data drawn from their skin partition. Book frames: fatal -> 13 engine render calls
     (9 world-frame sites at the time plus 4 page copies, which stay engine RenderEffect calls).
203. **Open bugs found:** native crashes when the world map opens (SetDirtyStates under the engine's end-of-frame family,
     SkyrimSE+0xE4B9BB; pre-existing); the blood Effect variant (EdgeBlood03, pass 0x4842) is not ported, so a random
     loading model using it is fatal in owned scheme 4; skinned menu shapes with several partitions are left out. Left:
     the local map (MapMenu::PreDisplay still runs from the offscreen loop), then deleting `CS_MENU_SCENES_OBSERVE`.

## 2026-11-27: shadows from a captured light set (snap7-lights; director accepted)

204. **Native shadow rendering reads a captured light set** (`Shadows/Native/LightSet.{h,cpp}`), not live engine lights:
     each kept light as values in `shadowLightsAccum` order (kind, maps, mask index, bias, NiLight values, each
     descriptor's target/slice/light transform, DCLF view draws with slice clears, the state the last draw leaves, lens
     flare data), plus the sun's splits and the masks' settings. Lights are keys only (no engine references: holding them
     broke the engine's teardown of the sun light). The game half's casters point runs `SelectCasters`, DCLF's
     `ShadowCastersSelected`, then `CaptureSet` (the maps' bookkeeping `Engine::PrepareLightMaps` under the TLS memory
     context, the values, and `ReturnShadowmaps` for every light, which the masks did before). `RecordFrame` adopts the
     set from `Prepared::shadowLights`; the maps, world masks, lens flares (queue and references gone) and
     `LocalShadowLights` read only it. Selection, cameras and bookkeeping stay game-side (they call engine allocation,
     constructors and TLS, decision 68); the engine light objects stay the selection's working storage there. Sun
     smoothing steps once per update. Menu masks and guest's engine-path masks read their lights at the call. Shadow
     light live reads per world frame: quick 6.6 -> 0, interior 21 -> 0. Open: Light Limit Fix, Exponential Height Fog
     and Deferred still read shadow lights at record time (the set has their values); menu scene shadows still select
     where they record.

## 2026-11-27: DCLF's frame start split by a per-update ticket (snap7-ticket; director accepted)

205. **DCLF's frame start has a game half and a render half joined by a `FrameTicket`** (`Core/Render/FrameTicket.h`):
     `FrameDriver::GameFrameStart` does every engine read and write in a capture scope (claims, LOD gates,
     `ServeFrameRequests`, draw families, list filter, shading fields, `LatePoses::PrepareFrame`, first-person sampling
     before the shift via `FrameValues::TakeRootViews`) and fills the ticket (frame globals, scene step, installed
     publication, loading and utility-shader flags, late-pose plan, one-shot frame-value inputs); `FrameDriver::BeginFrame`
     reads only the ticket (`FrameGlobals::Adopt`, coverage, kicks, `FrameValues::Kick`, payload). Tickets retire through
     the engine lane. Frame-start live reads per world frame: 26.5 -> 0.04 (one-time reads of render-owned target tables).
     The detector counts frame-start reads (`EngineReads::FrameStartScope`).
206. **Ticket cadence:** a repeat renders the same ticket (a `FragmentSource::takes` callback in `Revision.cpp` stops DCLF
     taking a newer scene during a repeat; if it still adopts one, the ticket is remade and counted); a dropped update runs
     the game half through `Snapshot::RegisterUnrenderedUpdate`, its ticket retires unused and hands its one-shot inputs
     to the next. Claims belong to the game half and DCLF's first install waits for a covered render (guest too; the
     engine draws that frame). `sceneStep` stays per render (a per-update step would make a repeat skip its forward
     epoch). Both halves still run at the SetupSunAndSky point until the thread exists. Open: the producer split (mover
     sampling and pool kicks per ticket), scene pairing for the render thread, `coveredLast` and the family decision as
     cross-thread messages, DCLF's other points (DepthCommitted, EarlyPrepass, Prepass, BeforeOpaquePass, EndFrame).

## 2026-11-27: every loading-screen model renders natively (snap5-blood; director accepted)

207. **Closes 203's blood and partition items:** blood Effects (EdgeBlood03, pass 0x4842: AlphaTestRef is the threshold
     x 1/255 plus the two weapon blood globals), Soft Effects (camera and screen-size rows, LightingInfluence.y =
     far*near/softFalloffDepth; t3 is a null view, since the engine binds kMAIN's depth SRV while it is bound for writing
     and D3D11/DXVK unbind it) and lit Effects (light rows from the scene node's lights, as Lighting draws) are computed;
     particle PreviousWorld = World as the engine copies it. A skinned menu shape without renderer data draws once per
     drawn partition with the whole skin's palette (the shape is left out if any partition's buffers are missing).
     cs-test's `loadscreens` command and `menu-loadscreens` config show all 266 distinct loading models through the
     engine's own setup: owned, no fatal, only Main::DrawFrame per main-menu frame. CS computes pass lists fresh each
     render; the engine's cached lists (rebuilt only when inputs change) explain the remaining observe differences.

## 2026-11-27: the world map is native; the local map runs; observe deleted (snap5-map; director accepted)

208. **Closes 203's world map crash:** world map frames kept their end-of-frame effects on the engine path (decision 7),
     whose `ImageSpaceEffect::Render` (AE 107446) calls `SetDirtyStates` after each pass; with the vertex layout dirty and
     no engine vertex shader ever bound (since menus5 made the loading model CS's, the last engine render that bound one)
     it read a null shader (as 188). Native stages the world map slot itself (`WorldMapSteps`, `NativePost.inl`) with
     rows from `ImageSpaceEffectWorldMap::UpdateParams` (AE 107802; globals AE 415301 / SE 528355). Guest keeps the engine
     path. World map frames: fatal -> 1.0 engine render call.
209. **The local map runs in the UI stage in both modes** (native hung before; guest drew it empty): `MapMenu::PreDisplay`
     runs at DrawInterface's start (as BookMenu's, 202); ISLocalMap is a menu composite step; the skeleton clears
     `kLOCAL_MAP_SWAP` at the UI places; Scaleform displays read engine targets through declared reads (a new read waits
     one revision); its two batch clients share their step and its latch is 4 MiB. Its draws are still the engine draw
     family's (latched): 35 engine render calls per local map frame. In graph mode (both modes) the panel is opaque and
     some land tiles draw white, unlike plain D3D11.
210. **`CS_MENU_SCENES_OBSERVE` is deleted:** every light scheme with a 3D scene (1, 2, 3, 4, 6, 7; 0 is the journal with
     none; nothing pushes 5 on AE) is owned. Left: port the local map (CS visibility for its ortho camera, render mode 0x12
     passes including tree LOD, the fog of war in mode 0x13, ISLocalMap's row), its graph-mode look, prebuilding its
     Utility programs 0x10000003 and 0x200001a, scheme 5 on SE.

## 2026-11-27: the render half reads captured values (snap7-reads; director accepted)

211. **Native's render half reads captured values:** `EngineReads::RenderHalfScope` wraps `RecordFrame` and the Present
     hook's body and splits render-half reads into game-mutated and render-owned objects (the render-owned Renderer,
     GraphicsState, ShadowState, Shaders, BoundState and Accumulator are counted but not the work list). Values go to the
     carrier matching when they are final: snapshot blocks (sky mode for Skylighting and Cloud Shadows, ImageSpace sky
     brightness, the water cubemap interior test, CS Editor preload, interior and menus, the main camera for texture
     streaming and the occlusion floor), DCLF's frame ticket (frame-globals contributions for Effect rows, Grass and Tree
     wind inputs, growing from 8 to 64 floats; `FrameGlobals` landBlend, projectedGlobals, pipeline), or `Prepared` (Light
     Limit Fix's whole light walk `LightLimitFix::CaptureLights` as `Prepared::pointLights`, the local-shadow caster
     tracking inputs). Deferred's sun cascades and LLF's `CopyLocalShadowMaps` read the shadow light set. Tree wind clocks
     step once per update. The ProjectedUV projection sits at the frame camera's eye in native. Exponential Height Fog
     reads no light in native and writes no engine local shadows (as before in practice; turning them on is a separate
     visual decision). Guest keeps its reads. Native quick, render half game-mutated reads per world frame: 59.5 -> 10.9.
212. **Left, with owners:** DCLF's EngineReadWindow hold still covers the water scene passes, sky root passes, skin
     material resolution, DCLF's load state and the DepthCommitted/EarlyPrepass/Prepass/BeforePresent/EndFrame walks;
     precipitation occlusion (`Skylighting.cpp`, `OccluderRules.cpp`, `WetnessEffects.cpp`) needs the engine's
     `ComputeProjection` ported; ImageSpace's step-lag check, Begin's reads and ApplyReflections' `active` write; the frame
     end's LODBlendRingFix and SunShadowMaskFix updates, the SSS settings write and the harness's player read.

## 2026-11-27: steps after phase 7 (user)

213. **Three steps follow the thread split** (roadmap section "After phase 7"): a cleanup pass over all render-thread
     changes (suboptimal code, duplicate-intent code consolidated, migration switches and temporary code removed); a
     performance investigation confirming fully asynchronous rendering (neither thread waits on the other), fixing clear
     issues and logging larger design decisions; a summary and handoff document for future agents.

## 2026-11-27: the render-side frame end is isolated (snap7-frameend; director accepted)

214. **The Present hook is `RenderFrameEnd(...)` then `Testing::OnGamePresent()`:** `RenderFrameEnd` is the old body in
     order under the detector's `Half::FrameEnd` scope (UI stage and overlay, DCLF's BeforePresent, present, seal,
     pacing, metrics, `State::Reset`, the test runner's render side, Tracy) and is what the render thread will call. The
     game side runs after it (steps still run after the present). `Testing::OnPresent` is split: `OnFrameEnd` (render
     frames, live-image shots, exit) and `OnGamePresent` (lifecycle with the player read, queued commands, steps).
215. **CS's own per-update engine writes run game-side in native**, once per update after the capture
     (`SideEffects::WriteCsEngineState` from `AfterCapture`): LODBlendRingFix (slides by the update's game delta, one
     update earlier than before), SunShadowMaskFix, the Subsurface Scattering character light from adopted settings
     (`CharacterLightingStrength` a bound setting), ApplyReflections' `active` kept off (the console's `ToggleAR` is the
     engine's only writer; native's post-resolve no longer reads it), `bEnableImprovedSnow` kept off. Guest keeps these
     writes in `State::Reset` (`SideEffects::Installed()` decides).
216. **Shots name the snapshot they must render:** `RequestCapture(path, minSnapshot)`; a shot step asks for
     `LastGameId()+1` and the render side takes it once the adopted snapshot reaches that id (a repeat cadence shot waits
     for the next update's first render).
217. **The world scopes' state is a snapshot value in native:** `WorldSettings` captures the SSR, SAO and snow helpers'
     active flags and the composite's portal fog values; `PostChain::ReadWorld` (Begin's description, the step-lag check)
     and the native draws read the block plus the captured frame counter. Frame end game-mutated reads per world frame
     (native quick): 8.7 -> 2.02, all DCLF's (`FrameView.cpp:291`, `LoadHold.cpp`), which snap7-hold clears.

## 2026-11-27: DCLF's render half without the read-window hold (snap7-hold; director accepted)

218. **Refines 140: the engine-read window has no hold bit.** The hold never protected the render side's own reads; it
     kept DCLF's workers out of engine memory during the engine's game-side writes. `EngineReadWindow` is open from DCLF's
     game half (`Open()` in `GameFrameStart`) to Present (`CloseAtPresent()` in `EndFrame`); `Close()` stays at the end of
     the DrawFrame call. `kHeld`, `HoldForRenderHalf` and `ReleaseRenderHalf` are deleted. The only lease taker still
     kicked from the render half is the frame values' producer.
219. **DCLF's render half reads its scene work from the ticket:** per-feature ticket slots (`RegisterTicketPart`,
     `TicketPartOf`) carry water (tracked shapes and every value BuildPass reads, native) and sky (the sky root flattened,
     both modes since guest's reflection faces cull it too). `FrameView::LoadingScreenInFrame()` reads the snapshot's
     `menus.loading` in native; LoadHold's frame-end reads use snapshot values and a game-half actor count. Native moves
     to the game side: the late-pose confirm (`FrameDriver::GameHalfEnd`, before Main::Draw's tail), the late-pose check
     (`Snapshot::RegisterUpdateEnd`), `ServeMaterialRequests` (in `GameFrameStart`; a request can wait one update longer),
     Skin's owner checks (`Skin::RevalidateOwners` at the capture). Render-to-game messages: `coveredLast` is an atomic;
     the adopted revision's family pipelines are published at adoption (`PublishFamilyRenderState`) and
     `DecideDrawFamilies` reads the latest. The detector counts scene-graph walks (`EngineReads::Object::Scene`). Native
     quick, record half game-mutated reads per world frame: 78.7 -> 26.0 (sky BuildPass 20.9 left, precipitation,
     PostChain 0.02); frame end: 0. Open: sky BuildPass per-pass values, the producer split, scene pairing (needs the
     revision to adopt a named scene and the render thread), family lane requests from the game half, lifetimes of the
     renderer-data and texture pointers the ticket's shapes lead to.

## 2026-11-27: precipitation occlusion from captured values (snap7-precip; director accepted)

220. **Precipitation occlusion reads captured values:** `Snapshot/PrecipitationOcclusion.{h,cpp}` ports the engine's
     `Precipitation::ComputeProjection` (SE 25643, AE 26185) and RenderMask's projection as functions of values (the
     shader direction and cube size `Precipitation::Update` writes in `Sky::Update`, the world camera, the occlusion
     camera's previous forward, port, scale and SetViewFrustum near limits); bit-exact against the engine in observe. A
     new block `BlockId::PrecipitationOcclusion` (guest and native fill it) gets the mask's camera and projection once per
     update; native also writes the rain emitter's projection there (the engine's particle setup reads it). Skylighting's
     sky map camera is computed render-side from the block (its direction and quarter are per render frame).
     `Api::OcclusionCamera` holds values and `IndirectDraws::OcclusionView` takes them; `DrawcallLimitFix::RenderMask` is
     removed; Wetness reads `maskProjection` from the block. The mask's previous forward is CS's game-side state (the
     engine's came from whichever render call ran last; they differ only the first frame after a direction jump). Native
     no longer sets the accumulator's camera. Guest keeps its engine paths. Build trap: the scene settings catalog
     generator matches struct names globally; avoid generic struct names (`Camera`, `Eye`, `Inputs`) in new headers.

## 2026-11-27: the local map's look in graph mode (snap5-localmap; director accepted, port not done)

221. **The local map's white land was Linear Lighting compiled out of the ORG Lighting build:** plain D3D11 compiles the
     land's PBR Lighting (pixel descriptor 0x8000029) with Linear Lighting on, and kLOCAL_MAP_SWAP stores that output; the
     ORG build without it lit the land with the raw sun colour and it saturated. A Lighting variant
     (`kLightingLinearVariant`, `LIGHTING_ORG_LINEAR`) keeps Linear Lighting; only the local map's land draws use it
     (`TryLatchLighting`). Plain D3D11's look is the target. The alpha (only the clear and the fog-of-war pass) was right
     in every mode; native's opaque panel came from refused batches with cold programs in the first frames. The Utility
     programs it needs are already in the lab manifest after one session. Open: the port itself (pass census, the
     LocalMapRenderer::Render reverse engineering and a plan in `snap5-localmap.md`; local map frames still 35 engine
     render calls); menu models in the ORG build lack Linear Lighting while D3D11 draws them with it (check against D3D11
     shots); `kMaxDraws` (2048 per batch) can be exceeded (Whiterun's local map draws about 1,380 passes); a D3D11 run
     with Linear Lighting disabled still drew the land dark (unexplained).

## 2026-11-27: native sky from captured passes; the frame values producer split (snap7-sky; director accepted)

222. **Native's sky reads its passes from the ticket:** `Native::PassObject` holds what a sky pass's draw reads of its
     geometry and property (`TakePass` reads it); the ticket's sky slot holds one per root pass, the sun query's pass and
     the sky globals (VParams, cloud offsets, sky colours, the fallback textures' views). `BuildPass` reads only the
     `PassObject`; native's main view, faces and sun query use the ticket. Guest calls `TakePass` on the live pass at the
     draw. The CS sky hooks (`State::UpdateSkyShaderPermutation`, `Effects11::ModifySky`, `CloudShadows::ModifySky`) take
     the sky object type and the geometry as a key; `SubmitSunQuery` takes the `SunQueryBlock`. Observe: 21,615 passes
     and 386 globals, 0 differences. A cloud layer index of 32 or more fails the pass (it read past the offsets array).
223. **The frame values' producer is split:** the game half kicks a sampling job per ticket (`FrameValues::KickSample`:
     plans, moved samples, shading rows, game-side pools' samples; it takes every lease; pools' frame starts and game-side
     kicks run per ticket); the render half kicks an upload job per render (`Kick(globals)`) on the same ordered chain,
     reading only sampled rows. `Api::FrameValuePool::perRender` marks the two pools needing render-side state (fade CPU
     states, pixel rows). The ticket's one-shot inputs and `PrependRootViews` are deleted. `EngineReadWindow::RenderSideJob`
     counts leases asked for on render-kicked jobs: native tour 1,844-5,930 per 300 frames -> 0. Native quick record-half
     game-mutated reads (before the precipitation merge): 25.9 -> 5.0, all precipitation's. Open for the thread: the render
     side reads the live kept row arrays (`RowsIfDone`, forward rows: must become views or copies); `MakeRegistered`
     belongs at install; fade CPU states' kick still reads engine state per render (uncounted); pointer lifetimes of the
     ticket's texture views and renderer data.
224. **Native's render half reads no game-mutated engine state** (native quick, detector at exit after the sky and
     precipitation merges): record half 0.02 per world frame (two one-time reads), frame end none. 1 engine render call
     per world frame. The render thread can now be created.

## 2026-11-27: native local map (snap5-localmap2; director accepted)

225. **In native, the local map is CS's:** the `LocalMapRender` detour calls `Scenes::Native::RenderLocalMap`. Roots are
     the attached cells' node children, the sky cell, the portal-graph list, ShadowSceneNode[0]'s children 8 and 9 and the
     fog root. Cell children are frustum culled a level at a time (ORGModuleServices' SIMD sphere kernel); the other roots
     keep everything outside hidden subtrees, as the engine does. Draws: Utility base-texture objects, Utility fog,
     Lighting land with local-map rules, and water through a new `WATER_ORG_SCENE` build. Skeleton clears; ISLocalMap is
     staged natively inside an effect scope. Per-draw observe: 0 differences apart from three explained ones (c21 1 ulp,
     the water timer comes from the snapshot, a fog view never read); the observe step is deleted. Local map frames:
     35.0 engine render calls per frame -> 2.0; the second is the frozen-world menu-background copy (AE 107130), not the
     local map. Accepted as is: tree LOD fails the frame (no batch held one); the local map batch takes 8,192 draws
     (guest too); a menu-scene draw whose shader is not compiled yet is left out of that render instead of failing.
     Open: membership (CS draws 174 passes the engine does not and misses 2), the frozen-world copy, the explored-area
     difference against D3D11 that predates this, SE untested.

## 2026-11-27: the native render thread (snap7-thread; director accepted)

226. **Native renders on a CS render thread** (`Native/RenderThread.{h,cpp}`; design and decisions TH-a..TH-q in
     `snap7-thread.md`). Routed updates (native, World, unpaused, no map, not the debug camera path) no longer call
     Main::DrawFrame: the game thread runs DrawFrame's game items, publishes the snapshot with its ticket (which now
     carries DCLF's newest fragment, adopted exactly by the render side) and returns at `PaceGameUpdate`. The render thread
     renders the newest snapshot or repeats the current one and never waits on the game. Unrouted frames (pausing menus,
     the map, main menu, loading screen, Bink) render on their producing thread with the render thread parked; parking at
     route changes is the only wait. The update-rate cap is always on with the thread (`CS_UPDATE_RATE_CAP` removed). The
     UI producer records into the update's snapshot and is replayed at the render side's UI point. About 15 DCLF states
     the halves shared became immutable copies in the ticket or light set. Accepted as proposed: TH-a..TH-q, U-a..d, P-a..e.
     Frame rates (Dev-Fast, one sample): perf-dragonsreach 181 -> 224 fps, perf-taa 139 -> ~146 fps at 60 updates/s.
     Full suite on the merge: 21/23; window-resize-stress-taa loses the device (passes single-threaded) and native-interior
     lost the device once at a load's held frame (rerun passed). Both go to snap7-thread2 with the shared-state, parity
     buffer, update-dip and frame-start-read items.

## 2026-11-27: render thread follow-ups (snap7-thread2; director accepted)

227. **The halves own their DCLF state** (`snap7-thread2.md`): FrameView's claims state is the game half's; a render-side
     stop only drops the render's claims and is counted, and the game half applies counted stops at its hand-over; coverage
     counts only after the last stop (T2-a). Toggles keep one frame word per half (T2-b). Fade states and tree wind pick
     their slot from the render serial, written into the frame row (T2-c). Frame-start reads go through CS's target set,
     not the ticket (T2-d, for snap7-pace). Not fixed: the resize device loss (snap7-devloss; native-interior's device
     losses look like the same fault), the portal main-context stamp, update dips and frame-start reads (snap7-pace).
     native-interior turns AI off after god mode: hostile guards followed into Dragonsreach and made its shots differ.

## 2026-11-27: lock scope, portal step, frame-start reads (snap7-pace; director accepted)

228. **The render half records without `Renderer::Lock`** (P-1, `snap7-pace.md`): it locks only around Renderer::Begin and
     the volumetric lighting/interface/End part. The game thread had spent 25% of perf-dragonsreach waiting for the lock in
     BGSDecalManager's update while the render thread held it for its whole render half. perf-dragonsreach 46-59 -> 60.0
     updates/s, 218-220 -> 223-227 fps (Dev-Fast). Porting Begin's and End's bodies (TH-b) would take the lock off the
     render side entirely (open). The main portal context is restamped with the game step at the point shadow source's
     frame start, native only, and the light atlas validates against the selection's step (P-2): every repeated render had
     rejected the atlas. Guest keeps its off-by-one camera stamp (nothing reads that context). First person's depth format
     and import come from CS's target set; grass's fade clock is a frame-globals value summed once per game update, which
     also fixes repeats running the spawn fade about three times too fast (P-3). Frame-start reads 3.01 -> 0.05 per world
     frame, all one-time (shadow catalog/placements, shadow import keyed on the texture pointer for Skylighting's swap,
     reflection faces' format). Targeted 8 configs passed on the merge; native-interior ~210 fps in Dragonsreach (the 110
     the lead saw was the old guard fight).

## 2026-11-27: render thread device loss, interim wait (snap7-devloss; director accepted as interim)

229. **The depth commit waits for the previous render's GPU work** (DL-a, interim; `snap7-devloss.md`). The device losses
     on the render thread (window-resize-stress-taa, native-interior; a D3D12 main-opaque hang once) are a race between
     overlapping renders: DCLF passes read through addresses never bound to any allocation, so render N+1 writes something
     on the CPU that render N's GPU work still reads. Bisected to the window between the start of DCLF's depth
     `CommitMainPayload` and `UploadSceneStreams`. `Native::RenderThread::WaitForLastRender()` at the top of that commit
     waits once on the previous render's `Retirement::SubmittedGpuPoint()` (guest and producer-thread frames never wait).
     Cost ~155-170 vs ~170 fps (Dev-Fast). This breaks the render thread's never-wait rule; snap7-devloss2 names the write,
     fixes its lifetime and deletes the wait. With crash markers on, BasicRHI records address binding events in a ring and
     the device-fault report lists those near the faulting address (DL-b; BasicRHI branch snap7/devloss). Merge checks:
     resize passed; native-d3d12-quick's shot once showed the land as a flat grey plane (rerun passed; possibly the same
     race, passed to snap7-devloss2).

## 2026-11-27: cleanup pass, first round (post-cleanup; director accepted)

230. **Cleanup round 1** (roadmap "After phase 7" item 1; `post-cleanup.md`). No migration-only switch was left; the
     roadmap's three (`CS_SNAPSHOT_DETECT`, `CS_SNAPSHOT_CADENCE`, `CS_ENGINE_ZONES`) stay, the last because it feeds
     cs-test's engine render counts. Consolidated: `Snapshot::CurrentBlock<T>()`, `Snapshot::StepOnce`, `Builder::Set(T&&)`;
     one `Native/EngineAccess.h` (engine globals, fields, required calls, memory context) replacing copies in six passes and
     the shadow code; one engine-state writer for guest and native; one frame start for both detectors; shadow camera tests
     in ShadowCameras; test tasks through `GameThread::Post`; UiStream and the replay share blend/perspective rules; `Park`
     takes a `ParkReason` (unrendered updates counted on their own). Removed unread snapshot fields, flags and API, observe
     leftovers (written masks, the Scaleform repeat check, the GameCall census) and dead local-map imports. The native
     bring-up log now prints in guest too, and test tasks run earlier in MainTick (both accepted). Proposals P1-P26 go to
     post-cleanup2 (P14/P15 after snap7-devloss2). Full suite on the merge: 24/24 after native-interior's vl-exterior shot
     caught a random foggy weather once; that config now forces clear weather (`fw 81a`) outside.

## 2026-11-27: cleanup pass, second round (post-cleanup2; director accepted)

231. **Cleanup round 2** (`post-cleanup.md`, "Second pass"). Fixes: `CaptureSet` copies `coverageLeft`, so native's
     render-side coverage re-check runs (the lights it drops were dropped before as "capture failed"; the `Fallback` enum
     and its log stay); LLF's native shadow fade steps by the game step and SunCamera checks `repeat` only outside the game
     half; native VL takes the sun cascades from the render set, not raw engine memory; water work (`WaterEffects::Render`)
     now runs in worlds drawn on Main::DrawFrame too (paused menus over the world, the camera path), which had held the
     queue until the next routed render. Consolidated: one normals-target rule (`WorldPass::NormalsTargetOf`, from the
     ImageSpace block, which also gives native's underwater state); the render half's remaining engine reads moved into
     `Prepared`; one `SaveScreenshotDue()`; `CoreFrame::fullSky` replaces the EHF, DynamicCubemaps, Skylighting and SSS
     blocks; shared menu-scene refusal and hand helpers, so every menu batch is fatal past its draw limit; fewer per-frame
     allocations. Skipped with reasons: the display-size reads (P9), the per-half copies (P13, decision 227). Open:
     Streamline `SimFrameId` repeats when two publishes precede one adoption (for the performance step); P14/P15 after the
     device loss. Broad suite on the merge 22/22.

## 2026-11-27: the device loss is the resize transition (snap7-devloss2; director accepted)

232. **The render-thread device loss is GPU-side overlap in the resize transition, not a CPU write** (`snap7-devloss2.md`).
     Without the interim wait window-resize-stress-taa lost the device 11/11; making each render wait on the GPU for the
     previous one passes, and the loss rate grows with the allowed overlap. Round 1's bisection inside the depth commit was
     noise. The GPU stops after the stages' new-size builds attach (alias placements given back, frame alias arena blocks
     freed) and before DCLF adopts its new-size main resources: DCLF draws its old-size scene against new-size stages,
     decision 94's open item, now frequent. The interim wait stays (DV2-a). The retirement clock counts only host tickets and
     can pass points whose external work still runs (DV2-b; fixed separately). snap7-devloss3 switches stages and DCLF at
     the same frame and removes the wait. The D3D12 grey-land shot (1127-114515) looks like zeroed land rows at startup, not
     this.

## 2026-11-27: performance investigation (post-perf; director accepted)

233. **Routed rendering is asynchronous in steady play** (roadmap "After phase 7" item 2; `post-perf.md`). The game thread
     spends 87-92% in the update cap's wait and under 0.3% in any other wait; it holds 30/60/240 updates/s at any render
     rate (60 at 58 fps 4K and at 225 fps), and rendering holds its rate when the game slows (40 extra actors: 190 updates/s,
     137 fps). Publish-to-render-end latency 6.5-9.9 ms at 1080p (Dev-Fast). The interim `WaitForLastRender` takes 46-90%
     of render-thread time; free in these GPU-bound Vulkan scenes, 11% on D3D12 (optimized). Fixed: one Streamline
     simulation id per game update, set at publish (no double SimulationStart); Reflex sleeps on the render thread before
     each adoption (an 85 fps limit now gives 85 fps, 60 updates/s); the present's pacing runs before Renderer::Lock (held
     13-19% instead of 49-67% once the interim wait goes); counters and zones for fresh/repeat renders, lock hold,
     publish-to-adoption/end and waits by kind. Recorded for later: D-1 port Renderer::Begin/End (lock holds up to 6-17 ms),
     D-2 repeats never idle the render thread (consider a display-rate cap), D-3 DCLF's animated fade batch is shared and the
     game thread waits in `WaitAnimatedDrain` (post-fades), D-4 non-world frame kinds on the render thread, D-5 ORG's
     submission thread is the next serial stage (39% busy). Open: game updates collapsed to ~2/s for 60-100 s in 2 of ~23
     runs (post-fades). Merge check: native-tour lost the device once with the interim wait in place (rerun passed).

234. **Resize renders wrong in native and guest, before the render thread** (user report, director check). After a resize
     everything DCLF draws turns black or disappears, background water flickers, and the UI keeps the old size (crosshair at
     the old centre). window-resize-stress-taa had no shot references, so it passed. Shot brightness shows it in every run
     kept (back to 2026-11-26 morning); d3d11 renders all 13 shots correctly; guest goes dark at the first resize and then
     lost the device. Owned by snap7-devloss3 together with the device loss: native and guest must match d3d11 after
     resizes, with references accepted.

## 2026-11-27: resize renders correctly again (snap7-devloss3; director accepted)

235. **DCLF bindings follow resized engine targets** (`snap7-devloss3.md`). A resize points the engine's target views at
     new images but keeps the view objects; DCLF keyed its shadow-mask binding on the view pointer and the GpuTextures
     generation, so every colour draw kept reading the released old `kSHADOW_MASK` (black lighting, then garbage), in native
     and guest. Now `GpuTextures::NoteViewChanged` supersedes the import of any view that names another image, a DCLF
     listener on `Frame::Revision::OnVersionsAdopted` supersedes engine views whose shape changed, and mask bindings
     re-resolve, reading the null descriptor while the new import is pending (a frame or two unshadowed; DV3-b/c). Native
     screenshots copy the adopted target's size (DV3-e). window-resize-stress-taa has references for native start/large and
     all d3d11 shots; native small shots wait for the HUD layout fix (snap7-resizeui). Without the interim wait resize went
     0/11 -> 5/10 passing, so the wait stays (DV3-a). Tried and not kept: one revision for stages and DCLF, an exact
     retirement clock (both made losses more frequent: the loss depends on retirement timing; DV3-d). Open, with
     snap7-devloss4: the remaining losses (z.depth, cull counters, reflection faces; one after a TAA switch without a
     resize), other bindings caching engine views by pointer, guest's loss at the second resize. With snap7-resizeui: the
     HUD keeps the old layout after a resize, a `WorldPass::CameraPlanes` null-camera crash, water flicker. Merge check 8/8.

## 2026-11-27: suite shot references (post-refs; director accepted)

236. **Suite configs start from a pinned scene and check their shots** (`post-refs.md`). The autoload save is a guard
     fight, so shots depended on timing: configs now run god mode, `tai` and `tcai`, put the player at the save's position
     and heading, restore health and close the Health Low tutorial, set 13:00 with timescale 0 and lock the weather (rain,
     cloud-shadows, sky-native and screen-blood keep their own weather, hours or fight). Two native runs then agree at cell
     correlation 0.95-1.00, native against d3d11 at 0.87-0.99. 21 suite configs have native references (map and map-local
     had references nobody checked: `shot_refs` was missing). Shots showing a known native bug stay out of `shot_refs`
     until it is fixed. Native's brighter river water is accepted in the references for now (an open defect). menu-main has
     none (random mist). Bugs found: B1 native draws fire glow as large orange see-through shapes (native Vulkan and D3D12,
     since at least 11-26; native-interior's references contain it); B2 a device loss on a coc into Dragonsreach (1 in 3,
     snap7-devloss4); B3 native draws the player solid up close where d3d11 fades it; B4 a crash while loading in
     `FrameCamera::WriteMain` from DCLF's water capture (1 in 3). B1/B3 go to post-bugs, B4 to snap7-resizeui. Merge check:
     22 referenced configs passed (cloud-shadows on a rerun after a loading-screen stall).

## 2026-11-27: fades in the ticket, HUD masks, water capture, render-area clip (post-fades, snap7-resizeui, snap7-devloss4; director accepted)

237. **The animated fade batch is the game half's ticket copy** (D-3 done, `post-fades.md`). The game half drains the
     animation jobs' fade queue into `TicketPart::AnimatedFades`; the render side's first reader takes it once per ticket,
     and a skipped update's batch folds into the next ticket (`RegisterTicketPart` takes an optional fold, applied in
     `TicketSuperseded`). `WaitAnimatedDrain`, the hand-off flag and the producer-side drain are gone. cs-test reports
     `no-progress` for a native run with a `mark` step whose render thread never ran between world-ready and exit. The
     update collapse is not the fade hand-off: during one, an engine actor-movement job waits on the Havok world's read lock
     (post-collapse).
238. **The replayed UI masks with kMAIN's depth and maps its layout onto the target** (`snap7-resizeui.md`, RU-a/b). On
     the render thread the replay read the depth-stencil from the shadow state, so every native frame since the render
     thread dropped the HUD's masks (compass letters outside the compass, full-width health fill). After a resize the
     display maps the movie's load-time layout onto the target's real size (the d3d11 look: the old HUD stretched). Mouse
     mapping in menus after a resize is unchecked. DCLF's water capture in the game half reads `Snapshot::Building()` through
     `Port::CaptureGameFrame`; native makes the water frame row per render on the render thread (RU-c). This fixes the
     `WorldPass::CameraPlanes` crash and post-refs' B4. Open: the river is missing at the small size after a resize and dark
     after resizing back, native and guest, pre-existing (stencil bit 0 set over it; snap7-water).
239. **BasicRHI clips a Vulkan pass's render area and scissor to its attachments** (DV4-a, `snap7-devloss4.md`), as D3D12
     does, and logs each clip. Right after a resize some passes still drew at the old full size into smaller targets (DCLF
     depth, sky, shadow mask, forward, copy-to-main, pp.output); guest's GPU wrote past the image and lost the device at the
     second resize. Guest resize now passes. The passes should still draw at their target's size (open). Native without
     the interim wait still loses the device in a third to half of resize runs, after DCLF adopts new main resources and
     tears down replaced graphs; the wait stays (DV4-b) and is not airtight (one loss after a TAA switch, one after a coc).
     snap7-devloss5 tests the released-view-ref hypothesis with a poison buffer. Merge checks: 18 configs (15 passed; guest
     resize before this fix, two startup stalls), then 8/8 with guest resize, native-river and native-tour.

## 2026-11-27: billboards keep their base rows; update collapses are CPU starvation (post-bugs, post-collapse; director accepted)

240. **Native's "previous = last drawn world" rule applies only to rows whose PreviousWorld is a transform**
     (`post-bugs.md`). Billboard rows hold the node's base rotation, bound radius and face mode there (Effect.hlsl turns the
     card with them); overwriting them stretched fire-glow cards to the ceiling (B1: Dragonsreach's hearth column, brazier
     blocks, Riverwood's smelter haze). `SampleRow` reports whether the row's PreviousWorld is a transform. native-interior's
     references were retaken (the old ones contained B1), and B1 shots are back in shot_refs. native-interior now pins the
     suite scene (its sun shafts moved with the hour). Open: B3 (player drawn solid up close; guest too, so a DCLF fade bug in
     both modes: post-bugs2); Terrain Blending off hits a fatal in native menu scenes (post-bugs2); B5, land missing after a
     coc back outside with the camera below the ground (native-interior vl-exterior, 1127-225423; like the D3D12 grey-land
     shot 1127-114515).
241. **The game-update collapses are CPU starvation by other processes, not a CS bug** (`post-collapse.md`). A 16-CPU load
     drops native, guest and d3d11 alike to 2-4 updates/s; native only keeps rendering repeats. The Havok-lock reader in the
     earlier dump was an ordinary acquisition caught asleep. cs-test runs the game above normal priority and reports CPU
     saturation by others (`cpu_load`, a summary clause at 5 s or more); the director's build scripts run cmake below normal.
     Repeats (D-2) cost the game about a fifth of its CPU when the machine is saturated (open). Merge check 6/6.

## 2026-11-28: menu draws wait for their shaders; water holes and B3 narrowed (post-bugs2, snap7-water; director accepted)

242. **A native menu-scene or local map draw whose shader is not compiled yet is left out of that render, for every
     shader type** (`post-bugs2.md`). Turning a feature off at boot changes the shader defines, so CS compiles on demand; the
     first menu-shadow renders asked for an uncompiled Utility vertex shader and `AddUtility` treated it as a refusal
     (fatal). It now leaves the draw out like Lighting and Effect draws; a missing BSUtilityShader object stays fatal. The
     local map's water had the same gap. Covers Terrain Blending, Dynamic Cubemaps and any other feature off at boot; new
     config `menu-scenes-features-off`. Merge check 7/7.
243. **Open, narrowed:** B3 is not a fade-amount bug: after a teleport the GPU sometimes judges the player's fade root out
     of view for seconds (kAccumulated cleared, never stepping), so the helmet stays solid; it stopped reproducing during
     the session (14/14 good after 22:40). The water after a resize is holes, not stencil: about one pixel in ten of the
     river surface is never written after a resize, in native and guest (`snap7-water.md`); culling is the lead
     (snap7-water2).

## 2026-11-28: window calls posted, poison diagnostic; previous inputs from the last render (snap7-devloss5, snap7-mvec; director accepted)

244. **The render thread posts its window calls** (DV5-b, `snap7-devloss5.md`). After a resize, `Renderer::Begin`'s window
     apply called `SetWindowPos` on the render thread, which waited for the game thread while the game thread waited for
     `Renderer::Lock` (hung 2 of 13 no-wait runs, older than this round); on the render thread those calls are now
     `ShowWindowAsync` / `SWP_ASYNCWINDOWPOS`. The water's last game-thread read of the render side's snapshot is gone
     (`UnifiedWater::FrameExteriorActive`), and an always-on check logs any other thread reading `Snapshot::Current()` while
     the render thread runs (DV5-c). `BASICRHI_VK_VIEW_REF_POISON=1` (BasicRHI snap7/devloss5) points released view-ref pairs
     at an unbound address that names them in the fault report (DV5-d). The interim wait stays (DV5-a): without it 3 of 9
     world runs lost the device 50 ms-2 s after a revision tore down 5-9 replaced DCLF graphs, in both pipelines
     (snap7-devloss6). Seen once: the game thread starved 70 s on `Renderer::Lock` while the render thread rendered repeats
     (snap7-lock ports Begin/End off the lock).
245. **Every previous-frame input comes from the last render** (`snap7-mvec.md`; the user's report of blurred moving
     characters). Native drew skin palettes with the engine's `prevBoneMatrices` (the last game update) and placement rows'
     PreviousWorld from the last sample, so each repeat drew moving skins with the last update's motion and TAA smeared them,
     and a render after skipped updates moved from a world never drawn. The frame values producer now records what each
     upload drew: the sampler takes previous transforms and palettes from it, and an upload sets previous = current for
     anything the last upload drew moving unless a sample wrote it again, so a repeat draws it still. Billboard and LOD rows
     are skipped; guest is unchanged. The camera's previous matrices, jitter, history resets and Streamline inputs were per
     render already. New config `mvec-turn` (player turning at cap 30, TAA and DLSS): smeared before, as sharp as guest
     after. Open (snap7-mvec2): renders whose upload runs between the next update's start and its publish draw objects one
     update ahead of the camera (5-10% of renders at cap 30, 21% at cap 240); a fragile `FrameGlobals` release timing.
     Merge checks 9/9 and 10/10.

## 2026-11-28: lock-free renders, B5 audit, float-index clue, flicker check, water fixed (snap7-lock, post-land, snap7-devloss6, post-flicker, snap7-water2; director accepted)

246. **The render thread takes `Renderer::Lock` only for renders that run engine code** (`snap7-lock.md`, L-a..d): window
     changes, TVL volumetric lighting, the inline interface. Otherwise `Frame::Driver::StartRendererFrame` (Begin's CS part)
     plus a ported Begin body (frame flag, jitter through its current call target, shadow-state reset) run lock-free, and the
     engine's Renderer::End is called without the lock (its body touches only render-owned memory; SSE Display Tweaks
     patches its limiter). Before, every render took the lock (2-3.4 s held per 10 s, up to 21 ms); now 0 in steady play,
     so repeats can no longer starve game-side holders (decal manager, texture purge, save screenshot, cell purge).
247. **B5 is wrong placement rows** (`post-land.md`): after a coc back outside, the producer's placement rows can hold other
     objects' or stale transforms (9,808 of 9,852 wrong in one repro; geometry right; persists until the next coc). A
     per-shot native audit (`Diagnostics/Scene/FrameAudit.cpp`, kept on) names whose place a wrong row holds; new config
     `land-cocs`. Cause open (snap7-mvec2, which restructures sampling). The D3D12 grey-land start shot is a separate texture
     import stall; white land and a `FrameView::GetSunCandidates` game-thread race go to post-small.
248. **The render-thread device loss reads a descriptor heap index from float data** (`snap7-devloss6.md`): every fault
     address in all rounds is heap base 0x14610000 + index x 16 with the index a float (0.571 in 19 runs; 0.51-0.62; exactly
     80, 50, 640, 2048). BasicRHI retries the fault query for 3 s after a loss (it failed with -13 before the driver marked
     the device lost) and decodes float indices in the report (BasicRHI snap7/devloss6). Ruled out: stale view refs (poison
     never fired), graph teardown, CPU slot lifetimes, missing cross-epoch barriers. Trigger: the first frames after a DCLF
     graph attach. The interim wait stays (snap7-devloss7).
249. **cs-test checks frame-to-frame flicker** (`post-flicker.md`; the user asked for it after the water flickered). A
     `burst` step captures consecutive rendered frames render-side (labelled render/snapshot/repeat; native costs x1.01-1.16
     frame time); `flicker.py` scores 40 px tiles for A-B-A spikes and fails a run past `expect.flicker` (max_spike 20,
     max_tiles 8, calibrated so d3d11's worst real case, a turning water wheel, passes). Bursts are in river, taa-water,
     update-cap30, native-interior and a new `flicker-scenes`. Found: the native water flicker (F1, fixed below) and one
     broken D3D12 repeat frame in Dragonsreach (F2, post-small).
250. **The water renders correctly again** (`snap7-water2.md`). After a resize, `MainBuild::BeginRows` clears every DCLF
     material and pipeline row and a resident region rewrote only the pairs its logs named, so the water's pairs read the null
     descriptor (dark, rippled river): a region that saw a newer clear count now resolves every pair once. The native water
     blend took its normals parity from the live frame counter while the mask wrote from the snapshot's, so the river vanished
     on every other snapshot (with or without a resize): it now uses the snapshot's counter. Dynamic Cubemaps fell back to the
     no-sky cube on repeats (no faces drawn): a repeat keeps its snapshot's choice. native-river's worst flicker spike 51.7
     (64 tiles) -> 2.6 (0); resize references retaken with the river right, guest's added. Merge checks: 10/10 on lock,
     8/10 on land/devloss6/flicker (native-river failing on F1 as intended; cadence-drop-cells' coc did not take once), 10/10
     with the water fix. That cadence shot (camera at (0, 0) with only LODs loaded because the coc had not taken: not a bug
     itself) also showed scattered white squares that may be real corruption (post-corrupt).

## 2026-11-28: retired tickets return their scene; each render draws its ticket's rows (snap7-mvec2/2b; director accepted)

251. **A ticket that retires without handing its DCLF scene to a render puts the scene back in the post**
     (`snap7-mvec2.md`). A routed game half takes DCLF's scene fragment into its `FrameTicket`; a ticket can retire unrendered
     (the cadence skips its snapshot, or a main-thread frame such as the loading-menu hold replaces it), and the scene was
     lost. The scene builder builds only after a Begin took the last scene, so it stopped; the frame revision planned after
     the `Interior` change waited forever for a fragment, the staged interior graphs never attached, and DCLF drew the
     exterior publication with the interior camera through every later load (Dragonsreach "drawn as the exterior", the coc
     that "did not take", and the white squares). `FrameTicket::~FrameTicket` returns an untaken scene through
     `Revision::ReturnPostedFragment` (fills only an empty post, skips a scene older than one a Begin already took). A frame
     revision not adopted 600 frames after it was planned logs what it waits for; the load hold's stall line shows the claims
     gate. Forced repro: 2/6 stalled before, 0/5 after. The extra shadow-mask view reference only shifted timing.
252. **Each render draws exactly its ticket's object state** (snap7-mvec2): rows reach the GPU only through staged records
     applied in ticket order, so no upload sends a later ticket's rows (counter 0 at cap 30 and cap 240; mvec-turn sharp).
     Grass wind time steps once per render (keyed on the commit's scene step), and new tables start without wind motion.
     Menu scenes keep the engine's previous bones (one render per update, no TAA). Open, with post-corrupt: on repeats, the
     player's arm drawn black once (A), Dragonsreach fires purple-blue (B), Riverwood mist missing once (C); an
     update-cap240 turn shot once had the camera pointing at the ground with no player. cadence-drop-cells now restores health
     and closes the Health Low tutorial like the other pinned configs. Merge check 9/11 (cap240 passed on rerun; cadence was
     the tutorial), cadence 2/2 after the config fix.

## 2026-11-28: game half's frame for sun candidates; F2 narrowed (post-small, post-small2; director accepted)

253. **The game thread reads the game half's frame** (`post-small.md`): `PrimaryCull::AtUpdateEntry` called
     `FrameView::GetSunCandidates` on the render side's `renderFrame`, which the render thread can replace (a crash after a
     `dclf:cull` toggle); it now reads the game half's frame. A load hold released with no progress logs the texture
     requests not answered (by stage, the oldest eight with file, source and window state); the D3D12 import stall did not
     return in 22 runs. The white land is probably fixed by decision 250's row rewrite after a clear (35 coc-outs clean).
     F2 is real on Vulkan and D3D12: on repeat renders the depth prepass culling drops most of the near scene (sky shows);
     not occlusion, portals, async compute or skipped epochs; the cull's camera/inputs from the latch are the suspect
     (post-f2). New config `dragonsreach-bursts` reproduces it. Merge check 7/7.

## 2026-11-28: the interim wait covers renders made while parked (snap7-devloss7b; director accepted)

254. **The render thread's first depth commit after a park waits for what the game thread rendered meanwhile** (DV7-a,
     `snap7-devloss7.md`). The interim wait was per thread (`t_lastRender`), so the render thread's first render after a
     load hold waited for nothing; most recent losses were at that handover. `OnPublished` releases the park and stores the
     game thread's submitted GPU point, which the render thread takes as its last render. Deleting the wait brought the
     resize loss back, so it stays. Without it, losses are now 2 in 30 world runs. Caught: a CPU-pipeline Z-prepass texture
     index read from a material row holding a negative float (the row ref named a buffer not holding a material row there);
     a GPU-path z.depth index 33249.0 (a world coordinate); a steady-play GPU-path loss after a teleport. Ruled out:
     frame-arena regions read after retirement, the retirement clock running ahead, mismatched animated-row copies, row
     offsets past the installed rows. New stress config `graph-switches` (trips a Cloud Shadows ">32 faces" fatal at a
     handover: post-fatals). F2's cause is a different race (post-f2: the CPU fade stage's kick copies
     `PortalViews::Encoded()` on the render thread while the game thread rewrites it). Merge check 6/8: native-interior and
     cloud-shadows lost the device with the wait in place (snap7-devloss8).

## 2026-11-28: post-load and repeat corruption fixed; bursts after loads (post-corrupt; director accepted)

255. **Corruption found with post-load bursts** (`post-corrupt.md`; the user asked for real corruption to be fixed,
     including one-frame flickers after loads). Guest drew the world under the loading menu the load hold keeps open for
     ~30 frames after every load (black land, untextured player, the old cell's LOD): guest now holds its presents while
     the menu is kept (PC-b); its load-out burst went from spike 127 (81 tiles) to 0.77. Native repeats drew animated effects
     from the wrong material row (purple Dragonsreach fires, Riverwood mist missing for a frame): texture-transform rows were
     sampled from the newest installed list across threads and sent as they stood, while a repeat keeps its ticket's older
     payload; now the game half reads the values at each frame start keyed by material and each upload builds the rows for
     its own render's list, with per-render pools (PC-c). snap7-devloss8 reports this mismatch also triggers the device loss
     (resize 5/5 without the interim wait). A freed Advanced Skin material-table row now waits 16 captures before reuse
     (PC-d; the black arm on a fresh render after repeats, cause inferred). A "Compiling Shaders 0/0" card no longer flashes
     after loads. The white squares came from the stalled scene fixed in decision 251. Bursts with `expect.flicker` added
     after loads in cadence-drop-cells, native-interior, land-cocs, native-tour, first-person-switch, menu-scenes and
     update-cap240 (the save's load is burst after the pinned steps; quick keeps none: the guard fight flickers in every
     mode). Open: a rare fresh frame without sunlight then a slow recovery (seen twice); a small one-frame pose jump in guest
     and D3D12 load-save bursts; cadence idle motion near the 20 limit. Merge check 11/11 (native-interior Vulkan and
     first-person-switch left out: they fail on F2 until post-f2 merges).

## 2026-11-28: Cloud Shadows scratch sized for a frame; tap-error detail; a menu crash is the engine's (post-fatals; director accepted)

256. **Cloud Shadows' layer scratch holds a whole frame's reads** (`post-fatals.md`). The fatal "a run's layer operations
     read more than 32 faces" was a real count, not a handover leak: after a load the other faces' masks still hold the
     previous cell's weather, so each new layer's propagation copies read from different faces; four or five new layers
     exceed 32. `kScratchSlots = kLayers*(kFaces-1)+kFaces` (166; ~10.4 MB of R8 at 256x256); the fatal stays as the
     invariant and prints the queued ops (a bigger scratch rather than direct reads, which could race between undivided
     face dispatches). graph-switches passes. The "uncovered epoch" tap error did not reproduce in six stressed runs; its
     message now names each uncovered epoch's shape and recording state, the revision's versions, the payload pools, the
     CPU-pipeline flag and the batches. A crash on the loading-screen thread is the engine's: `BSDirectInputManager::
     GetDeviceData` (AE 68678) ignores a failed DirectInput read and Poll reads unwritten entries; no CS change. Merge check
     7/7 (native-tour logged a fault address while passing: snap7-devloss8).

## 2026-11-28: the render side reads its ticket's portal walk (post-f2; director accepted)

257. **Native's render side reads the main portal walk from its ticket** (`post-f2.md`; F2). Dragonsreach draws through
     DCLF's CPU pipeline; the CPU fade stage's kick copied `PortalViews::Encoded()` on the render thread while the game
     thread's next `Main::Update` walk rewrote it in place, so about one repeat render in 1,500 culled most of the near scene
     (portal test rejected 1744 lanes instead of 937). The room map behind `ProgramOf`/`ProgramsVersion` had the same race.
     The game half puts its main portal context in `TicketPart::Portals`; `PortalViews::FrameContext()`/`FramePrograms()`
     give native's render side the ticket's context (guest and same-thread frames read the last walk); the room map is
     immutable, replaced whole on a graph change. `Encoded()` and `MainContext()` log once when read off the walk's thread.
     dragonsreach-bursts: 0 breaks in 48 bursts (Vulkan and D3D12, frustum and occlusion). Open (post-stamp): StampFrustum's
     "in view last frame" is stamp-1 though consecutive renders' stamps can differ by 2; the GPU programs publication still
     falls back to `Encoded()`. Merge check 7/9: native-interior and first-person-switch pass again; flicker-scenes' river
     caught a fresh render without sunlight (post-sun) and cadence-drop-cells' load into Dragonsreach a ghosted fresh frame
     followed by a repeat without the player (post-ghost).

## 2026-11-28: sky light colours published once; per-burst flicker limits (post-sun; director accepted)

258. **The rare native render with no sunlight was a race between Physical Sky and Sky Sync** (`post-sun.md`). Physical
     Sky's per-render `Reset` (render thread in native) cleared `SkySync::workingLightColors` and refilled them ~130 lines
     later; the game thread's Sky::Update override read them, and an update in the gap kept the weather's sunlight (about
     five times dimmer) for one snapshot, fresh render and repeats. `Reset` now builds the colours locally and publishes
     them once under a lock; the reader copies. A sun watch at native's world masks logs any sun input change (on change,
     capped; PS-a). The guest/D3D12 pose jump after the save's load is the game's own animation (plain D3D11 shows it).
     cs-test takes `[expect.flicker.bursts.<name>]` limits: cadence-drop-cells' load-riverwood gets 35 for real camera
     settling (the missing mist it guards scored 57-79; PS-b); menu-scenes stops the guard fight and waits out the swing.
     The second CS-state race in a day: post-race sweeps the features for more. Merge check 8/8.

## 2026-11-28: "last frame" is the last render that stamped; GPU portal programs from the frame walk (post-stamp; director accepted)

259. **"In view last frame" for the main-camera fade test is the last render whose main camera stamped** (`post-stamp.md`).
     Both culls took it as stamp - 1, but render steps share the game half's counter, so in 19% of renders the previous
     render was not stamp - 1 and every far fade-tested lane without a serviced root verdict was hidden (staying hidden via
     `wasHidden` until back within fade distance). `Direct::MainStampBefore(stamp)` tracks it on the render owner; the CPU
     cull carries it in `CullFrame::previousStamp`, the GPU path in `BuildDrawsLatch::previousVisibilityStamp` (latch 400 ->
     416 bytes); a render that drew no DCLF work keeps the history of the one before. The GPU portal programs publication
     reads `PortalViews::FramePrograms()` like the CPU path; `PortalViews::Encoded()` and `CasterBoards::portals` are gone.
     Merge check 10/10 (D3D12 quick on a rerun after a harness slot-lock error).

## 2026-11-28: the render-thread device loss is fixed; the interim wait is deleted (snap7-devloss8, post-corrupt; director accepted)

260. **The device loss was the animated material row copy read past the rows its render wrote** (`snap7-devloss8.md`).
     Draws with an animated material row read it from the frame's `animated-material-rows` copy, at the row the material
     header names; nothing checks it. The texture-transform pools were kicked on the game half against the list the render
     thread had installed at that moment, so after any payload change (load-hold release, graph switch, resize clear, new
     cells after a teleport) the render's material rows used the new numbering while the copy was planned and sized for the
     old list: rows past the old count were never written and fresh backings held other frame values (placements, tree
     wind: the float "heap indices" of decision 248). Per-render texture-transform rows (decision 255, PC-c) fix it, and the
     interim wait (decisions 229, 254) is deleted (DV8-a); no bounds check in the shaders (DV8-b: it would only hide a future
     mismatch). No device loss in 31 world runs without the wait (resize 5/5); fps the same on Vulkan (143.6 -> 143.3),
     D3D12 88.7 -> 91.0 (Dev-Fast, CPUs busy). The render thread now runs fully asynchronously in routed frames.
     Broad suite without the wait: 21/22, no device loss; menu-scenes hung once (game thread in `GraphHost::Async::
     WaitTicket` on an unrouted frame, host thread with one unread message, render thread parked; 2 reruns passed: post-hang).

## 2026-11-28: cross-thread feature state swept (post-race; director accepted)

261. **Six more CS-state races between the game and render threads fixed** (`post-race.md`, with a thread map): Effects11's
     common data (refilled by game-thread sky hooks under render readers: now render-side only; PR-a: in native the game side
     grades the sky with the render side's last Effects11 factors), WeatherManager's location weather map (published whole),
     Interior Sun's shadow cull arrays (cleared at the game-side capture, PR-c), Physical Sky's storm replacement (an
     immutable object published with the light colours), Skylighting/Dynamic Cubemaps load-end resets (atomics), the sun
     shadow mask (built locally, stored once). `Utils/ThreadSide` (`ExpectRender`/`ExpectGame`) logs once per call site when
     owned state is touched from the wrong side (PR-b; never in guest or while parked). Left with reasons: toggle-only flags,
     editor/debug paths, CS_DCLF=0-only code; render-thread engine reads noted for their owners. The lab cannot exercise
     these races (no ENB preset, location weather, authored storms or sunlit interior). Merge check 9/9, no ThreadSide line.

## 2026-11-28: the tonemap owner per render frame; handoff document (post-ghost, post-handoff; director accepted)

262. **The tonemap owner is resolved per render frame from that frame's menus** (`post-ghost.md`, PG-a). The game thread's
     Post Processing capture read the render side's cached owner (`State::GetTonemapOwner`, cleared after Present); after a
     load hold the main thread cached the vanilla owner from the hold's loading menu, so the render thread's first render ran
     no Post Processing chain and the vanilla bloom drew a bright blurred ghost of the hold's view. The capture calls
     `State::TonemapOwnerFor(menus it captured)` (no cache), and the render cache is keyed on `Snapshot::Render().frame`;
     guest had the same one-frame wrong owner after a menu change. The player missing on the next renders after a load is
     the engine's camera turning to the player's heading once the loading menu closes (PG-b). Merge check 10/10.
263. **The render-thread work has a handoff document**: `docs/development/render-thread-handoff.md` (architecture, file map,
     a routed update step by step, the rules with their decisions, testing and debugging, performance, open items), linked
     from AGENTS.md, the docs index and the roadmap; the roadmap shows phases 0-7 and the after-phase-7 steps done. Stale
     comments it found are fixed (PrepareRouted, the cadence switch text, the snapshot retire wording).

## 2026-11-28: the menu-scene hang is a driver-side reset wait; diagnostics added (post-hang; director accepted)

264. **The one menu-scene hang (1 in ~14 runs) is a three-way wait ending in the NVIDIA driver** (`post-hang.md`). The game
     thread waited in `GraphHost::Async::WaitTicket`; the host thread was blocked on the persistent sequencer mutex
     (`SynchronousAdmission::PrepareFrame`), not asleep; the submission thread held the sequencer while recording an inline
     late batch and spun 15 s in `vkResetCommandBuffer` because the driver still saw the list's last submission as pending,
     while the GPU was idle and every host timeline complete. Not the deleted interim wait (render-thread only), not a missed
     wake, not ownership, not the copy-queue stall. Not reproduced in 19 runs, so no fix (PH-a: no guessed wait). BasicRHI
     (branch post/hang) now keeps a 64-entry submit log per queue, logs a critical line when a list is reset or resubmitted
     while its last submission is pending (a reached signal counts as complete) and when a timeline signal does not rise,
     and the hang report lists each queue's pending submissions with "NO SIGNAL SUBMITTED" waits (PH-b/c: log only, always
     on). None fired in 16 runs. Also seen: an intermittent invalid-write device loss at menu-loading's held frame copying
     `kPLAYER_FACEGEN_TINT` to a native texture (post-tint). Merge check 8/8.

## 2026-11-28: GraphHost attaches rebuilt epochs at the hold's end (post-epoch; director accepted)

265. **The "uncovered epoch" tap error after a staged DCLF attach came from ORG's GraphHost** (`post-epoch.md`; ORG branch
     post/epoch). `ReplaceAsyncInstances` held the host's thread with a Detach, swapped in the staged graph, released the
     hold and only then posted an Attach with the new generation; a recording request the host took from its queue in that
     gap saw its epoch paused with no staged graph and was dropped, even for the build that had just attached. DCLF keeps a
     drop until its inputs change (`KeepUntilNewKey`), and staging then attaching one build leaves the generation sum alike,
     so those epochs sealed with "recording none". The owner now writes the rebuilt instances and generations into
     `Async::attachAtRelease` while the host's thread holds; the host applies them in the Detach handler right after the
     release, before reading anything else; the Attach message kind is gone. Reproduced with host-slowing hooks (old code:
     the exact fatal; fix: 102 detaches, no drop). Open: an attach made inside another hold swaps the graph without detaching
     the epoch. Merge check 9/10: land-cocs hung with the decision-264 signature (a CS worker spinning in the NVIDIA driver's
     `vkResetCommandBuffer` while every queue's progress is complete; none of post-hang's pending-reset or timeline lines
     fired, so ORG did not reset a pending list: post-hang2).

## 2026-11-28: face tint copies hold their textures; fault reports name placed images (post-tint; director accepted)

266. **The face-tint bake holds references to the textures it copies** (`post-tint.md`). The bake kept raw
     `ID3D11Texture2D*` from the game-side capture and the render side copied between them a frame or more later; a released
     and recycled handle could name a smaller texture and write out of bounds (fits the one menu-loading invalid-write loss,
     run 1128-120126, not proven: 0 losses in 10 runs). Both are `winrt::com_ptr` now; the tint copy checks shapes and is
     fatal on a mismatch (PT-b); `NativeDevice::RecordCopyRhi` drops and logs an image copy whose region falls outside a
     subresource, as D3D11 does (PT-a). BasicRHI (branch post/tint) lists, at a fault, the live images placed in the memory
     holding the address (image or unbound gap, nearest below/above) and any recently destroyed image that covered it.
     Merge check 8/8.

## 2026-11-28: command pool use audited; a recording list is ended before its reset (post-hang2; director accepted)

267. **The driver-side reset hang is not a command pool threading violation** (`post-hang2.md`). Sample 2 (land-cocs) had a CS
     worker spinning in the NVIDIA driver's `vkResetCommandBuffer` with every queue's progress complete and none of post-hang's
     checks firing. The audit found `org::CommandListPool`, the copy uploader, DCLF's preprocess pool and D3D12's allocators
     externally synchronized as the spec requires; a thread-safety validation run logged nothing. BasicRHI (branch post/hang2)
     ends a recording list before resetting it (NVIDIA's confirmed race on resetting a buffer still recording; DCLF's
     preprocess lists hit it four times at startup), and logs frees of pending lists, secondary/primary misuse and timelines
     destroyed while named by a pending submission (PH2-a: log only, always on; PH2-c: no wait or retry). Not reproduced in 21
     runs. Lead: both samples began 0.1-0.2 s after GraphHost's deleter thread tore down replaced graphs right after staged
     builds attached. The handoff document's open items carry the final status. Merge check 9/9.

## 2026-11-28: the per-file Release build is clean again (rel-relbuild; director accepted)

268. **`ShadowEpochs.h` includes DCLF's shadow `Internal.h`** (`rel-relbuild.md`). `ShadowPayload.h` is not self-contained:
     `Internal.h` includes it after the types it needs. `ShadowEpochs.h` included it directly, so the per-file Release build
     parsed it without them (the unity Dev-Fast build hid it). The whole AIO target now builds in the Release preset at /W4
     /WX with LTCG; the Release DLL passed native-vulkan+quick, guest+quick and native-d3d12-quick. A fresh worktree needs
     `extern/dxvk` and `extern/Streamline` initialised recursively, plus Streamline's plugin DLLs, before a Release AIO build.
     `CS_SNAPSHOT_CADENCE`'s description now says what it does with the render thread. The Tracy "startup zones only" report
     did not reproduce on the Release build (457 CS zone names in a 6 s capture). Merge check 1/1.

## 2026-11-28: native's render side makes no engine writes (rel-writes; director accepted)

269. **The engine writes and calls left on native's render side moved to the game side or became CS state**
     (`rel-writes.md`). Volumetric Lighting: native never runs `ApplyEngineVL`; the capture takes on/off from CS settings
     (RW-a: the console's TVL path renders at the INI quality). Unified Water: the `BSWaterShader_SetupGeometry` hook writes
     nothing in native (DCLF's water port computes the values). Physical Sky: thunder sounds through `GameThread::Run`;
     storm replacements carry form ids resolved in the capture; the lightning ground pick (a Havok query) runs on the game
     thread from the same seed (RW-d). Landscape Seams Fix's `Reset` runs in `State::WriteCsEngineState`. Advanced Skin's
     geometry prune runs at the capture; Horizon Fix's plugin setters are posted. Skin wetness is a snapshot block
     (`BlockId::SkinWetness`) filled by the capture; its only native caller was DCLF's game half, which had read live actors
     and render-side state (RW-b: guest reads the same block; a fade starts when the actor enters the process lists).
     Native's Sky::Update hooks grade from `Building()` through a thread-local factor scope (RW-c), which removes the
     one-snapshot Effects11 lag; the other Effects11 races were reviewed in code only. Open: a dim sun for some updates after a
     load (seen 78 updates once under CPU load, 4-5 normally), Skin's `Observe` parent walk and Horizon Fix's far-water read
     on the render side, live engine reads in debug panels.

## 2026-11-28: attaches inside a GraphHost hold throw; reset-hang diagnostics (rel-hang; director accepted)

270. **The reset hang has no CS-side ordering cause found; attaches inside a hold are forbidden** (`rel-hang.md`). Teardowns
     now log the driver calls made on every thread while they run: over 434 teardowns they freed 14,780 lists under their
     pools' claims while other threads made 15,476 resets in other pools, which is legal; no structural change (RH-a). Both
     hang samples began in the first frame after a render ownership change; only one was near a teardown. BasicRHI (branch
     rel/hang) names any `vkResetCommandBuffer` running 1 s or more in the hang report, with its list's last submission (RH-c:
     always on). `StageEpochGraph`, `AttachEpochGraph` and `AttachStagedEpochGraphs` throw inside a hold, and the in-place swap
     branches are gone (RH-b; decision 265's open item), with a unit test. 34 clean menu-scenes/land-cocs-class runs across
     post-hang, post-hang2 and rel-hang. Next hang: read the long-reset line, then send the NVIDIA draft (rel-hang section 4).

## 2026-11-28: native resizes run no engine code and take no lock (rel-resize; director accepted)

271. **A native window resize is CS's port, not the engine's Begin body** (`rel-resize.md`; D-1, TH-j). The WindowProc hook
     notes the client size on the game thread (`RenderThread::NoteWindowResize`), writes the render target manager's entry 0
     for the camera aspect and puts the size in the snapshot; a minimized window is not a resize (RZ-d). The render side's
     resize event resizes the swapchain and CS's targets from `SizesFor`, a port of `BSShaderRenderTargets::Create` (RZ-a),
     rebuilds kSAO_CAMERAZ and its mips, and writes the manager's property tables (RZ-b). Engine screen size and the frame
     buffer viewport reach the game thread at the revision's adoption (RZ-e). `BeginChanges` and the "window" lock reason are
     gone: window-resize-stress went from 8-12 locked renders (up to 99 ms) to 0 on Vulkan and D3D12. Every native launch
     compares the port's sizes with the engine's at the startup size and six probes, fatal on a difference. Menus follow the
     new size: cursor bounds, position and speed are updated in the same game-thread task (RZ-c; decision 238 was a real bug;
     new cs-test step `cursor`). `cs.upscaling.copy-to-main` draws its whole target; the post chain's output and guest's
     latched passes still rely on BasicRHI's clip (rel-resize2 follows up, with targets the startup set did not make).
     Merge check 5/5.

## 2026-11-28: walking stalls attributed; an exterior cell step is no teleport (rel-stall, director; director accepted)

272. **Stalls while walking are measured with the stall probe; a cell crossing no longer resets histories**
     ([stall-attribution.md](stall-attribution.md), `rel-stall.md`). `CS_STALL_PROBE=1` times each update's engine and CS parts,
     every serving-thread frame job and each Present's render parts; `route` walks a fixed route (`stall-walk`). On quiet CPUs no
     mode has an update gap over 100 ms while walking; the engine's worst are the Partial Terrain Manager Update job (17-48 ms,
     waited on as WaitForJobTask #2) and grid shifts (12-19 ms). The render thread's 40-70 ms gaps were SSGI history rebuilds:
     `Publication.cpp` added `Event::Teleport` on every cell change. Now a cell change counts only when the player enters an
     interior or another worldspace; a jump inside a worldspace still shows as distance. Walk render gaps p99 15.8 ms, one of
     58 ms. Engine-side fixes (terrain job, land vertex preload, spread attach) belong in a companion engine-fix mod.

## 2026-11-28: game-thread spikes: seam imports off the game thread, retire lane budgeted (rel-install; director accepted)

273. **The DCLF spike was Landscape Seams Fix's inline texture imports; the retire lane stays on the main thread with a budget**
     (`rel-install.md`). Seam textures go through `GpuTextures::Request` on the import thread with a per-view binding cache; a
     quad draws without seams until bound (rule 19). Ghidra: collision-object and node destructors touch engine globals and the
     Havok world unlocked, so rule 14 holds and nothing moved to a worker. The engine lane drains within 2 ms per update, with
     floors (1/64 of the backlog, anything 240 drains old), drains fully while the loading menu is open, slices batches (one
     owner, 64 references per entry) and frees a subtree one level per drain. `cs.game_frame` max 22 -> 4.9 ms walking; the
     lane after a coc 65.5 -> 2.0 ms. Retire stats stay flat over 12 loads.

## 2026-11-28: the third-person body's visibility is per ticket; pacing before adoption (rel-pov, rel-latency; director accepted)

274. **The player's third-person root hidden bit travels with the ticket** (`rel-pov.md`). It reached the draws only through the
     frame revision, so a pov switch hid the body 3-4 updates late and showed it up to 10 late. `FrameSnapshot::thirdPersonShown`
     is captured with `firstPersonShown`; FrameGlobals carries the root per ticket; `ClassifyFrame` keeps its members resident;
     the ticket's sampling job writes `kHiddenBoundRadius` (-1) into rows under the hidden root and `MarkDue` resamples on a flip;
     `BuildDrawsCS` and the CPU lane test drop negative radii (P-1..P-3 to confirm). Rule 10 now covers visibility that pairs
     with the camera.
275. **Native present pacing runs before snapshot adoption** (`rel-latency.md`, `rel-pov.md`). It ran after the record, so every
     render drew a snapshot taken before a 4.6 ms wait. Snapshot age at Present 14.0 -> 9.3 ms at cap 60 and 23.5 -> 17.7 ms at
     cap 30; record end to Present 4.9 -> 0.8 ms. A camera side channel (1.7-2.5 ms, breaks rule 10), adopting later in the
     frame (about 0) and a GPU late latch were measured or judged and not taken. Merge check 10/10 (/O2 build).

## 2026-11-28: the engine's look input lag is two updates (rel-enginelat; director accepted)

276. **A look poll reaches the camera two updates later, for two reasons** (`rel-enginelat.md`). The "Poll controls" frame job
     (AE 36578) runs after Main::UpdatePlayer, so it feeds the next update; there `PlayerCharacter::Update` builds the camera
     before the movement agent (`MovementHandlerAgentPlayerControls`) turns `lookInputVec` into yaw, so the camera shows it one
     update later still (third person chases `targetYaw` at `fChaseCameraSpeed`; first person follows the first-person root).
     Measured the same in native, guest and d3d11. Poll to Present: 41.8 ms at cap 60, 71.1 at cap 30; CS's share about 6 ms.
     Polling at the player update's start (`CS_LOOK_SAME_UPDATE=1`, a diagnostic experiment) saves one update (41.8 -> 29.3 ms);
     re-running the camera before capture was rejected. Render-side late look is the fix for the rest; its latch is the poll two
     updates before the snapshot's UpdatePlayer. Product choices (early poll in CS or a companion mod; late look next) are the
     user's.

## 2026-11-28: Dev-Fast builds render exteriors unshaded (rel-white; open)

277. **Fresh Dev-Fast builds render DCLF's GPU-driven exterior pipeline unshaded (white albedo, flat normals, AO only)**; /O2,
     Release and incremental builds made before the 20:56 reconfigure render correctly. Not a merge, not the shared caches or lab
     state: a CS translation unit compiled at /Od. Under investigation (rel-white). Until fixed, merge checks use an /O2 build of
     the main checkout (`build/Opt`, `-DSC_DEVFAST_OPTS=OFF`), and land-cocs exteriors need a look (no references).

## 2026-11-29: a Camera Latency Fix core feature with early poll and late look (user)

278. **Both camera latency fixes ship in CS as one core feature, "Camera Latency Fix"** (user). It holds the early input poll
     (decision 276: poll at the start of the player update, saves one update) and render-side late look (the snapshot camera
     rotated by look input the snapshot does not contain yet, decided in decoupled-input-streaming.md and rel-latency.md). A new
     feature under `src/Features/`, bundled (CORE), with user toggles. Director's defaults, to confirm: the early poll works in
     every mode (it is an engine-side change that helps any renderer), late look is native only (it needs the render thread);
     the feature enters at Beta 0-2-0.

## 2026-11-29: the Dev-Fast whiteout was a string-literal pointer compare (rel-white; director accepted; closes 277)

279. **Nothing compares or keys by string-literal pointer; compare by text** (`rel-white.md`). DCLF's `SameState`
     (`DrawPipelinesImpl.h`) compared `(const char* name, value)` field lists including the name pointers, each list from its own
     `StateFields` lambda instantiation. /O2 pools literals (/GF), Dev-Fast's /Od does not, so every pipeline became its own state
     class (2048 instead of 64) and exterior GPU-driven Lighting draws wrote nothing to the G-buffer (white albedo, flat normals,
     AO only); interiors use the CPU pipeline. Fresh Dev-Fast builds of every revision failed; incremental builds hid it until the
     20:56 reconfigure. Names now compare by text with the values. The sweep fixed three diagnostic dedupes the same way;
     PhysicalSky's global `TextureManager` is now `NdfTextureManager` (a one-definition clash with Effects11's, exit-only). Merge
     check 5/5 on Dev-Fast. Open: land-cocs needs shot references (it passed while white).

## 2026-11-29: the backward flicker while walking is the engine's camera collision (rel-judder; director accepted)

280. **A one-frame backward flicker of the player while walking is the third-person camera's collision, not CS**
     (`rel-judder.md`). Over walks in native (cap 60 and 30), guest and d3d11, no game position (location, 3D root, root bone,
     character controller, camera) ever stepped back, and the drawn body was never from a different update than its camera: the
     camera is built in `PlayerCharacter::Update` from the 3D root, and the engine moves the root later (the "Non render-safe AI"
     job, AE 40522), after the world view; native samples rows before that. The flicker caught in a burst: running past a thin
     tree, the collision cast (AE 0x1408e8640, from `ThirdPersonState::Update`) snaps the camera 42 units in one update and eases
     it out over about 60 ms. Path-dependent (1.8/min in one route, 0 in others). Not CS's to smooth (decision 8: the camera is
     game logic); a companion engine-fix mod could limit the pull-in rate (risk: brief clipping into thin obstacles; camera mods
     that replace the cast opt out). The earlier "vanilla" conclusion was not written down anywhere. The stall probe now records
     player and camera positions per update and render (`tools/cs-test/judder.py`, `judder-walk`).

## 2026-11-29: Camera Latency Fix (rel-camfix; director accepted; user decisions pending)

281. **Camera Latency Fix brings look input to Present from 38 / 68 ms to 4 / 9 ms at cap 60 / 30** (`rel-camfix.md`, decision
     278; /O2, p50). A core feature (`src/Features/CameraLatencyFix*`, `features/Camera Latency Fix/`, Beta 0-2-0, off by default)
     with EarlyPoll, LateLook, AutoDisable and MaxCorrectionDegrees. Early poll (every mode): input polled at the start of
     `PlayerCharacter::Update` in updates that run frame jobs; the Poll controls job (SE 35575 / AE 36578 +0x23) skips its poll, so
     there is one poll per update; the `CS_LOOK_SAME_UPDATE` experiment is deleted. Late look (native): a detour on
     `BSWin32MouseDevice::Poll`'s GetDeviceState is the only mouse reader; a `LookCamera` snapshot block carries what the snapshot
     consumed (yaw through the previous update's poll, pitch through this one's), the game's gains (yaw from INI and the movement
     agent, pitch learned) and lock conditions (menus, non-player camera states, kill moves, animated camera, disabled controls);
     `FrameCamera` builds the drawn camera once per render (third person orbits the pivot), previous camera stays the last drawn,
     the portal walk widens by the correction limit, `HistoryBreak` renders draw uncorrected; a residual monitor turns late look off
     above 50% residual over 60 updates. The right stick counts as mouse counts. DCLF: first person draws with the first-person
     camera block the game half took (`OwnsFrameConstants` for every view), which ends the 15 px arm swim with the world; shots
     match d3d11. Merge check 10/11 on Dev-Fast (d3d11+first-person-switch waits for a native-only held frame; its shots match),
     Release /W4 /WX build clean after a C4459 fix, Release runs 2/2. To confirm with the user: C-1 no third-person chase model
     (flicks above about 570 deg/s bounded by the limit), C-3 pitch learned (no pitch correction before the first vertical move),
     C-5 auto-off sticky until toggled, C-7 Beta off by default. Not tested with camera mods (SmoothCam, TDM, IFPV).

## 2026-11-29: Camera Latency Fix on by default; uncapped updates measured (user; director)

282. **Camera Latency Fix ships enabled** (user): promoted to release (1-0-0, Beta removed). **An uncapped default update rate** (user)
     is held back on branch `hold/uncapped-default` (user, after these measurements): the cores are contended (native, /O2, quiet CPUs, latency-look). Look input to
     Present p50: uncapped with the fix 7.3 ms (1.9-31), uncapped without 12.3 ms, cap 60 with the fix 5.5 ms (1.2-8.8), cap 60
     without 36.2 ms. Uncapped, the game runs about 230-300 updates a second in the look segments and the render rate falls from
     about 176 to 88-170 renders a second; `native-vulkan+quick`'s shot lands mid fade-in after the load 3 of 3 times uncapped
     (lightness 41-47, reference 125) and passes with cap 60. Physics at uncapped rates is untested. Next: one scheduler for the game's jobs, CS's tasks and CS's threads
     (decision 283).

## 2026-11-29: one CPU scheduler for Skyrim's jobs and CS's work (user direction; sched-plan; director accepted)

283. **Skyrim's job lists and all of CS's CPU work run on one oneTBB scheduler; CS's threads become tasks** ([cpu-scheduling.md](cpu-scheduling.md),
     `sched-plan.md`). User direction: a combined scheduler (Skyrim's jobs through TBB), not a worker cap or split, which is wrong
     on every machine but the one it was tuned on. The census (`tools/cs-test/threads.py`, no in-process thread) found about 208
     threads in native; uncapped on 16 CPUs the game ran 6.5-7.5 cores and was over-subscribed in 14-17% of samples, at 4 CPUs
     95-97%; pools are sized from the CPU count as if each owned the machine; TBB never schedules today. Skyrim's job system is id
     Tech 5's job lists with one dispatch point (`NotifyJobThreadForBegin`, AE 69398 / SE 68047) and jobs that carry no thread
     index; non-worker waiters spin on `SwitchToThread` in `JobList::Finish`. Target: W = P - H workers (H: main and render in
     native, main and `dxvk-cs` in guest, main in d3d11), three arenas (frame high, normal, background low capped at max(1, W/4),
     raised to W while no world frame renders), Skyrim's lists dispatched into the frame arena, waiters help then block, the OMS
     executor replaced behind `GraphScheduler`, ORG's submission thread dedicated and outside the count, a 2-thread blocking lane.
     Invariants I-1 to I-4 (runnable threads at most P at p95; main, render and submission ready under 2%; every CS thread in the
     inventory; void when the machine is saturated by others). Director's changes: the main thread is raised only with phase 3's
     Finish hook; phase 3 proves every job runs before `iMaxJobThreads` goes to 1 and checks every SE id and `BSThread`'s whole
     start path; hybrid-CPU arenas wait for phase 7. The uncapped default stays held (decision 282) until phase 3 passes the census.

## 2026-11-29: CPU scheduling phases 0 and 1, census and thread names (sched-p01; director accepted)

284. **Phases 0 and 1 of the CPU scheduling roadmap** (`sched-p01.md`). cs-test's `run.census` records the thread
     census beside a run and writes I-1 to I-4 into `result.json`'s `sched`; `expect.sched` holds the limits, with the new outcome
     `inconclusive` when only I-1 or I-2 limits break on a machine other processes saturate (I-3 always fails). Roles are data
     (`tools/cs-test/data/thread-roles.json`); `run.affinity` simulates fewer CPUs. `sched-census` fails only on I-3; the I-1/I-2
     limits sit in the composable `sched-invariant` until phase 7 sets release thresholds. Every CS, ORG and OMS thread is named at
     its creation site (ORG's public `ThreadIdentity.h`); the native render thread, ORG's submission thread and Skyrim's serving
     thread (raised at kDataLoaded in every mode, VR skipped) run above normal; the main thread waits for phase 3. At 4 CPUs, cap
     60 (both sets quiet): render 4.4-5.3% ready to 0.2-0.9%, submission 3.3-5.1% to 0.7-2.3%, serving 11-15% to 0-0.2%;
     uncapped at 4 CPUs the serving thread went from 28-45% to 0-1.2%. Over-subscription (I-1) and the main thread's waits are
     unchanged, as expected before phases 2-3. Director: the agent's decisions are confirmed as listed in the notes; a new thread
     needs a name and a roles row (handoff section 4).

## 2026-11-29: CPU scheduling phase 5, polling threads retired (sched-p5, sched-p5b; director accepted)

285. **Phase 5 of the CPU scheduling roadmap** ([sched-p5.md](sched-p5.md)). ORG's uploader waits on its timeline instead of a 1 ms
     poll; one process-wide below-normal `ORG deleter` (`org::runtime::Deleter`) replaces the resource cleanup queue and the runtime
     deleter; guest's copy kind aliases graphics, so its copy submitter thread is gone (`WaitForPoints` deleted); DXVK's
     `numCompilerThreads` is `clamp((P-2)/4, 1, 8)`. Census, uncapped, 16 CPUs: the uploader wakes more (about 1,150 against 820
     switches a second) because it now wakes on every submission and completion, at 0.065 cores; the deleter is one thread at
     0.003-0.008 cores. Guest perf-taa 146.9 against 147.0 fps. Warm loads take the same 34.6 s with 3 or 16 DXVK compiler threads;
     the cold case is not measured (the shared driver cache would go cold for everyone), and phase 2's background arena widening
     to W during loads covers it. **Q-7 closed, not CS:** the busy NVIDIA thread is the driver's own shader compiler (`nvgpucomp64`)
     in bursts after world-ready, 16-26 CPU-seconds per run whatever the update rate; it looked rate-bound because the uncapped
     "still" segment is short and falls inside the first burst. The driver's DXCache (4.1 GB) has written nothing since 01:46 and
     may be full (unconfirmed; it needs a driver setting, left to the user). Director: the `dir` stage is an accepted census
     baseline. Follow-ups go to phase 4: the uploader waits on the GPU only when it needs a page or `WaitIdle` waits, the deleter
     takes one post per frame, and sched-census's "still" mark starts a fixed time after world-ready.

## 2026-11-29: CPU scheduling phase 3 step one, Skyrim's job lists counted (sched-p3; director accepted)

286. **Phase 3, step one** ([sched-p3.md](sched-p3.md)): `src/Scheduling/EngineJobs` counts every Skyrim job list round at
     dispatch, at each RunJobsInternal call site and at the job call (a stub with unwind data), in every mode, on AE 1.6.1170 and SE
     1.5.97 (other runtimes log and skip; VR skipped). A round must match the engine's bookkeeping (entries run = entries = the
     engine's current job, end marker present, signal counts 0, no worker at the round's version still inside), and at Main::Update's
     return the stall probe's frame-job thunks (AE) must equal the hook's counts; any mismatch is fatal. No mismatch in 6 AE runs (up
     to 30.5M jobs: quick in three modes, stall-walk native and d3d11, a ragdoll fight) and 3 SE runs (d3d11 quick, d3d11
     stall-walk 8.9M jobs). Submit's inline site is hooked but no run reached it. It stays on as phase 3's proof; the per-job cost is
     one shared atomic increment beside the engine's own CAS. Ghidra (AE and SE): every id phase 3 uses, including SE Wait 68009; SE
     inlines the worker loop (3 RJI sites against 2) and starts one JobThread per logical CPU; `iMaxJobThreads = 0` means 32, so step
     two uses 1. The arena observer, from BSThread's whole start path: GetThreadScrapHeap, a Havok router with a 0x32000 stack, and
     BSThreadEvent start/stop through the engine's source; a non-null JobThread start callback is fatal. No SKSE plugin in the
     modlist hooks the job system. The counts show six workers waking for every list and TES::CellAnimations stalling at a sync about
     700 times a round. Director: the agent's decisions are confirmed (rounds close at Clear, frame-job compare only while the
     serving thread idles, observer through BSThreadEvent). Step two (lists as frame-arena tasks, waiters help then block) waits for
     phase 2. Found on the way: SE native hangs after a DCLF frame tap error on the base build too (handoff open item 18).

## 2026-11-29: CPU scheduling phase 2, the OMS scheduler on oneTBB (sched-p2; director accepted)

287. **Phase 2** (`sched-p2.md`): `org::async::TbbScheduler` (OMS) replaces the Executor behind `GraphScheduler`;
     W = P - H workers (`global_control` W + 1), H from `Engine::GraphMode()` (2 in graph mode, 1 in d3d11). Arenas narrowed
     from the plan's three W-wide ones after the census showed their search cost: frame-critical max(2, W/4); Coordinator and
     Scene as one-slot FIFO strands (order kept exactly); Preparation max(2, W/2); Background narrow (W/4) and wide (W), wide while
     no world frame renders (Q-2, `FrameDriver` sets it each frame); ParallelFor arenas of 1, 3, 7... and W at high and normal
     priority, simple partitioner grain 1 (exact chunks), isolated; Streaming is the 2-thread blocking lane. Observers set
     priority and name workers `CS task worker N`; `leave_policy::fast` through oneTBB 2022.3's parallel-phase preview (overlay
     port `cmake/ports/tbb`, static). One timer thread that only enqueues; `CS_SCHED_STATS=1` is a diagnostic. ORG's
     `CommandListPool` takes over a queued reset. Deleted: the executor's 21 threads, WorkerBoost, WaitBoost, the frame-critical
     raise, ExecutorTaskService, the 20 ms wait; no switch brings the executor back. Census against phase 1 (/O2): main thread
     ready 11-15% to 2.6-3.7% at 4 CPUs uncapped and 13-18% to 6-9% at cap 60 on 4 CPUs; updates at 4 CPUs 156-223 to 187-300 a
     second; render and submission 0-3% ready, renders 166-175 a second. **I-1 got worse on 16 CPUs uncapped (8-11% to 17-22% of
     samples over P)**: idle oneTBB workers searching after each wake burn 2.7-2.9 cores against the executor's 1.1. Director:
     accepted, with that cost taken up after phase 3, which puts Skyrim's lists on these workers and changes the census. External
     enqueue p99 under 64 us, so no launcher thread (Q-4). perf-taa: guest 143 (base 142.6), native Vulkan 146-148. Native D3D12,
     director's same-day /O2 pair on quiet CPUs: base 9e9ab537a 85.6 fps, branch 156.5 fps. Phase 2 is not slower; the base's
     D3D12 number is low against 88.7 on 2026-11-28 builds, and why phase 2 lifts it is not explained. Merge check
     (Dev-Fast, with phase 3 step one): native-vulkan, guest and d3d11 quick passed with the census on, no thread outside the
     inventory. The agent's decisions are confirmed as listed in the notes.

## 2026-11-29: SE native's t98 tap error was a mirror ordering bug; fatals end test runs (rel-sedclf; director accepted)

288. **DCLF mirrors Deferred's sun cascade buffer (t98) from its creation** (`rel-sedclf.md`). `ConstantMirror`
     recorded writes only after a reader started watching, and the one-time empty exemption goes to the first watcher. In SE's
     test save the reflection cube faces read t98 first in the first world frame, after `Deferred::CopyShadowLightData` had already
     written it unwatched: the faces read zeros and the main colour commit hit the "frame buffer t98 is not filled" tap error. AE's
     save draws no cube faces in that frame; any AE scene that does would fail the same way. Not an SE address or layout. Fix at the
     producer: `Deferred::SetupResources` calls the new `DrawcallLimitFix::MirrorFrameBuffer` (rules 19, 21 kept). A probe build
     without the fix brought the error back. **The hang** was `RenderGraph::Fatal`'s modal message box in test runs (the watchdog
     fired 15 s later); `Testing::ReportFatal` now records `failed` with a `fatal:` reason and ends the process in a test run,
     unchanged outside one. Runs: SE native-vulkan quick (world reached, no tap error; only AE's reference shot differs) and
     stall-walk passed; AE native-vulkan and guest quick passed. Closes handoff open item 18. Left: a view epoch still reads zeros
     silently when the exemption applies; any new CPU-written buffer DCLF reads must call `MirrorFrameBuffer` (handoff section 4).

## 2026-11-29: CPU scheduling phase 4, CS threads become scheduler tasks (sched-p4; director accepted)

289. **CS's async threads are scheduler tasks** (`sched-p4.md`). File and lock work (texture streaming's tick, the
     DCLF importer, water cache builds, grass loading, the cache and manifest saves) runs on the Streaming lane; shader compiles,
     DCLF compile submissions, screenshots and ORG's compiler submitter run in the Background arena; grass preparation and
     registry reloads in Preparation; ORG's frame placement on its task service. The compile manager and its 14-thread pool,
     CompletionFlight's fallback thread, the two compiler-thread settings (old values are ignored) and the bshoshany pool are
     gone; OMS services with no submitter refuse work instead of starting a thread. Compile admission is min(background width,
     workers less the normal arena's width), at least 1: without the cap, compiles waiting on DCLF stages took every worker and
     startup never finished. The uploader waits on the GPU only when a completion is needed, including any ticket with a
     subscriber (without that, loads hung with no revision adopted); the deleter wakes once a frame from CS's frame begin. The
     census's "still" mark is 20 s after the scene is set (`wait = "elapsed"`). Census, uncapped, /O2: threads 205 to 174 (16
     CPUs) and 175 to 141 (4 CPUs); CS/ORG/OMS threads 56 to 24 and 45 to 12; main thread ready at most 1.0% on 16 CPUs; I-1
     still fails on 16 CPUs uncapped for decision 287's reason. Cold shader cache 6:06 to 6:27 (+5.7%, the admission cap); warm
     world-ready about 2-3 s faster. Merge check: native-vulkan, guest and d3d11 quick passed. Open: with 3 or fewer CPUs (one
     worker) a waiting compile can still starve the normal arena; the shader file watcher's loop (developer-only) and BasicRHI's
     Streamline prewarm `std::async` remain threads.

## 2026-11-29: CPU scheduling phase 3 step two, Skyrim's job lists run on scheduler host threads (sched-p3b; director accepted)

290. **Skyrim's job lists run as tasks on CS's scheduler, on host threads it owns** ([sched-p3b.md](sched-p3b.md)). A oneTBB
     arena cannot run them: any worker takes any task, and the engine keeps per-thread state in a fixed-size TLS table (capacity
     10 in TES); with 14 workers running jobs, guest and native loads crashed in Job_IO (AE 13238). So the scheduler owns
     K = clamp(W/2, 2, 6) `CS host worker` threads (normal priority, FIFO) inside the same budget, and oneTBB keeps
     max(2, W - K) workers (one oneTBB worker deadlocked DCLF's frame-values upload; one host thread lost a fifth of the updates
     at 4 CPUs). Each list becomes min(usedThreads, entries, K) tasks that join a round only while it is open; stalled tasks
     re-enqueue ahead of the queue within a per-round bound (fatal above it). Wait is replaced: host threads help, other waiters
     block on a progress counter. The main thread does not help (it never ran entries, and some jobs branch on the main
     thread), reversing step one's design; it runs above normal. The observer runs at a host thread's first Skyrim job.
     iMaxJobThreads is forced to 1 through Main's JobThread init call; kDataLoaded checks one JobThread exists. A list that
     waits for another list is fatal (no caller passes one). Every round matched the engine's bookkeeping on AE and SE (up to
     200M jobs per run). Census against phase 2, uncapped: over-share 17-22% to 10-17% (16 CPUs), 71-79% to 31-38% (6),
     91-93% to 79-84% (4); main thread ready at most 1.7% everywhere, 0.3-0.8% at a 60 cap on 4 CPUs (was 6.2-8.6%); update
     rates and WaitForFrameJobs unchanged within noise. Merge check: native-vulkan, guest, d3d11 and native-d3d12 quick passed.
     **Director note:** K is a fixed share, which the user's preference warns against. Follow-up before phase 6: idle host
     threads take engine-safe scheduler tasks, or K adapts to load, so neither side idles while the other has work. Open: I-1
     at 16 CPUs (CBPC's 18 threads, oneTBB's search); 4 CPUs over-subscribes by two at full load; cs-test sets affinity after
     the scheduler sizes itself (check the `[Scheduler]` line in affinity runs, or set affinity at launch); unknown fixed-size
     per-thread tables in plugins.

## 2026-11-29: CPU scheduling, one budget for lists and tasks, prompt sleep, launch-time affinity (sched-p6; director accepted)

291. **One budget for Skyrim's lists and CS's tasks; idle workers sleep sooner; cs-test affinity at launch** ([sched-p6.md](sched-p6.md)).
     Host threads take Preparation jobs when no worker is free (one kept free for the lists), so the fixed K no longer idles
     CPUs and a compile waiting for a stage cannot starve it (decision 289's one-worker case). Each job class has one FIFO and
     one-slot runner arenas, so a job wakes at most one oneTBB worker (an idle arena called in all its slots) and dispatch order
     is exact; oneTBB is patched so an idle worker yields 10 times, not 100, before it sleeps. The worker count no longer
     underflows at 3 CPUs or fewer. cs-test starts the game on its affinity and checks the `[Scheduler]` line's CPU count; the
     census attributes over-subscribed samples by role. 16 CPUs uncapped: oneTBB workers 1.9 to 1.0 cores, the game 1.3-1.7
     cores less at the same update rates; I-1 still fails there on CBPC alone (about 15 of its threads runnable in over samples,
     CS's about 6). 6 CPUs: 17-24% over (p3b 31-38%), more updates. 4 CPUs: 74-75% over (base 79-86%); cap 60 on 4 CPUs 25-29%
     (43-46%). Phase 6 not needed: serving thread, tasklets and Havok uncontended.
     Director merge check: native-vulkan, guest, d3d11, native-d3d12 and 3-CPU quick passed (Dev-Fast); /O2 4-CPU census twice
     with updates uncapped: 74-79% over, walk-end segment 250-272 updates/s, so the lead's single 218-243 walk sample was noise.
     Open: Skyrim jobs still wait beside idle oneTBB workers at 4-6 CPUs (engine TLS limit); K is for phase 7 on real 4- and
     6-core machines; the oneTBB patch must be carried on upgrades; CBPC is third party.

## 2026-11-29: native drew the player with stale poses; the read window waits for its frame values sampling (rel-playeranim; director accepted)

292. **The engine-read window waits for its frame values sampling before it closes** ([rel-playeranim.md](rel-playeranim.md)). In
     native the player's body was drawn with a new pose about once a second at 4 CPUs (85% of updates at 16 CPUs), NPCs on 75%: the
     game animated it every update, but a routed update closed the window right after its game frame, before the sampling job it
     kicked had started, so that job's late chunks were refused and owed to the next window, which refused them again. The race
     existed since the window closes before the publish; from phase 2 the sampling started after the close in most updates.
     `EngineReadWindow::Close` now waits for the window's sampling job (0.3-1.2 ms on average at 4 CPUs); the player and NPC palettes
     are sampled in every update. Cost: uncapped, standing and turning run 10-15% fewer updates at 4 CPUs and 4-10% at 16; capped
     runs are unchanged; shortening the job's start is the follow-up. `CS_POSE_WATCH=1` (with the stall probe) counts pose changes per update on the game and drawn sides.
     Director merge check: native-vulkan, guest and d3d11 quick passed. Follow-up lead: start the sampling sooner, and measure
     the other lease users' refusals (primary cull, classification, fade seeds and bounds, light cull, frame requests).

## 2026-11-29: read window elimination plan accepted; Stage B target is a decoupled simulation lane (re-readwindow + five mappers; user and director)

293. **The read window is replaced by a copy group, and Stage B's end state is a simulation lane decoupled from the main
     thread** ([read-window-elimination.md](read-window-elimination.md); maps in [../engine-threading/](../engine-threading/README.md)).
     Stage A (director): adopt the copy group as the end state: A1 fixes the lease misuse in `ResolveSunEntry`/`LightEntryOf`
     (rel-windowlease owns it); A2 adds a render-safe barrier in `Scheduling::EngineJobs` (list 3 and list 4's pre-shadow jobs
     done); A3 makes every lease taker part of one copy group kicked at the barrier, so nothing is refused; A4 runs today's
     side effects (mask clear, frame counter, stage events 5-9) at the group's completion off the main thread, moves DCLF's
     `UpdateEnd` and the test steps after `WaitForFrameJobs`, and gives guest the same stage-5 hold in place of `WindowWriters`.
     Decision 292's wait stays until A4; rel-windowlease's tuning is interim. Poses were not torn: the animation job writes
     local bone transforms only (world transforms come in Cell animations and Non render-safe AI, after Close in native).
     Stage B: the engine's render-safe rule (stage events and the render-unsafe mask) is already off the render side in native;
     what ties the main thread to NPC work is the one-update contract (W3, the UI job wait, and W6, `WaitForFrameJobs`). The
     crowd measurement (map-animation, 16 CPUs, /Od, 0 to 80 bandits) showed updates 170 to 107/s: +1.1 ms the serial tail in
     W6 (Cell animations, Ragdoll post physics, Non render-safe AI, ~7 us per actor each) and +2.0 ms CS's own capture and game
     half (overstated at /Od). Order: B2 shortens the joins (raise stage 5 right after the capture's reads, cut CS's per-actor
     cost, the engine's animation LOD), B3 writers publish to CS, B4 front/back NPC pose copies for game-logic readers, B5 the
     simulation lane (NPC movement, animation, Havok, the world pass, face morphs on their own tick; the player every main
     iteration; one sync point per tick for the task pool, SKSE tasks, Papyrus, IO completions and the frame counter; display
     interpolates NPC poses). **User decisions:** the lane's tick rate is configurable (default 60 Hz, matching Havok's
     fMaxTime step); compatibility policy is decoupled always with a user opt-out to lockstep, plus a new "simulation step
     published" SKSE message for plugins to adopt.

## 2026-11-29: the read window's other lease users converge; D1 fixed (rel-windowlease; director accepted)

294. **The engine-read window's other lease users converge; the closer runs an unstarted sampling job; D1 fixed**
     ([rel-windowlease.md](rel-windowlease.md)). Counted per user: since decision 292 the sampling job's users (items, roots, keys,
     shading, fade bounds and seeds) are never refused; the primary cull's cut plans (up to 480 of 14k a run at 4 CPUs, none at 16)
     and the frame-start captures (9-21 of 1.4k) are refused only by the close and done in the next interval (the longest run without
     a grant 1-2 intervals), and their fallbacks draw correctly (a refused plan's entry stays in the engine's lists); the light filter
     and Classification took none. The close's wait is the sampling job's own work (0.95 ms at 4 CPUs, 0.42 at 16), not a late start
     (kick to start 0.24 ms, 0.02 at 16); in 19% of updates at 4 CPUs it had not started, behind the render side's frame-critical
     jobs, and the closing thread now runs it (`FrameValues::RunSampleIfUnstarted`, its leases game-side under `WindowJob`). Updates
     do not change outside the run-to-run spread (4 CPUs base 154-157 / 149-154 / 212-215, final 159-168 / 151-158 / 202-220);
     decision 292's loss stays until the read-window elimination plan takes the close off the main thread. D1: Classification's live
     sun and light entries no longer walk engine memory on a refused lease (the mirror's answer). The window's report line counts
     leases per user and the sampling job's hops (`dclf.stats`).
     Director merge check: native-vulkan, guest and d3d11 quick passed (unity build; the non-unity build was not checked).

295. **Stage A of the read window elimination: a render-safe barrier, one copy group per update, and the group's end releases the
     engine** ([rw-stagea.md](rw-stagea.md)). `Scheduling::EngineJobs` fires a barrier when list 4's entries before Wait For Shadow
     Culling have run (list 3 is done by then); every list 4 round and every frame-job update must have one (fatal otherwise). The
     engine-read window, its leases, refusals, owed items, `WindowWriters` and `Suspend` are replaced by `Snapshot::CopyGroup`: DCLF's
     game half opens it, its members (the frame values' sampling, frame-start captures, cut plans, the light filter, the cull counters)
     run whole from the barrier, and its end runs S7/S8, the main thread's render-unsafe bit, the frame counter and stages 5-9 on the
     main thread's set; guest holds the engine's stage 5 until the group ends. The main thread no longer waits for the copy; the
     update's game-side end and routed test steps run after the frame-job wait. Census (/O2, uncapped): no list 3 or pre-shadow list
     4 job ends after the group starts (A2's base: 16% of updates at 4 CPUs), the player's palettes sampled every update, CS's hook
     about 1 ms shorter at 4 CPUs, update rates unchanged against the base run back to back (4 CPUs 152 / 152 / 213 against
     152 / 150 / 213; 16 CPUs 227 / 298 against 237 / 317 turn / walk): the engine's later lists still wait for the copy, so decision
     292's loss needs a shorter copy (A5), not another wait. Quick in four modes, stall-walk, cadence-drop-cells, menu-scenes,
     first-person-switch (3 of 4; one load-in burst without the first-person weapon for two frames) and SE quick passed; the
     non-unity build is clean.
     Director merge check (3e6efa332, /O2): quick in four modes, native-vulkan first-person-switch 3 of 3 (load-in bursts clean)
     and pose-watch passed. Open: the MainTick order in updates without frame jobs (other plugins' callbacks may run while the group
     reads); next is A5 (a shorter copy) before Stage B.

296. **rw-a5: a shorter copy group** ([rw-a5.md](rw-a5.md)). The stall probe records the copy group's parts (`stall-group.csv`). The
     group's long pole was the frame values' sampling, dispatched late because texture transforms' frame start (a perRender pool,
     0.8 ms reading ~5,400 entries on the main thread) ran inside the kick first. Now the perRender pools' frame starts run after the
     dispatch, the sampling releases its group place as soon as its engine reads are done, and texture transforms' values use a flat
     map (a third of the time). Producer-side palettes (A5) were measured and not built: palettes are a quarter of the sampling's item
     work, the world bones they read are the previous update's in either place, and at 4 CPUs there is no idle CPU to move work to.
     Census back to back (/O2, uncapped): barrier to group end 1.70 / 1.81 / 1.26 to 1.34 / 1.39 / 0.86 ms at 4 CPUs and 1.37 / 1.33 /
     0.92 to 0.70 / 0.65 / 0.49 at 16; updates/s 153 / 145 / 207 to 160 / 148 / 227 at 4 CPUs (a repeat pair 154 / 145 / 195
     to 163 / 154 / 229; CPU-bound there) and 231 / 229 / 308 to 283 / 279 / 353 at 16. Stage A's proofs hold: a barrier in every
     round, job counts matched, no list 3 or pre-shadow list 4 job end inside a group, the player's palettes sampled in every update
     but one a run, no engine reads outside a member. Quick in four modes (d3d11 after one boot crash in the driver),
     stall-walk, pose-watch, first-person-switch three times, crowd-anim and SE quick passed; the non-unity build is clean.
     Director merge check (307fff302, /O2): quick in four modes, native-vulkan first-person-switch and pose-watch passed.

297. **rw-b2: CS's per-actor capture cost removed; per-iteration side effects; the hidden rate audited; a third host
     thread at 4 CPUs** ([rw-b2.md](rw-b2.md)). At /O2 the capture's growth with actors was Grass Collision walking every nearby
     actor's whole 3D each capture; it now keeps each actor's collision bodies, checks them each capture and walks again on a root
     change, a failed check or every 16 captures (bit-identical to the walk over 380k actor captures). `SideEffects` splits
     `EveryIteration` (S4's bit read, S17, S5, CS's engine writes) from `EveryCapture` (S6, S7); the post-render list's Sky,
     Shared particles and Update grass jobs run on the main thread at the frame-job wait (about 45 us an update). The engine's
     animation rate reduction was already fed by S6 and S9 (79-88 of 139 actors at the hidden rate with 80 bandits; 0.00-0.01 of
     them in view an update); the pre-cull's frustum now widens by the view's turn for late look (the whole guard cost 4-6% at 4
     CPUs). K is 3 at 4 CPUs (host jobs waited beside idle workers in ~60% of samples). Back to back (/O2): crowd at 80 actors
     155 to 169 updates/s at 16 CPUs and 73 to 83 at 4 (40 actors 189 to 212, 91 to 101), CS's hook 2.53 to 1.77 ms at 16 CPUs;
     uncapped census inside its spread at 16 CPUs, 174 / 160 / 236 to 178 / 172 / 240 at 4. Stage A's proofs hold. The crowd's
     long pole is now the engine's serial tail in `WaitForFrameJobs`.
     Director merge check (80a182922, /O2): quick in four modes, native-vulkan first-person-switch, pose-watch and crowd-anim
     passed (crowd functional only: CPUs saturated by a parallel build). Open: one SE native ORG fatal ("Binding replacement
     requires a structural alias edit", deferred+water), passed on rerun.

298. **rw-b3: writers publish, observed; collect built and left off** ([rw-b3.md](rw-b3.md)). `DCLF::WriterPublish` keeps a
     record per moved geometry, written at each value writer's end through FrameValues' move keys; observe mode (`CS_WRITER_OBSERVE=1`)
     compares every due mover's live row and bone worlds with its newest record and names every mismatch, and collect
     (`CS_WRITER_COLLECT`) lets the sampling job take a due mover's transform from a collected writer's record of this update. The NPC
     census found that NPC world transforms are written in Non render-safe AI (list 6: AE 37371 -> 37976 / SE 36951), not in the Cell
     animations pass the plan named; that point is B4's NPC choke point. Over pose-watch, ragdolls, first-person-switch, stall-walk,
     crowd-anim and the 4-CPU census, actor-update, graph-animation and reference-3d had 0 transform and 0 bone mismatches (11.3M
     actor-update checks in crowd-anim) and collect with them drew no stale transform; world-pass and player-3d mismatch after teleports,
     havok-node on every Havok-driven child, projectile on stuck arrows, so they stay on the old path. Collect stays off by default: the
     publishes cost more on list 6 than they take off the copy group (on the merged base, back to back: crowd-anim 11-14% fewer
     updates, the 4-CPU census 9-11%, WaitForFrameJobs 0.5-0.7 ms longer, the group no shorter; actor-update is the cost); as shipped
     the branch matches the base, and it pays only once palettes are CS's own computation from the published bones. Stage A's proofs
     hold; quick in four modes, the functional suite and SE quick passed; the non-unity build is clean.
     Director merge check (635aeda40, /O2): quick in four modes, native-vulkan first-person-switch, pose-watch and crowd-anim
     passed. With both switches off no hook is installed and every entry returns early (code read).

299. **alias-fatal: one backing for a transient several epochs use** (`alias-fatal.md`). The rare native fatal
     "Binding replacement requires a structural alias edit" came from two stages' graphs (deferred+water and water) each placing
     the same declared transients (`ImageSpace::SSRMaskDownsampled`, `ImageSpace::SAOBlurTemp`) by their own plans: when one stage
     was rebuilt alone with different transients, its plan moved them under the other stage's executable. ORG now gives a
     transient that several epochs' graphs place memory of its own while no frame placement plans it (~10.8 MB), a graph whose
     placed transient moved under it plans again in a structural edit, and the refusal names the resource and its last
     placements. It stays fatal. ORG test `several` fails before and passes after; quick in four modes, upscalers, vram-loads,
     river and native-validation passed.
     Director merge check (f8cc64a14, /O2): quick in four modes, native-vulkan first-person-switch, upscalers and vram-loads
     passed; epoch 13 plans again once at frame 5 ("another graph moved ... which it placed"). ORG fix/alias-fatal pushed.

300. **rw-b4: versioned NPC poses designed; a lockstep back copy proven** ([rw-b4.md](rw-b4.md)). B4's back copy is
     the bone locals the lane computes, written by the pose write redirected at its leaf (SE 62933 / AE 63856: the generate, and the
     ragdoll post step for graphs with their ragdoll in the world); the per-actor world pass (SE 36951 / AE 37976) is moved to the
     sync point and runs there on the front, because it also drives keyframed bodies, flattened trees and face animation. The front
     is the live skeleton. `Simulation::PoseBack` (`CS_POSE_BACK=capture|redirect`, off by default, no hook) keeps the back in
     lockstep and copies it at the frame-job wait: over pose-watch, ragdolls, first-person-switch, stall-walk and crowd-anim, 0 world
     mismatches in 0.57 billion compares outside 15 equipment attaches after the pass, and 0 local mismatches outside new actors'
     equipment nodes at 3D load; redirect mode passed all five, keeping those foreign writes as today. Q10: keyframed bodies are set
     from the live bone worlds at the world pass (91-99% at this update's bone world), so hit detection reads the front; every
     measured `CalculateLOSLocation` and `GetLookingAtLocation` on an NPC already reads the last update's pose. Per actor at 80
     placed actors: pose-write capture 3.7 us, the locals' copy about 1-2 us, the engine's world pass about 26 us (B5's sync-point
     cost, to fan out over the host threads). B5's blockers, largest first: Main::Update's projectile and effects work, the shared
     Havok world's lock, CBPC and HDT-SMP on the main loop (lockstep by default with them), the world pass's cost, animation events
     that create projectiles. With the switch off the branch matches 824b2913f back to back; quick in four modes, the functional
     suite and SE quick passed; the non-unity build is clean.
     Director merge: fast-forwarded into org_integration with no separate check (the lead ran the full set, switch off installs
     no hook); covered by the sync-18 combined checks.

301. Sync batch 18 (#3231-#3297) merged: upstream's behaviour on D3D11 and the shared shaders; where upstream added
     resources the graph does not bind (SSGI resolved AO and sky mask, VL fog/sky occlusion, cloud shadow history, reflection history),
     the graph keeps its previous behaviour behind `CS_ORG_BINDLESS` until the mirrors land. Tree Wind builds on an ORG job lane;
     moon photometry reads captured texture paths.
     User decisions for the batch (D1 moon decode async, Q1 SSS full screen + open defect, Q2 FXC skip-optimization taken with
     a guest A/B, D4 both Post Processing fusions ported, D5 default presets accepted everywhere) are in
     `sync18-triage.md`. Merged with a plain merge commit (user: org_integration will later be split into
     component branches, so no rewrite; follow-up fixes one component per commit). Port leads fog-vl, psky18, gi-va, pp-fx and
     misc18 follow; the Vulkan black far field with the default packs (undeclared fog volumes in DCLF) blocks the push.

302. **Sync batch 18 ports and fixes** (notes: `gi-va.md`, `fog-vl.md`, [pp-fx.md](pp-fx.md),
     `psky18.md`, `misc18.md`, `vl-toggle.md`). Every gate the merge left on the graph is gone:
     SSGI resolved AO and sky mask (#3244/#3253/#3265), View Atmosphere reflection history (#3275), VL occluded by fog and clouds
     (#3282), cloud low-quality toggles and shadow history (#3200/#3279), storm revision (#3214), moon measured on an async job
     (#3250, D1), both Post Processing fusions (#3199, D4; `cs.pp_fusion`), Effects11 adaptation published (#3181), float TAA
     history (#3257, +66 MB at 4K), graph program builds in the shader bar (#3289). Bugs found on the way: the black far field and
     first-person weapon on Vulkan were the graph middle-cloud tile dispatch leaving trace pixels unwritten (not the fog); native
     never applied scene settings (resolved only in State::Draw), now captured on the game thread into a snapshot block and
     resolved in State::Reset in native and guest; the fog kept its volumes readable when the shared volume replaced them (DCLF
     imported them undeclared); turning VL on mid-session ran a stale precipitation-mask depth clear (fatal), and turning Color
     Grading back on re-imported its ramp outside adoption (fatal): both fixed, the skeleton's fatal kept. FXC skip-optimization
     (#3196, Q2) stays: guest unchanged (DCLF draws the world with DXC), d3d11 on DXVK not slower. SSS face rect recorded as a
     graph port gap (Q1). Reference shots regenerated for upstream's default presets (D5).
     Director merge check (ee0687e02, /O2): quick in four modes and native first-person-switch match d3d11 by eye; lane-combat,
     crowd-anim and pose-watch passed. Open for the cleanup pass: guest+effects11 sits in the main menu, native cannot load FX11
     presets, the scene resolver's game hour, storms unchecked in game, no native sun glare, the guest ECS snapshot crash seen once.

303. **rw-b5: the simulation lane, multiplexed, decoupled by default** ([rw-b5.md](rw-b5.md)). `Simulation::Lane`
     splits Main::Update into passes: every unpaused pass runs the main iteration (input, the player's update, movement, animation and
     3D on the main thread, camera, cull, UI pump, CS's capture and publish), and lane passes at a fixed rate (a setting, 60 Hz) also run
     the frame jobs and Main::Update's NPC and world calls with the lane's own delta written into the engine's timer for their span; the
     sync point (the frame-job wait of a lane pass) sends the SKSE message 'CSL1' "simulation step published". Lockstep (the menu's
     opt-out) passes every hook through: B4's identity checks hold (0 mismatches) and the rates match 6ce57542e. Decoupled, crowd-anim:
     main iterations 471 / 364 / 293 a second at 0 / 40 / 80 bandits against the base's 291 / 210 / 161 (16 CPUs), 306 / 189 / 109
     against 180 / 117 / 80 (4 CPUs); NPC poses change 60 times a second, the player's every pass. CBPC and HDT-SMP run unchanged, no
     fallback. What is left of the fall with the NPC count is CS's per-NPC capture on main-only passes and the lane pass itself; the
     overlapped lane is the next stage.
     Director merge (ee0687e02): combined checks with the sync-18 ports below; follow-up lead rw-b5b does the overlapped lane,
     NPC row reuse between lane steps and display interpolation.

304. **cleanup-core: the scheduling and read-window work tidied** (`cleanup-core.md`). The engine-read window's
     last code (FrameValues' sampling hop ring and accessors) and its comments are gone; writer publish's collect mode
     (`CS_WRITER_COLLECT`, off by default since decision 298) is removed and observe mode stays as the diagnostic; OMS's scheduler
     drops its unused thread-start hook and keeps the occupancy-only counts only with `CS_SCHED_STATS`; the executor's comments,
     cpu-scheduling.md and the read window plan describe what was built, and the engine threading maps note that their CS side
     predates the copy group. No behaviour change otherwise; quick in four modes, stall-walk, pose-watch, crowd-anim and the uncapped
     4-CPU census match d26d59d75.
     Director merge 5a6626060; OMS cleanup/core 94b727a pushed.

305. **cleanup-open**: Effects11 runs in native (FX11 gets a null class linkage), and both graph modes keep the game's tonemap group (`cleanup-open.md`)
     described and gated under Effects11, since a lagging FX chain falls back to it; guest+effects11's "main menu" stall was a cold
     shader cache plus that fatal, not the adaptation publish. DCLF clears the engine's precipitation mask in its own pass. ORG's
     memory snapshot query is released under the tracking world's ownership. The scene resolver's game hour comes from the frame
     snapshot. cs-test stops only a dead lab run's game, adds test-only Data files to a run, and checks storms with a Tamriel test
     instance.
     Director merge d9c28021f; ORG fix/memory-query-owner e855446 pushed. Follow-up lead vis-defects.

306. **rw-b5b: CS reads NPCs once a lane step; the overlapped lane's races measured** (`rw-b5b.md`).
     `Simulation::Lane::NpcGeneration` steps at each sync point; Grass Collision, Advanced Skin's wetness and DCLF's skin material slots
     keep their NPC rows between lane steps, and DCLF's frame values skip NPC settling re-samples between two main-only passes of one
     step (the player is read every pass). The update's copy group is joined before every other main-tick callback (`MainTick::AddFront`),
     since a main-only pass's group could still read the player's rows when the lane's sync point updated the player's 3D. The overlapped
     lane is not built: the capture beside the tail's writers, the Havok step beside the player's controller and the tail's live reads of
     the frame delta (seven sites, measured with `CS_SIM_LANE_WATCH`) keep the tail in a main pass until B3's published records exist.
     No NPC display interpolation at the default 60 Hz. New test steps `talk` and `fasttravel` and the config `lane-tour2`.
     Director merge 60f28b29f; the main rate still falls with NPCs (goal not met), lead rw-b5c builds the overlapped lane.

     Director check (60f28b29f, /O2, fresh stage dir2): quick in four modes, pose-watch, lane-tour2 passed. A long-lived stage
     (dir) made Vulkan's startup program batch wait 35-40 s on every boot; a fresh stage of the same build waits ~1 s.

307. vis-defects: Effects11's graph FX chain reads kMAIN and writes the world chain's final target whenever CS's steps draw the post chain
     (ImageSpace::ChainSceneTargets), as the chain's own tonemap step does, since the engine's tonemap call names targets those steps
     neither fill nor read; this fixes the near-black Effects11 image in guest and native. Native's player sinking through Riverwood's
     dock (unsupported on a slanted edge contact that D3D11 supports), the dusk water haze, guest's water ripple scale and SSR, and the
     warmer storm haze are noted with evidence for later work.
     Director merge f6c41f934; items 2-5 went to lead vis2.

308. **rw-b5c: the overlapped lane** ([rw-b5c.md](rw-b5c.md)). In native with 8 or more CPUs, a decoupled lane pass waits
     only for list 4 (the Havok step, kept for the world lock); lists 5-7 run beside the main passes and are joined at the next lane pass
     or at a pass start that finds them done, which is the sync point. Engine-wide jobs leave the tail for the main thread (Garbage, Ref
     movement and Havok reset at list 4's end; Post process, PostAIJobUpdate, Face morphing and Post reset at the join; Poll controls on
     the main thread every pass); CS's capture is protected by a read window that the tail's writers (actor world pass jobs, Particles,
     Animated cell object update) wait for; the stage reset is kept while a tail runs; 13 frame-time reads in the tail are patched to the
     lane step's copies, among them a new one (the keyframed-body drive's Havok step time, AE 78100) that had made the Havok step 6x
     slower. The TexcoordOffset buffer flips once a lane step and DCLF reads texture transforms once a step. crowd-anim 16 CPUs: 380-383
     against 341-348 main iterations a second at 80 bandits; the fall from 0 to 80 is still about a third (the Havok step in the lane
     pass, CS's per-NPC capture, physics plugins). Section 6 lists where CS's live reads still join the lanes, for the snapshot round.
     Director merge ca292a258. The rest of "flat" needs a Havok world split (or a kinematic player between steps) and the user's snapshot-based replacement of CS's reading lock (noted for later).

309. **lane-hang: the lane-combat hang and AddIdle starvation** (`lane-hang.md`). The hang in rw-b5c's
     lane-combat run was a lost wake in `EngineJobs::Wait`, not the overlap: a non-helping waiter read the list's progress count after
     its done check, so a worker ending the list in between went unseen; the wait now reads the count first (widened window: 3 of 3 hung
     before, 0 after; under a CPU burner 0 hangs in 6 lane-combat runs). With a capped rate every main tick had a tail beside it and the
     AddIdle callbacks starved; the tick now joins a done tail, or any tail after 100 ms of skipped idle callbacks. The overlap stays on
     by default. The Havok step is not slower with the overlap (1.17-1.33 ms at 80 bandits on, off and at ca292a258; rw-b5c's 1.8 was a
     4.9 s window cut by the stall probe's buffer).
     Director merge 5458d1d3f; check (/O2, stage dir2): quick in four modes, lane-combat, pose-watch, first-person-switch passed.

310. **frame-timing: the F10 window times real presents; ORG's host thread no longer waits on a busy copy**
     ([frame-timing.md](frame-timing.md)). The overlay timed its own Present hook and showed one sampled frame every half second.
     FrameTiming now stamps presents where they reach the swap chain, and shows thread CPU, the GPU wait and passes against frames.
     2-5% of native renders stalled 12-15 ms because ORG's single async thread waited on the GPU for an ahead ticket's copy. It now
     puts the ticket off: native Vulkan walk p99 18.9 → 9.4 ms (intervals over twice the median 208 → 26 a minute), D3D12 still p99
     21.2 → 9.8 ms (1240 → 0 a minute). Guest stays decoupled; its uneven presents (the lane pass's serial player update) are an open item.
     Director merge 7154256b7 (ORG perf/copy-defer 566f4f5 pushed); check (/O2, dir2): quick in four modes, crowd-anim,
     lane-tour2, stall-walk native Vulkan and D3D12 passed. Follow-up lead guest-pacing (decoupled guest presents).

311. **guest-pacing: guest's frame jobs after the draw run during the present; the lane steps on a fixed grid**
     (`guest-pacing.md`). Guest's uneven decoupled presents came from the copy group holding stage 5 until after the
     present, so a lane pass waited 2 ms for lists 4-7 (not from the lane pass's player update, 0.36 ms). Guest now seals the update's
     copy group and sets stage 9 right before the blocking present: still, intervals over 1.5x the median 190 -> 14 a minute, p99
     10.98 -> 8.64 ms, 152.7 presents a second (lockstep 7, 8.69, 152.1). The lane steps at the pass nearest each point of a fixed grid,
     60 steps a second at 60 Hz (was 51). Native and d3d11 unchanged. `CS_PRESENT_RELEASE=0` and `CS_SIM_LANE_STEP=reset` restore the
     old behaviour. Director merge d3b0cc0fb; check (/O2, dir2): quick in four modes, guest lane-combat and pacing, native pose-watch,
     full non-unity build passed.

312. **cpu-perf: CPU pass over the game, render and submission threads** (`cpu-perf.md`). Every mode is GPU-bound
     at 1080p on the 9800X3D/5080; the native render thread is busy 1.5-2.4 ms a frame, the submission thread 2-3.8 ms, the game
     thread 2-2.5 ms an update. Game-thread fixes (DCLF texture transforms by index, the water capture's census copy, memoized
     ancestor walks and reuse, the core frame's INI lookups, cached engine globals) cut it 11-16% (guest crowd-anim 129 -> 135
     fps, uncapped main-only passes +5-8%); PhysicalSky's cloud keys compare as CBOR and BasicRHI's registry lookups take no lock
     (BasicRHI perf/registry-reads b8f06b2 pushed). Noted for later: fewer queue submissions per frame, the lane's read windows,
     a claims-aware water capture.

313. **move-stalls: movement stalls attributed and cut** ([move-stalls.md](move-stalls.md)). Native engine buffers of 1 MiB or
     less made with contents are placed in ORG's blocks and freed after the GPU (`CS_NATIVE_PLACED_BUFFERS=0` restores committed
     buffers). Landscape Seams Fix builds on a Background lane, the Land Quad Build Fix builds each land quadrant once
     (`CS_LAND_QUAD_BUILD=0`), and DCLF's scene-writer lookup retries a missing provider once a second. Native stall-run against
     5458d1d3f: jump 266 -> 128 ms, walk terrain wait 269 -> 94 ms, no update over 33 ms. Plain D3D11 walk p50 20.6 -> 6.2 ms.
     Left: the whole-grid preload and cell detach on jumps, guest's per-pass shadow-culling wait, the walking grid shift.
     Director merges 182d9764b and c9732c7d8; check (/O2, dir2): quick in four modes, guest crowd-anim, stall-walk native Vulkan and
     guest, stall-run native Vulkan, native-tour, full non-unity build passed.

314. **vis2: D3D11 water gets Unified Water's flowmap rewrite; feature-off runs no longer hang on the loading screen**
     ([vis2.md](vis2.md)). Unified Water's frame capture was never registered, so D3D11 drew rivers with the engine's flowmap
     scale (about 12x the UV tiling, the "small, fast-repeating pattern"); registering it makes D3D11 match the graph modes.
     EngineJobs reserves the job lists' host threads by runtime, not install order: a feature turned off created the scheduler
     before Install with 0 host threads, and the main thread waited in JobList::Finish forever. A scheduler without host
     threads is now a load-time failure. Effects11's sky grade reads the game update's snapshot instead of a live read on the
     render thread. Native's dock sinking is Improved Camera's collision bumper not running in native (recorded in
     [known-mod-issues.md](../known-mod-issues.md), not fixed); native's milky dusk water (added after the water draw) and the
     storm haze tint (Volumetric Lighting in-scatter through Exponential Height Fog) are narrowed for later.
     Director merge a9786cf3f; check (/O2, dir2): quick in four modes, native-vulkan effects11, d3d11 storm-tamriel with
     Exponential Height Fog off, guest crowd-anim, full non-unity build passed.
315. **fp-race: the first-person subtree is game-thread state** ([fp-race.md](fp-race.md)). The user's Release crash (native,
     Improved Camera's body, heap corruption in WalkSubtree) was FrameGlobals' first-person subtree synced from both the game
     half (Capture) and the native render thread (RenderDepth's NoteFirstPersonCulled). The culls' note is now
     `FirstPerson::CullPoint`: RenderDepth's hook calls it in D3D11 and guest, native's game half calls it after
     TakeFirstPersonCamera. SyncSubtree refuses other threads with a logged error. No lock: the render half reads the subtree
     only through the ticket's capture. Improved Camera's first-person flicker in native (its +0x2EC shrink runs on the render
     thread, the late poses are confirmed on the game thread) is a separate defect, recorded. New config fp-body-ic.
     Director merge 567c66ddb.
316. **vis3: native's dusk water takes Linear Lighting's colour conversion** (`vis3.md`). The water port's game half
     read Linear Lighting's switch through the render-side customPixelShader, which native never sets, so native's water
     colours stayed sRGB (about 14x too bright at dusk). It now takes IsLinearLightingActive() alone, as WaterNative does.
     Correction to 314: the storm haze is not Volumetric Lighting (off in exteriors in the default packs) but Exponential
     Height Fog's volumetric fog, which adds a bluish haze at the storm density in D3D11 and almost none in guest; narrowed.
     cs-test's base config turns the performance overlay off (the lab mirrors the user's MO2 overwrite settings).
     Director merge a04f2b0e5; check for 315-316 (/O2, dir3, d75f51c55): quick in four modes, fp-body-ic in native-vulkan and
     guest, native-vulkan first-person-switch, river-sunset in native-vulkan, guest and d3d11 (shots checked), full non-unity
     build passed.
317. **haze: the graph modes' storm haze scatters the volumetric fog** (`haze.md`). With the default packs, Atmosphere
     and Fog's shared volume replaces Exponential Height Fog's own volumes, and its scattering picks the volumetric fog only
     while `volumetricFogEnabled` is set. The graph's guard cleared that field whenever the fog's own near volume was unwritten,
     which is always so while the shared volume runs, so guest and native scattered the analytic height fog. The guard now
     skips the shared-volume case. Storm haze blue gap 4.2 -> 0.5 (guest), 1.0 (native-vulkan); the switch moves guest as it
     moves D3D11. D3D11 was the reference; this corrects 316's storm note. Director merge 3a736a5bb.
318. **tabout: the SDK upscaler keeps running while the window is unfocused** (`tabout.md`). Losing focus turned the
     upscaler and TAA off while the frame still rendered at the upscaler's size, and native's engine upsample drew a flat tan
     frame (the user's tabbed-out screen). `Upscaling::IsUpscalerSuspended` (minimized, or a size/move) now gates them; frame
     generation, the PCL markers and HDR keep the focus gate. New switch `CS_TEST_UNFOCUSED`, configs tabout and tabout-drag.
     Native Vulkan's window-drag device loss, found here, is lead resize's. Also: cs-test runs start in god mode
     (`game.god_mode`, user request) and turn the performance overlay off. Director merge 9681dcb43; check for 317-318 (/O2,
     dir3, 9681dcb43): quick in four modes, storm-tamriel in guest, native-vulkan and d3d11, tabout in native-vulkan and guest,
     native-vulkan upscalers, full non-unity build passed.
319. **matcap: DCLF takes material references under the engine's material database lock** (`matcap.md`). The
     11-19 load crash (guest, executing 0x1ffff under MaterialPort::Capture) fits a freed material: CaptureLeaf read
     `property->material` and only then took a count, while texture-set swaps on the loading thread and the task-pool drain
     store a new material and release the old one, which deletes it under the database's spin lock (AE 0x1435ef070, id
     415284 / SE 528338). `MaterialPort::TakeMaterial` reads and counts under that lock, in CaptureLeaf, ServeMaterialRequests
     and the transform writer's swap check. A captured material whose vtable lies outside every module is logged and skipped.
     Not reproduced (7 clean guest loads); the closed window is the evidence. Director merge 8b06770dc.
320. **fgcost: native's Reflex present markers come from the submission thread** ([fgcost.md](fgcost.md)). Native set
     PresentStart/End around the render thread's queueing of the present, so Reflex's sleep, which DLSS-G requires, overslept
     6.5-8.7 ms a frame and the GPU idled a third of the time: DLSS-G halved the rendered rate (the user's 150 -> 88). The
     queued present carries its render frame id and the submission thread marks the real Present; a native render frame is
     one Reflex frame; RenderSubmitStart sits at the render's start in every mode. Native Vulkan DLSS-G 2x 83 -> 107 fps (FG
     off 126), matching guest's cost; native D3D12 136 -> 116. Switches CS_REFLEX_REPORT/SLEEP/RENDER_SIM/PRESENT_ON_SUBMIT;
     configs fgcost, fgcost-dlss. Director merge f90c863e9; check for 319-320 (/O2, dir3, f90c863e9): quick in four modes,
     guest menu-main-load, native-vulkan fgcost and fgcost-dlss (foreground, displays held), guest fg, full non-unity build
     passed; guest resize failed only on the Exponential Height Fog graph_frames expectation, which lead resize owns.
321. **confirm: built DCLF fixes confirmed in game; object LOD without the LOD flags is admitted** (`confirm.md`).
     Fade seeds and the stood-in never-fading animated roots hold on a forest walk and at Riverwood's wheel. Object LOD shapes
     that carry no LOD flags (DynDOLOD-style tree LOD, made here with Oculory) are admitted under the LOD root as
     non-casting LOD with no reflection (`rootClass`), and checked with Oculory's Tamriel LOD (`game.mods_on`). The
     BSTreeNode tree list stays blocked until a load order has such trees. Director merge cae25b66d.
322. **resize: window drags, growth and mid-drag shots no longer lose the device** (`resize.md`). Vulkan makes
     swapchain images at the surface's size, which differed from the asked size in 21 of 42 drag resizes, and the present
     copy wrote past them; it is now bounded by the images' size (BasicRHI `Swapchain::Extent`, branch
     fix/swapchain-extent). A screenshot armed before a smaller framebuffer version copied at the armed size; it is clamped
     to the run's adopted size. A larger screen's luminance steps and SAO mips are declared up front (every luminance
     target with UAV, since they swap roles). Native post steps size from the adopted targets; TAA suspends with the
     upscaler; the dynamic-res upsample gets its constant row. resize counts the shared fog volume. Left: the upsample is
     magnified while a window is sized or moved with an SDK upscaler. Director merge 95fe76274.
323. **coldstart: texture tags serialized, references regenerated, cold boots pass** ([coldstart.md](coldstart.md)). DXVK's
     private data has no lock, and the GetTexture hook tagged one texture from two threads; `TagGameTexture` takes one
     mutex (a DXVK-side lock is the general fix, not done). switches.json is regenerated from a dump. 23 configs' stale
     references (older than d26d59d75, 20-50 brighter now) were regenerated after looking at every shot. Cold boots pass
     in guest, native Vulkan and native D3D12 (config cold-boot); a graph screenshot is lost only after 600 capture points
     and 30 s. 511 and 557 no longer reproduce. Written up, not changed: the ORG setup batch (63-69 s Vulkan, 15 s D3D12)
     and guest's stage-5 hold (~0.6 ms main thread per lane pass, for the snapshot work). Director merge 63d7b46d7.
     Check for 321-323 (/O2, dir3, 6731ebbe3): quick in four modes, guest resize, native-vulkan window-drag (displays
     held), window-grow in guest and native-vulkan, native-vulkan lod-view, forest-walk in native-vulkan and guest, full
     non-unity build passed.
324. **fginn: frame generation needs no epoch separator** ([fginn.md](fginn.md)). FG's inputs are passes inside the UI
     stage's epoch in every graph mode; guest's interpolation runs behind the late-epoch separator and DXVK's
     descriptor-binding presenter blit; native Vulkan presents after graph lists on descriptor buffers, where in-list
     upscalers are clean; native D3D12 has no Vulkan work. Checked at the Sleeping Giant Inn in motion (guest and native
     Vulkan, FSR-FG and DLSS-G, ~2,000 window grabs per run, no corruption). The FSR-FG startup hang did not reproduce in
     31 boots, 9 with a focus change at the swap chain recreate. Comments and test tools only (wingrab.py, focusflip.py,
     configs fginn, fginn-dlss, fgboot). Its runs found the guest load crash, queued as item F. Director merge 39b0ead87.
325. **rd: DCLF sees four more engine writers; world membranes and actor refraction are open gaps** ([rd.md](rd.md)).
     SceneWriterFramework ABI minor 6 (branch rd/writers) hooks Papyrus `EnableImpl` (it resets LOD type 9 inline), the
     alpha test-ref controller, `NiAVObject::SetRefraction` (material +0x84) and the Effect `SetMaterialAlpha`, plus the
     effect data store (hook 63, no subscriber yet). The survey's other writers were already covered: NiVisController's
     store is an SWF hidden-flag site, controlled nodes update every frame, LLF reads light colour and fade each capture,
     and SWF 30 handles Lighting float type 12. The stats line splits NotTriShape by geometry type; vanilla scenes have only
     type 4, so types 5/6/9-13 wait for a mod scene. Found and filed, both from before this branch: world membranes are
     drawn by nobody in graph modes, and actor refraction is wrong there (lead membrane). Configs writers, script-fade.
     Director merge c5e85fbdb.
326. **ra: every engine vertex and index buffer creator is served by ORG** ([ra.md](ra.md)). The five creators that were
     missing (skinned, land and runtime-built buffers) are detoured with one template that takes each function's own
     signature; `Utility::CreateTriShape` calls its FromMemory creator and needs no detour. Guest serves ~15,800 engine
     buffers with 0 fallbacks (native the same), DXVK's allocation falls 152 -> 104 MB, and SE 1.5.97 serves with 0
     fallbacks. The buffer census (`CS_ORG_BUFFER_CENSUS`) finds last references dropped only on the main and movie threads
     (a CS host worker on SE); any thread is safe because ORG buffers retire through the tripwire queue the render thread
     drains. Left: native Vulkan holds ~64 MB more device-local memory; the dynamic creators had no calls.
     Director merge 9dc2b8c38. Check for 325-326 (/O2, dir3, 9dc2b8c38): quick in four modes, writers in guest and
     native-vulkan, native-vulkan script-fade, vram-loads in three graph modes (guest with the census), guest lane-combat,
     native-vulkan forest-walk (one route stuck at a rock, rerun passed), full non-unity build passed.
327. **rc: the survey's live reads were already game-side; the drawn world FOV is fixed** (`rc.md`). Ambient
     specular, the shader timers, the UV-scroll index, the character light, fog w and invFrameBufferRange are captured by
     DCLF's frame ticket, the water port, the sky ticket, Grass and the ImageSpace block; the detector now sees the raw
     address reads, and native's render half reads none live. ShadowBuild's UV-scroll index stays live until phase 3 moves
     it with the shadow material texcoords. The "DoF INI values" are the underwater fog the water update writes (renamed
     `underwaterFog`, already captured after the update). `Util::GetWorldFOVDegrees` read two unrelated globals (on SE a
     tan term, so Streamline got ~1 degree); it, the core block and Effects11 now read SceneGraph+0x13C (worldFOV +
     fovOffset). UnifiedWater's map-menu sink no longer writes the scene from the UI job. Director merge f060599af. Check
     (/O2, dir3, 4a7cc0588): quick in four modes, upscalers in native-vulkan and guest, native-river, ui-menus in
     native-vulkan and native-d3d12, guest fg, full non-unity build passed.
328. **lcrash: DXVK's COM private data takes a lock** (`lcrash.md`). The guest load crash (main thread in
     `dxvk_d3d11+0x20C717..723`, then `LandscapeSeamsFix::Reset` on the next render owner) is DXVK's `ComPrivateData`: an
     unlocked entry vector that the Landscape Seams Fix rebuild lane and the main thread grew at once while tagging the
     same landscape texture through the GetTexture hook. The Reset fault is the corrupt heap (both 40-byte nodes share a
     bucket), and heap fail-fast skipped every dump. Reproduced with coldstart's lock removed (4 of 81 guest boots, one
     dump); a stress program fails the old DXVK 5 of 5 and passes the locked one 5 of 5. dxvk branch
     fix/private-data-lock locks `setData`, `setInterface` and `getData`; coldstart's `TagGameTexture` lock stays. A
     first-chance fault in DXVK or ntdll now writes a dump. The lab mod CS AB nfg carries the locked DLLs (old ones in
     D:\Dev\dxvk-backup-2026-11-25). Director merge e6293c9bf.
329. **rb: small shading items** (`rb.md`). Legacy shadow filter 3 is PCF and maps to 4 in
     `GetUtilityShaderDefines` too. The `iNumFocusShadow` write is removed: the engine reads only copies made before WinMain,
     so focus shadows have always been on (making it work is the user's call). TruePBR grass reads early-Z at SE/AE
     +0x55/+0x59. PBR land keeps casting shadows (established since its first version). The land tangent's x, stored as
     (t.x+1)*0.5 and read raw by vanilla's MTLand shader, is decoded in the LANDSCAPE vertex shader (up to 11 degrees on
     steep slopes; a visible correction from vanilla's look). LLF's attach gate keeps stale receiver lists, which no world
     shading reads with LLF loaded. Director merge 5118031e6. Check for 328-329 (/O2, dir3, ca49f3aeb, locked DXVK): quick in
     four modes, 10 guest quick boots, guest menu-main-load and resize, native-vulkan first-person-switch and
     storm-tamriel, river-sunset in d3d11 and guest, full non-unity build passed.
330. **snapsim: CS's reading lock is to be replaced by writer-published simulation snapshots**
     ([snapsim-design.md](snapsim-design.md)). Each writer family publishes into a CS-owned publication per lane step,
     sealed whole and taken latest-wins through `FrameSnapshot::sim`: actors at the per-actor world pass job with
     CS-computed palettes, Player3D on main, objects at Cell animations' end and the lane's Animated cell object and
     Particles jobs, structure as a delta at the join and cell events, lights at the engine's light queue.
     `CS_SIM_SNAPSHOT=off|observe|read|free` (off by default; free drops the stage hold, read window, update-end join and
     guest's stage-5 hold), and it becomes the default only with the user, once crowd-anim, lane-combat, movement and quick in four modes
     pass with those waits at 0. Leads A (actors, the core), B (objects), C (scene, then the removal). Changes 295 and
     308; completes 293's B3; actor publishing returns under 298's own condition (CS palettes). Director: the publish
     points, pairing and removal order as written; U1 built as option (a), a narrow window only while CBPC or HDT-SMP is
     loaded, separable, the user's final call; U2 is the user's only if visible. Baseline (native-vulkan crowd-anim):
     11,976 read windows, 89% waiting, writers waited 34.3 s. Director merge a26dc3f5c.
331. **re: one frame limiter, the engine fall-through detector, deactivation and the native underwater mask** ([re.md](re.md)).
     The engine's `bLockFramerate` cap and SSE Display Tweaks' FramerateLimit join Reflex's limit, and `bLockFramerate` is
     turned off once Reflex can pace (`CS_PACING_EXTERNAL_LIMIT=0` restores the old way). In native, `EndWithoutWaits` runs
     Renderer::End's body without its lock spin and the Present site Display Tweaks patches. Native Vulkan with Display Tweaks
     at 100: End's wait 6.7 -> 0.2 ms, input to present 21 -> 12 ms; without it 28 -> 16 ms; D3D12 19.5 -> 12 ms (p99 present
     10.3 -> 11.9 ms); guest 8.7 -> 6.8 ms (Display Tweaks still spins there). A `Renderer::SubmitAccumulator` detector counts
     fall-through views (native 0; guest 3 around loads; `CS_ORG_ENGINE_DRAW_TAP=1` makes them tap errors). A deactivated native
     game renders every 50 ms (`CS_NATIVE_INACTIVE_PACE`; 104 -> 18 presents/s). HDR eye adaptation steps by wall time (was
     1.65x fast). Native draws the underwater mask from a game-half quad (it was missing, and its target change was fatal).
     Left: Display Tweaks' per-menu limits and OSD in native; native underwater shots brighter than d3d11. Director merge
     ee8ec4bf6.
332. **havok: the Havok world split design** ([havok-design.md](havok-design.md)). The step and its same-step consumers
     (managed nodes, Ragdoll post physics) leave the lane pass's wait and head the overlapped tail; VM render-safe and IO move to
     the join. Writes the next step consumes (keyframed targets via SE 76268 / AE 78100, body setters, adds and removes beside
     a step, step time) go into a per-step input set applied on the stepping thread; CS reads results through phase 3's
     publication; the player's front stays synchronous on the world lock; contact events reaching the main iteration are
     journaled to the join. `CS_HAVOK_SPLIT=off|observe|queue|async`, off by default, changed only by the user. Leads H1
     (observe, input set), H2 (async; after phase 3 B's read, before C's removal), H3 (multithreaded Havok, ragdoll loop,
     plugin leases). User calls U-H1 (contact events up to one lane period later), U-H2 (Improved Camera lease), U-H3 (async
     off with unchecked Havok plugins), U-H4 (multithreaded Havok as default). Director merge 47f8e40c1.
333. **senative: SE native parity** (`senative.md`). The old SE hang was 288 and the alias fatal 299; the later
     "SE native skipped" was stale. What failed was a lost first shot: Physical Sky's cloud maps saw a new step-set pointer
     with equal content every frame and restaged the pending revision, so it took up to 383 frames to adopt (AE too: 318);
     `ORGCloudMaps::EndFrame` skips an equal step set (AE's longest revision 318 -> 22 frames). A lost or unmappable graph
     capture now calls back with no pixels, releasing the scripted-shot count. SE runs opened CS's first-start dialog; base.toml
     sets `FirstTimeSetupCompleted`. Director merge 6b33fea0e.
334. **membrane2: actor refraction fixed; world membranes behind a switch; the missing glow is particle geometry**
     ([membrane.md](membrane.md)). A kept binding compared property and material but not property flags, so skin kept its
     opaque binding and armour kept its refraction binding after off; `Tracked::Derived` records the flags and both witnesses
     compare them. The first "on" still draws skin pink for a few seconds while Lighting pipelines build (open defect). World
     membranes are behind `CS_DCLF_WORLD_MEMBRANES`, off by default (1 = guest, live = native for tests), until native draws
     them from a capture. Fire and Detect Life glow is the effect's BSParticleShader technique Particle geometry, dropped in
     graph modes (lead particles). `CS_RENDERDOC_CAPTURE_DIR` keeps captures outside the lab slot. Director merge b97f9e915.
     Check for 331, 333, 334 (/O2, dir3, b97f9e915, locked DXVK): quick in four modes, pacing-limit (displays held), deactivate
     and underwater in three graph modes and d3d11, native-vulkan tabout and fgcost-dlss, guest vram-loads; SE 1.5.97 guest
     and d3d11 quick, native-vulkan quick x5, native-d3d12 quick x5, native-vulkan stall-walk; all passed. The non-unity build
     ran in val10. The PC hard-reset at 12:48 during a lead's run (bugcheck 0, no dump; the same signature ten times this
     month, with and without runs).
335. **snapact: the simulation publication core and the actor family** ([snapact.md](snapact.md)). `Simulation/Publication`
     seals a per-step publication at the lane's sync point and the snapshot takes it into `FrameSnapshot::sim`
     (`CS_SIM_SNAPSHOT=off|observe|read|free`, off by default, free fatal for now; `CS_SIM_SNAPSHOT_FAMILIES`). Actors publish
     after the world pass body (SE 40367 / AE 41381, which also runs ridden mounts), the player after its 3D update, and actors
     moved by other writers at the sync point; CS computes palettes bit-equal to UpdateSkinInstance, and the reader supplies the
     previous palette. Observe: ~4.3M rows and 3.5M palettes, 0 mismatches outside three explained cases. Read within noise
     (16 CPUs n80 350 -> 378 updates/s; 4 CPUs and lockstep within spread), so neither keeps the old path. Left: GrassCollision,
     wetness, SkinMaterials and PoseBack still read live; Shield/Symbol items; U1's plugin window (removal step 2).
     Director merge dd5cf1db6. Check (/O2, dir3, dd5cf1db6): quick in four modes, read mode in native-vulkan quick, pose-watch
     and first-person-switch and guest lane-combat, native-vulkan refraction-toggle, full non-unity build passed.
336. **havokq: Havok observe probes and the per-step input set (H1)** ([havokq.md](havokq.md)). `CS_HAVOK_SPLIT=observe`
     measures the step and its parts, psi steps, the world lock's users by thread and caller, keyframed drives, setters,
     callbacks and the damage drain; `queue` applies keyframed drives (SE 76268 / AE 78100) and the lane step's time on the
     stepping thread at the step's start. S0: simType 2 single-threaded, 3 psi steps a step; only `FOCollisionListener` runs
     game code on the step; the 1.5x step slowdown is CPU sharing; the damage array drains on the Cell animations thread; the
     main tick's first world lock (`bhkCharProxyController::Unk_09`) and unlocked player body reads would make an async step
     wait 0.13 / 0.32 / 0.51 ms a main-only pass (H2 moves them). `queue` passes ragdolls, lane-combat, river-footing(-frames),
     stall-walk, pose-watch, crowd-anim and quick in four modes, rates within noise. Exact lockstep parity cannot be shown (off
     against off already differs from a save load); off against queue within the off/off spread is the criterion.
     Director merge fdb473f26 (Lane.cpp include conflict resolved). Check (/O2, dir3, fdb473f26): quick in four modes, queue
     ragdolls, river-footing and lane-combat, physics-parity off, read + queue quick, full non-unity build passed.
337. **particles: actor effects' particle glow and native membranes from the game half** (`particles.md`).
     Guest latches `DrawParticleShaderTriShape`'s Particle techniques into the precipitation family; native draws
     `TicketPart::EffectParticles` after the blended draw, with the world pass's viewport (`LatchViewport` read a stale
     shadow viewport outside a world pass scope). Native draws world membranes from `TicketPart::WorldMembranes` through the menu
     path's code via a facts view; render-half game-mutated reads 0. `CS_DCLF_WORLD_MEMBRANES` is on by default and `live` is
     gone. Left: a new particle technique's first frame is dropped while its program builds; head and hair, lit, projected and
     first-person membranes. Director merge 3b07bda97. Check (/O2, dir3, 3b07bda97): quick in four modes, membranes in four
     modes, menu-scenes in guest and native-vulkan, native-vulkan ui-menus2, guest refraction-toggle, full non-unity build
     passed; native-d3d12 menu-scenes failed twice on one untextured frame after the journal closes (open defect; no older run).
338. **A decoupled lane step keeps its whole Havok time by default** (user, 2026-12-01; havokq.md). SSE Display Tweaks sizes
     Havok's psi step from the main passes' frame time, so a decoupled lane step overflowed the cap into the carry, which
     main-only passes spent: physics ran 20-25% slow. `Physics::KeepLaneStepTime` gives the lane step its whole time in the
     same psi steps (each at most 1/30 s) whatever `CS_HAVOK_SPLIT` is; `CS_HAVOK_KEEP_STEP_TIME=0` restores the engine's cap.
     Native Vulkan crowd-anim: 10.0 s of lane time advanced the world 10.0 s (7.5 s with the switch at 0). Also: cs-test's
     runner tests expect `FirstTimeSetupCompleted` and switches.json is in the writer's format. The non-unity build now runs
     only for batches that add `.cpp` files or move code, otherwise every fourth batch (user). Commit ab95911cd. Check (/O2,
     dir3, 84454ca65): quick in four modes, native-vulkan ragdolls, river-footing, lane-combat, stall-walk, crowd-anim
     observe with the switch on and off, guest river-footing, full non-unity build passed.
339. **snapobj: the publication's object family (phase 3 lead B)** ([snapobj.md](snapobj.md)). Non-actor movers publish their
     rows' transform half at each writer's end (graph animation, the cells' world passes, reference moves, projectiles, feature
     move reports, and Animated cell object update's end, detoured directly); the four Lighting/effect material controllers
     publish emissive multiplier and material/base alpha after each update (99.5% equal and dropped). Read takes objects from
     the sealed step and properties latest-wins until lead C seals the structure (sealed property records lit first-person hands
     for a frame). Observe: 0 mismatches for graph animation, Havok job, reference moves and properties; the rest are named
     (a writer ahead of graph animation, render-side previous/flags, reattached 3D, particle ordered nodes). Havok children
     propagate inside Animated cell object update (unblocks H2); properties are collected at the controllers' update. Cost
     within noise. Left for B2: the writer ahead of graph animation, ShadowBuild's UV index with its texcoords,
     TextureTransformsPool, emissive colours, temp effects, material captures. Director merge a9dc20da2. Check (/O2, dir3,
     10cb24c5e): quick in four modes; read in native-vulkan quick, native-river and first-person-switch, guest forest-walk;
     native-vulkan menu-scenes; passed (no non-unity build: no new .cpp files).
340. **shake: the decoupled lane holds a standing player's height between lane steps** ([shake.md](shake.md); user report). The
     vertical camera shake in uncapped runs (crowd-anim, so it looked tied to NPCs) was the lane: on main-only passes the
     player's 3D update (SE 39446 / AE 40522 +0x21) moves the location by the animation's motion, slightly down when standing,
     and nothing resets it until the next lane step: a 60 Hz sawtooth of 0.3-0.6 units the camera follows, in every mode above
     60 passes, d3d11 included; lockstep and walking are smooth. A call hook there puts the location's height back on the
     controller's ground plane under the new x/y on decoupled passes with the player grounded (gaps over 4 units left alone);
     `CS_SIM_LANE_GROUND`, on by default. Camera saw 0.2-0.4 -> ~0 in native Vulkan, guest and d3d11 at n0/n40/n80.
     lane-combat's camera jitter while hit and shoved is the engine's (d3d11 shows it; decision 8). Tools: shake.py,
     shake-crowd. Director merge 63438adf9. Check (/O2, dir3, 63438adf9): quick in four modes, native-vulkan shake-crowd,
     lane-combat, river-footing, guest judder-walk passed.
341. **havokcost: the Havok step's cost (H3)** ([havokcost.md](havokcost.md)). The engine's multithreaded Havok
     (`iSimType` 4) crashes as shipped: its pool setup (AE 79368 +0xF9 / SE 77496 +0xE4) clears the job-queue cinfo's no-SPU
     byte and the first step indexes a 26-entry queue table with 42. `CS_HAVOK_THREADS=N` sets the byte at that call site,
     sets the simulation type through its setter and runs the step's helpers as host jobs (`CS_HAVOK_POOL=engine` for Havok's
     own pool); a step never waits for a helper that has not started. After `killall` the step goes 1.95 -> 0.97 ms on 4
     threads; a standing crowd is unchanged; one thread in multithreaded mode costs ~10% more. The ragdoll animation loop is
     at most ~0.04 ms and fanning it out gains nothing (`CS_HAVOK_RAGDOLL_FANOUT` stays off). List 3's world-lock waits are
     writer starvation in `BSReadWriteLock` (0.46 ms summed a lane step at n80, quiet); writer priority deadlocks on nested
     reads, so it is characterised, not changed. `CS_HAVOK_LEASE` waits at the tick and at Improved Camera's PostDisplay under
     `async`. All off by default; multithreaded Havok as a default is the user's U-H4 (it patches engine data).
     Director merge cc3a2fc3d (switch registry and switches.json conflicts with 338 resolved by keeping both). Check (/O2,
     dir3, 46c4e7d18): quick in four modes, native-vulkan ragdolls and lane-combat with 4 threads, river-footing in
     native-vulkan and d3d11 with async, native-vulkan shake-crowd, full non-unity build passed.
342. **snapscene: the publication's scene family, observe and read (phase 3 lead C)** ([snapscene.md](snapscene.md)). The
     rows' other half (sun entry, fade node, forward sort) is the scene family's: FrameValues hands it the kept set, the seal
     reads every kept geometry's entries, and each take rereads the player's, projectiles' and fade- or LOD-changed geometries;
     records are keyed by (geometry, listed root). Lights are observe only. Observe over 11 configs: lane passes 0 apart from
     fading animals whose sort key or LOD type changes without a hooked fade event (one step late in read; a visible change,
     reported, not decided); read passes in three graph modes; SE quick passes. Superseded in part on 2026-12-02 (user): the
     seal-time walk (235 us of main thread a lane step) goes; the scene family is to be fed by DCLF's event-driven scene from
     SceneEvents/SWF, and new writer hooks (the fade-in writer, Animated cell object update's end, the material controllers)
     become SceneWriterFramework hook families (lead C2). Director merge ff59cd3f2. Check (/O2, dir3, ff59cd3f2): quick in four
     modes, read quick in three graph modes, read lod-view and lane-combat, observe cadence-drop-cells, full non-unity build
     passed.
343. **snapact2 + snapmerge: the remaining actor readers read the publication** ([snapact2.md](snapact2.md)). Actor records also
     carry vitals (position, stamina, death, water), Grass Collision's bodies and Advanced Skin's surface inputs, sampled on the
     writer's thread; in read mode Grass Collision, Skin's wetness and owner check, and DCLF's skin material slots read records
     only (the player's position stays live). Written items (Shield/Symbol) and every actor-owned skin slot are keyed under
     their actor (unrecorded only at load-in, 31-43 a run, was 3,288-4,979); a root update by another writer republishes the
     actor at once (republish-pending 0, was 112-412); `Unindex` removes only its own source's target (a crash in observe
     before the fix). PoseBack stays a measuring slice. snapmerge resolved the WriterPublish/FrameValues conflicts with lead B:
     `Target` keeps both `rows` and `actor`, sampling reads actor record -> object record -> scene half. Observe 0 actor
     mismatches outside named cases; each family alone and all together pass; cost within noise (publish 10-14 us a record).
     Director merge 0f102e992. Check (/O2, dir3, 0f102e992): quick in four modes; read quick in native-vulkan and guest, rain
     and forest-walk in native-vulkan; observe lane-combat; passed.
344. **snapscene2: the scene family's follow-up (phase 3, lead C2)** ([snapscene2.md](snapscene2.md)). The fading NPCs' lane
     sort-key differences were DCLF's own fade write-back (`WriteFadeStores` at Main::Update's entry), not an engine writer; it
     now calls `ScenePublish::NoteFade` (cadence-drop-cells 492 -> 1). Kept parent walks were tried and dropped (stale after
     equipment edits under the fade node); the seal still walks every entry until the event-driven family (lead snapevent)
     replaces it. Light Limit Fix reads lane-written lights from records in read mode. `CS_SIM_SNAPSHOT=free` is plumbed but
     not run: it waits for the event-driven work. All behind `CS_SIM_SNAPSHOT`, off by default. Director merge 6b079cc97.
     Check (/O2, dir3, 1b3758ada): quick in four modes, read quick in native-d3d12, read lane-tour2, observe stall-walk and
     read cadence-drop-cells passed. One native-d3d12 quick stayed on the loading screen for 120 s with frames advancing (no
     hang); the next run passed. Collected as a rare stuck load, not decided.
345. **menuflash: native's grey world after menus, diagnosed; eye from the frame camera** ([menuflash.md](menuflash.md)). The
     grey world after a freezing menu is not D3D12-only and not new: native Vulkan shows it for up to 20 frames in every
     menu-scenes run back to 11-28, D3D12 for 2. It needs a paused, non-freezing menu (console, inventory) before a freezing
     one (journal), and it is added between DCLF's main opaque pass and post. No feature alone removes it; all features off
     but DCLF and Graphics API does. Burst checks gain `max_unsettled` (menu-scenes fails above 10% on exit-inventory and
     exit-journal), so native menu-scenes fails until the cause is fixed (lead menuflash2). Native's render owner takes its eye
     from the frame camera in `Util::GetEyePosition`, never the engine's per-thread renderer state (stale by ~360 units, which
     reset Skylighting's probes on every render-thread change). A rare D3D12 stall in `PaceQueuedPresent` after the journal is
     filed under open hangs. Director merge f24b83701. Check (/O2, dir3, f24b83701): quick in four modes, guest menu-scenes,
     native-vulkan lane-tour2 passed; native-vulkan and native-d3d12 menu-scenes fail on the grey (46% of the frame off), as
     expected.
346. **havokasync: the asynchronous Havok step (phase 4, H2), behind `CS_HAVOK_SPLIT=async`** ([havokasync.md](havokasync.md)).
     In a decoupled overlapped native lane step, list 4 from Cell animations on runs in the lane's tail; the lane pass waits only
     for list 4's earlier rows. VM render-safe, IO, the collision damage drain and the player's Ragdoll post physics run at the
     join; the TexcoordOffset flip becomes CS's, owed at the join; 10 more step-time read sites go through the lane's caves (AE
     and SE matched). The player phase and the main tick never run beside the step proper (each waits about 0.05 ms for the
     other); main-thread world locks beside a step fell from 1,100-2,300 a segment to 0, front and tick waits at most 0.0007 ms
     a pass. Stopgap: Cell animations and each actor's Ragdoll post physics are `WriterScope` writers. Rates at n0/n40/n80 are
     within noise of off (699/538/458 vs 686/526/465): the lane pass drops about 1 ms at n80 but main-only passes grow
     0.05-0.1 ms as the tail's gated writers meet more read windows. The gain needs the publication's `free` mode. Async acts as
     queue on fewer than 8 CPUs and while Precision, PLANCK, SmoothCam or TDM is loaded (`cs.havok_async_block`, U-H3). Hooks
     stay in Lane.cpp's tail (main's OK). Off by default. A navmesh path build crash (also seen with the split off) is filed
     under crashes probably unrelated to DCLF. Director merge 2bf60f330 (Lane.cpp conflicts with the free plumbing resolved by
     keeping both). Check (/O2, dir3, c683ad501): quick in four modes; async: native-vulkan lane-combat, river-footing,
     ragdolls, havok-paths, crowd-anim and guest quick; off: native-vulkan lane-tour2; passed. The full non-unity build caught
     a hidden-name warning in WriterPublish.cpp from 343 (fixed a644dc8d0), its first catch since the rule.
347. **menuflash2: native's grey world after a freezing menu, fixed** (`menuflash2.md`). DCLF's colour epoch drew
     nothing: a freezing menu's background capture frame took no depth shift block (only `World` snapshots did), so it posted
     [0, 1] to the colour shape while the Z-prepass kept 0.999998, and the EQUAL test failed until a revision was adopted (2
     frames on D3D12, up to 20 on Vulkan). `MenuOverWorld` snapshots now take the block; DCLF warns when the colour and Z ranges
     differ (never fired after the fix). Two of 345's findings were wrong: "all features off, no grey" was all black
     (Screenshot off), and the journal alone triggers it. `menu-console-journal` has no `max_unsettled` on exit-console. Also
     the test status file: the status thread, exit path and crash handler wrote one temporary file at once (a passed guest run
     read as a crash); each write is now whole under one lock (3b8b2dd95). Director merge 85e06ba47. Check (/O2, dir3,
     85e06ba47 and 3b8b2dd95): quick in four modes twice; menu-scenes in native-vulkan, native-d3d12 and guest; native-vulkan
     menu-console-journal; full non-unity build; passed.
348. **snapevent: the publication's scene family is event-driven; writer hooks in SWF (phase 3, item 2b)** ([snapevent.md](snapevent.md)).
     The seal no longer walks the scene: each row's other half is built from records the writers' events keep current. Bounds
     come from the actor and object publishes and new SWF job hooks; fade, property and alpha from `SceneTracker::PushUpdate`
     and `NoteFade`; structure is computed at each child edit on the editing thread (DCLF's mirror lags the pump); the sampling
     job seeds geometries new to a kept set. The objects family runs on SWF call events (the four material controllers were
     already SWF families 30/31/51/52 and 61), and CS's controller and job detours are gone. SWF `snap/event-hooks` (ABI minor
     7, pushed, pin 67c625c): `SWF_HOOK_ANIMATED_CELL_OBJECTS`, the cell attaches' fade-reset stores, `SWF_HOOK_PARTICLES_JOB`,
     `SWF_HOOK_UPDATE_CELL_NODE`. Hardware write watches found the missed writers (particle roots, task-pool `NiAVObject::Update`
     on the main thread, published through WriterPublish's existing detour, to move into SWF). The scene family requires the
     actor and object families. Observe: lane-pass differences near snapscene2's except arrows stuck in actors (quick 7,
     lane-combat 48, menu-scenes 7); 0 stale bounds. The seal still costs main-thread time (crowd-anim 248 us, was 191: about
     1,000 changed rows recomputed each seal). Left to snapevent2: the seal's cost, lights read on the main thread, stuck
     arrows, butterflies' LOD bits, the structure delta (item 3) and `free` (item 4). Off by default. Director merge bf38e073f.
     Check (/O2, dir3, bf38e073f): quick in four modes off; read quick in native-vulkan, guest and native-d3d12, read
     lane-combat, menu-scenes, crowd-anim (native-vulkan) and stall-walk (guest); observe lane-tour2; passed.
349. **Phase 5 setup: the mod compatibility harness (lead compat-setup)** ([mod-compatibility.md](../mod-compatibility.md)).
     34 mods are disabled `Compat - ` MO2 folders in `C:\Modding\MO2`, turned on per run with `game.mods_on`; their plugins go
     only into the lab slot's plugins.txt, ordered by masters. `build.cs_off` runs a slot with no stage (vanilla D3D11) to check a
     mod loads before any CS verdict. Configs `compat-render`, `compat-actors`, `compat-menus` compose with a mode; the test
     step `attack` swings or shoots the held weapon. `src/Compat/` holds a DLL registry detected at kPostLoad; each mod's
     workaround goes in its own file there. Load checks: all load except JContainers 4.3.2 (needs a 1.6.1170 build) and
     Skyrim Souls RE 3.2.0 (crashes 11 s in with CS off, HDT-SMP on the stack; the clash is the menus lead's first item).
     Nemesis/Pandora output is not installed (Precision, TDM, Animated Armoury lack animations). Director merge 6a2e34559.
     Check (/O2, dir3, 6a2e34559): quick in four modes, guest compat-render, full non-unity build passed; native-vulkan
     compat-render crashed in FLICK (FUCK.dll, a null read in its HUD draw), a compat finding handed to compat-render.
350. **Phase 5 mod compatibility: three batches categorised** ([mod-compatibility.md](../mod-compatibility.md)). Categories (user,
     2026-12-02): A works everywhere, B works in guest and not native, C broken in both; sub-categories 1 CS-side fix, 2 guest-only
     fix, 3 needs an API integration or a substantial change. Every mod's checks now go through `src/Compat` (registry and one file
     per mod's workaround). Actors (compat-actors): IED, OAR, AMR, Animation Queue Fix, EFM, HPH, NPC AI fix, Actor Limit Fix,
     Animated Armoury and TDM are A; Simple Dual Sheath was C1 (fixed in 352). Rendering (compat-render): TrueHUD, CNO + Infinity
     UI, moreHUD, BTPS, Precision (trails unchecked without Nemesis), Lanterns and DynDOLOD DLL (idle) are A; SmoothCam, Detection
     Meter and dMenu are B3 (their own D3D11/ImGui draws fail cleanly in native; approach: the overlay API); FLICK is C3: its ImGui
     crashes native whether its init succeeds or not, so native stops at device creation with a message naming it
     (`src/Compat/Flick.cpp`, user call pending). Menus (compat-menus): Papyrus Tweaks, po3's Tweaks, Scrambled Bugs, MCM Helper,
     SkyUI, KID, SPID, SkyPatcher, MergeMapper are A, also with read and async; no patch-site clashes. Not loadable on 1.6.1170:
     Skyrim Souls RE 3.2.0 (its Main::Update hook lands one byte off) and JContainers 4.3.2; Nemesis/Pandora output is not
     installed. The async Havok block list is Precision and PLANCK (SmoothCam: casts only in the player phase, `nv-sc-async`;
     TDM: its one cast is read-locked, 4,729 tail steps clean). Director merges 973a9c1e6, efa0dd40b (block list conflicts
     resolved to Precision + PLANCK), ad13f671c. Checks: val26/val27 (quick in four modes, the batches in guest and native,
     async with the actors batch and lane-combat, non-unity builds) passed; native with FLICK stops with the message.
351. **snapevent2: the seal off the main thread, lights from events, the missed writers** (`snapevent2.md`). A
     composer lane on the workers composes changed entries as records change; the seal composes only the rest (crowd-anim read
     248 -> 27 us, quick ~200 -> 55 us, lane-tour2 128 -> 18.5 us; about 0.9 ms of one worker per lane step, accepted: the
     user's direction is off the main thread). Lights come from new SWF light-queue, queue-processing and cell light-colour hooks;
     the seal reads no engine memory (LLF's LOD dimmer stays live, written each drawn frame). Stuck arrows (`SetFadeNode`) and
     butterflies (Papyrus Disable/EnableImpl) are published (lane-combat 48 -> 0). The `NiAVObject::Update` publish moved to SWF
     (ABI minor 8, `snap/seal-hooks` 6b9859f, pushed); CS's detour stays only for `CS_WRITER_OBSERVE`'s caller census. `free`
     seeds kept sets at the seal. crowd-anim n0/n40/n80, one sample each: off 701/549/462, free (plugin windows off) 705/583/503,
     free + async Havok 734/590/537, with 0 read windows and 0 writer waits. Open (lead snapevent3): free with the CBPC/HDT-SMP
     windows hangs (a leaked writer count), the structure delta, read 7-12% slower than off in one pair, SE. Off by default.
     Director merge 5a16a0ce9.
352. **dclfvis: skinned decals and plugin hidden reports** (`dclfvis.md`). Actor blood was black in guest and native:
     a `BSSkinnedDecalTriShape` shares its target's skin instance and partitions, the engine draws it once from its own buffers
     (vfunc 0x1B0 skips the partition loop), and DCLF's capture recorded the target's partitions, drawing the whole body with the
     decal's multiply blend. It is now captured as one partition of its own buffers. DCLF takes `NotifyWritten(SWF_FIELD_HIDDEN)`
     as a hidden event, since `Write` fires nothing for a bit already stored; Simple Dual Sheath's compat watches each hidden
     attach until its late show and reports it that way, so its sheathed left sword draws in all modes. New config
     `actor-blood`. Director merge 367c7409d. Check (/O2, dir3, 367c7409d): quick in four modes; actor-blood in d3d11, guest and
     native-vulkan (red wounds, looked at); read quick in native-vulkan and guest, read lane-combat; observe lane-tour2; guest
     compat-actors; passed.
353. **snapobj3: the object family's open items (queue item B2)** (`snapobj3.md`). The writer ahead of graph
     animation was `UpdateCellNode` (SE 36019 / AE 36995, already `SWF_HOOK_UPDATE_CELL_NODE`): the object family now publishes
     there as source `cell-node`, and world-pass mismatches are 0 in five configs (native-river was 165, lane-combat 325). The
     float controllers publish texcoord records (both TexcoordOffset buffers and the flip count, `Lane::TextureFlips`);
     TextureTransforms' frame start and the shadow build read the frame's buffer from the newest record at its captured flip, so
     ShadowBuild no longer reads the live UV-scroll index (0 texcoord mismatches over 9.4M rows; records older than 4 flips read
     live). Material captures already run at the writers; the request answers and attach captures go with the structure delta.
     Emissive colours and temp effects have main-thread writers and stay captures. No SWF change. Off by default. Director merge
     49f67b1b6. Check (/O2, dir3, 49f67b1b6): quick in four modes; read quick in native-vulkan and native-d3d12, read
     native-river (water scroll looked at), guest-river, observe lod-view, read lane-combat; full non-unity build; passed.
354. **snapevent3: `free` with the physics plugins' windows, written items from records** (`snapevent3.md`).
     crowd-anim's `free` hang with CBPC and HDT-SMP was a lost wakeup: the copy group's end, on a worker, closed the main thread's
     next read window while it waited for writers, so the last writer did not notify. The gate word now holds the open bit, a
     window number and the writer count, and a close names its window (free with windows: crowd-anim 5 of 6, the sixth a new
     native device loss filed under open crashes). Written and settling items join the scene family's kept set: crowd-anim `free`
     reads 3.9k other halves live instead of 150k. Read's 3-8% gap to off (near the 6% noise between two off runs) is the actor
     publish lengthening the tail by about 0.9 ms (more read windows); `free` has no windows, so it is left. SE: read and free
     reach the world (the graph-mode "failures" were AE references, fixed in afcca6368). The full structure delta is designed
     and handed to lead snapevent4. Off by default. Director merge 536d14140. Check (/O2, dir3, 536d14140): quick in four modes;
     read quick in guest, read lane-tour2 and stall-walk; free quick and lane-combat; free + async crowd-anim (windows on);
     passed.
355. **The best implementation on by default: `free` publication and async Havok** (user, 2026-12-02). Unset
     `CS_SIM_SNAPSHOT` is `free` and unset `CS_HAVOK_SPLIT` is `async`; `off` still turns each off. Async still acts as queue
     below 8 CPUs, outside native, in lockstep, or while a mod on `Compat::HavokAsyncBlock()` is loaded. The user's calls the
     same day: the CBPC/HDT-SMP plugin windows stay (U1; what each mod would change is in external-mod-requirements.md); the
     copy group and read windows are removed once `free` is validated; U2 is implemented (357); U-H1 (contact events up to one
     lane period later) is accepted and documented in `Physics.h`; U-H3's automatic fallback stays (why Precision needed it is
     in external-mod-requirements.md; 358 takes it off); U-H4 (multithreaded Havok) stays off; the land tangent correction
     stays; focus shadows are to be made visible before their switch ships; FLICK's native stop stays; the plugins API is a
     needs document only ([cs-plugins-api.md](../cs-plugins-api.md)). SE reference shots are keyed apart from AE's
     (afcca6368). Director commit 80685d174. Check (/O2, dir3, 80685d174 and b56689c68): quick in four modes, an explicit
     off/off quick, menu-scenes in three modes (guest's one exit-inventory spike reran clean 4 of 4, with and without the
     new defaults), lane-combat in native and guest, crowd-anim, river-footing, ragdolls, havok-paths, lane-tour2, stall-walk,
     lod-view, actor-blood, compat-actors, native-river, native-d3d12 rain, full non-unity build, and SE 1.5.97 quick in four
     modes; passed.
356. **snapevent4: the structure delta** (`snapevent4.md`). Under `free` every in-world attach seeds the scene
     family's records and structure on the attaching thread (about 10 us an attach) and the detach lets them go; new kept sets
     take them with no engine read, and a row the step has no entry for is built from them when sampled (the newest records:
     main's call). crowd-anim's live other halves 3,944 -> 32 of 57.3M; written items and unrecorded lights 0. The frame-start
     job, cut plans, material requests and mirror requests run at the lane's sync point (`CopyGroup::SubmitStructure`, 2-3 us a
     sync point; copy group members after 100 ms without one, e.g. loading screens), so no copy group member reads the engine in
     the world. The scene family tracks the whole world under `free` (main's call). Left: the category capture and
     `FindCategoryNodeLive` at the frame start, and about 600 live reads of written items in lane-combat. Director merge
     3f86f988f.
357. **precision: Precision 2.0.6 under async Havok** ([precision.md](precision.md)). From its source (user's request):
     its pre-step patch is inside the step function (76018 / 77851), so it stays correct; its main update (pending hits, body
     adds and removes, a read-then-clear of the hit list) ran beside the step proper, and its post-ragdoll hit-job work changed
     the player's 3D, ragdoll and graph beside the player phase. `src/Compat/Precision` holds the step proper off around its main
     update (`Physics::PluginBegin/End`) and runs its hit-job call at the join after the player's Ragdoll post physics, so
     Precision leaves the block list (PLANCK remains). crowd-anim n80 with Precision: async 220-250 against queue 176; its body
     clones make the step about 7 times longer, and the main tick waits for it in about a quarter of ticks (4.5 ms): a narrower
     tick hold is open. Director merge 5e722c65d. Check for 356-357 (/O2, dir3, 5e722c65d): quick in four modes, lane-combat,
     crowd-anim with and without the plugin windows, lane-tour2, stall-walk, lod-view, menu-scenes in native and guest, read and
     observe quick, native compat-render with SmoothCam, Precision and TrueHUD, full non-unity build; passed.
358. **u2cull: U2, the engine's main-thread code beside the tail** (`u2cull.md`). Native skips the engine's main
     camera walk: DCLF's PortalViews answer the walk's visibility map, the local map reads the graph from the scene node, and
     native builds no scene lists, so two byte-checked patches jump the walk and nop the rooms' and multibound nodes' world-bound
     refresh (redundant writes of constant shape bounds); occluder resets, plane judgement, frustums, multibound results, land
     fade and the distant objects' cull still run. `CS_DCLF_ENGINE_WALK=1` keeps the walk; guest and d3d11 keep it; a plugin
     patch inside the walk keeps it too. The housekeeping FaceGen case is put off beside a tail and runs at the join after face
     morphing. The saving is below noise (the walk costs microseconds); the value is the race removed. Director merge 22eeb9e62
     (switches.json re-rendered in schema order). Check (/O2, dir3, a6b99963d): quick in four modes, native and guest
     Dragonsreach interiors, native local map, native-d3d12 lane-tour2 and menu-scenes, lod-view, crowd-anim; passed.
359. **texpop: land seam rows hold across texture window swaps; terrain heights take each layer's own mip** ([texpop.md](texpop.md);
     user report of ground popping and per-run blend differences). Shader feedback works in guest, native Vulkan and native D3D12
     (13-19k reports in 10 s, about 460 upgrades; d3d11 has no DCLF and no streaming). The ground flicker after loads was DCLF's
     seam capture (`LandscapeSeams.cpp`) dropping a quad's seam row whenever a borrowed land texture's window was superseded
     (414 invalid rows over about 80 quads in one native load); it now holds the old binding until the new one arrives, as
     material bindings do (guest ground flicker 4 of 5 base runs, 0 of 5 fixed; it needs CPU contention to show). Extended
     Materials' terrain height blend and parallax used layer 0's mip for every layer, reading other layers' windows at the wrong
     detail while windows differ; each layer now uses its own (also nudges d3d11 toward the right mip where layer sizes differ).
     Settled land is the same run to run. Left: a one-frame player arm pose after loads under CPU load, in all graph modes; a
     brand-new quad at a cell edge can draw 1-2 frames without seams. Director merge 3953ef62d. Check (/O2, dir3, 3953ef62d):
     quick in four modes; texpop in guest, native-vulkan and native-d3d12 (d3d11 has no tex-stats command, expected); native and
     guest river, lod-view, lane-tour2; passed.
360. **lockremove: the copy group's locks and the read windows removed** (`lockremove.md`; user, 2026-12-02: remove
     them once `free` is validated). `CS_SIM_SNAPSHOT` is `free` (default) or `observe` (a diagnostic; its live compares now race
     the lane's writers); `off` and `read` are fatal, naming the value, and `CS_SIM_SNAPSHOT_FAMILIES` is gone (no ini or config
     in the MO2 instances sets either). The read windows are only the CBPC/HDT-SMP ones (U1); the housekeeping and capture windows
     and the copy group's close are gone. The seal releases the engine, nothing waits for the group, and guest holds no stage.
     The copy group's gate (stages 5-9 at its end, guest's stage-5 hold, the update-end wait) stays only for runtimes without the
     lane (AE 1.7.104, or Main::Update's sites patched by another plugin), where no step is sealed: not a mode, logged at
     install. Live reads left under `free`: the category capture and `FindCategoryNodeLive`, about 600 written items in
     lane-combat, LLF's LOD dimmer, ShadowBuild texcoord records older than 4 flips, the loading-screen model. crowd-anim within
     noise of before, 0 update-end join waits; without the plugin windows 0 windows and 0 writer waits. The lead's own checks
     covered quick in four modes and observe, lane-combat, lane-tour2, stall-walk, lod-view, menu-scenes, loads, interiors,
     crowd-anim and SE quick in four modes. Director merge 9c7af3b58. Merge check (targeted, per the user's rule that merge
     checks test only what changed): build, native-vulkan and guest quick, full non-unity build; passed.
361. **Focus shadows: visible in every mode, with a working switch** (leads focusshadow, focusshadow2, focusshadow3, focusshadow4;
     `focusshadow.md` to `focusshadow4.md`; user, 2026-12-02: fix the switch, and make them
     visible first). Volumetric Shadows' "Focus Shadows" (default on, live) writes the engine's focus target limit (AE 414621 /
     SE 527699), so with it off every reader sees zero targets. Focus shadows had never shown with CS's shaders: Utility.hlsl
     read the focus stencil from red (always 0) instead of green; d3d11 shows them now. In the graph modes the shadow masks get
     every focus input (fades, focus projections, kSHADOWMAPS at t6, kMAIN's stencil plane at t5 through ORG's existing stencil
     view, `.x` under SPIR-V), and DCLF draws the stencil marks: per focus target (from the Focus source's `focusTargets`, no
     engine read) a main-list view with `focusRoot`, no frustum test and no stamps, recorded with mark pipelines (pulled depth,
     LessEqual, no depth write, stencil Replace, bias 8) and `SetStencilRef(index + 1)`; CPU frames before first person, GPU
     frames through the gpuLate pass `core.z.focus-marks` (not a GPU view kind: 1000-2000 mostly empty indirect draws). After a
     view batch set change the marks build their own cull frame from the set's newest live-sphere seq, which fixed a one-frame
     flicker after menus and loads; nothing waits. Cost in crowd-anim: 3.7 mark views, 26 us of culls and 51 us of recording a
     frame, 0.01 ms GPU. Director merge 100467dc5. Merge check (targeted: the branch was tested on f38bb0ccf, before the new
     defaults, snapevent4 and lockremove): quick in four modes, focus-shadow on/off in guest and native-vulkan (on/off differs
     on the player above on/on-again), menu-scenes in native-vulkan and guest; passed.
362. **d3d12perf: native D3D12's gap to Vulkan is a bimodal colour pass** (`d3d12perf.md`; user report 110 vs
     155 fps). Same settings in both backends; every run GPU-bound. The whole gap is DCLF's colour shading, bimodal from run to
     run (main opaque 6.8-8.4 ms slow, 2.3 fast, Vulkan 1.9; the Z-prepass and every other pass match). Not recording mode, the
     pipeline cache, resolution, present or submit waits. `DEVICE_REF_ASSUME_UNIFORM` now applies to every D3D12 vendor: the
     DeviceRef slot is uniform within a draw by construction, which the API contract allows (slow-mode main opaque 8.4 -> 6.8
     ms); DCLF's colour sub-ranges time on D3D12. The slow mode goes to lead d3d12perf2. Director merge a2f269fb2.
363. **psocache: D3D12 already caches pipelines; its slower warm start is elsewhere** ([psocache.md](psocache.md); user's
     question). BasicRHI's one cache interface serves both backends (D3D12: `ID3D12PipelineLibrary1` keyed by a hash of the whole
     PSO stream; warm starts serve all 5,472 pipelines at 0.12-0.16 ms each). The cache now reports driver time on both backends
     and D3D12 writes its file outside the lock (BasicRHI `feat/pipeline-cache-timing` 16a74ff, pushed). DCLF keeps each DXIL
     module's reflection for the session instead of reading it through DXC per pipeline (D3D12 precompile 6.5 -> 5.0 s). Left to
     lead psocache2: ~22 ms per D3D12 DCLF pipeline build, 24 shaders recompiled on every D3D12 start, Vulkan's 3.6 GB cache
     file. Director merge 4f4cbbede.
364. **f10gpu: the F10 pass graph has GPU times in Release** (`f10gpu.md`; user report). The Release profile turned
     ORG's pass statistics off, so native modes (no D3D11 queries) had no GPU source and guest lost its graph rows. They are on
     in every build now (`CS_ORG_PASS_STATISTICS=0` turns them off): with the overlay closed the kept recordings write no
     timestamps (0 pairs read back in steady state); an open overlay costs about 1.0-1.2 ms of render-thread CPU a frame, as in
     Opt builds (left: profile that cost; smooth the bursty graph). The graph says why when it has no GPU times;
     `CS_PROFILER_LOG` now logs the rolling GPU averages. Director merge 68ec6d849. Merge check for 362-364 (targeted): build;
     native-d3d12 and native-vulkan quick after 362-363; build after 364 (the lead checked quick in four modes and the overlay in
     a Release-profile build); passed.
365. **d3d12perf2: native D3D12's slow mode was texture feedback in system memory** (`d3d12perf2.md`). DCLF's
     Lighting colour pixel shader reads (and sometimes writes) texture streaming's feedback buffer from one pixel in 64, so nearly
     every wave touches it; on D3D12 that buffer was a committed `HostCached` CUSTOM heap in system memory, so main opaque and
     decals stalled on the bus (the Z-prepass has no feedback and matched Vulkan). It is now `HostVisibleDeviceLocal` (a
     GPU_UPLOAD heap) where the device supports GPU upload heaps; otherwise it stays in system memory. Warm native-d3d12 perf-taa
     138 fps in 4 of 4 runs (was 67-85 in most; Vulkan 130), perf-dlss 159-163 (was 117-176, bimodal); the main-opaque list
     7.04 -> 2.12 ms. VRAM pressure, residency priority and upload heaps were ruled out; the shader store does not differ between
     fast and slow runs. Left: devices without GPU upload heaps keep the old cost; Vulkan's memory type for the buffer is
     unchecked (its colour pass was already fast). Director merge 41c7ccc05. Merge check (targeted; the lead ran D3D12 and
     Vulkan quick and four warm perf runs): build; passed.
366. **psocache2: D3D12 and Vulkan warm starts** (`psocache2.md`). D3D12's slower warm start was DCLF disassembling
     DXIL five times per pipeline build (fragment facts are now kept per module) and an uncached DXC preprocess per pulled stage
     (the rewritten frame source is now a shader store artifact). The 24 recompiles per start were cs-test dropping the cache of
     every game whose teardown outlasted the exit wait (fixed in c2c23c71d). Vulkan's 3.6 GB pipeline cache file was 97% stale:
     BasicRHI perf/pipeline-cache-bound (dd8fef9) skips a file over BASICRHI_VK_PIPELINE_CACHE_MAX_MB (default 1024) so the
     next save rewrites it, and skips saves that match the file. Warm quick world-ready: D3D12 32.2 -> ~23 s, Vulkan 29.9-36.1
     -> ~23 s, guest 48.2 -> 38.5 s. Cost: one cold pipeline rebuild after a cap reset (guest worst, 58.7 s once). Director
     merge 6139dbdb4. Merge check (targeted; the lead ran quick in four modes and D3D12 menu-scenes): build, native-d3d12 quick;
     passed.
367. **feedbackrb: texture feedback in device memory, read back** (`feedbackrb.md`; user request, replaces
     365's GPU_UPLOAD placement). Texture streaming's feedback buffer is plain device-local memory on both backends and every
     vendor (no ReBAR or GPU upload heap). The colour epoch's last pass (`cs.dclf.texture-feedback-readback`) copies its 256 KiB
     into a per-run region of a 16-region readback ring, and the worker reads the newest copy whose run has committed again,
     never waiting. Words carry a 64-frame epoch in their high 16 bits, so the CPU never clears device memory and torn or old
     copies are harmless. Reports and upgrades match the base in guest, native Vulkan and D3D12 (texpop, ~460 upgrades);
     copies are 4-5 frames old when read; D3D12 main opaque 2.12 ms (fast level); graph time +0.02-0.03 ms; 4 MiB readback.
     Director merge 2bce98ced. Merge check (targeted; the lead ran quick in four modes and texpop in three): build,
     native-d3d12 texpop (Lighting now built through 366's cached D3D12 path); passed.
368. **inputthread: the input thread (presentation interpolation phase 1)** (`inputthread.md`,
     [presentation-interpolation.md](presentation-interpolation.md); user plan, supersedes rel-camfix C-6). Native mode reads
     the mouse by Raw Input on a message-only window on its own thread and serves the game's mouse read from it with no device
     call. The engine's only mouse Acquire is inside that read (Ghidra, SE: BSDirectInputManager::GetDeviceState from
     BSWin32MouseDevice::Poll), so DirectInput never re-registers and takes the mouse; a lost registration is retaken, and a
     1 kHz DirectInput fallback starts after 3 losses a minute or a failed re-register. ClipCursor replaces exclusive mode's
     confinement while foreground with the OS cursor hidden and the game unpaused. XInput is polled every 1 ms; gamepad look
     between polls is the last poll's gain times the stick integral. latency-look drawn camera p50 7.3 -> 5.0 ms (same-base A/B);
     residual 0.000/0.001 deg. Gamepad and focused feel wait for the user's hand check. Director merge 69725469c. Merge check
     (targeted; the lead ran camfix-turn, latency-look, first-person-switch, update-cap30/240, guest and d3d11 quick): build,
     non-unity build (new .cpp), native-vulkan camfix-device; passed.
369. **presmeasure: presentation measurement (interpolation phase 0)** (`presmeasure.md`). Each Present in
     stall-renders.csv records DCLF's upload sequence, the drawn camera eye (after late look), the player's and a watched NPC's
     drawn bodies (palette bone centroids from DCLF's upload job, after DrawStill, so phase 3's blend shows in them) and two
     reserved alpha columns filled through StallProbe::OnPresentationAlpha. `watch <n>` picks the NPC; `interp-walk` (player
     runs about 15 s, a melee bandit chases) and smooth.py score even displacement per Present and body minus eye; judder.py
     and shake.py key renders on Presents, not snapshot ids. Baseline native Vulkan: defaults still 58% (60 of 144), player
     minus eye saw 12.6; cap 30 + lane 20 + uncapped still 80% / NPC 87%, saw 70.7. Director merge c1a963629. Merge check
     (targeted; the lead ran interp-walk at both rates, guest and d3d11 quick): build, native-vulkan interp-walk (still 58.9%,
     saw 10.0, matching the baseline); passed.
370. **presclock: presentation clock and camera position (interpolation phase 2)** (`presclock.md`). Lane
     steps carry their time (summed capped real seconds) and seal time; actor and object records carry a Main/Lane clock tag
     set from the actor (the player and its main-thread mount are Main); one presentation clock per source maps source time to
     wall time from arrivals and presents at now - (period + jitter margin), with one delay in lockstep and the history-break,
     teleport, cut, load and pause resets; the native camera's position blends between the last two main passes before late
     look (locked states also slerp rotation), with a one-pass positional pad on the portal walk's outer frustum;
     CS_MOTION_INTERP=0 turns it off. interp-walk camera d2 5.23 -> 0.43, still 59% -> 0% at defaults; at cap 30 + lane 20,
     still 80% -> 1.7% but d2 stays ~10 from game-driven rotation steps. Body minus eye rises until phase 3 (expected). User
     call: the game-driven part of rotation also blends on the main clock, mouse and pad look stay immediate on top (amends
     the plan's decision 1; lead presrot). Open: camfix-turn+cap30 third-turn burst at lane 20 varies 9-68 in every build
     (presrot). Director merge 205c90870. Merge check (targeted; the lead ran mvec-turn, cadence-still, cadence-drop-cells,
     update-cap30/240, latency-look, camfix-turn, guest and d3d11 quick): build, non-unity build (new .cpp), native-vulkan
     interp-walk (cam d2 0.445); passed.
371. **presrows: rows and palettes blend to presentation time (interpolation phase 3)** ([presrows.md](presrows.md)). DCLF's
     written rows and palette blocks carry a Main/Lane clock and their ticket's sample times; ApplyOne keeps a sparse entry
     (three timed samples plus the last drawn value) only where previous is what was drawn; the upload's blend step after
     DrawStill draws the pair around the render's presentation time with the last drawn value as previous, and the entry leaves
     once its newest sample was drawn twice. The lerp is element-wise and keeps row lengths. A 1024-unit jump, a rotation
     element change over 1.2, a hidden-root change, a new owner, a lost record or a clock reset draws the newest sample.
     First-person members blend in the first-person camera's space. CaptureParity and FrameAudit read the newest sample.
     Rule 10 now reads: a render draws its ticket's row set, with values blended to presentation time. CS_MOTION_INTERP=0
     turns it off. interp-walk defaults: player d2 5.28 -> 0.60, NPC 4.76 -> 0.36, still 42% -> 0%, player minus eye 5.53 ->
     0.28; at cap 30 + lane 20 body minus eye stays ~10 from the camera's game-driven yaw steps (presrot). crowd-anim (80
     bandits): 2.35 vs 2.10 MB sent a render, 1 ms on the frame-values pool thread, frame rate unchanged, so no GPU blend.
     Follow-ups: SWF SetPosition/MoveTo discontinuity hook; 4 single-render clock resets at lane 20 (presrot). Director merge
     ba05f62bc. Merge check (targeted; the lead ran first-person-switch, mvec-turn, cadence-still, cadence-drop-cells,
     lane-combat, native-interior, crowd-anim, guest and d3d11 quick): build, native-vulkan interp-walk (player d2 0.47,
     player minus eye 0.26); passed.
372. **presrot: game-driven camera rotation blends; third-person latch after main-only passes** (`presrot.md`;
     user call 2026-12-02, amends the plan's "rotation immediate"). Late look's capture splits each pass's heading change into
     consumed counts times gain and the game's remainder, summed per run (a lock, mode change or game turn over 0.2 rad ends
     the run and is drawn at once); the render side turns the newest rotation back by the remainder beyond the blended pair
     before placing the eye, then late look adds newer input. Pitch is not split. The split runs with Late Look off too.
     interp-walk at cap 30 + lane 20: camera d2 6.95 off -> 0.84 on, player minus eye 3.17 -> 0.86 (smooth.py now splits at
     drawn-heading cuts over 0.3 rad: the route's scripted SetHeading turns, which were also phase 3's 4 clock resets).
     Separate fix: late look's third-person heading latch skips simulation-lane main-only passes, where the chased camera
     received two polls at once; at lane 20 the residual went 0.60/0.90 -> 0.000/0.001 deg, late look no longer switches
     itself off, and the camfix-turn third-turn spike went 9-68 -> 4-8 (it was in every build, before the input thread too).
     Open: at cap 60 + lane 40 the camfix-turn third-turn burst spikes ~29 at the left edge (73-104 flickering tiles) with
     interpolation on and off alike and residual 0.000, so it is neither the blend nor the latch. Director merge 89a60ff63.
     Merge check (targeted; the lead ran interp-walk at both rates, camfix-turn, camfix-device, latency-look, three quicks):
     build, non-unity build, camfix-turn at cap 30 + lane 20 (spike 5.3) and at lane 40 (above); passed.
373. **edgespike: the lane-40 camfix-turn edge burst is a cart wheel, not a defect** (`edgespike.md`; closes
     372's open item). The third-turn burst at cap 60 + lane 40 (~29 at the left edge) is a cart wheel's thin near rim moving
     24 px a snapshot (14 px for the background, third-person parallax) out through the edge tiles in even steps, so
     flicker.py scores each cell dark for one snapshot. Repeated renders of a snapshot are identical. The default lane at cap 60
     scores the same (19-28.5 in older runs); cap 30 bursts end before the rim arrives, which made it look lane-specific. No
     code change. Director merge (docs only; checked the lead's crops); no runs.
374. **presstep: lights, grass bodies, sun entry and texture transforms follow the blend (interpolation phase 4)**
     ([presstep.md](presstep.md)). A render-side keyed blend (Snapshot::PresentationTrack: three timed samples per key, the
     rows' pair and alpha, the 1024-unit break) places Light Limit Fix's captured lights (Lane for a scene record, Main for a
     live read), the local shadow cache's actors and Grass Collision's bodies per actor at presentation time. The row blend
     also lerps the sun entry, so the cascades' caster test follows the drawn body. Texture transforms keep their last three
     lane-step reads and lerp on the lane clock (a 0.25 jump draws the newest). Light/grass point minus body d2 at cap 30 +
     lane 20: 6.8-8.4 -> 0.9-2.2; at defaults 5.0-5.6 -> 0.15-0.25; crowd-anim fps unchanged. Not blended: particle rows,
     Advanced Skin's wetness waterline (shading rows have no clock), the engine's shadow-light choice; a blended shadow light
     keeps its newest shadow projection. Director merge f8b99392b plus a C4459 rename the non-unity build caught. Merge check
     (targeted; the lead ran interp-light, llf-local-shadows, lane-combat, forest-walk, first-person-switch, shadows-blend,
     quick, mvec-turn, cadence-still, native-river, crowd-anim, guest and d3d11 quick): build, non-unity build, native-vulkan
     interp-light at cap 30 + lane 20 (lights 1.8-3.3, grass 0.9-1.8 vs 6.7-8.2 newest); passed.
375. **presui: Motion Interpolation and mouse source settings (interpolation phase 5; plan complete)** (`presui.md`).
     "Motion Interpolation" (Advanced, Simulation Lane card, on by default, native only) is the control; CS_MOTION_INTERP /
     cs.motion_interp overrides it when set (the checkbox greys out). Each capture stores the setting in its snapshot and a
     render follows the snapshot it adopted, so a change never lands mid-frame; off, tickets carry no sample times and held
     entries draw their newest sample and leave. Camera Latency Fix's "Read the Mouse With Raw Input" (on by default) makes
     the input thread read DirectInput at 1 kHz when off (the pre-thread path is gone); its .ini is 1-1-0. The Simulation Lane
     card's Debug section shows both clocks and each blend's entry count. render-thread-handoff.md and mod-compatibility.md
     describe the model, rule 10's wording and the input thread. interp-walk: on, cam d2 0.44, NPC 0.32; off (setting or
     switch), 5.26 and 4.95 with 59% still. Director merge 653a38a80 (TextureTransformsPool conflict with 374's rename
     resolved to presui's on/off handling with the rename). Merge check (targeted; the lead ran interp-walk on/off by setting
     and switch, camfix-device with each mouse source, guest and d3d11 quick): build, non-unity build, native-vulkan
     interp-walk (cam d2 0.375); passed.
376. **loadframes: after-load seams and terrain mip warnings** ([loadframes.md](loadframes.md)).
     A rebuilt land quad (a land record load rebuilds its neighbours too) keeps drawing its last complete seam value until
     the new resources' textures are bound (31860a366); a brand-new quad still waits for its first binding, as d3d11 does.
     GetTerrainLayerMipLevel returns once, so its 12 X4000 warnings are gone (2c492c747; optimized DXBC is the same program).
     The after-load arm pose needs two games loading at once and the player's records stay smooth, so it enters in
     FrameValues or later; the GPU room resolve is designed, not built (26 files, five shader families, 1-3 frames per
     interior load). New cs-test config loadframes. Director merge d6ceeecec. Merge check (targeted; the lead ran guest, native-vulkan
     and native-d3d12 quick on the same tree): build, non-unity build; passed.
377. **crowdshadow: NPC focus shadows no longer flicker in crowds** ([crowdshadow.md](crowdshadow.md)).
     Native's actor pre-cull (S6, SideEffects.cpp) read NPC root bounds live while the simulation lane rebuilt them, often
     seeing radius 0 mid-update. That marked actors in view kNotVisible for an update; the engine's focus loop skips those, so
     an NPC left the 4 focus targets for one frame and took the cascades (crowd-focus bursts 16-32, 18-67 one-frame flips a
     run). The pre-cull now tests the union of the geometry bounds in each actor's newest published actor-family record (live
     bound only without a record; a zero live radius keeps the last sphere): bursts under 2 with interpolation on and off,
     flips only while actors spawn (vanilla does the same). S7's animated-reference visibility reads live root bounds the same
     way; not measured. New config crowd-focus (fails over max_spike 10 / max_tiles 4). Director merge 46692a7e0. Merge check
     (targeted; the lead ran crowd-focus native-vulkan on/off interpolation and guest, native-vulkan and native-d3d12 quick):
     build, native-vulkan crowd-focus (bursts 0.25-0.88, 0 flickering tiles); passed.
378. **skyflicker: the drawn camera is the frame's eye (amends 370)** ([skyflicker.md](skyflicker.md)).
     Native's per-frame block takes the drawn camera's position (presentation blend, then a late-look orbit) as
     CameraPosAdjust, no longer the snapshot's eye with the move in the view matrix. Shaders assume the eye is at the
     camera-relative origin (Physical Sky's AP shadow and composite, Sky.hlsl, Lighting/Grass/Water view vectors), so the
     sky's shading dipped on each fresh render and recovered over the repeats, the atmosphere and cloud flicker the user saw
     while running. The previous eye is the last render's block, so motion vectors and history compare render to render. The
     sky root (DCLF sky objects keep their place relative to the snapshot camera, drawn around this render's eye), Grass
     Collision's bodies and Skylighting's occlusion map follow the frame eye. Game-side code that makes a value camera-relative
     must use the frame eye. interp-sky at cap 30 + lane 20: first-render sky step -8.0 to +0.1 (interpolation off +0.5);
     interp-walk and interp-light as smooth as the base the same day. New config interp-sky and tools/cs-test/skystep.py.
     Director merge 4e9985bf6. Merge check (targeted; the lead ran the four quick modes, camfix-turn, native-river,
     interp-walk/light): build, non-unity build, native-vulkan interp-walk passed; the first interp-sky run died on a full C:
     and passed on 60054c695 (sky step i0 +0.36, i1 +0.40).
379. **sunglare: native draws the sun disc and its glare; graph occlusion counts are real** ([sunglare.md](sunglare.md)).
     Native's sky draws turn billboard leaves to their view's camera from the root capture (the engine turns them in culls
     native does not run; the disc and the sun's query quad lay flat, so native had no sun at all). The sun glare is a
     native-only sky client at EngineDraws (cs.sky.glare), drawn at the post-resolve's end in third person and once over the
     first-person view in first person, as D3D11. QueryRing notes its stores with RunSlotsRegistry, so a stage's counts are
     read from the run it submitted: every graph occlusion count read 0 before, in all graph modes; decal occlusion tests now
     get real counts too. The VUID-10684 SPIR-V blocker no longer reproduces with DXC 1.9.0.5399. sun-glare rings around the
     sun, d3d11 153.6/137.0/112.8, native D3D12 153.5/136.8/112.5, Vulkan +5 (exposure). Guest sun-glare (Physical Sky off)
     never loads, before and after: lead guestload. Director merge 60054c695. Merge check (targeted): build, non-unity build,
     native-vulkan and native-d3d12 sun-glare, guest quick, guest and native-vulkan actor-blood (decals); passed.
380. **grassfire: the tundra's flame-like grass is its real texture** ([grassfire.md](grassfire.md)). The red and yellow
     stalks in interp-sky's native bursts look the same in D3D11, guest, native Vulkan and native D3D12 (grass-fire, stage
     dir3 at 4e9985bf6). No change; grass-fire stays as the four-mode grass comparison, and an "Accepted differences" entry
     records it. watergap (no merge): the river gap was measured again and Skylighting ruled out; the composite's inputs are
     next (lead watergap2), notes in the defect entry.
381. **texxform: texture transforms before the Z-prepass are not a defect** (`texxform.md`). No epoch before
     main.depth reads the main material rows in guest, native Vulkan or native D3D12: the reflection and first-person depth
     run inside main.depth after texture-transforms.apply (the logged epoch order matches in all three modes), and the
     shadow/occlusion epoch reads the shadow rows, whose latch carries no animated rows. ResolveSchedule already refuses an
     install that places the animated-rows pass anywhere else, and every latch takes the one blended backing per render, so
     the reflection draws the main view's blended values. The entry moved to accepted differences; a readback of the copy
     joins the material-row readback entry. Docs only. Director merge 0a2d8788f. Merge check: none needed (no code).
382. **animvis: native's animated-reference visibility (S7) is not torn** (`animvis.md`). S7 reads live root
     bounds as S6 did before 377, but measured they never tear: native-vulkan river-flicker and lane-tour traces, 1.7M reads,
     0 at radius 0, 2,845 verdict changes, none with a zero or jumped bound (changes only at loads, scripted turns and camera
     switches). No code change; noted under Accepted differences. If ever needed, S7 can take published bounds from the
     objects family, whose index today holds only FrameValues' movers. Docs only. Director merge 845c0f70a. Merge check: none
     needed (no code).
383. **guestload: startup pipeline builds queue behind play's** ([guestload.md](guestload.md)). guest+sun-glare never
     loaded: no deadlock, but DCLF's load hold waited for play's pipelines queued behind all 1,622 builds of the startup
     pipeline step (Physical Sky off changes the Lighting programs, so the driver cache missed every key; cs-test compiles in
     the background, and a killed run saves no cache, so the cold combination stayed cold). A finished build counts as
     progress, so the stall release never fired. BuildExecutor now has a lowest BuildKind::Background queue; the step's
     main and shadow builds go there, and play's request for one of their keys promotes it (whichever copy is reached first
     runs, once). Users without background compilation see no change. Warm guest+sun-glare hold 0.8 s; a cold run with a
     shader compile ended its hold 3 s after the compile while the step still built. A cold pipeline cache without a shader
     compile is not yet observed (check: the hold ends before "pipeline precompile: done" with "moved ahead" above 0). Guest
     draws no sun glare: lead guestglare. Director merge 5cb0a5ed2. Merge check (targeted; the lead ran guest sun-glare
     cold and warm, d3d11, native-vulkan and native-d3d12 quick on the same code): build, non-unity build; passed.
384. **guestglare: guest draws the sun glare** (`guestglare.md`). In graph mode the engine's D3D11 context
     keeps binds and drops draws, guest included, so the engine's glare draw (the post-resolve's last
     RenderBatches(0x5C006072)) drew nothing. A guest-only GlareBatch hook builds the draw from the engine's registered pass
     (the engine's cull has already turned the billboard), takes the pass out and submits it to the cs.sky.glare client;
     if the client can't draw, the engine's call runs as before. Native keeps drawing it from the frame ticket. sun-glare
     rings, shot "sun": guest 177.5/147.9/119.2/93.3 before, 180.5/159.6/142.5/116.1 after; d3d11 174.3/154.2/137.8/113.7;
     native unchanged. Both Vulkan modes read about 5 brighter near the sun than D3D11 and native D3D12 (not exposure, the
     away shot matches): lead vksun. Director merge d2eeca665. Merge check (targeted; the lead ran sun-glare in all four
     modes on the same code): build, non-unity build; passed.
385. **refrtoggle: a reference's parts switch to refraction together** (`refrtoggle.md`). The first refraction
     toggle's "pink, untextured" parts were the player's bare skin under armour that had already turned: each part kept its
     opaque binding until its own refraction key built (MergeJoin's per-part readiness), and the armour's keys built first.
     Coordinator::RefractionGroupWaits keeps a ready part staged while another staged part with the same moveKey still waits;
     the last admission re-queues them all, and after 600 scene frames a part switches alone. New test switch
     CS_DCLF_COLD_REFRACTION_MS (dclf.cold_refraction_ms) leaves refraction keys out of the startup step and starts their
     builds late on their own thread, since a warm manifest hides the defect. Left: a cold toggle still waits for the keys'
     Lighting pipelines, which refraction never draws. Director merge a685a99eb (MainPipelines.cpp conflict with 383's
     background queue resolved: one completion, the background handle on the normal path, the cold delay only for play's
     builds). Merge check (targeted; the lead ran cold and warm in native Vulkan, guest and native D3D12, and D3D11): build,
     non-unity build, native-vulkan refraction-toggle cold at 8 s (on1 whole, on1late and on2 invisible, off2 whole; looked at)
     and guest refraction-toggle; passed.
386. **coldcompile: no settings change wipes the shader store** (`coldcompile.md`). The user ruled that
     loads waiting on the shader compile after a settings change are intended by the cache's design; the only adjustment
     wanted is removing full-cache wipes on settings changes. None exist: the disk store is deleted only by the explicit Full
     Recache button and the DevBench bridge. The Advanced settings' ShaderCache::Clear() calls (Shader Defines, Half
     Precision, Avoid Flow Control) clear memory only and stay, because the memory maps don't key on the user's defines or
     compile flags; the store, which does, recompiles only changed programs (native run with a new define: 7,521 of 7,531
     absorbed, 0 compiled). The post-processing pipeline selector's false "full recache pending" banner is removed. New
     cs-test option build.shader_cache = private (start from the shared cache, never keep the copy). Left: the memory clear
     re-checks every shader against the store (10-70 s); Light Limit Fix's lights visualisation overwrites the user's Shader
     Defines. Director merge be6497400. Merge check: build, non-unity build; passed.
387. **watergap2: graph water re-measured; native Skylighting projection transposed** (`watergap2.md`). The
     old water numbers compared different views: in native the player sinks through Riverwood's dock (z -220 against
     -153). New config river-match holds the player on the dock (tcl), so every mode logs the same camera. With it, guest
     equals D3D11; native Vulkan and D3D12 agree with each other and differ from D3D11 (near water 118 vs 125, water by the
     mill wall 126 vs 118, low wall 109 vs 102). Water terms output one at a time: the engine cube, Dynamic Cubemaps, fresnel
     and refraction match; Skylighting's visibility does not, as native probes read close to open sky.
     Snapshot::PrecipitationOcclusion::Projection now returns the engine's (transposed) layout, so native probes read the
     occlusion map DCLF draws (before, no translation, an empty map); rain occlusion for the rain emitter and Wetness use
     the same matrix. Open: native's Prepass shared-constant commit mostly takes a non-world GetCommonBufferData block, so
     AccumulateOcclusion is mostly 0 and the image is unchanged yet (lead skyconst). Graph ripples 5-10% sharper in guest and
     native, not explained. Director merge b20be9780. Merge check (targeted): build, native-vulkan river-match, native-vulkan
     and guest rain (both rain and wet; cameras differ by the dock sink); passed.
388. **copygroup: the D3D11 copy group fatal is not reproduced; not chased** (`copygroup.md`). "group N waits
     for barrier round M while group K still waits" (two d3d11+river-match runs with a feature off, lead watergap2) did not
     recur in six d3d11+river-match runs with Dynamic Cubemaps or Skylighting off, two under CPU stress (no group even waited
     for its barrier). The user ruled D3D11-only defects are not chased, as that path will be removed. From the code
     (CopyGroup.cpp StartOrAwaitLocked): State::awaiting holds one waiting group; gated publication cannot reach the fatal,
     ungated can in principle in any mode if list 4 runs late and the next update opens its group first. If it recurs or
     shows in guest or native: queue waiting groups oldest first and start every group whose round has fired. Docs only.
     Director merge 4f3291391. Merge check: none needed (no code).
389. **vksun: BasicRHI's Vulkan backend keeps a 3D texture's depth** (`vksun.md`). The Vulkan backend stored
     depthOrLayers = 1 for every Texture3D, so a whole-texture copy took slice 0 only. Exponential Height Fog copies its
     froxel scattering volume into a history each run (about 96% of each froxel), so on Vulkan slices 1-63 stayed zero and
     native Vulkan and guest drew almost no fog in-scatter: a bluer sky everywhere and a brighter sun region (the "Vulkan sun
     region" gap from 379/384; the sun and glare draws were right). depthOrLayers now holds a 3D texture's depth, as
     import_image did; barriers and subresource ranges take their layer count from VkTextureLayerCount (BasicRHI
     fix/vulkan-3d-depth 01efb0a, pushed). sun-glare "sun" rings: native Vulkan 180.1/159.1/142.0/115.6 before,
     173.6/153.6/137.0/112.7 after; guest 173.8/153.8/137.4/113.2; D3D12 173.5/153.5/136.9/112.6; d3d11 173.4/153.4/136.6/112.4.
     Other whole 3D copies on Vulkan (Atmosphere and Fog's medium history with Physical Sky) now take every slice too.
     native-vulkan+sun-glare with Post Processing Mode "Vanilla" stayed on the loading screen twice; not chased. Director
     merge aaf4cc599 (defects-doc conflict: both sides were entries since fixed). Merge check (targeted): build, non-unity
     build, native-vulkan and guest sun-glare, native-vulkan and native-d3d12 clouds (image means within 1, top third within
     2.6); passed.
390. **skyconst: native draws the sky occlusion map into its own target** (`skyconst.md`). Native Skylighting's
     probes read an empty map: IndirectDraws::OcclusionView re-imported its target from the engine's depth target 10 every
     frame; guest puts Skylighting's texture there, native never does, so native DCLF drew the sky map into the engine's
     precipitation map (the precipitation mask's target) and Skylighting's graph twin stayed cleared.
     ShadowEngine::ImportOcclusionTarget gives the sky map the feature's importTarget; only the precipitation mask uses target
     10, and native no longer reads an engine depth target for the sky map. watergap2's reading (387) was wrong: the Prepass
     commit holds the in-world block (AccumulateOcclusion 1, 0 only on zenith frames as in guest). river-match: water by the
     mill wall 125.8 -> 111.0 (guest 112.9, D3D11 113.5), water under the bridge 91.9 -> 82.0 (guest 81.6); native D3D12 the
     same; guest and D3D11 unchanged. Guest and native share the remaining small gap to D3D11 (near water 2-6 darker, low wall
     4-6 brighter, ripples 5-10% sharper). Director merge 86b9ee075 (defects-doc conflict: kept both fixed entries). Merge
     check (targeted): build, native-vulkan river-match, native-vulkan and native-d3d12 rain (the same rainy, wet frame;
     looked at); passed.
391. **psclouds: Physical Sky's graph clouds match D3D11** ([psclouds.md](psclouds.md)). The "6% darker" gap is gone on
     86b9ee075: cloud region means match within 0-4 luma (graph modes never darker) in d3d11, guest, native D3D12 and native
     Vulkan, with the Effects11 "Legacy" profile and with Linear Lighting on (SkyrimCloudy_A cloud body 187.6 / 188.0 / 187.9
     / 188.7; SkyrimClear open sky within 1). Most likely vksun's 3D copy fix (389): the clouds' ambient transport and
     Atmosphere and Fog's medium history copy whole 3D volumes, which filled slice 0 only on Vulkan. New configs clouds-sky
     and clouds-sky-cloudy look up at the clouds with the weather set before coc (setting it mid-run leaves a mid-transition
     shape per mode). Linear Lighting is off under Effects11 "Legacy" (IsLinearLightingActive), so turning it on needs Post
     Processing Mode = PostProcessing. Configs and docs only. Director merge 8fb0d0f29. Merge check: none needed (no code).
392. **vanillaload: Vanilla's cold load wait is intended; the fix is not taken** ([dclf-open-defects.md](../dclf-open-defects.md),
     Load hold and Accepted differences). native-vulkan+sun-glare with Post Processing Mode "Vanilla" stayed on the loading
     screen: no deadlock, but Vanilla turns Linear Lighting off, so every shader is cold in the lab, and DCLF's load hold
     waited for the whole cold precompile (143 s Vulkan, 101 s D3D12). Lead vanillaload's fix (precompile stages queued
     behind play's as BuildKind::BackgroundStage, the hold counting only play's queues; cold hold 32 s) was dropped: the
     user ruled that loads waiting on the shader compile after a settings change are intended. Open from it: every load hold
     ends by its stall release with 426 objects waiting on "pipeline" (at least the 5 s stall per load, nothing withheld).
393. **armpose: the after-load "arm pose" is the war axe, drawn the same in D3D11** (`armpose.md`). The one-frame
     jump is the war axe on the player's hip, about 3.4 units off its path for one game update with the same offset in every
     run; the player's record and the live engine node agree, and D3D11 draws it too (600-frame bursts, spike 20-40 at the
     axe; with Improved Camera or CBPC and HDT-SMP off as well). Two games loading at once only lower the render rate to the
     update rate, so the twitch scores; alone, renders blend it over several frames. A CPU copy of every frame-value buffer
     matched the drawn rows after every send (12 runs, about 50,000 sends), which clears FrameValues' staging and journal.
     Moved to accepted differences. Docs only. Director merge 62155b6b5. Merge check: none needed (no code).
394. **ripples: graph water samples its frame textures as the engine does** (`ripples.md`). DCLF's scene water
     took clamp + point samplers for every slot without a material texture (MainBuild::PackMaterialSamplers): refraction t1,
     displacement t2, flow map t8 and SSR t10/t11. The engine's SetupGeometry samples refraction and SSR bilinear, so point
     sampling the half-resolution SSR and the refraction copy, offset by the normal, added pixel-scale noise and pulled in
     more raw SSR. MaterialPortEvaluation::SetSamplerModes sets a slot's modes without a texture and the material row uses
     them; the water port sets SetupGeometry's (LODLandNoise t15 and Effect slot 0 now take the modes they already set).
     river-match water Laplacian guest 19.3 -> 18.2, native Vulkan 19.2 -> 18.5 (D3D11 18.2-18.4); water mean 121.9 -> 123.5
     and 117.3 -> 120.0 (D3D11 124-126). Open, shared by guest and native: low wall 3-4 brighter, under the bridge 5-6 darker
     (closes with Skylighting's minimum visibilities at 1); guest water about 8% more fine detail with upscaling off. A guest
     run with Skylighting off at boot stayed on the loading screen once: likely the cold compile after a settings change
     (intended). Director merge 965fd595f (defects-doc conflict: kept both sides' newer lines). Merge check (targeted):
     build, non-unity build, native-d3d12 and guest river-match, native-vulkan quick; passed.
395. **llfdefines: feature defines no longer overwrite the user's Shader Defines** (`llfdefines.md`). Light
     Limit Fix's lights visualisation called SetDefines("LLFDEBUG" / ""), replacing the user's defines. State now keeps a
     separate feature-define list: SetFeatureDefine(name, enabled) adds or removes one name, GetDefines() returns the user's
     defines then each feature define the user hasn't set (every compile and the disk store keys), and GetDefinesString()
     (settings save, the Advanced field) returns only the user's text. LightLimitFix::Reset (end of frame, after Present)
     sets LLFDEBUG to match EnableLightsVisualisation, so presets, loaded settings and test steps reach it; the narrow
     Clear(Lighting) stays. New config llf-vis-defines. Logs go CS_USER_DEFINE=1 -> CS_USER_DEFINE=1;LLFDEBUG ->
     CS_USER_DEFINE=1 in d3d11, guest and native Vulkan. Open: guest and native don't rebuild DCLF's graph Lighting programs
     when defines change, so the visualisation (and edited Shader Defines) don't show there (lead defrebuild). Director merge
     12a18546c. Merge check (targeted; the lead ran llf-vis-defines in three modes): build, non-unity build; passed.
396. **settle426: water family shaders are recorded at engine load** (`settle426.md`). The 426 objects every
     native load hold waited on were water shapes: their Water family keys sat in l.blocked with "no family source", because
     ShaderPrograms::FamilyShader(Water) was set only by ShaderPrograms::Precompile, which only CS compile tasks call; a warm
     load with no Water compile task left it null for the session (blocked keys retry only on a frame input change). The
     water still showed through the engine's EngineDraws-anchor batches. The BSShader_LoadShaders hook now also calls
     ShaderPrograms::NoteFamilyShader, which Precompile uses too. No queue order, priority or hold progress counting changed.
     Warm native sun-glare: stall release 5.4 s -> settled 1.4 s (Vulkan), 2.9 s (D3D12); shots go from "objects waiting:
     pipeline 930" to none; water now drawn by the water family. Director merge 8e6024e2e. Merge check (targeted): build,
     non-unity build, native-vulkan and guest river-match (holds settled 0.3 s and 0.7 s; native and guest shot means within
     2), native-d3d12 sun-glare; passed.
397. **skyprobe: graph Skylighting matches D3D11; the remaining water gap is SSR** (`skyprobe.md`). On
     river-match, guest's Skylighting equals D3D11's: the same zenith cadence (1 frame in 7), the same occluders and depth in
     the zenith capture (mean abs difference 2/255), the same probe SH and grid sampling positions within run noise. The
     under-bridge and under-roof gaps were D3D11's wind-blown foliage near the camera (under-bridge 104-118 over 6 D3D11 runs,
     guest 112-113). The real gap is the water's screen-space reflections: water under the bridge 87 vs 81 closes to 92 vs 90
     with Dynamic Cubemaps' SSR off; guest's raw SSR is noisier with higher alpha from the same inputs. The low wall's 1-3 is
     untraced. Next: the SSR ray-march output and the graph ssr.raymarch step's samplers (s0/s2 default, s1/s3 bilinear clamp)
     against the engine's binds. Docs only. Director merge 7058c981c. Merge check: none needed (no code).
398. **defrebuild: Shader Defines changes reach the graph programs** (`defrebuild.md`). In guest and native a
     Shader Defines change (the Advanced field, or a feature define such as LLFDEBUG) reached neither DCLF's programs (they
     re-read defines only on a shader reload) nor OMS/ORG programs (they kept the defines they were queued with). State's
     GetDefinesRevision moves only when the define list changes; ORG's WithCommonDefines tags its result with the revision and
     ProgramBuild::RefreshDefines swaps in the current defines at every stage request (OMS ProgramEnvironment::refreshDefines,
     fix/refresh-defines 8c84e82, pushed; the tag never reaches compiler or store keys). When the revision moves, the pipeline
     registry reloads, through the hot-reload path, the files naming a changed define and their includers (found off the
     render thread); frames keep the old pipelines until a frame revision adopts the new generation. Half Precision and Avoid
     Flow Control change FXC flags only, which DXC never reads. llf-vis-defines draws the visualisation in guest, native Vulkan
     and D3D12. The first change recompiles every registered DCLF Lighting pipeline (104-506 s under loaded CPUs; a wait after
     a settings change, frames never block). Left: the visualisation draws darker than d3d11 in graph modes; Linear Lighting's
     common defines aren't in the revision. Director merge cee657a5b. Merge check (targeted; the lead ran llf-vis-defines in
     four modes): build, non-unity build, quick in guest, native Vulkan and native D3D12, native-vulkan shader-reload-resize;
     passed.
399. **pswx: Physical Sky's remaining paths tested on the graph; voxel cloud lighting fixed** ([pswx.md](pswx.md)). New
     configs, kept as regression tests: clouds-lightning (a seeded strike via the new `call physicalsky.lightning=<seed>`
     test command; a seeded event is generation 1 because the source query hashes it), clouds-layers, clouds-assets
     (synthetic voxel and local cloud assets from data/make_ps_assets.py) and clouds-water (Lake Ilinalta). Lightning (same
     strike and bolt in every mode, flash within 1-3), middle and cirrus layers (sky within 0.5), local cloud maps and clouds
     in water match D3D11; storms matched in storm-tamriel. Voxel clouds were unshadowed on the graph: the voxel lighting
     cache (t85) was made only by D3D11's UpdateLighting and PlanLighting spent its one full rebuild on frames with no
     target bound. VoxelCloudManager::EnsureLighting makes it from Update, and the clouds client invalidates and plans only
     while a target is bound: voxel box 232 -> about 171 (D3D11 155). Open: dense clouds 8-16 brighter on the graph (direct
     sunlight through dense cloud); dark blotches on Lake Ilinalta from the graph water reflection (passed to ssrgap); the
     player not drawn at Bleak Falls Barrow's terrace in graph modes (lead bfbplayer). Director merge 165a5cf74 (defects-doc
     conflict: kept the SSR entry and pswx's new entries). Merge check (targeted): build, native-vulkan and d3d11
     clouds-assets (voxel cloud shaded, no rings; looked at), guest clouds-sky-cloudy; passed.
400. **ssrgap: graph water's mask writes depth for the SSR ray start** ([ssrgap.md](ssrgap.md)). The engine draws water as a
     mask that tests and writes depth (mode 3), then the surface; between them ISReflectionsRayTracing starts each water
     pixel's ray at kMAIN's depth. Since a4d58a5e6 DCLF's mask only tested depth (to stop bands where the surface landed a depth
     step behind the mask), so graph rays started at the river bed (water depth 0.981 in D3D11 against 0.986 in guest):
     stretched reflections that hit more often. The mask's depth mode is 3 again and, in DCLF builds only, Water.hlsl's mask
     writes SV_Depth 2.5e-7 behind the water so the surface still passes (SV_DepthGreaterEqual failed DXIL validation on
     D3D12). Samplers, SSR constants, projection and the blur matched the engine already. river-match: SSR alpha 110 -> 97
     (D3D11 98); under the bridge guest 81 -> 85-87, native 82 -> 85-87 (D3D11 87-88); no bands; Lake Ilinalta's blotches
     gone. Open: guest's open water about 4 brighter than D3D11 and native with SSR off too (outside the ray march); the low
     wall 1-3. Director merge 9b398e11a (defects-doc conflict: dropped the fixed entries, kept the open ones). Merge check
     (targeted): build, non-unity build, native-vulkan clouds-water (no blotches; looked at), native-d3d12 river-match, guest
     river (shoreline clean; looked at); passed.
401. **dynresize: end-of-frame effects draw in the dynamic-resolution part during a drag** (`dynresize.md`).
     With the SDK upscaler suspended (window sized or moved), the engine's ISUpsampleDynamicResolution stands in, and the
     end-of-frame shaders that scale UVs by the dynamic-resolution ratios (tonemap blend, ISCopy, refraction, world map, DoF,
     radial blur, double vision) draw on D3D11 in the dynamic-resolution viewport (RenderEndOfFrameEffects' UpdateViewPort).
     The graph drew them over the whole target, so each stretched the image 1.5x before the upsample (drag-still at 1.5^3). New
     StepArea::Dynamic: a latched viewport using the ratios while dynamic resolution is unlocked and the whole output while
     locked (normal upscaler frames are locked, unchanged); native composites follow the selector they write
     (NativeStep::dynamicViewport). A gated pre-copy (image to scratch) before a Dynamic scratch writer fills the transient
     scratch around the part, only in frames where it draws a partial viewport (without it, black or blue-tinted frames).
     drag-still matches D3D11 in guest, native Vulkan and native D3D12; guest tabout-drag too. Open: native frames during a size
     change show the render-size image top-left with grey around (lead nativeresize). Director merge 687d330de (defects-doc
     conflict: kept both fixed entries). Merge check (targeted): build, non-unity build, native-vulkan drag-still (dragging
     framed as dragged; looked at), guest and native-d3d12 quick; passed.
402. **bfbplayer: unmirrored subtrees are retried past their batch** ([bfbplayer.md](bfbplayer.md)). After a long teleport
     (coc Riverwood, setpos to Bleak Falls Barrow) the player vanished in every graph mode: the move detached his root before
     the new cell's category node existed; that node's walk found the root missing from the mirror and queued it, and
     RefreshBatchCategories retried the queue in the same batch, found it still unmirrored and dropped it for good. DCLF then
     tracked none of his 25 geometries, and graph frames drop the engine's own draws. Retries now start with the next batch,
     and a retry whose root is still unmirrored is queued again, keeping its reference, for up to 60 scene frames
     (kSubtreeRetryFrames), then dropped and counted (back after 9 batches, 35 ms, in the test). New config bfb-player. Director
     merge a6fa50bca (defects-doc conflict: dropped the fixed entries). Merge check (targeted): build, non-unity build,
     native-vulkan and guest bfb-player (player drawn; looked at), native-vulkan stall-walk; passed.
403. **defectdoc: the open defects list cleaned up (user request)** ([dclf-open-defects.md](../dclf-open-defects.md)). 925 ->
     353 lines, about 93 -> 40 entries. Fixed entries are one line each with their decision number; five "built, not
     confirmed" entries keep their open check; about 40 entries were removed with a one-line reason each in "Removed in the
     2026-12-03 cleanup" (October crashes and hangs with no repeat, checks whose switches or tags are gone, D3D11-only items,
     cold compiles after a settings change, the LLF local-shadow section that no longer holds); parity flags consolidated into
     one "re-baseline the parity suite" entry. Docs only. Director merge 705935b49.
404. **nativeresize: an SDK upscaler runs only when its passes are scheduled** (`nativeresize.md`). Native
     frames after a window size change showed the render-size image top-left with grey around. Every frame during the drag was
     right; after it the upscaler resumed (PerformUpscaling locks the dynamic-resolution ratios) while for 40-80 frames the
     frame's schedule still lacked the cs.upscaling client (the copy into kMAIN and the evaluate's run), so kMAIN kept the
     render-size world and the post chain drew it as full size. Upscaling::Main_PostProcessing runs an SDK upscaler only when
     ORGUpscaling::EvaluateScheduled() (evaluate and Upscale clients placed at the Upscale anchor); otherwise the frame draws
     as suspended and takes the dynamic-resolution upsample (softer, correct). New config tabout-drag-shots (six shots through
     the drag). Left: why the schedule goes without cs.upscaling for tens of frames after a drag. Director merge 3e3bcb043 (this
     merge). Merge check (targeted): build, non-unity build, native-vulkan and native-d3d12 tabout-drag-shots (every shot full
     frame, bottom-right detail sd 30-52 against 3.8 for the grey frames), guest quick; passed.
405. **densecloud: graph clouds leave the aerial perspective to the composite** (`densecloud.md`). Physical
     Sky's dense clouds were 8-16 brighter on the graph. The graph's cloud programs do not bind the view medium, so they
     compile with VIEW_ATMOSPHERE_ABSENT and ViewAtmosphere::Enabled() is always false in them: the main, voxel, upper
     (middle/cirrus) and lightning-channel views blended the aerial perspective into the cloud themselves, and Atmosphere and
     Fog's post-water composite added it again. The term scales with opacity, so dense cores were lifted toward the haze
     colour while open sky and thin clouds matched (it looked like missing self-shadow; the shadow volume and voxel cache were
     ruled out). CloudAirFromViewAtmosphere() returns SharedData::PostWaterComposite on the graph and Enabled() on D3D11; all
     four views use it. clouds-assets: voxel cloud D3D11 156.1, guest 156.8, native Vulkan 157.2, D3D12 157.1 (guest 170.0
     before); local deck 169.2 / 169.0 / 168.9 / 168.9 (176.2 before). Left: CLOUD_REFLECTION and other VIEW_ATMOSPHERE_ABSENT
     passes still use ReflectionEnabled(), always false on the graph (unmeasured); two one-off native D3D12 failures in the
     lead's runs (a 15 s PaceQueuedPresent stall, a device removal), both passed on retry, dumps kept. Director merge b82240866.
     Merge check (targeted): build, native-vulkan and d3d11 clouds-assets (clouds match; looked at), guest clouds-layers;
     passed.
406. **guestwater: guest's open-water gap is Skylighting's probe field (no fix)** ([guestwater.md](guestwater.md)). Guest's
     open water reads 4 brighter than native and D3D11 with SSR off (129.1-129.7 against 124.7-126.2 over three runs each);
     with Skylighting's minimum visibilities at 1 guest and native match (125.7 against 125.4), and the low wall too (107.9
     against 108.0). The water draw's inputs, its pre-exposure, ISWaterBlend, the post-water composite and the post chain
     match, and so do Skylighting's constants as the water reads them. The gap sits where the water reflects the mill:
     guest's Skylighting specular visibility there is higher, so the reflection takes more sky cube. Next: the sky-direction
     occlusion map and the probe SH at the mill, guest against native (skyprobe compared guest against D3D11 only). Docs only.
     Director merge d558baa89. Merge check: none needed (no code).
407. **shadowslots: a new shadow key slot rewrites the held latch tables** ([shadowslots.md](shadowslots.md)). After some
     play, some view directions showed a far-cascade slab of false shadow that moved with an actor. A caster with a new
     (vertex layout, technique) pair took a new shadow key slot; when it mapped to an already-bound pipeline,
     `ShadowFrame::SameShape` (which skipped `rows` and `slotLayouts`) kept the old shape, so the slot's draws read the
     bucket's pushed vertex layout. An Argonian head (no vertex colours) read a human head's bone offsets, stretched, and the
     clamped sun cascade flattened it to depth 0. `SameShape` now compares rows and slot layouts by value. Two unattended
     repro runs (about 12,000 frames of a guard fight) clean, and the user confirmed in play. Kept as diagnostics: the sun
     trace (`CS_DCLF_SHADOW_TRACE`), mask debug channels and map thumbnails, slot bits in flattened depth, the slot table and
     palette audits; a native DCLF capture now holds a `shadows/` folder read by `tools/dclf-capture-shadows.py`. Lab:
     worktree stages now copy every `features/*/SKSE` (the default presets); a stage without them failed every reference
     shot on lightness. Director merge 88313a25e. Merge check (targeted): build, non-unity build, native-vulkan, native-d3d12 and guest quick
     (looked at); passed.
408. **grasscol: grass no longer bends ahead of a running player** ([grasscol.md](grasscol.md)). Grass Collision's graph
     path published its per-frame clipmap values (PosOffset, ArrayOrigin) only while `GrassShared::DclfOwned` was set; the
     game half sets that flag and each render's BeginFrame clears it, so DCLF's grass drew with values 14-28 frames old and
     read each cell where the eye had been (p90 241 units behind, max 1950). EarlyPrepass now publishes every frame. Draw-row
     values match the frame's on 881/881 frames (native Vulkan), 920/920 (guest), 2135/2135 (native D3D12); grass-run bursts
     match d3d11. New config grass-run. Left: `DclfOwned` is written by both threads (cross-thread feature state). Director
     merge 080a098a2. Merge check (targeted): build, non-unity build, native-vulkan grass-run (grass ahead stands; looked
     at), guest quick; passed.
409. **ppdof: graph DoF keeps near coverage; saves keep the user's choices** ([ppdof.md](ppdof.md)). Post Processing's
     DoF blurred the whole screen on the graph: ORGDoF made the setup-colour and near-layer images in kMAIN_COPY's
     R11G11B10F, so the near layer's alpha coverage read 1 and the combiner took the half-resolution blur everywhere. Both
     are RGBA16F, as D3D11's since #3171; pp-dof sharpness matches d3d11 in native Vulkan, D3D12 and guest (wagon 2729 on
     native against 2704 on d3d11; 58 before). Settings: State::Save wrote only differences from the feature's base, and
     both default packs set DoF off, so a DoF-off choice was never written and came back when the base changed (a build
     without the Presets folder). State::FeatureEditsToSave keeps what differs from the base, what changed since the last
     save or load, and what the user's file already holds; Restore Defaults and dropped pack edits release theirs at the
     next save. New cs-test step `settings` (save, load, restore=, show=) and configs pp-dof, pp-settings,
     pp-settings-boot, pp-settings-restore. Left: a kept value equal to the base shows no "edited" badge; the settings
     defect was not reproduced through the menu's widgets. Director merge 9d90b7d3a. Merge check (targeted): build, non-unity
     build, native-vulkan pp-dof (focus sharp, out-of-focus blurred; looked at), guest pp-settings, native-d3d12 quick;
     passed.
410. **shadowpose: the player's bind-pose shadow not reproduced; slot audit added** ([shadowpose.md](shadowpose.md)). The
     user saw the player's shadow snap to an unrotated A-pose in the autoload save. A rigid bind pose means an unskinned
     draw, which in the graph modes happens only when the key slot's technique lacks SKINNED. Bad palettes give a collapse or
     another pose, and the pre-407 stale shape gave stretched junk, so neither fits. Not reproduced in native Vulkan: 2,400
     idle burst frames, 2,400 fight burst frames with Improved Camera on, and 18,000 fight frames with the new audit
     (9.3 million skinned caster inputs: 0 unskinned slots, 0 past the table, 0 wrong layouts or geometries). Added
     `CS_DCLF_SHADOW_SKIN_AUDIT` (`dclf.shadow_skin_audit`) and the `shadow-pose` config. The entry waits on the user's build
     and a DCLF capture while it shows. Director merge ff9ee948a. Merge check (targeted): build, non-unity build,
     native-vulkan quick with the audit on (passed; the audit reports every 600 frames, past a quick run).
411. **waterrefl: native SSR's water normal comes from the drawn camera** ([waterrefl.md](waterrefl.md)). The user saw
     water reflections slide and snap back with camera pitch at a distance (the river by Whiterun). Native's ReadReflections
     took the ray march's view-space water up direction from the snapshot camera while depth and projection came from the
     drawn camera's frame block, so late look's pitch correction tilted every reflection ray by twice the correction. Native
     now reads Snapshot::FrameCamera::View(). The user's slide was not reproduced before or after: late look in first person
     (1.25-2.3 deg corrections) at the Honningbrew river and Lake Ilinalta, third-person pitch (native matched d3d11), and
     the user's setup (DLSS, uncapped, about 2.3 renders per update, interpolation on and off). Open lead: third-person pitch
     changes only on a snapshot's first render, so at 2x render rate the view steps at 60 Hz and DLSS history on water may
     lag each step; blending third-person pitch is a user call (12-02 kept rotation immediate). Left: RunLensFlares places
     flares with the snapshot camera (same mismatch class, unchecked). New config water-pitch. Director merge 9b2653365.
     Merge check (targeted): build, non-unity build, native-vulkan river-match (reflections present; looked at); passed.
412. **Native lens flares and SSAO's camera use the drawn camera** (director). Following 411: RunLensFlares placed flares
     with the snapshot's main camera and RenderSSAO's CurrentCamera (SSAO frustum, the SAO/fog composite's eye) read it
     too, while the world was drawn with Snapshot::FrameCamera::View() (presentation blend, late look). Both read the frame
     camera now; guest and D3D11 are unchanged (View() is the snapshot camera there). No measured defect; same class as
     411. Director merge f650f1e60. Merge check (targeted): build, non-unity build, native-vulkan sun-glare (sun, glare and eave
     shots normal; looked at), guest quick; passed.
413. **Native D3D12 hangs and TDRs: D3D12 records late batches each submission** (lead d3d12hang). The 12-03 clouds-sky
     stall and clouds-layers 0x887A0006 were one defect: GPU work that never finished, 1-3 s after a settings change, a
     load or an SSGI reset, in the sun glare's ExecuteIndirect or Atmosphere and Fog's composite dispatch (DRED). Inline
     late batches keyed by their skip answers kept their command list and submitted it again; on D3D12 a kept list
     submitted after resources were replaced hangs the GPU. ORG c6f0e4b sets OwnedRecordingList::keepsList false on
     D3D12 queues (about 1.3 ms more submit-thread time in clouds-layers, frames paced); Vulkan and guest keep lists.
     Telemetry: ORG 532fa0a (retired-run latch reads), BasicRHI 63fc7a0 (stuck submissions' indirect commands with
     BASICRHI_DX12_SUBMIT_LOG=1). Lead: clouds-layers 16/16 (base 3/18 failed), clouds-sky 4/4, tour 1/1. Root invariant
     open (which resource a kept list reaches); the one dclf build-draws hang after a load may be separate. Merge
     cac53839a. Merge check (targeted): build, non-unity build, native-d3d12 and native-vulkan clouds-layers, guest quick;
     passed, shots looked at.
414. **Presentation interpolation: game-driven tilt, presentation game time, first person on the drawn camera, Presented<T>**
     (lead presinterp; user calls 2026-12-04). LateLook::SplitTurn splits each capture's turn into input and game parts
     for heading and pitch together; FrameCamera::Place turns the newest rotation back on both axes, so game-driven pitch
     blends like yaw. Input-driven rotation without late look stays stepped (user). Each render takes a game time lerped
     on the main clock, never past the newest snapshot (SharedData::Timer, grass wind, tree clock steps, cloud offsets).
     The native first-person pass and its FrameValues members use FrameCamera::View(). Snapshot::Presented<T, Traits, N>
     and one pair rule (PairStart/PairAlpha) hold the camera pose ring, PresentationTrack and the game clock;
     TextureTransformsPool, FrameValues and Frame::Alpha use the pair rule. Left: FrameValues entries onto Presented,
     water normal scroll, sun cascade padding, late look's pitch gain needs captures with 2+ y counts. Lead: pitch moves
     within every changed pair (9/139 Presents with interpolation off), wind moves every render. Merge 5c2fcbc5b, plus a
     C4459 fix in TextureTransformsPool. Merge check (targeted): build, non-unity build, native-vulkan pres-interp (first
     person shot looked at), native-d3d12 quick, guest quick; passed.
415. **List-lifetime checks: the D3D12 kept-list hang is not a list-lifetime defect** (lead listlife). Step 0 of the
     rerecsurvey design. BasicRHI (dd2110f) and ORG (fbaf0b7, 3bd071b) check, under org.list_lifetime, that no D3D12 list is
     submitted again before its last submission's first fence is reached, none is submitted twice in one submission, and no
     allocator is reset while one of its lists is pending; ORG checks kept inline lists against their batch's last signal.
     Temporary switches org.d3d12_keep_lists and org.kept_list_delay_us. clouds-layers with keeps on: 3 of 17 hung (the
     glare's ExecuteIndirect), 0 lifetime events in any run (about 65k kept resubmissions checked per run); keeps off 6/6;
     keeps on plus a 30 us spin per kept resubmission 16/16. Decision 413's workaround stays. Merge 6f87d1f6e.
416. **Render-graph cleanup, batches 1-4** (lead cleanup-rg; surveys and user calls 2026-12-04). Dead and write-only code
     (FrameDriver/PostChain census, Recipe/Revision fields, PoseBack), comments without history, ScheduleWindow title
     through T(). Removed switches and their paths: CS_NATIVE_PLACED_BUFFERS, CS_PACING_EXTERNAL_LIMIT, CS_PRESENT_RELEASE,
     CS_SIM_LANE_STEP/OVERLAP/OVERLAP_DEBUG, CS_SIM_PLUGIN_WINDOW, CS_HAVOK_KEEP_STEP_TIME/LEASE/SPLIT/ASYNC_GATE/ASYNC_BLOCK/
     THREADS/POOL/RAGDOLL_FANOUT; the Havok split is always installed. Draw-tap polarity split (CS_ORG_ENGINE_DRAW_TAP,
     CS_ORG_ENGINE_CENSUS_TAP). Shared helpers (DxgiFormats.h, Align, AtomicStats, Runtime, Util::Fnv1a with the correct
     offset). Engine code checks stop the game at startup with the port and address (CodeCheck.h): Lane no longer falls
     back to lockstep. Fixed: StealthLights stats race, an unchecked effect index, jitter stored twice. Deferred: Mode.h,
     ImageSpace's foreign-hook engine-path family (user call), ORG's truncated FNV. Merge 0bd579fad.
417. **Feature cleanup, batches A, G, H, C, B** (lead cleanup-feat). [FGTEST] lines only in test runs; CS_FSRFG_QDEPTH
     replaced by a constant; dead functions, headers, gpu_noise_lib.hlsl and unset defines removed; Util::Button; unnamed
     resources named. Removed CS_REFLEX_RENDER_SIM/PRESENT_ON_SUBMIT/SLEEP, CS_PP_FUSION, CS_ORG_SSGI_DEBUG,
     CS_ORG_VIEW_ATMOSPHERE_DEBUG. No SEH in Streamline or DXVKInterop (user: crash with a dump); no 5 s target retries;
     no per-frame catch(...) or recompiles. Shared port helpers: MakeLatch, Builder::TakeOrFatal, fatal
     PublishedResources::Publish, RevisionOf, EngineDepthOf, ImportDepthView, DivideRoundUp. Comments without history.
     Deferred: CS_NATIVE_D3D11 and CS_ORG_FOG_DEBUG (read in DCLF), the DoF focus difference between paths. Merge 15a72809a;
     switches.json regenerated (24a3d41a1).
     Merge check for 415-417 (targeted): build, non-unity build, guest quick, native-vulkan quick and pp-dof, native-d3d12
     quick (after a boot run warmed the shader edits); passed, shots looked at.
418. **Latch write check and stall-report argument reread** (lead frameupload). Under org.latch_write_check, ORG's LatchBlock
     asks GraphHost before every host write into a stable run's region (Write/WriteValue, so every RunGate open; Zero;
     Bytes; ZeroStableRun; CopyStableRun's target) whether the leases that last read it have completed (ORG 5cb2999). BasicRHI's
     D3D12 stall report rereads each indirect command's argument words and marks changed ones; the cap is 1024 commands
     (bdddd29). clouds-layers with keeps on: 1 hang in 18, 0 early writes of about 13M; native-vulkan 3/3, 0 of about 2M. So the
     D3D12 kept-list hang is not host latch/gate writes racing the GPU, and moving them onto UploadInstance would not fix it;
     the uploaded-latch design is recorded in plans/frameupload.md, not built. Hangs follow the deferred+water and water
     staged builds' switch-in (user: chase that next, lead switchin). Inventory of direct per-frame writes in the notes
     (about 230 latch and gate call sites). Merge 06706a41c. Also cs-test keeps a shader cache per stage, seeded from the first
     shared cache, and lab slots set the shader store limit to 16 GB (660f78774; user request: leads' caches replaced each
     other's work). Merge check (targeted): build, non-unity build, native-d3d12 and native-vulkan quick after boot warms;
     passed, shot looked at.
419. **One switch reader; lab probes out of Release** (lead diagcut; user calls 2026-12-04). Utils/Switches.h is the only
     reader (environment, then the test config's dclf_ini, then CommunityShaders-DCLF.ini; Set/Find/Path); SwitchFile is gone
     and about 30 raw getenv reads go through it, so every switch can be set in the ini. CommunityShaders.env stays
     (Switches::ApplyEnvironmentFile): it is how DXVK and the Vulkan loader see a value under MO2. Release
     (CS_RELEASE_PROFILE) compiles out StallProbe, EngineZones, PoseWatch, GpuEventTimers, MemProbe, SpillLab, the texture
     census, CS_TEST_CRASH/HANG, the screenshot burst, GPU counters and the test runner; it keeps the DCLF capture, logs,
     the hang watchdog and crash dumps (Release DLL 53.8 MB vs Opt 68.2; probe symbols absent from its PDB). VkDriverTrace:
     the per-allocation module-name walk runs only for its lab switches; the client memory priority for DLSS, DLSS-G,
     FidelityFX and Streamline stays on by default (user) through a path that classifies the caller's module once per module
     (director, a195ec763). The last CS_PACING_EXTERNAL_LIMIT read removed. Lead: Opt quick runs in three modes, a DCLF
     capture with shadows/ in native Vulkan, a Release link. Merge f4db47efe. Merge check (targeted): build, non-unity build,
     native-vulkan, guest (VkTrace hooked at priority 1), native-d3d12 quick; passed.
420. **The player sank between lane steps because of the foot IK clear; the ground hold is removed** (leads groundhold,
     groundhold2; user: find the cause, then remove the hold). The player's foot IK flag (BGSFootIkRaycastInterfaceDB, SE
     514961 / AE 401101, entry byte +0x30) decides whether bhkCharacterMoveFinishEvent's handler keeps the location's z or takes
     the controller's, and whether root motion adds the animation's motion or eases toward the controller. The Player
     animation job (SE 38099 / AE 39055) clears it just before the player's animation. Decoupled, the player's animation runs
     on the main thread every pass but the clear stayed in the lane step, after it: once per step the next movement snapped z
     up to the controller and root motion carried it back down, a saw at the lane rate. Lane.cpp's FootIk clears the
     player's flag before its main-thread animation and a hook on the job's clear (+0xB) restores the player's flag on
     decoupled passes. CS_SIM_LANE_GROUND, PlayerRootMotion and its stats removed. Standing saw: native Vulkan 0.655 to
     0.013 (lead), guest 0.000; running saw about 4 in every build including lockstep (route terrain). Merge 0b4567822.
     Merge check (targeted): build, non-unity build, native-vulkan ground-run (standing saw 0.016, shake.py), guest quick,
     native-d3d12 quick; passed.
421. **D3D12 kept-list hang paused; stall-time kept list check** (lead switchin; user: resume on the RX 6600, possibly related
     to its glare crash). With org.d3d12_keep_lists=true, native-d3d12+clouds-layers did not hang in 19 runs plus 3 stress
     runs (switchin-stress: about 31 epoch-13 and 17 epoch-18 in-world switch-ins each) at about 180 fps, against about 160
     when it hung; every run still had the epoch 13+14 switch-in. BasicRHI 03b736c adds a check run only at stall or device
     loss time for the stuck submission's resubmitted lists (freed or re-pointed handles, new placements over a kept
     resource's bytes, descriptor slots written again), switch org.kept_list_check. In clean runs it showed SSS, SSGI, Post
     Processing and ImageSpace kept lists naming frame-alias-arena bytes the next build places over (by design); never the
     glare's or composite's. Open: old/new build overlap on those bytes across queues; the glare's bindless indices. Decision
     413's workaround stays. Merge baae781f6; notes plans/switchin.md. Merge check (targeted): build, non-unity build,
     native-d3d12 and native-vulkan quick; passed.
422. **Fail loudly; real waits; one Mode.h** (lead failloud; cleanrg survey batches 5-6 and the mode item). In graph mode these
     are fatal with a clear message instead of logged: guest device install, GraphResources refusals (one Refuse path; a
     mismatched slot join), ShaderBindings, SharedConstants (Make), PublishedResources off the render owner, Revision without a
     host or build manager, PublishBuffer without a slot, the runtime's in-stream log-once paths. Native Tripwire refuses
     invalid depth-stencil, rasterizer and sampler descriptions with E_INVALIDARG as D3D11 does; converters no longer clamp.
     Off-render-thread graphics submit is fatal (no 10 s poll); frame pace waits unbounded (device loss fatal, a GPU that
     never arrives is the hang watchdog's); Physics waits on its world word (no polls, no 200 ms cut); the Improved Camera
     lease waits on the step-end word; CopyGroup structure jobs run as members only when no lane step comes (no 100 ms
     fallback). Defrag's Pin kept (org.defrag only; reason in the notes). RenderGraph/Mode.h resolves the graph mode once
     after GraphicsAPI::ApplyAtBoot; an invalid backend or d3d12 without native mode is fatal at boot; VR runs as Dxvk.
     None of the new fatal checks fired in the lead's runs (three modes, interiors, settings). Merge 3ff82f99c. Merge check
     (targeted): build, non-unity build, guest quick, native-vulkan ground-run (standing saw 0.052, no jumps), native-d3d12
     quick, native-interior (shots looked at); passed.
423. **Late look learns pitch from slow input; water scroll and timer at presentation time** (lead presinterp2). LearnPitch
     learned only from captures with 2+ y counts, so slow aiming (under a count an update) never taught it and input pitch
     stepped at the update rate; captures are now summed until a whole count is in (8a34c3368). Each water material row
     carries the normal scroll's rate per game second (the short way round the wrap at 1) and the frame row the game seconds
     from the ticket to the render's presentation game time, so the shader advances the scroll on decision 414's clock; the
     reflection timer is taken with AtGameTime in CaptureFrame (6aa68ad78). Guest unchanged. Lead: water-pitch-third (Riverwood's
     river, third person): the mill wall and its reflection moved together on every Present at normal speed, never one alone
     slowly; river-flicker repeat/first water change 0.81/1.00. FrameValues onto Presented not merged: a third more blend
     time (crowd-anim n80 510 to 650 us), branch feat/pres-interp-2-fv. The user's slide still unreproduced (suspect: DLSS
     history on water without a reactive mask). Merge 905c196bf. Merge check (targeted): build, non-unity build,
     native-vulkan water-pitch-third, guest and native-d3d12 quick, native-vulkan quick with Improved Camera off; passed.
424. **Frame placement stays off; version churn fixed; cross-version hazard documented as an open ORG gap** (lead placement;
     user decision 2026-12-04, superseding "fix and make default"). Cause of the placement corruption: native epochs are
     revision-driven and each adopts a published placement version at its next recording, moving resources in place, so a
     frame runs recordings of several versions; resources shared by epochs (frame-placed engine targets, declared transients)
     are written at the old backing and read at the new one (entered from Undefined), versions share heap bytes, and eye
     adaptation spreads the garbage. Fix options for a later full design pass (user): an atomic in-world switch (one frame
     revision over every epoch) or a reuse-aware alias planner (resources used by pre-recorded commands locked to their
     previous layout, new resources aliased elsewhere); plans/placement.md. The lead's idle-point adoption was not built.
     ORG a46d5df: multi-epoch candidates a version declines to place no longer count as uncovered, which flipped the summary
     hash every plan (placement on: 1,280 versions and 1,211 forced re-placements in 3 minutes, now 31 and 59, all in the
     first load). New config placement-resize. Not the D3D12 kept-list hang. Left: 512 MB placed against a 101 MB need with
     placement on (stale holders). Merge 1dc081b8a. Merge check (targeted): build, non-unity build, native-vulkan,
     native-d3d12, guest quick; passed.
425. **Cleanup 3: one texture shape and maker, shared port and shader code** (lead cleanup3). RenderGraph/TextureShape.h is
     the single texture description (graph description, BasicRHI image and D3D11 wrap built from it); MakeExport is the one
     path for every exported version (ExportTexture, MakeExportedTexture, CreateExportedTexture, CreateNativeOwnedTexture,
     PrepareNativeOwned gone); a guest twin's first D3D11 wrap now holds its graph texture like later versions.
     Deferred::LatchDirectionalShadow replaces five copies; six single gated-dispatch passes use AnchorPasses::Dispatch;
     height fog and Volumetric Lighting use Builder::Add. Shared shader headers DirectionalShadowLightData, OrgSceneDraw
     (+Bindings) and Random::Rand4DPCG32 (FXC identical for 10 shaders, DXC SPIR-V/DXIL identical in 30 cases);
     check-dual-target-shaders.py in the shader-validation CI job (4 of 148 push-block shaders; a per-shader define
     manifest is next). FrameCamera::WorldToScreen, the depth table from DxgiFormats, FollowJumps/ModuleAt/OwnModule/InModule
     in CodeCheck.h (ImageSpace and DCLF HookSites), EngineZones on Util::Runtime. Lead: 13 runs across three modes and the
     touched features. Merge 3886975ec. Merge check (compile-only, user: refactors are compile-checked): build, non-unity build.
426. **ImageSpace restructure** (lead imagespace; cleanrg survey batch 8). The order-dependent .inl chain is split into
     translation units with headers (Core, NativeSteps, Draws, Hooks, Steps and the World/Chain/Start/Menu step groups,
     NativePost with LensFlares/Screenshots/NativeWorld/NativeStart). StepKeys.h has one encoder per step variant and
     HdrStepOf is the one HDR key for the world chain and menu scenes (MenuHdrKey gone). StepSource is the one place native
     and captured steps differ, with ArmedStep clearing every per-step switch. BuildChainSteps and BuildWorldSteps are
     named Add steps plus Register. No behaviour change (pass counts unchanged; one native-vulkan quick smoke run). The
     engine-path fallback for families another mod hooks is unchanged. Merge e05201c92.
427. **Scene walks investigated; camera helpers into FrameCamera** (lead scenewalks; user: the lane can be absent on AE
     1.7.104 or with plugins hooking Main::Update, and native must keep working there). S7's roots can come from an SWF call
     hook on the animated-reference test (AE 19384 / SE 18972) without the lane; S6 and the stealth NPC sum need per-actor
     values. User chose option a (actor records published without the lane), deferred until after the next test release;
     plans/scenewalks.md. Moved: StoreTransposed (FrameCamera, DCLF ShadowCameras, precipitation occlusion), EyesOf, a raw
     WorldToScreen (DCLF SunCamera's copy removed), kJumpDistance. D3D12 handle types: plan only. Merge 2f5712beb.
     Merge check for 426-427 (compile-only, user: refactors are compile-checked): build, non-unity build.
428. **Chainable Main::Update hooks** (lead chainhooks; user: CS must coexist with plugins hooking Main::Update and support
     AE 1.7.104). CodeCheck::RequireChainedCall: a call site whose call leads into another loaded module is a hook, logged
     with the module, and CS's thunk calls through it; only a call to another engine function or to no module stays fatal.
     Applied to every lane call site in Main::Update and the frame jobs, including the five tail sites fatal since 416;
     housekeeping's case counter is read from the engine's round robin. Byte patches fall back only when another module's
     patch explains the mismatch (SetFrameDelta's entry or a moved frame-delta read: tail not overlapped; an async step's
     time read or the texture flip: async acts as queue), fatal otherwise. StealthLights' LOS call chained; DCLF HookSites
     on the shared ModuleName/InGameCode helpers. CS_TEST_CHAIN_HOOK (Test, out of Release) writes counting hooks before the
     lane. Survey: no surveyed mod patches the five tail sites; the CBPC/HDT-SMP read windows still exist (416 removed only
     the opt-out switch); IED and SDS write actor 3D at Main::Update's epilogue beside the tail (user: add a read window);
     early-loading plugins' hooks on skipped lane sites skip too (user: log once per site); native ports are not gated for
     AE 1.7.104 (user: add its offsets). Lead: native-vulkan and guest quick with the test hook, CBPC, HDT-SMP, IED, SDS,
     TDM, OAR, Precision. Merge 663aaaa40. Merge check (compile-only): build, non-unity build.
429. **IED/SDS epilogue read window; skipped plugin hooks logged** (lead epiwindow; user calls 2026-12-04). Immersive
     Equipment Displays and Simple Dual Sheath write actor 3D from Main::Update's epilogue (AE +0xC3C, SE +0x759), after the
     capture and beside a running tail. WindowSite::Epilogue: Tail::LastCall hooks Main::Update's last call (AE +0xC37, SE
     +0x754, RequireChainedCall), calls on, then opens the window; the entry detour closes it at Main::Update's return. Only
     while either DLL is loaded and a tail runs (native-vulkan with both: 93 windows, 0 writers inside; about 0.5 ms of main
     wait an update in that scene against about 0.05 ms for CBPC's). CodeCheck::NoteSkippedHook logs once per site, with
     the module, a plugin hook inside a lane site skipped on main-only passes, the frame jobs' player parts (lockstep only)
     and DCLF's chained native skip sites (HookSites::RequireSkippingCall). Skip sites that require the engine's exact
     target are still fatal on a hook. external-mod-requirements.md: what IED and SDS would change to remove the window (run
     their epilogue work from a CS callback or a CS writer span, report hidden and transform stores through SWF). Merge
     48c27b202. Merge check (compile-only): build, non-unity build.
430. **Native mode supports AE 1.7.104; ports gated per runtime** (lead rt17104; user: support 1.7.104). Util::Runtime has
     Game, runtime sets, In() and Gate(port, set): on an unchecked runtime a port logs one line and stays off (Checked()
     removed; DCLF's runtime enum is Util::Runtime::Game). Gated on SE 1.5.97, AE 1.6.1170 and AE 1.7.104: SideEffects,
     FaceTint, StealthLights, RenderThread, RenderScene, WaterEffects, the native window-resize hook. 1.7.104 offsets
     (VersionedRelocation::Select / DCLF ae17): Main::Draw's clears, their Finish, the VL block, the render-unsafe clear;
     the loading loop's UpdatePending; Main::Update's DrawFrame call; RenderPlayerView points; DCLF MenuViews, kMenuMasks and
     the blood splatter call; BSGraphics::State's jitter table and early-Z flag. EngineJobs, Physics and EngineZones include
     1.7.104 (64 moved EngineZones sites); the lane stays SE and AE 1.6.1170 (1.7.104 rewrote the garbage job; struct reads
     unchecked). Found by comparing the unpacked executables with 1.7.104's Address Library (scripts in
     _notes/rt17104-tools); not run on 1.7.104. Left: raw struct offsets with no per-runtime value (ImageSpaceManager,
     PlayerCharacter). Lead: native-vulkan quick on 1.6.1170 unchanged. Merge 4a2cd4a67 (blood splatter: epiwindow's
     RequireSkippingCall with rt17104's ScreenSplatterSite). Merge check (compile-only): build, non-unity build.
431. **Simulation lane on AE 1.7.104** (lead lane17104; user: enable the lane on 1.7.104). The lane is gated on SE 1.5.97, AE
     1.6.1170 and AE 1.7.104 (Util::Runtime::Gate kAll). 1.7.104's garbage job (AE 39077) wraps the same three calls with a set
     and put-back of the calling thread's render-unsafe bit (TLS +0x688), as 1.6.1170's other jobs already do; the lane runs
     or skips the whole function and only the main thread clears its own bit, so the ordering holds unchanged. Job lists
     differ by one IO update sync barrier in list 4 (the join already runs VM render-safe then IO). Main::Update's sites from
     +0x2D6 move by +0x12 (InMainUpdate(se, ae, ae17) via VersionedRelocation::Select); PlayerCharacter's queued move and jail
     flag move by +8; Precision's Main::Update call is at +0xC38. Everything else the lane and Physics read is unchanged
     (plans/lane17104.md). Code comparison only (capstone; 1.7.104 was not in the Ghidra session). Lead: AE 1.6.1170
     native-vulkan quick unchanged. Merge 10015c5af. Merge check (compile-only): build, non-unity build.
432. **Native struct offsets checked on AE 1.7.104; job-list globals by id; 1.7.104's second jitter pair** (lead struct17104).
     Every raw struct offset in native code outside the lane matches on 1.7.104 (ImageSpaceManager and its helpers,
     ImageSpaceEffect/BSImagespaceShader fields, RenderPlayerView's sky/TES/UI/water reads, Actor +0x27C, SideEffects,
     FaceTint, BGSAutoWater, the VL descriptor, all of DCLF, RenderGraph engine code, Scaleform, Upscaling); PlayerCharacter
     has no raw reads outside the lane; State's frame counter moved +0x4C to +0x54 but every reader uses id 411489. Fixed:
     EngineJobs and EngineZones read the serving thread's job lists (and EngineZones the job-name table) at fixed 1.6.1170
     addresses, wrong on 1.7.104 (and the table on SE); now Address Library ids 516843/403104 and 508691/380450. 1.7.104's
     UpdateJitter also writes a second pair at State +0x4C/+0x50 while TAA is on; PostChain::JitterCopy names it on 1.7.104,
     PostChain::UpdateJitter writes it, Upscaling writes its jitter there and restores it in PostDisplay (which draws read it
     is unknown). Code comparison only. Lead: AE 1.6.1170 native-vulkan quick (EngineJobs found its lists by id). Merge ec8d006d7.
     Merge check (compile-only): build, non-unity build.
433. **Every chainable hook site chains or skips** (lead chain2; user: anything that can be made chainable should be).
     CodeCheck::RequireSkippingCall: a thunk that skips (or always replaces) its call accepts the engine's function or another
     plugin's hook, logs a hook once per site and calls through it whenever CS calls on; NoteSkippedTarget/Entry/BranchesIn log
     hooks on replaced entries and inside jumped-over code. DCLF HookSites: RequireSkippingCall/Jump/Slot/Entry and
     RequireChainedCall/Jump replace RequireCallTo/JumpTo/Slot/Entry. Converted: DCLF pass capture (slot and 20 group
     insertions), primary cull slots, scene list clears, fades, room visibility (now one thunk per site; a shared func would
     have called one site's hook from all three), reflection LOD roots, local and sun shadow culls, the precipitation mask,
     load hold; native StealthLights, SideEffects, RenderScene, WaterEffects, FaceTint (NOPs and the RenderWaterEffects jump
     became no-op call thunks); EngineJobs (Begin, inline run, JobThread init call through; dispatch and runs skip). Code reads
     became Address Library ids (stage manager global, Renderer::End's timers and frame flag, CreateTriShape), checked on SE,
     AE and AE 1.7.104. Still fatal (chainhooks.md): inline rewrites of indirect virtual/D3D calls, EngineJobs' job call,
     SideEffects' frame counter inc and fade count jne, the first byte of jumped-over blocks, the lane patches from 428.
     CS_TEST_CHAIN_HOOK covers one site of each kind. Lead: native-vulkan and guest quick with the test hook. Merge d134645c2.
     Merge check: build, non-unity build, native-vulkan quick with cs.test_chain_hook (hooks chained and skipped, logged);
     passed. Also cs-test keeps the shader cache of a run the harness stopped (72cd0e8cb).
434. **Render-graph file splits** (lead splitrg; cleanrg survey batch 9). NativeDevice (5.6k lines) is NativeDeviceInternal.h
     plus device/queues, Resources, Context, Present, Interop and Presenter, with NativeState's members grouped into five base
     part structs in their original order; FrameAnchors into Imports, Owner, Stages, Revision and Place; RenderGraphRuntime's
     Initialize (482 lines) into nine named steps and Impl into an internal header, with Submit, Stream, Timing, Epochs, Frame,
     Shaders and Resources files; EngineTargetSet into Shapes, Objects, Sizes, Detours and Declare; Revision into Fragments,
     Prepare, Adopt and Memory; Lane into Sites, Tail, TailReads, Windows and Diagnostics; Physics into Hooks and Probes. Bodies
     moved unchanged (line comparison), per-runtime offsets and checks unchanged, static initialization order unchanged. Merge
     13a61b48b. Merge check (compile-only, no runs per the user): build, non-unity build.
435. **Lab shader recompiles: cache merge copied packs the dying game still held** (lead cachefix; user: every run recompiled).
     An offline reader of the store found packs shorter than the index says (dir4 pack 664: index end 67,100,798, file
     59,956,968; the next pack whole). lab.mirror judged changes from the folder listing (os.scandir), which Windows updates
     only when a file's last handle closes, and procs.alive used GetExitCodeProcess, which reports an exit code while the game
     is still torn down with its files open; so the merge copied the index and the new pack but not the pack the game had
     appended to. The next start dropped those entries, compiled them into the same pack, and the next merge lost them
     again ("artifact invalid" every run). cs-test (2ee7da0b6): cache mirrors stat each file (exact=True); alive() waits on the
     process object and pids_of lists only live processes; the runner waits up to 60 s for the game to be gone before the
     merge; a unit test reproduces the appended-pack case. ORGModuleServices 7ef38b1 (branch fix/shader-cache-invalid, pushed):
     the store drops variant records whose artifact is gone at startup (29,820 removed once) and names lost artifacts and the
     reasons for artifact-invalid misses. Keep-on-stop (72cd0e8cb) stays. Lead: boot runs vulkan, vulkan, d3d12, vulkan, d3d12
     compiled 1, 0, 2,310 (stale d3d12 shaders), 0, 0, with 0 artifact invalid. Left: parallel runs on one stage keep only the
     first merge (a store import would fix it). Merge faf735306. Merge check: build, non-unity build, cs-test unit tests (191).
436. **Feature file splits** (lead splitfeat; cleanfeat survey batch I). Streamline.cpp (2742 to 662 lines) into
     StreamlineReflex, StreamlineUpscalers, StreamlineInterop, StreamlineFrameGen and StreamlineInternal.h; Upscaling.cpp into
     UpscalingPacing, UpscalingTestHooks, UpscalingWindowState, UpscalingFrameGenInputs; PhysicalSky's UI into PhysicalSkyUI and
     PhysicalSkyCloudsUI (scene settings catalog byte-identical); RenderVolumetricClouds (951 lines) into 16 steps in
     VolumetricCloudsRender.cpp; ORGVolumetricClouds' Make into a pass builder; LightLimitFix's LocalShadows and ParticleLights
     into their own files; DoF::Draw and PhysicalLens::SetupResources into named steps. Bodies moved unchanged (line comparison).
     A loading-screen crash in the lead's one smoke run did not repeat: native-vulkan quick passed twice on its stage. Merge d9a4c31d0.
     Merge check: build, non-unity build.
437. **Inline late batches on the submission thread measured; sun occlusion batch keeps its list** (lead recinline; user report:
     RecordInline up to 0.6 ms, RecordOwned.Record 0.2 ms on the submission thread). Native Vulkan (Opt, 143 fps): the
     submission thread is busy about 3.5 ms a 7 ms frame, RecordInline 1.51 ms over 61 calls: per-frame unkeyed passes 0.89 ms
     (DCLF forward.direct, upscaling evaluate, the 179-pass interface batch with the HUD's Scaleform pass, focus marks, blood
     splatter, shadow mask, composite, Bink), skip churn 0.21 (ping-pong ImageSpace steps, cubemap faces), key churn 0.21 (sky
     faces: Run::Hash includes the face), untouched churn 0.08; 46 kept batches about 1 us each. Native D3D12: all 60 re-record
     (decision 413), 3.39 ms. Costs: each list begin about 11 us (reset 4.7, begin through Streamline's hook 4.5) plus end 3.5;
     upscaling's SDK evaluate 143 of 165 us; forward.direct's 50 binds through Streamline's interposer; per-draw rendering passes
     in RasterProgram::Draw (clouds BeginPass 64 us). The sun occlusion parts are keyed by revision (queries per lease;
     QueryRing::Resolves re-records an unresolved run): 41 to 1 us a frame, sun-glare shots match. Kept instrumentation:
     RecordInline zone text names the batch and reason; BasicRHI list reset/end/barrier/heap zones and D3D12 pass/bind/indirect
     zones; upscaling SDK zones (ORG bbb9c25, BasicRHI a2e3742, branches diag/record-inline pushed). Proposed, awaiting the user:
     keep K lists per keyed batch, worker recording of per-frame batches, cheaper list begins, one pass per draw run, HUD out of
     the interface batch, binds past Streamline. Merge 36e31e0c7. Merge check (compile-only): build, non-unity build.
438. **Late batches recorded on the render thread; the submission thread only submits** (lead submitwork; user: recording is
     the render thread's job, the submit thread must not record inline). Late batches were recorded at execution only because
     the mechanism came from guest mode (DXVK records at execution); everything they read is known when CommitTicket returns
     (commit data, skip answers, record keys, the untouched resources from the ticket's publication and frame rebindings, an
     idle list). ORG 549d213: RenderGraph::RecordPersistentTicketLate at the end of CommitTicket asks the skips once, finds
     the untouched resources, keeps both in the segment and records each batch (RecordAhead); SubmitPersistentTicket uses the
     kept values and Gather only submits; counters InlineRecordedAtSubmission and SubmitWhileRecordingLate stay 0. Keyed late
     batches keep up to 6 lists (LRU, own allocation and retention). ORGModuleServices cb5f6f1: RasterProgram::PassRun keeps
     one rendering pass across consecutive draws to the same targets (sky, blood splatter, shadow mask). Dropped: implicit list
     reset in vkBeginCommandBuffer (about 54 us per start on the RX 6600 vs about 5 us explicit), bypassing Streamline's hooks
     (manual-hook mode keeps per-thread state to restore binds after an evaluate), moving the HUD pass (at most 21 us).
     RX 6600 Tracy: native Vulkan submission thread 3.19 to 1.24 ms a frame, render thread 3.46 to 3.78 ms (late recording 1.04 ms,
     65 calls; key/skip/untouched churn 0.79 to 0.31 ms); native D3D12 submission thread 4.11 to 1.66 ms, render thread 18.4 to
     21.9 ms, 47.4 to 45.3 fps (decision 413 still re-records everything; D3D12 kept lists would recover it). Lead: native-vulkan
     quick, sun-glare, menu-ui, clouds-water pass (one cold-stage grey world not repeated in six runs). Branches feat/submit-work
     pushed (ORG, ORGModuleServices). Merge 0dcd60afe. Merge check (compile-only): build, non-unity build.
439. **Grey world after a load with slow window builds** (lead greyworld). The texture import lane ran on the blocking lane
     (Executor::Streaming: two lowest-priority threads in push order) with the texture window builds, so after a load a request
     whose base window was ready waited behind hundreds of window builds; its material stayed withheld, the load hold saw no
     finished material for 5 s, released, and the world drew grey. It needs slow window reads (cold file cache, pipeline compiles
     taking the CPU), so it came and went. Fix (5cfa444c1): the import lane runs on the preparation pool (serialized drain, at most
     one worker); the load hold counts finished base windows as progress (TextureStreaming::BaseWindowsBuilt), as it does pipeline
     builds; its "texture requests not answered" line shows the import lane's state. Lead: with CS_DCLF_TEX_STREAM_DELAY_MS=20,
     before: hold released at 5.9 s, 976 requests queued, grey world; after: hold waited 12.4 s and settled, full scene; two cold
     pipeline runs textured. Left: base windows still build in push order rather than by demand. Merge 32458b948. Merge check
     (compile-only): build, non-unity build.
440. **Cold DCLF pipeline step behind the main menu; RX 6600 mode sweep** (leads precompile, sweep6600). Sweep (plans/sweep6600.md):
     native Vulkan and d3d11 pass every config and match by eye (FSR-FG included); native D3D12 loses the device at state changes
     (3 of 3; lead crash6600); guest faulted past the sampler heap at its first load (lead guestfault); DLSS falls back to FSR and
     DLSS-G is absent cleanly on AMD; the hidden system D3D11 mode hangs at the first loading screen (not chased). Precompile
     (plans/precompile.md): the build pump ran on the 4-wide Preparation pool (about 4.2 builds in flight), the cache saved only
     after 5 s with no new pipeline, XSEPlugin held the main menu for the whole step, and boot exited at shaders-ready. Now
     stages and play builds stay on 4 Preparation runners while background runners use the scheduler's Background class (6 of 8
     workers at the menu and loading screens, 2 in play); the menu no longer waits and a load holds its world until the step ends
     (unless skipped, decision 383); the cache saves every 30 s while pipelines arrive; milestone pipelines-ready, which boot now
     waits for. RX 6600: native Vulkan cold 277 to 160 s with the menu at 51 s; guest 733 to 596 s, menu at 56 s; an interrupted
     start kept 3689 entries. Left: guest pays about 3.5x native per pipeline; cold D3D12 unmeasured (AMD's driver cache warm).
     Merge 79d4917f8. Merge check: build, non-unity build, cs-test unit tests.
441. **D3D12 validation-layer state errors fixed** (lead d3d12val; found in crash6600's debug-layer and GBV runs). (1) FSR's
     accumulate wrote Upscaling::UpscaledTexture as a UAV in COMMON: the host tags images in COMMON but sl.fsr told FFX the output
     was already a UAV and the inputs shader-read, so FFX's DX12 backend moved nothing; sl.fsr now passes FFX the state each tag
     names (Streamline b142d46, branch fix/d3d12-validation pushed; Vulkan was correct). (2) id 1422: D3D12 render target and
     depth textures outside alias heaps are committed in zeroed memory, needing no initialization (the copy queue can't clear;
     ORG fedcd50, branch pushed). (3) An exempt DCLF import texture (Native::Texture2D) written by the main menu is promoted to
     tracked and its ledger writes left it in COPY_DEST while DCLF's raw view expects shader-read: on D3D12 the native context's
     copies of tracked images use COMMON; D3D12 imports keep the wrapped resource's name. Vulkan has the latent counterpart
     (lead vkloss: DCLF rebuilds its view on promotion). Lead: debug layer + GBV main menu without error-level messages (base:
     47 UpscaledTexture hits, 11 id-1422 hits plus the COPY_DEST read); debug layer in the world with FSR: 0 id 1422 (base 70).
     GBV can't reach the world on the RX 6600 (AMD instruments every pipeline). Not fixed: id 1047 cross-queue writes on packed
     buffers (possibly disjoint ranges). A native-vulkan quick lost the device at the loading screen on that lead's stage (lead
     vkloss). The release AIO needs the rebuilt sl.fsr.dll. Merge c3f29cff9. Merge check (compile-only): build, non-unity build.
442. **RX 6600 crash diagnostics; D3D12 state-change removal narrowed; pipeline-binary cap** (lead crash6600). Vulkan sun-glare
     crash did not reproduce (sun-glare, glare-scene camera sweeps with Physical Sky off/on, clouds-layers, RGD armed). Native
     D3D12 with the default build loses the device (0x887A0007) 0.1-0.7 s after many staged epoch graphs attach (every
     window-resize, a coc, Journal Menu=hide); needs Physical Sky's volumetric clouds; not VRAM, upscalers, barrier scope, the
     uploader's copy queue, premature frees, the arena's same-lane bytes, or D3D11-view imports (each A/B'd); DRED gives nothing on
     AMD. Cause open, continued by lead d3d12rm. BasicRHI 4f341fb: Vulkan list slots keep their own marker names (the 8192 global
     ring lost a kept list's names); pipeline-binary file cap 1 GiB (guest ~300 MB and native ~200 MB pruned each other, forcing
     full rebuilds). BasicRHI 1edf1b3: D3D12 crash markers in hang mode (WriteBufferImmediate per list, dumped at removal) and a
     live-memory line every 300 presents. Configs crash6600-glare/resize/resize-noclouds. Merge 3192839c3.
443. **Native Vulkan: promoted exempt texture back to shader-read; unbound-heaps check** (lead vkloss). After a context write
     leaves a promoted exempt texture (Native::Texture2D written by the main menu) outside shader-read on Vulkan, RunOp submits an
     empty external-client batch that moves it back through the ledger (decision 441's Vulkan counterpart; DCLF's bindless reads
     are declared by no pass, so a graph view alone wouldn't hold the layout). BasicRHI ca546af: org.unbound_heaps_check logs a
     draw/dispatch with no descriptor heaps set (never fired in 15 native runs). The loading-screen loss (vk1, fault at AMD's
     descriptor-buffer base + 1408*32) is not sl.fsr.dll (6 of 6 A/B runs passed) and fits the cross-device pipeline binaries
     (lead guestfault); rv1 was a TDR'd hang that has not repeated. BasicRHI branches merged inside the submodule as 6202168
     (rx6600-integration, pushed). Merge 3270c7b0d. Merge check (compile-only): build, non-unity build, switch schema.
444. **Vulkan pipeline files per device configuration: guest fault and native loading-screen loss** (lead guestfault). Guest
     (DXVK's VkDevice) and native Vulkan shared pipelines-vulkan.bin and its .binaries/.identifiers files; BasicRHI's binary key
     hashes only binding-model parameters, identical for both, so each device loaded binaries the other built. AMD lays out push
     constants and descriptor-buffer addresses differently per device: OcclusionCopyCS built fresh reads its UAV handle at push
     offset 0x1c (native) and 0x24 (guest); the ISA RGD caught at the guest fault read 0x1c, so a native binary ran on DXVK's
     device and took set 0 from the sampler buffer (sampler base + 32 x the UAV indices 1886-1891 = the fault page). Both guest
     faults came on stages where native had run; a guest-only stage never faulted in 17 loads; vkloss's native loss (vk1) fits
     the reverse. BasicRHI c50a6e7 (branch fix/vulkan-device-cache-files, pushed): deviceConfigurationHash (sorted enabled
     extensions, core and 1.1-1.4 feature structs, chained sTypes) on create and adopt; d_openPipelineCache opens
     <stem>.dev<hash><ext> with its binary and identifier stores; binary cap 512 MB per device file (replaces decision 442's 1 GiB
     shared cap); also ends guest/native eviction. Lead: alternating native and guest runs on one stage, 19 world loads (17 guest)
     with no fault, each device warm on its own files. Merge f7ed1574b. Merge check (compile-only): build, non-unity build.
445. **Old shared Vulkan pipeline files deleted; RX 6600 sweep 2** (lead sweep2). When d_openPipelineCache opens the per-device
     files (decision 444) it deletes exactly pipelines-vulkan.bin, .bin.binaries and .bin.identifiers in that folder, logs each,
     and retries a held file at the next start (BasicRHI e399572, branch fix/vulkan-legacy-cache-files pushed); the lab stage
     freed 297 MB. Sweep 2 (plans/sweep6600.md): guest passes the whole sweep with no fault (upscalers with DLSS falling back to
     FSR, walk, journal, CS menu, resize, clouds, river, Dragonsreach; FSR-FG 48 fps rendered, ~94 presents/s); native Vulkan
     unchanged; each device loads and saves only its own file; native and guest match d3d11 by eye and run level, about 7%
     behind d3d11 (42 vs 45.5 fps in the TAA window). New: guest drops 751 engine draws and 34 scene views fall through in the
     first 600 frames of the first world load only (lead guestdraws). Merge 435e39a07. Merge check (compile-only): build, non-unity build.
446. **Guest menu-scene capture leaves a streaming draw out instead of refusing the batch** (lead guestdraws). The loading
     screen's 3D model (MenuViews::Scenes::SceneBatch<MenuColour>, CommunityShaders.dll+0x3ad31f, and its shadow light through
     BSShadowLight::RenderShadowmap on the serving thread) hit textures still streaming at the first load; one refused slot handed
     the rest of the batch to the engine, which guest drops in a graph frame (282 draws). A slot failing as Pending or
     StreamedWindow now leaves only that draw out, as native does (kStreaming); other reasons still refuse (c3e1a3a9f). The
     600-frame engine-draw report adds a dropped-by-caller line (e79f5f62d, diagnostics only despite its feat label). Lead: guest
     first loads with 0 loading-screen fall-throughs (3 runs), native unchanged. Left: 180-310 world draws dropped after the hold
     (the player's head parts untracked ~15 steps, two untracked particle systems; lead playerhead). Merge 00b4bae57.
447. **Native resize VRAM leak: stale ExternalClient publications** (lead resizevram). Each native window resize left the
     replaced Engine::kSAO_CAMERAZ (11 MB at 1080p) in video memory: ORG's ExternalClient publication cache (up to 32 entries)
     held its allocation through cached bindings, evicted only when it needed room. ORG cee3ca5 (branch fix/resize-vram, pushed):
     a cached entry goes once a resource it was built from is gone or re-backed. CS 24a367133: native textures pass debug names
     to ORG. Native Vulkan: BasicRHI heaps flat from round 2 to 7 (2394/2433 MiB; before 2369 to 2561 MiB, 14 copies of the
     texture), flat with upscalers. Open: the OS counter still rises ~100-170 MB per round while the driver's own usage
     (VK_EXT_memory_budget) stays within 90 MB: outside CS and ORG (an RMV trace is the next step). Merge 3441ac2fb.
     Merge check for 446-447 (compile-only): build, non-unity build.
448. **D3D12 crash markers per recording; the RX 6600 state-change removal is a sudden fault during cloud work** (lead d3d12rm).
     crash6600's "no list in flight" came from the marker reading: a draw stalled after a label leaves began == finished, and one
     slot per list mixed recordings when a list was reset or resubmitted while running. Now each recording has its own slot and
     each submission records its sequence, queue and time; the removal report lists per queue the newest finished submission
     and every unfinished recording with where it stopped; hang mode logs a timeline destroyed while a queue waits on it
     (BasicRHI 3f58b45, merged with decisions 444-445 inside the submodule as b0b5cab, branch rx6600-integration pushed). The
     removal is sudden (work submitted 1-8 ms earlier on every queue, no TDR event) and the work in flight is always the volumetric
     clouds or a reader of their outputs, often the first submission of a newly attached graph's pre-recorded recording. Also
     ruled out: retired graphs submitting late, timelines destroyed while waited on, latch/gate writes, 3 s graveyards for memory
     and descriptors, a global barrier at every list begin. Continued by lead d3d12rm2 (cloud texture states and first-run reads
     after an attach). Merge dc05b5e2e. Merge check (compile-only): build, non-unity build; a trial Release build packaged.
449. **Player head late after the first load: diagnosed, design call pending** (lead playerhead; docs only). About 20 game steps
     after the first world frame a mod's Scaleform callback (through SKSE, in Main::Update's UI pass) runs Actor::DoReset3D, which
     replaces the player's BSFaceGenNiNodeSkinned and geometries (native bakes the new head's tint too). DCLF's scene side
     captures the attach and claims the five geometries at once, but frames adopt those claims 5-15 steps late: in the first ~40
     steps after the hold releases, about nine frame-version sets (Skylighting's volume reset, SSGI targets, the Post Processing
     chain at the first seen tonemap, ImageSpace composites, DCLF's buffers growing back) make every DCLF epoch record again, and
     the snapshot builder waits 60-250 ms per snapshot for its revision's recordings. Frames keep the older publication meanwhile
     (old head drawn, no visible gap; guest drops the new head's engine draws). No hold change (the mod decides the timing). User
     to choose: let first-frame features switch in under the hold, or make DCLF's recordings depend only on the versions each epoch
     reads. Diagnostic patch kept outside git (_notes/phdiag.patch). Merge e10967e6f.

450. **Guest cold pipelines as fast as native on AMD** (lead guestpso). Guest's 3.5x cold pipeline cost came from capture
     names under DXVK_DEBUG=hang: BasicRHI renamed every labelled stage whenever debug utils were on, so the binary store
     shared no entries and the driver reused no compiled stages. Stages are now renamed only when Nsight or RenderDoc is
     loaded (BasicRHI 3d88a38). RX 6600 guest cold step 661 s to 164 s (native 160 s); binary file 297 MB to 172 MB.
     Robustness (Vulkan 1.4 pipelineRobustness on DXVK's device, 739 s) and GPL off (820 s) ruled out by measurement. Merge
     a41328408.

451. **Native D3D12 RX 6600 device loss stays open** (lead d3d12rm2; docs only). native-d3d12+window-resize loses the device
     10-120 ms after staged graphs attach, at a different graphics pass each time. Waiting for each command list on the CPU
     passes 3 of 3 runs, and a CPU sleep before each submission sometimes helps, so it is a CPU/GPU race. Ruled out: GPU
     ordering between lists, cross-queue order, texture layout and compression, uninitialized heaps, descriptor reuse and
     release timing, first-use barriers, LatchBlock writes after submission, list lifetimes. Next: check other host writes
     (upload pages, FrameArena pointers, DCLF CPU-pipeline buffers, packed buffers) after their submission begins. No
     workaround is shipped. Merge 0ab7d8b11.

452. **Native D3D12 RX 6600 device loss: host-writer leads ruled out** (lead d3d12rm3; docs only). Not reuse of upload memory
     before its fence (holding UploadRing, FrameArena, UploadInstance and copy pages 1.5 s still loses the device), not native
     objects freed early (3 s graveyard), not pass statistics, texture streaming or DCLF CPU-pipeline buffers, and not GPU list
     order: one list per ExecuteCommandLists with queue waits and no CPU wait still loses it, so d3d12rm2's passing variant
     works by holding the CPU back. Next: detect in-place CPU writes to mapped memory in flight, and find which CPU wait
     matters. No workaround is shipped. Merge f7dab1b21.

453. **Native D3D12 RX 6600 resize loss: a CPU-thread race around DCLF's attach** (lead d3d12rm4; docs only). Every loss
     comes 11-90 ms after DCLF's epochs attach together and AdoptPendingMain adopts its main resources. Holding the graphics
     submit thread 2 ms after each list passes even with the GPU 5-40 ms behind; holding the GPU alone, or holding only
     DCLF's lists, does not. So it is not an in-place host write. Ruled out: allocator reuse in flight, live shader-visible
     descriptor rewrites, stale slots (null-filled), aliasing, debug-layer findings. Next: order DCLF main-resource producers
     (HZB, signatures, initial uploads, descriptors) before the staged graph's first submission. Merge 53a007b3e.

454. **Native D3D12 RX 6600 resize loss: CPU timeline shows no late producer** (lead d3d12rm5; docs only). A crash-safe event
     ring (creates/destroys, descriptor writes, list and allocator events, submits, waits, signals, per-queue fence polling,
     ORG slots, graph attach, DCLF adoption) shows no early release of DCLF's previous main resources, no allocator reuse,
     no copy-queue fence disorder, and no descriptor slot reuse (a 6 s freed-slot hold still loses the device, 178 ms after
     the attach). The GPU runs 20-30 ms behind and dies about 2 ms into a varying graphics batch. d3d12rm4's curing hold also
     throttled the texture-upload threads, which submit initial-contents lists to the graphics queue. Next: bisect the hold
     per submitter and time upload-memory writes. Merge e624159af.

455. **Native D3D12 RX 6600 resize loss fixed: the driver's command allocator limit** (lead d3d12rm6). AMD's D3D12 driver
     removes the device (no TDR, nothing in DRED) once about 2048 command allocators hold command memory. ORG's
     CommandListPool gave each D3D12 list its own allocator; with clouds on, kept per-slot recordings plus old and new graphs
     at a resize attach reached about 1700 lists. Proof: empty command lists still lost the device; padding allocators with
     a list each removed it at about 2030 live; 6000 allocators without lists, or 7100 lists on one allocator, were fine.
     The pool now shares D3D12 allocators, up to 16 recordings each: the allocator resets at Begin only when its other lists
     are idle, a full allocator that can't reset takes no more recordings. Live peak 256 (319 max); the log reports every
     64th new peak and warns once at 1024. Vulkan unchanged. window-resize 5/5, coc/journal, native Vulkan and guest quick
     pass; non-local memory 2.4 GB to 1.6 GB on resize runs; clouds-on perf-taa no regression. The kept-list hang worked
     around in decision 413 may share this cause. ORG 548b78b. Merge a72cb6670.

456. **D3D12 kept-list hang still happens on the 5080; workaround stays** (lead keptlist). With kept lists on: 1 hang in 48
     native-d3d12 clouds-layers runs, 0 in 3 stress, 0 in 11 attach-loop runs (283 joint attaches of epochs 13 and 14). The
     hang came 150 ms after those epochs attached: submission #13907 (SSGI water blend, Atmosphere composite) never finished
     though its only wait was satisfied, so it is a GPU-side non-completion, not a fence wait; the device was not removed.
     Decision 413's workaround stays (removal patch kept outside git). Kept lists block their shared allocator's reset
     (checked in code). Diagnostics (BasicRHI 95a6061): the D3D12 stall report dumps crash markers, and org.kept_list_check
     notes render-thread recordings again (it had noted nothing since decision 438). Not investigated: two attach-loop runs
     with the check on crashed during a coc load (call to 0 on a TBB worker, near PassCapture::ViewCovered /
     TextureFeedback::ReadNewest). Merge 5d515b10c.

457. **Startup stops with a clear message when required GPU features are missing** (lead featgate). BasicRHI
     Device::MissingRequiredFeatures (device ABI 19) checks once and logs every item; CS calls it right after the native
     device is created or the guest device adopted, and stops through RenderGraph::Fatal naming the mode, GPU, each missing
     feature and the fallback (DXVK for native modes, system D3D11 for guest; menu or GraphicsAPI.ini [Override] Mode).
     Required: native Vulkan 1.3, dynamicRendering, timelineSemaphore, a working binding model (buffer or sets); native D3D12
     feature level 12_0 with Device10, enhanced barriers, SM 6.6, binding tier 3; guest a binding model; every mode int64
     shader ops and depth clamp/clip-off (DCLF). Not required (fallbacks exist): sync2 on native, demote, drawIndirectCount,
     mutable descriptors, descriptor buffer/heap models, push descriptors, maintenance5, DGC, pipeline binaries,
     nullDescriptor, root signature 1.1, heap tier 2, GPU upload heap. Per-call guards that only covered required features
     removed; guest no longer turns itself off without a binding model. Failure path tested with BASICRHI_VK_MAX_DESCRIPTORS.
     BasicRHI c2ee59f. Merge ff1565468.

458. **Upstream sync batch 19 merged** (#3293-#3369, `sync19.md`). Base merge 81c1f24b8 on `sync/vulkan-base`, integration
     merge 651ad3d79, ports and mirrors in chunks C1-C7. User calls: #3166's exterior reflection cube is ported to both graph
     modes, native first; #3320 takes upstream's removal from `PostDisplay` plus an upload at native's UI point. A native
     D3D12-only defect from #3335's upper pass (red blobs on water, tinted ambient) was traced with cube readbacks:
     `renderCubemapUpper`'s group barriers sat under a branch on groupshared data, and on native D3D12 (NVIDIA) they did not
     hold the group, so its reduction read stale groupshared data. All barriers now run unconditionally (06ff28cf6).
     `CS_ORG_SHOT_PHYSSKY` gains the cloud cube textures and logs small half-float shots as hex. Not checked in game:
     HorizonFix sea horizon, Sovngarde aurora, minimize/restore, cube away from water, cloud shadows under interpolation.
     Merge a85ce35f6.

459. **D3D12 kept-list hang not reproduced in 74 runs; workaround stays** (lead keptlist2, `plans/keptlist2.md`; user
     2026-12-06: stop at about 100 runs without a repro). With keeps on: 3,200 forced attaches of epochs 13 and 14 alone
     (new test command `org.rebuild-epochs`), half with alias placements moved 4 MB each time (`org.alias-jitter`, ORG
     c5cdb4a), 55 clouds-layers runs (35 with the CPUs saturated by a burner, 15 on kl-c1's ORG 548b78b with
     `org.d3d12_keep_lists`). No hang. kl-c1 itself had light CPU load and warm caches, so CPU load alone looks unlikely.
     Ruled out in code: neighbour-dependent overlap setup in kept lists (first use starts from Undefined with sync All). The
     stall report now reads back GPU-written indirect arguments (BasicRHI bbfdc5e, not yet exercised). cs-test autoloads
     the lab character's newest save, so a user's new-game save no longer brings up the Survival Mode prompt. The user's
     cloud-slide sighting did not reproduce (likely from a run that loaded the wrong save); D3D12's camera overshoots about
     40 px after a turn and settles by frame 18 (Vulkan: frame 7). Next attempt starts from the notes' "what may have
     differed" list. Merge 438638812.

460. **Buffer view ref pairs take slots from ORG's heap; the fixed pool is gone** (user 2026-12-06: fix it fundamentally,
     not by raising the limit; option 2 left open). A pair used to live in a reserved region past the client's capacity:
     16,384 pairs, then 65,536 (BasicRHI 281ed4e), after a large load order in Whiterun ran out and 8,500 objects never got
     geometry. Pairs already freed with their buffer, but in graph mode every static engine VB/IB is its own ORG buffer kept
     as long as the game keeps it, so the count followed loaded meshes. Now the client sets its heap and a pair allocator
     (`Device::SetBufferViewRefSlots`, device ABI 20). BasicRHI writes each pair straight into two slots that
     `org::DescriptorHeap::AllocateDescriptorPair` hands out, and gives them back when the buffer is destroyed. Freed pairs are
     reused as pairs, never split into single slots. D3D12 and Vulkan heaps hold the full 1,000,000 again. Still open
     (`dclf-open-defects.md`): suballocating engine geometry from a few arenas, as BasicRenderer's `PagePool` does, so
     descriptors stop growing with mesh count. Checked: Dev-Fast build; `native-vulkan+quick`, `native-d3d12-quick` and
     `guest+quick` passed (a first Vulkan run failed its shot with the camera pitched up at the guard fight, with everything
     drawn; the rerun passed). Not reproduced: the exhaustion itself, which needs the user's load order.

## 2026-12-07: the engine mirror rule (user)

461. **Engine memory is read only in its write hooks; downstream reads CS records** (user 2026-12-07, after a crash where a
     kept scabbard's parent chain led to a freed fade node). Scope: the frame values' sampling path, WriterPublish and the
     structure jobs; Light Limit Fix's LOD dimmer and the loading-screen model stay exceptions. A missing record keeps the
     row's last value, holds back a new row, or uses neutral defaults, and is counted by kind; `dclf.mirror_strict` makes it
     fatal in tests. Guide: [engine-mirror.md](../engine-mirror.md). Phases P0-P4 moved rows, palettes, shading and fade
     bounds to records (2e3f3816f through 76084abbb): the Riverwood/Whiterun coc loop went from 2.96M live reads to 71.8k.

462. **New writer hooks go into SceneWriterFramework** (user). The effect property's render passes became
     `SWF_HOOK_EFFECT_GET_RENDER_PASSES` (SWF b8ab9f0, ABI minor 9), which records the fade alpha the call stores inline.
     Main-thread state may be read at its main-thread write point (the frame's start, the frame values' input point) under
     `HookScope`; the water material kick is one.

463. **The primary cut is planned from the mirror** (director, 6d6e38663). The coordinator plans each sun candidate from its
     `SceneMirror` records (each node's OnVisible slot is now recorded) as it writes the entry; the plan rides in the
     `EntrySpace` snapshot. The pool's subtree walks, their copy group job and the plan queue are gone. Coc loop: 71.8k ->
     11.0k live reads, none of the plans rejected for a missing record.

464. **Observe's live compare needs `CS_MIRROR_OBSERVE_LIVE=1`** (user). Its readers read the engine outside the hooks and
     can crash; without the switch `cs.sim_snapshot=observe` runs free and logs why. `check-engine-lifetimes.py` also counts
     parent chain walks and live-read census sites, so neither can grow unnoticed.

465. **Native menu scenes draw decals in the engine's decal groups.** A Lighting decal (hint 2 or 3) draws after every plain
     batch, opaque decals then blended ones, each group in reverse scene order; a blended decal tests depth without writing it,
     bias mode 10 (11 with the closest point sort), write mode 11, as guest's engine draws showed for the Wood Elf loading
     model. Before, decals drew in scene order and wrote depth, so a face's paint, brows and hairline that came before the face
     hid it (`loadscreen-woodelf`). Blended Lighting draws into kMAIN also write mode 11, as the engine's eyes do.
466. **The load hold keeps only a world load's loading menu close.** The coordinator also closes the loading menu at startup,
     on the way to the main menu, with no world loaded; a hold there waited for world frames that only a save load brings.
     A save with a missing plugin asks first in a message box, which opens only once the loading menu is gone, so the game
     locked. The close hook now checks the player has a parent cell before it starts a hold (`missing-plugin`).
467. **Engine targets raise the ImageSpace shape with their own.** At a native resize and at a later engine target set,
     `ImageSpace::OnTargetsResized` raises the ImageSpace shape together with the target shapes, so no revision pairs new
     engine-owned targets with stale SAO or luminance level counts (a 2x720 window named mip 10 of a 10-mip kSAO_CAMERAZ).
     Screen-following target extents are at least 1 on each axis, and every target set's depth slice count is checked.
     A native present and swap chain resize wait while the window is iconic or has an empty client area; the pending
     recreate runs on the restore (minimizing made a 0x0 swap chain). `window-minimize`, `window-tiny`.
468. **Skin partition stores have a main-thread owner.** RaceMenu replaces `NiSkinInstance::skinPartition` and relinks skin
     instances only on the main thread, with no engine writer to hook. FrameValues' sampling job no longer reads skins: it
     names the items holding a watched copy's source (`SkinPartitionWatch::NoteHolder`), and the main thread reads those
     skins at the frame values' input point (`CheckHolders`, under HookScope) and captures them again. A partition counts as
     RaceMenu-morphed when it is a live deep copy or its shape is tagged `SHAPEDATA`, so the actor-wide walk is gone. Native
     world membranes draw only from the game half's copy (buffers, triangle counts, held partition, palettes); a copy
     without palettes is refused and counted. Native menu scenes keep their reads in `Render`, which runs the scene's update
     under the manager's lock on the same thread, so it is the scene's writer.
469. **The update entry is not a quiescent point under the decoupled lane.** Fade writer tables replaced while the lane
     tail runs are kept until `Lane::TailJoins()` moves; the fade stores the tail reads are atomic stores. The load hold
     starts under its lock. GpuTextures' registry, cleanup and null caches are set up with atomics, so any resolving thread
     may make them. With HDT-SMP loaded, actors with a skin under its marker publish again at the capture, before its
     window closes (`Lane::SetBeforeCapture`); bodies driven only by BBP configs remain uncovered.
470. **GPU reads are bounded where data can name past a table.** A decal input dropped before its culling writes zero-count
     fillers in its fixed slots, and shadow-only records with a decal ordinal push a blank, so no slot keeps an older
     frame's draw. A missing fade-state binding means "not yet written" (the seed state; the frustum stamp uses its
     distance test). Animated material rows are bounded by the frame's copy count, plain bucket lookups by the set and
     bucket counts, bone indices by the object's block, shadow volume texels by the volume. Waterfall loops in the Water
     and Effect stages run at most 64 passes, then use the lane's own instance. Grass counts are reset by the depth
     commit's upload and appends stop at the bucket's capacity. Pulled material texture and sampler indices are
     `NonUniformResourceIndex`; device refs stay assumed uniform on D3D12.
471. **Rows and palette blocks have owner generations.** Every slot occupancy and placed palette block takes a generation
     from `SceneTables::ownerSerial`; plans carry the slots and blocks released since the last plan, and items carry their
     generations. FrameValues continues a row or block only for the same geometry and generation after a good last sample
     with no leave since. A new owner starts from an explicit reset: previous equals current, the row is staged even when
     equal, its blend entries are erased (by overlap for blocks), and a block with no good first sample is zeroed. Releases
     and a first-person item's leave retire its blend entries. Focus-only shadow casters record (mayRecord), placements
     seeded before the world update read as `Pending` until a write hook takes them, a palette with a null bone is not
     published, and written items a move key names are sampled again (the written index).
472. **A replaced skin keeps following its record; the writer index compares every plan.** Holding an unplanned skin's
     last rows froze armor in place while the body moved, so the record's palette is taken when its row count fits the
     block (counted in the frame values line). The publish merged a geometry's index targets by sort order, and a skin
     material slot's target (no plan) made about 9 skins a frame look replaced for good; a target with a plan now wins the
     merge, a second differing plan is kept, and either one plans the skin.
473. **Material bindings switch a whole material at once.** A resolved material waiting on any new view keeps its full
     previous binding, with the answers so far held, until every view is answered; a pending answer asks again. A
     registry entry replaced by a synchronous import is superseded. Shadow material slots follow their diffuse and hold
     its view. Textures captured with no renderer view are watched, and `BSShaderResourceManager::LoadTexture` (vtable
     0xd0) pushes their view to the held captures.
474. **Bounded draw loops keep one call site.** The 64-pass bound on the pulled Water, Effect, shadow and refraction
     loops called the stage again after the loop for lanes it never served; NVIDIA's D3D12 compiler made the forward
     pass 5.9 ms against 0.27 ms on Vulkan. On the last pass every waiting lane takes its own draw inside the one call,
     so the bound stays and D3D12 matches Vulkan in perf-taa (8.0 against 7.7 ms of graph ranges).
475. **The portal room index follows the graph's room list.** PortalViews rebuilt its room index only on a new graph
     pointer while `Encode` numbers programs by the graph's current room order; it now rebuilds, and bumps the rooms
     generation, whenever the room list changes. This did not fix the Dragonsreach throne-side holes, which are still
     being diagnosed (`CS_DCLF_PORTAL_DUMP`).
476. **Portal shared nodes and the always-render list get the engine's programs.** A reference that touches one portal
     is placed under that portal's `BSPortalSharedNode`, one that touches two or more in the graph's always-render list
     with no parent; load order decides which, so Dragonsreach lost different walls per run in native and guest. A
     shared node's children take the OR of its two rooms' programs (`BuildSharedCompoundFrustum`); always-render roots
     take a view-only program. Verified with `dragonsreach-portals`: 120 shared-node and 15 always-render roots, no sky
     right of the throne in guest and three native runs.
477. **The always-render list is an SWF writer family.** The graph's commit, direct add and remove and destructor are
     hooked (SWF ABI 1.11, capability `always-render`, required by DCLF); entering roots are seeded as an in-world attach
     does and leaving ones retired as `LeaveWorld` does. Before, the detach from their room dropped their records and
     the GPU culled them as zero-radius roots. The room placement itself (`AttachRef3DToMultiBoundOrPortalGraph`) is an
     optional capability (`cell-placement-calls`) used only by `CS_DCLF_PORTAL_DUMP=2`'s placement trace, so a plugin
     that patched it first cannot stop DCLF.
478. **The diagnostic capture carries the portal dump.** The capture zip gets `portals.txt` (walk, roots and room
     placements), so a user's capture explains a portal hole without a debug build. The placement trace keeps its last
     8192 placements in a ring that subscribes whenever `cell-placement-calls` is present, not only under
     `CS_DCLF_PORTAL_DUMP=2`; this replaces the "used only by" in 477.
479. **Native menu scenes follow the engine's blend and decal rules.** `StateOf` takes both blend factors through
     `AlphaBlendModeOf`, so multiply blends (the orc loading screen's body blood) no longer draw as plain alpha with
     white edges. Effect-shader decals go in the decal groups (2 unblended, 3 blended with depth bias, 10 or 11 with
     the closest point), ahead of lighting decals, so the axe-blade blood draws. Checked with `loadscreen-orc` in
     native Vulkan and D3D12 against guest.
480. **Bug hunt round 2: spot fixes.** Nine read-only reviews; each fix re-read its path first.
     - Scene: detach events carry a sequence taken at the hook, the mirror keeps records captured after a detach, and a
       root's held detach is pushed before the render thread's capture of that root. The attach capture checks a
       material's vtable under the database lock before it takes a count, and reads material fields only once the
       reference is taken.
     - Tables: retired or reshaped palette blocks drop their DrawStill entries, and forced applies dedupe the moving
       lists. WriterPublish counts targets per geometry and records an actor or object removal only when the last
       source leaves (confirmed: about 4,000 removals per teleport loop used to drop live actor geometries); the
       removal order is read under the index lock after the erase. `ListFadeRoot` logs a bindings change on every root
       row change, unlist-only included.
     - GPU: the pulled waterfall exits (474) and BuildDrawsCS's view, focus and decal-phase exits are single unsigned
       compares or bit tests (the RDNA2 miscompile shape). Animated material rows are bounded by the rows
       TextureTransformsCS copies, on the CPU direct path and in the relative-row shaders (direct-draw word 16).
       Indirect runs take the pass their view records in, so CPU-pipeline focus marks bind the mark pipelines. After a
       buffer move the snapshot builder never passes a publication through.
     - Features: the precipitation and effect-particle client grows from 32 to 512 draws per registration, and guest
       leaves a full frame's rest to the engine. Tree wind's capture checks the ShadowSceneNode for null.
     - Off-main menu state comes from `Util::MenuState` (flags written by a MenuOpenCloseEvent sink, seeded on the main
       thread); `UI::IsMenuOpen` is called only on the main thread.
     - Rejected: the null show veto (the default veto is never null); the Mist Menu end off the main thread (refuted in
       round 1). Open: fade states and tree clocks restart when their buffers grow (needs a carry-forward contents mode
       in ORGModuleServices); shading rows have no owner generation (needs a decision on a new owner's missed read).
481. **Portal judging and strict light gates read chains from records.** `PortalViews::ProgramOf`, `Portals::ChainOf`
     and the portal dump walked live parent chains on native's render thread. `WalkChain` now records each geometry's
     rooms, portal shared nodes and multibound nodes at attach and edit, a node is answered through a geometry under
     it, and a missing record is a `PortalChain` miss (no program, open gate). Dragonsreach under strict: about 27,000
     chains from records, no misses; the dump's room per root matches the live walk's apart from five table items the
     live walk had left without a room.
482. **Tree wind sways object-LOD trees under DCLF.** CS Tree Wind never touched near (TreeAnim) trees, which DCLF ports;
     what stood still under DCLF were DynDOLOD's 3D LOD trees. The LOD capture copies classified tree shapes, a table
     family gives each resident shape a block in a t99 buffer named by record word 6, a background lane builds the bend
     data per LOD block, and the depth commit latches `FrameWind()` into the block's first rows. The pulled Lighting
     stages sway with `precise` maths so depth and colour agree; shadow stages are skipped since these shapes never
     cast (321). Not yet seen in game: the lab has no 3D tree LOD.

## 2026-12-08: no fixed capacities

483. **No hard draw or row limits** (user). A fixed capacity that drops or hands back work past it is a defect, even with
     growth up to a ceiling. The effect-particle glows (`BSParticleShaderGeometry`) leave the precipitation family's
     per-registration latch for the main scene's forward sort; rain and snow stay on that client, which grows without a
     ceiling. A glow's palette block is sized from its allocation, and a grown allocation draws the old quads until the
     bigger block is published: nothing is truncated. Done in 485.
484. **Frame values own no growable data** (user; fvgrowth, `38b2e1ae12`). Every growable row set, the built-in ones and
     the registered `Api::FrameRowSet`s (renamed from `FrameValuePool`), is a scene-set buffer sized by `require` /
     `postRows` and grown by the async growth batch. One version per buffer is written in place each frame by
     `FrameValuesScatterCS` from staging, on the readers' queue, through a per-run latch; the GPU orders it after the
     previous frame's reads, and only the scatter waits on the upload's host signal. Rows and shading fields past the
     adopted version wait for the next revision. The water frame row is written per run through the depth commit's latched
     uploads. Late-pose twins always exist. The moved buffers follow `CS_DCLF_SHRINK`. Removed: the leased pools,
     `FitCapacity`/`kPoolGrowth` on this path, the overflow pools and `CS_DCLF_SCENE_COPIES`.
485. **Effect-particle glows draw in the main scene** (user 483; leads pshader 1-3, merged `0e51ad4155`).
     `BSParticleShaderGeometry` (type 11) is the `ParticleShader` object class under the effect root (AE 400800, SE 514640):
     a writer thunk on its vtable slot 0x2C snapshots quads and property values, a palette rows class carries them, the
     material port snapshots the property itself (`MaterialPortRules::propertySnapshot`, released through the engine lane),
     and the `ParticleShader` program family draws them with `Particle.hlsl`'s DCLF build last in the forward sort, as the
     engine's grouped alphas do. Each block's quad pattern is its own 16-bit index buffer; the engine's quad writer stops at
     0x3FFF quads, which one pattern holds (a static assert). The old path (`EffectParticles.cpp`, the precipitation detour
     and latch) and `CS_DCLF_PARTICLE_SHADER` are gone; the precipitation run doubles with no maximum. The vertex
     frame-record range starts at t99 (the t99 tree-LOD read had left about 12,000 objects waiting on pipelines that never
     built), and prebuild skips manifest keys a family no longer builds. A glow's first use builds its pipeline on demand
     and shows late once (dclf-open-defects.md).

## 2026-12-10: render camera, first person, cell flicker, tint

486. **The render half owns the frame camera and the dynamic-resolution ratios** (director; `672469c2f4`). A game-thread
     `FrameCamera::View()` (DCLF's particle snapshots in `GameFrameStart`) built the render frame's camera and resolution
     blocks mid-frame, which showed as single frames at the render size in the top-left. The frame camera now builds only
     on the render owner (`FrameAnchors::IsRenderOwner`) and logs a refused read once; the particle snapshots use the game
     camera. Dynamic-resolution readers read `FrameCamera::DynamicResolution()`, fixed at BeginRender, and its lock phase
     moves only through `SetLocked`, `OnFullResolution` and `LockScope`. Check: the pan-glitch scene went from about three
     runs in four with the glitch to none in 9; campin had 0 flickering tiles.
487. **First person draws from its own eye** (lead fparms, `fix/fp-arms`, [fp-arms.md](fp-arms.md)). The engine draws
     first person from DrawWorld's first-person node position (AE 415027), about 17 units ahead of the world camera while
     the player runs; native used the world camera's position, so the arms sat farther away, small and upright. The game
     half records the eye's offset in world-camera space and the render places it from the drawn camera. Check: `fp-arms`
     run shots in native-vulkan, native-d3d12 and guest match d3d11; still and turn shots unchanged.
488. **Fade states carry across per-root buffer growth** (lead cellfly, `fix/cell-flicker`,
     [cell-flicker.md](cell-flicker.md)). A growth's step states are undefined and its published versions zero-filled, so
     every root fell back to its listing fade for one frame (7,738 roots at one growth). FadeStateCS reseeds from its last
     published states (`FadeFrame.carryIndex`) and readers read the previous published version until the new one is
     written (`FadeStatesReadCarry`). New harness: the `fly` test command, `cellfly.toml`, `dclf:fade-track`. Check: about
     200-cell flights in native-vulkan, native-d3d12 and guest with 0 state lost and 0 object flicker.
489. **The entry Havok batch end waits for the tail's join** (lead flycrash, `fix/fly-crash`, [fly-crash.md](fly-crash.md)).
     Decoupled native ran Main::Update's entry flush of the world's queued adds and removes (AE 36564 +0xAB, 77906) beside
     the tail's Cell animations, whose water-collision walk (AE 32089) reads bodies outside the world lock. A pass beside a
     tail leaves the batch open and the join ends it after the frame jobs. Adds made beside a tail enter the world at most
     one lane step later (director's call). Check: `flycrash` 4/4 native-vulkan and 2/2 native-d3d12 on seed 1, seed 2 in
     both, one guest flight; 2 crashes in a row before.
490. **Effects11 settles its preset state before the engine-draw families build** (lead tint, `fix/native-tint`,
     [native-tint.md](native-tint.md)). The families' programs were queued in DCLF's PostSetupResources before Effects11
     set `EFFECTS11`, and were never rebuilt, so native's reflection faces skipped Effects11's sky treatment and its IBL went
     bright and blue (final B/R 0.778 against d3d11's 0.700). Effects11 settles `presetActive` in SetupResources; a shader
     cache clear marks every family stale and each key rebuilds, drawing its old program until done
     (`Family::RebuildAll`, `EngineDrawPrograms::Epoch`). Check: Whiterun with NAT 3.1.1C, B/R 0.708 native-vulkan and
     native-d3d12, 0.711 guest against 0.700; a runtime toggle matches the boot state.
491. **Tree clocks and wind carry across buffer growth, and a failed family rebuild keeps its program** (lead treeclock,
     `fix/tree-clocks`, `tree-clocks.md`). A growth's clocks are undefined and its wind versions
     zero-filled, so every tree restarted its clock and drew its listing's wind for a frame. TreeWindCS takes each clock
     from the version it last stepped (`CarryIndex`), and t124 reads the last written wind version until the new one is
     written (`WindReadCarry`), as fade states do (488). A rebuild after a shader cache clear that fails is logged once per
     family and the key keeps drawing its previous program; a key's first build still fails fatally. The particle camera
     fix expands particles per render in the upload job, reusing `ExpandSlot` (director's call over GPU expansion, which
     needs a per-system GPU sort); not built yet. Check: a forced-failure build reloaded 48 rebuilds and exited cleanly;
     the carry is unproven in game, since the lab's tree table held at most one tree.
492. **The blood flare point has its AE 1.7.104 id** (lead ae17, `fix/ae17-start`, `ae17-start.md`).
     `BloodSplatter::kFlarePoint` gave only AE id 106384, which the 1.7.104 Address Library lacks, so the lookup fell back
     to it and stopped the game at the first world frame. It now gives 527758, which the 1.7.104 flare setup calls at
     +0x73. A scan of every engine id table and RelocationID against the 1.7.104 library found no other miss. Check:
     1.7.104 native-vulkan and d3d11 quick reach the world; AE 1.6.1170 native-vulkan quick unchanged.
493. **Reflection faces draw only the LOD roots the engine's update adds, and native draws no-sky faces** (lead reflect,
     `fix/reflect-gaps`, [reflect-gaps.md](reflect-gaps.md)). The update adds a LOD root to the cube camera only while its
     `bReflectLOD*` setting is on; DCLF drew every LOD slot regardless. The add-root hooks now note the roots added, the
     reflection view leaves out the lighting techniques of a missing root (a per-view revision input, since the revision
     resolves the slots' pipelines), and the tree faces draw nothing without the tree root. With `bReflectSky` off
     (mode 0x19) native clears each face to the engine's clear colour (sky lower times `invFrameBufferRange`) and draws
     the LOD on top. The faces' lighting is one sky update apart from the engine's, which draws them before the frame's
     Sky update job; accepted. Effects11's brighter kMAIN sky in native stays open in the sky family. Check: down face
     with LOD off 0.22 against D3D11 0.08 (1.37 before); no-sky up face 0.52/0.63/0.80 against 0.59/0.71/0.88.
494. **Fly flights step in the player's update** (lead flyjitter, `fix/flyjitter`, [fly-jitter.md](fly-jitter.md)). The
     `fly` command stepped from `GameThread::Post`, whose idle callbacks run only every 100 ms beside native's overlapped
     lane tail, so flights teleported about 250 units at ~10 Hz and the engine's camera bounced back and forth. A test-run
     hook on `PlayerCharacter::Update` steps the flight once per game update with the update's game seconds. Harness
     only; native's presentation added nothing. The 10 Hz post rate itself is an open timing window. Check:
     native-vulkan and native-d3d12, 0 backward steps in the game camera and the drawn eye (50% and 46% before).
495. **Menus see TAA off from the first UI draw, and explicit image-space Renders key from their bound targets** (lead
     guestmenu, `fix/guest-menu`, [guest-menu.md](guest-menu.md)). When the startup data load outlasted the intro, the
     first loading screen drew before kDataLoaded, and `Util::SetTemporal` reached the TAA flag through
     `globals::game::imageSpaceManager`, which is set there, so the menu scene drew its TAA mask fill (ISSimpleColor into
     rt 0x55) and guest stopped with "no CS pass". The TAA shader is read from the engine's ImageSpaceManager singleton.
     Native steps for an explicit Render read the targets the caller bound in the shadow state, not the effect's empty
     texture list. Menus with TAA on stay unported past the mask (port gap). Check: guest with `run.affinity=2` forces the
     path and gets past the loading screen; guest flight-mem 2/2; guest and native-vulkan quick normal.
496. **The engine retire lane no longer backs up** (lead memflight, `fix/flight-memory`,
     [flight-memory.md](flight-memory.md)). The lane took about 50,000 entries a second and drains only on idle main
     ticks within 2 ms, so it sat 250k-1M entries deep and frame tickets and water captures waited seconds behind it
     (about 400 live tickets). Writers' holds on cell roots drop at once when they are not the last reference
     (`EngineReleases::Release`), single references and small owners share lane entries 64 to one (`Retire::Gather`,
     each entry waiting for its newest frame), and retired batch owners go in slices of 64. No cap and nothing dropped;
     the drain budget is unchanged. Graph modes still hold about 4 GB more than D3D11 on Vulkan, flat (driver and
     per-ticket staging); D3D12's end-of-flight jump is unattributed. Check, at 4K: native-vulkan flight 18.2-18.8 GB
     against 20.1-21.9 before, guest 18.4-18.7 against 19.1-20.7, live tickets 19-88 in flight and 25 held still.
497. **Water phantoms no longer read freed current zones** (lead flycrash2, `fix/flycrash2`,
     [fly-crash.md](fly-crash.md), "Recurrence after 489"). A cell leaving the exterior buffer frees its
     `ExtraWaterData` current array while a listed water phantom of a reference in it still points there (node +0x38)
     and stays in the world: an engine bug, a few frames long in guest and seconds in native, so the water collision
     update (AE 32089 to 75852) read the freed array; 2 of 4 native flights crashed after 489. `ExtraWaterData`'s
     deleting destructor clears every listed node pointing at the array, in every mode, and in an async step the water
     update runs at the join on the main thread after the batch ends, with the lane step's delta, so it is serial with
     every main-thread world writer; lists 5-7 see water state one lane step old. 489's deferral stays, now redundant
     for the water update. Check: `flycrash` seeds 1-3 native Vulkan, seeds 1 and 3 native D3D12, guest seed 3, all
     passed with 1-30 nodes cleared each; join work 0.7-1.2 ms.
498. **Near trees sway in graph modes** (lead treesway, `fix/tree-sway`, [tree-sway.md](tree-sway.md)). The tree table
     listed a TreeAnim member only under a `BSTreeNode`, but the load order's trees are `BSLeafAnimNode`s, which the
     engine's tree animation reads alike (vtable slot 0x3F is `AsLeafAnimNode`) and its tree manager keeps on the
     animation list. DCLF took them off that list, so every tree drew the nodeless wind entry and none moved, in native
     and guest. The capture marks leaf-anim nodes (`kKindLeafAnim`), the table lists members under any, and a clock
     advances by the list the engine would use: a `BSTreeNode` in the near loop when its model has bones, a
     `BSLeafAnimNode` whenever its reference has a base form, also while hidden (director's call: only its phase
     shifts). Check: `tree-sway` bursts at Riverwood in wind, native Vulkan, D3D12 and guest leaves move within
     d3d11's range (before, no more than the wall beside them); 1768 trees clocked, 0 nodeless. 491's growth carry ran
     once with live clocks, without errors; no visible check.
499. **A sky draw whose texture still streams in is left out** (lead cloudshadow, `fix/guest-cloudshadow`,
     `guest-cloudshadow.md`). After a weather change and a coc, a reflection face's first cloud
     draw found a cloud texture still streaming in; `SlotsOf` treated it as unreadable, the face's cloud group failed to
     the engine, which drew it on D3D11 through Cloud Shadows' occlusion path, and guest stopped on the tap error. A
     `Pending` or `StreamedWindow` texture now leaves the draw out for the frame, as a building program does (and as
     menu scenes do, 446), in every sky view and mode. Other refusals of a face cloud group still hand it to the engine.
     Check: guest+tree-sway 2/2 with Cloud Shadows on, native-vulkan+tree-sway, guest+cloud-shadows with its reference
     shots, guest quick.
500. **Effects11 settles its preset before any graph program resolves its defines** (lead e11sky, `fix/e11-sky`,
     [e11-sky.md](e11-sky.md)). Linear Lighting drops `ENABLE_LL` while an Effects11 preset is active, but Effects11
     settled `presetActive` in its SetupResources, after the engine setup and most features had resolved their graph
     programs' common defines. The graph-mode volumetric rays kept `ENABLE_LL` and took the horizon colour through the
     sRGB EOTF: +37/49/63 on kMAIN's sky against D3D11's +10/11/10 (about 40 other programs resolved it too).
     `Effects11::SetupPreset` runs in `State::Setup` right after the render graph initialises, and the rays re-resolve
     their descriptions at each Effects11 shader cache clear. Feature common defines that read runtime state still
     freeze in programs resolved at setup; only State's defines revision rebuilds them. Check: NAT 3.1.1C kMAIN sky
     69.6/89.0/135.0 native-vulkan, 69.6/88.9/134.8 native-d3d12, 69.8/89.1/134.6 guest against D3D11's 69.2/88.3/131.9
     (93.0/121.4/179.0 before); final R/B 0.503-0.506 against 0.522 (0.611 against 0.489 before). About +3 B remains,
     rays on or off, open.
501. **Grid land attaches hold the terrain manager's lock** (lead cellcrash, `fix/cellload-crash`,
     [cellload-crash.md](cellload-crash.md)). `TES::LoadGridCell` puts a cell in the grid and then attaches its land;
     `AttachQuadMeshes` stores each quadrant node before giving it geometry. The terrain manager update's job walks the
     grid's lands after a LOD swap (`TES::InitDistantTextureBlending`, AE 13414 to 18789) and reads each quadrant node's
     first child without a null check, so a walk beside the main thread's attach crashed (guest flight, 2 CPUs, a cell
     VRAM Budget had just unloaded). Land Attach Lock Fix (an engine fix, every mode) wraps `AttachQuadMeshes` for lands
     in the grid with BGSTerrainManager's recursive lock, which the update holds around the walk; IO preloads attach
     without it. DCLF's LOD gate hook on the stack was bystander bookkeeping. Check: a fault-injection probe caught the
     empty quadrant once without the lock and 0 times in 550 walks with it; 4/4 fast flights (guest and native-vulkan)
     pass, 5 lock waits of 0.4-37 ms.
502. **The CS Editor's weather lock holds only outside interiors; native's missing precipitation is a port gap** (lead
     interiorrain, `fix/interior-rain`, [interior-rain.md](interior-rain.md)). Entering a sky-showing interior
     (Dragonsreach keeps the full sky), the engine sets the cell's own weather; the lock's game tick forced the locked
     storm back, so rain fell indoors in d3d11 and guest. Vanilla (`fw`, or no forcing) has no precipitation there. The
     lock now stands aside while the player's cell is an interior and forces its weather back on the first tick outside
     (director accepts: the editor no longer previews a locked weather inside such an interior). Separately, native has
     drawn no rain or snow since RenderWorld stopped running the engine's blended draw (92a8422266): the precipitation
     family only takes draws from the engine's `DrawTriShape`. Check: d3d11 and guest interior bursts without drops,
     native-vulkan and native-d3d12 pass; outdoor storm burst 1043 moving px a frame in d3d11, 1146 guest, 27 native
     Vulkan.
503. **Address Library ids are audited before a game runs** (lead idaudit, `test/address-audit`, `idaudit.md`).
     `tools/re/address_audit.py` extracts every id the source and SWF's tables use, per runtime, with Engine::Offset's
     and RelocationID's 1.7.104 fallback to the AE id, and checks each against the SE, AE 1.6.1170 and AE 1.7.104
     libraries it is given (`--library-dir`, `CS_ADDRESS_LIBRARY`). `cs-test stage` refuses a worktree with a miss
     against the instance's libraries; PR tests and a pre-commit hook fail any id use in a form the audit cannot read
     (CI has no libraries, so it checks forms only). Check: current tree 2898 uses, 0 missing, 0 unread; the tree before
     492 reports BloodSplatter's 106384 for AE 1.7.104.
504. **Native particle quads are expanded every render with the drawn camera** (lead particlecam, `fix/particle-camera`,
     [particle-camera.md](particle-camera.md); 491's design built). The sampling job hands an immutable copy of each
     changed class block's newest snapshot (`ParticleSnapshots::Hold`, one per new sequence), and the upload job expands
     every held block after the blend step on every render, faced by `FrameCamera::View()` at Kick, with `ExpandSlot`
     unchanged. A block whose copy and camera match its last expansion is skipped, only rows that held or hold quads are
     written, and above 32 blocks the expansion fans out over the shared pool. Guest and D3D11 keep the sampling-job
     expansion. Check: torch flame with the game camera turned 90 degrees and the drawn one pinned, 335 hot px against 25
     (edge-on) before; late-look sweep flicker 4 tiles against 1013; native-d3d12 passes. Cost at 300 fires and 100 smoke
     (about 1.5k particles): 65-75 us a render, 31-41 us with the camera still; staging falls from about 1,190 KB to
     800 KB. 10k+ particles is unmeasured.

505. **Native frame brightness does not follow the game camera** (lead cambright, `fix/camera-brightness`,
     [camera-brightness.md](camera-brightness.md)). With the drawn camera pinned and exposure settled, turning or pitching
     the game camera moves the frame and the main target by no more than their noise, indoors and outdoors, in native
     Vulkan and D3D12 (cb-final-*, cb-sun-*). particle-camera's change came from exposure still adapting after the load,
     plus the player's torch light turning with the player. No code change; configs camera-brightness and
     camera-brightness-sun stay as the check.

506. **Test steps' engine writes post to the main tick** (lead oneoffs, `fix/oneoff-crashes`,
     [oneoff-crashes.md](oneoff-crashes.md)). Test steps run at Present, beside the frame's jobs; `GameThread::BesideJobsScope`
     makes `Run` post their writes there instead of writing inline. The weather lock's `Sky::ForceWeather` cleared
     `currentWeather` while the Sky job's `Sky::Update` read it (the guest Improved Camera crash). Check: weather forced every
     frame for 600 frames crashed the base build twice and passed fixed in guest and native Vulkan. Other `GameThread::Run`
     callers at a guest Present (Physical Sky thunder, the resize's screen-size write) still write inline.

507. **Biped Root Lifetime Fix pins a queued biped's root until its destructor** (lead oneoffs, `fix/oneoff-crashes`,
     [oneoff-crashes.md](oneoff-crashes.md)). The Garbage job pops the biped and NiObject queues independently and can
     release the root first; with a bone below it held elsewhere, the destructor's weapon-bone lookup went through the freed
     root (AE 36477 -> 15656 -> 76207). Native flights saw the exact crash state 3 times in 971 bipeds, all passed with the pin.
     The bones' extra holder is not identified.

508. **Native draws rain and snow from a frame ticket part** (lead precip, `fix/native-precip`,
     [native-precip.md](native-precip.md)). `TicketPart::Precipitation` carries the sky's last and current precipitation
     geometries, their emitter values, the depth flags, the source texture and the ScaleAdjust/ColorScale globals; the render
     half computes ENVCUBE's SetupTechnique/SetupGeometry rows and draws through the precipitation client after the forward
     epoch, underwater and normal orders alike. Rain Refraction's raindrop texture (t80) is imported directly, since native
     runs no engine rain setup to bind it. Check: native rain streaks match D3D11's density (Riverwood 1113 Vulkan, ~1447
     D3D12 against 1208), snow draws in both backends, none falls inside Dragonsreach or on covered ground; guest unchanged.
     The native-vulkan+rain references are re-accepted (the user moved the config's camera). The engine's rain EffectRadius
     (9563 against native's 625) is not read by Particle.hlsl's ENVCUBE path.

509. **VRAM Budget keeps the cells the grid is about to take and backs off when unloads don't pay** (lead vrambudget,
     `fix/vram-budget-cells`, [vram-budget-cells.md](vram-budget-cells.md)). Outside, the victim scan skips cells within the
     grid's radius plus one ring of the player's cell and the swath ahead along the smoothed heading (3 cells aside, 3 cells
     plus 10 s of travel ahead). A step that removes less than a quarter of the excess it aimed at holds off the next one
     for 2 s, doubling to 128 s; a paying step or use at the target clears the hold. On the seed-1 flight at 1080p (test
     budget `CS_VRAM_BUDGET_MIB` 6000), native Vulkan went from 441 cells unloaded and 161 reloaded by the grid on the main
     thread (frames up to 159 ms) to 19 and 0, guest from 321 and 104 to 17 and 0, VRAM use unchanged. Not measured at 4K
     or in interiors.

510. **Native D3D12's flight memory is ORG's command allocators, not eviction** (lead d12mem, `fix/d3d12-flight-memory`,
     [d3d12-flight-memory.md](d3d12-flight-memory.md)). At 1080p with the budget at the whole card, D3D12 still ends
     `flight-mem` about 5 GB above Vulkan, all of it non-local memory that follows the D3D12 allocator count (7-9 MB each).
     `CommandListPool` shards that keep a list that is not idle never reset and take up to 16 recordings; without the
     stacking the excess drops 3 GB but the pool needs 1,400-1,770 allocators, near AMD's ~2048 device-removal limit. No
     code change yet; nothing on our side responds to the DXGI budget for this. The last leg's ~2.9 GB rise is common to
     Vulkan and D3D12.

511. **The Effects11 ORG chain's Original takes kMAIN's format** (lead e11blue, `fix/e11-sky-blue`,
     `e11-sky-blue.md`). FX11 copies the tonemap input into kMAIN (R11G11B10) and colour-corrects it
     there; the graph did this in an R16G16B16A16 Original and kept precision D3D11 loses, so graph kMAIN and post came out
     about 0.9% brighter in red and green and 2.2% in blue. The input, depth of field and kMAIN copies follow the format (a
     copy when it matches, a draw otherwise). Check: `e11-sky` kMAIN sky within 0.5 of D3D11 in native-vulkan, native-d3d12
     and guest; final sky R/B 0.509-0.515 against 0.510. Effects11 with HDR Display not run.

512. **CS writes engine and game state only through `GameThread::Write`** (lead presentwrites, `fix/present-writes`,
     [present-writes.md](present-writes.md); the user asked for one standard path that is easy to use right and hard to use
     wrong, not a patch per caller). Every write is a catalogued `GameWrite` in `Utils/GameWrites.h` with a declared timing
     (`kMainTick` or `kNowOrMainTick`); `Post` and `Run` are private, so an uncatalogued write does not compile. The
     DrawFrame and Present hooks open `BesideJobsScope`, so every write from Main::Update's render half queues to the main
     tick at the end of the same update. Engine setters call `ExpectWritable` (fatal in test runs, counted as
     `unsafe_engine_writes`), and `tools/check-game-writes.py` (CI: `pr-game-writes.yaml`) flags direct engine mutators
     outside a write task or a marked setter. All 43 call sites are migrated. Check: quick in guest, native-vulkan and
     d3d11, clouds-lightning, menu-ui, window-resize, and a 600-frame Present-hook weather-lock probe, all with no unsafe
     writes. Native-d3d12 not run. Landscape Seams Fix's land release at Present stays logged.

513. **The lab's "autoload" save is pinned to Save95** (lead quickrefs, `fix/quick-refs`, `quick-refs.md`).
     `game.save = "autoload"` loaded the lab character's newest save; the references and configs' coordinates were made on
     Save95 (the Honningbrew guard fight), and play saves up to Save104 moved every config's starting scene, so the 12-10
     quick runs passed or failed by chance. `game.autoload_save` (base.toml: Save95) pins it; a missing pinned save fails
     the run. `quick` stops the fight, holds time and shoots 6 s after world-ready; `d3d11+quick/start` gets a reference.
     Every mode passes twice with 0 wrong tiles. Today's configs measured from Save104 (campin, camera-brightness-sun, the
     seeded flights' first legs) now start from Save95.

514. **D3D12 command-list shards reset once their lists finish** (lead listhold, `fix/d3d12-list-holders`,
     [d3d12-flight-memory.md](d3d12-flight-memory.md); ORG f58b971, 257ecf7). At held-60 the pool's out lists were kept
     recordings (660), cached ticket handoffs (248), inline late batches (317) and the compute pool (80), and lists
     acquired but not yet begun counted as busy, so no shard reset. A shard now resets when no other list is live; Frame and
     Kept lists take separate shards; a shard takes a new recording only while every recording since its reset is live; a
     kept shard records one epoch group between resets; checked-out lists count per pair (Vulkan takes only that). On
     flight-mem at 1080p, native D3D12 non-local falls from 5.9 to 3.3 GB and the allocator peak from 640 to 419; Vulkan
     unchanged. `flight-mem-short` (3 legs at speed 5000, about 2 minutes) shows the growth for future checks. About 2.5 GB
     above Vulkan remains (dead re-recordings in frame shards, split kept groups); no allocator retirement yet.

515. **Streamed water takes its setup's inline writes** (lead water, `fix/water-opacity`, `water-opacity.md`;
     SWF 19ee38d). Water in cells that load in during play drew nearly transparent in the graph modes: the mirror captured
     the water shape when the cell attached, before `TESWaterSystem::AddWater` (AE 32179, SE 31388) wrote its plane and
     reflection flag and the cell attach's flowmap setup (AE 32031, SE 31231) wrote its offsets and flowmap flags, all
     inline, so the record kept a zero plane and flags 0xc4 while the cell stayed loaded. A loaded save's first walk runs
     after both, which hid it. SWF hooks both (`SWF_HOOK_WATER_ADD`, `SWF_HOOK_WATER_FLOWMAP`, ABI minor 12) and the water
     port pushes the property update at their POSTs. `water-save105` shows the surface after a flight in native Vulkan,
     native D3D12 and guest (a visual repro: the tile check passes the broken shot). Left: d3d11 draws streamed water darker
     than loaded water (property +0x8C differs), not investigated.

516. **Tracy on demand holds nothing until a profiler connects** (lead memsurvey, `feat/memory-survey`,
     [memory-survey.md](memory-survey.md)). An unconnected Tracy held 0.8-0.9 GB in every mode and build: a queue producer
     per thread at thread attach (600-630 MB) and every module's symbols loaded at startup (230-270 MB of dbghelp heap). The
     Tracy port gains a `delayed-init` feature (TRACY_DELAYED_INIT, public on TracyClient), enabled in vcpkg.json, and on
     demand the symbol worker waits for the first connection before `InitCallstack`. d3d11 private bytes at fly-start
     11,416 to 10,853 MB, native-vulkan 12,599 to 11,975 MB; tracy-capture still connects and records zones. The survey
     found no texture data kept in CPU memory after upload in any path, and the NVIDIA Vulkan driver's 3.4-4.2 GB of
     write-combined commit for device-local memory, counted in private bytes but not resident: memory baselines should
     read working set beside private bytes. Open for the user: shader bytecode held 4-5 times in the native modes (about
     1.3 GB), DXVK's IR and cache retention, and the game's own ini budgets.

517. **Frame holders retire before the engine lane's backlog; shader bytecode held once** (lead memgap,
     `fix/graph-memory`, [graph-memory.md](graph-memory.md)). After a fast flight both native modes rose about 500 MB a
     second for 15 s held still: frame tickets (535 live), installed frames and snapshots retired through the engine lane
     in push order behind 10,000-19,000 released scene objects drained under its 2 ms budget, holding their material
     records (3.8 GB), scene table columns (0.8 GB) and water captures. A frame lane (`Snapshot::Retire::Lane::Frame`)
     takes those holders and is drained without a budget right before the engine lane (longest drain about 1.9 ms; live
     tickets 3-8). DCLF's stage requests no longer keep a copy in the compiler's memory cache (about 250 MB), and Tripwire
     shader handles share the engine shader description's bytecode instead of copying it (about 220 MB).
     `flight-mem-quick` (new: 2 legs of seed 1 at 9000 units a second, about 25 s of flight), held-15 private / working
     set: native Vulkan 24.7 / 18.8 to 13.8 / 8.7 GB, native D3D12 24.4 / 18.7 to 14.0 / 9.2 GB, D3D11 11.3-11.8 / 5.5-5.8.
     Left: graph modes 2.0-2.9 GB above D3D11 (descriptor heap, DCLF program copies of stage binaries, ORG tables, the
     NVIDIA driver's non-resident commit); D3D12 non-local about 1.2 GB above Vulkan from inline late batches' dead
     re-recordings, which needs a design choice. The frame lane is part of the retire system tracked in
     `dclf-architecture-defects.md`.

518. **The test4 user reports, analysed** (lead test4, `fix/test4-issues`, [test4-issues.md](test4-issues.md); no code).
     Six reports from build 696cd7684b (149 commits before), stacks resolved against that build's PDB. No cause was shown
     well enough to fix. Open in dclf-open-defects.md: ColorGrading's curve SRV throws because CS's own textures are judged
     foreign (another plugin likely patches the device handle's `CreateTexture2D` slot; HitchHunter suspected); foreign
     present hooks run on CS's render thread (BobbingFramework's Havok work races a `coc` load); guest forwards a foreign
     copy of `kMAIN` (CinematicDoFStandalone) to DXVK's immediate context ahead of the plugin's deferred draws (black
     screen); low FPS after a long unfocused spell with VRAM over budget while the allocator holds 1.2 GB of empty
     blocks; and an AMD (RX 9070 XT, 1.7.104) swap chain replacement at the startup frame-generation unload that fails
     while Streamline still holds the old one. The invisible NPC (fade 0 on 21 actors, VRAM Budget unloading) is
     unconfirmed and predates decisions 488 and 509. The swap chain report's hang dump is decision 492. The upscaler
     default picks XeSS on an AMD card (no vendor check).

519. **Each shader binary is held once** (lead shaderblob, `feat/shader-blob-once`, [shader-blob-once.md](shader-blob-once.md);
     ORGModuleServices 93d64bc). Native Vulkan held 1.37 GB of shader binaries where 0.25 GB is needed: engine DXBC three
     times (SIE `shaderMap` 187 MB, `Pipeline::ShaderDescription` 252 MB, Tripwire handle copies 253 MB; nothing read the
     last two since the engine-state pipeline translation went), DCLF's program structs copying every SPIR-V/DXIL stage
     again (326 MB, beside the stage cache's 254 MB), and ORG programs in the compiler's memory cache (94 MB). Now: CS keeps
     no engine DXBC (descriptions, `RecordShader`/`FindShader`, the creation detours and handle bytecode removed; this
     replaces decision 517's sharing); SIE marks a shader compiled by status (`IsShaderCompleted`) and keeps blobs only
     when the shader store does not save to disk, reading them back otherwise; DCLF programs hold `StageBinary` views of
     the stage cache's artifacts; ORG programs skip the compiler's memory cache when the store is persistent.
     `flight-mem-quick` held-15 private / working set: native Vulkan 13.5 / 8.9 to 12.3 / 7.9 GB, native D3D12 12.7 / 8.0
     to 11.6 / 7.5 GB; D3D11 drops its 187 MB of blobs. `shader-reload` rebuilds all 5,162 pipelines, the native tint
     toggle remakes 526 programs, `quick` passes in the three graph modes. The four DCLF pipeline builders (main, shadow,
     forward/refraction, family) stay: their consumers differ; one stage-set type and a shared find/park/build/admit
     cycle is recommended, not done. Left: the stage cache keeps every compiled stage for the process (255 MB Vulkan).

520. **Native D3D12 keeps inline late lists as Vulkan does** (lead d12kept, `fix/d12-kept-resubmit`,
     [d3d12-kept-lists.md](d3d12-kept-lists.md); ORG 13dbace). By the user's decision, decision 413's workaround
     (`keepsList` false on D3D12) and its temporary switches are removed: D3D12 keys and resubmits inline replayable late
     batches like Vulkan. The hang was never explained and did not appear in 20 stress runs (clouds-layers, attach-loop,
     switchin-stress, vram-loads; 65k-131k checked resubmissions a run with `org.list_lifetime`); the kept-list check and
     stall markers stay as the tripwire, and the 413 entry is a watch item. Kept in per-frame shards the lists pinned 1,763
     dead recordings, so a list kept for its key is a `Kept` list in its epoch's own group (`KeptListKind::InlineLists`).
     `flight-mem-quick` native D3D12 held-15: dead recordings about 700 to 415, non-local 1.93 to 1.86 GB, working set
     8.2 to 8.0 GB (Vulkan 8.9), allocators 300 to 375-400, submit time 2.3-4.5 to 2.2-2.9 ms. Most of D3D12's non-local
     above Vulkan is live command memory D3D12 counts as non-local, not dead recordings. cs-test memory readings report
     working set and peak working set beside private bytes (`CS-AB-memory.csv`, `vram-json`'s `process`, `compare.py`).

521. **DXVK's long-lived shader objects stop embedding worst-case storage** (lead dxvkmem, `perf/dxvk-memory`,
     `dxvk-memory.md`; DXVK fork 37696e69 on `perf/dxvk-memory`). `DxvkPipelineBindings`' 23 lists embed 4
     descriptors instead of 32 (pipeline library 13,104 to 2,800 bytes), the shader cache LUT key's `xfbEntries` moves to
     the heap (408 to 96 bytes, 134,560 keys; cache format unchanged), and `DxvkShaderIo` embeds 16 variables instead of 32.
     d3d11 and guest hold 105-120 MiB less heap held still; `flight-mem-quick` fly-1 to held-15 40-200 MiB lower private
     and working set; load times unchanged; `quick` passes in d3d11 and guest. memsurvey's other DXVK items were not
     savings: the IR builders are locals (the commit probe charged heap-segment growth to them) and the serialized IR must
     stay for later pipeline variants; `DXVK_DEBUG=hang` is set only by the release-profile preset and the lab, never in
     shipping. Recommendations for the user: read cached shaders' IR from the cache file on demand (about 130 MiB, a read
     per pipeline compile), prune the shader cache (the lab's holds 134,560 shaders, 1.9 GB, and never shrinks), and
     correct `CS_RELEASE_PROFILE`'s "Shipping defaults" description.

522. **Tripwire judges calls through other plugins' handle-slot patches by the patch's caller** (lead modrepro,
     `fix/mod-repro`, [mod-repro.md](mod-repro.md)). HitchHunter writes its functions into slots 5 (`CreateTexture2D`) and
     3 (`CreateBuffer`) of CS's device handle vtable and forwards; every create through them returned into its patch, so
     native mode judged CS's and the game's creates as HitchHunter's and sent them to the side device (failed views, game
     geometry buffers on DXVK, the ColorGrading crash of test4). The first registration of a handle class keeps a copy of
     its vtable; `Detail::ThroughPatches` takes a caller inside the function a patched slot (or an inline detour on CS's
     method) leads to and returns the patch's own caller from the stack. Handle methods and `OuterCaller` use it; a
     plugin's own call through its patch stays its own. `modrepro-hitch0` crashed at the first load; `modrepro-hitch5`
     passes with no failed views. Left: the per-call cost for foreign callers (a walk of both vtables' slots with unwind
     lookups) was not measured; post-processing `SetupResources` still lets a failed create throw.

523. **Guest drops other plugins' writes into engine and CS handles** (lead modrepro, [mod-repro.md](mod-repro.md)). In
     guest, CinematicDoF's `CopySubresourceRegion` into `kMAIN` ran at once on DXVK's immediate context while its
     dispatches were deferred to the present, so an empty texture landed in `kMAIN` (the black world of test4). Another
     plugin's copies, updates and mip generation into an engine or CS handle are now dropped and logged once per site, as
     its clears already were and as native already does; its reads of handles are still forwarded. `modrepro-cdof0` black,
     `modrepro-cdof2` normal. CinematicDoF's DoF does not apply in guest, as in native.

524. **Native runs other plugins' Renderer::End timer hooks on the game thread** (lead modrepro,
     [mod-repro.md](mod-repro.md)). BobbingFramework's `DrawHook` sits on Renderer::End+0x9 (the frame timer's start) and
     ran on CS's render thread, where its Havok work raced a `coc` load (test4 crash_coc_whiterun). Before each routed End
     the render thread takes over the End+0x9 call and keeps the plugins' hooks; on the render thread End only starts the
     timer; the game thread runs the kept hooks at the routed update's end, where Main::DrawFrame calls End in D3D11, with
     the timer stubbed for that run, and their D3D11 work goes through the game thread's foreign draws. An End on another
     thread runs the hooks in place. Not reproduced in the lab (no Bobbing configs); `modrepro-bob2` shows the hook run on
     the game thread, `native-vulkan+compat-imgui` passes. ImGui plugins hooked there now draw at the game update rate.

525. **VRAM slack is fragmentation: empty blocks trimmed near budget, the defrag Pin fixed, defrag still off** (lead
     vramtrim, `fix/vram-trim`, [vram-trim.md](vram-trim.md); BasicRHI 66426fd, 3caeee1, ORG 801fa26, f382155, branches
     `feat/trim-empty-blocks`). test4's low-FPS capture held 1,167 MB free in 63 device-local blocks and not one empty block:
     fragmentation. The lab reproduces it: an interior load after a flight leaves 46 (Vulkan) / 42 (D3D12) blocks 43-55%
     free, 0 empty. BasicRHI gains a block census, `ReleaseEmptyBlocks` (the hysteresis block too) and `RefreshBudget`
     (the cached budget was refetched only after 30 allocator operations); `Vram::BlockTrim` frees every empty block at 90%
     of the budget, checked once a second and on regained focus, for Vulkan, D3D12 and guest's ORG allocator (DXVK's own
     allocator already frees empty chunks). It found no empty block to free in these runs. The defrag Pin of decision 422
     is fixed (moved resources rest in Common; D3D12 copies whole BC mips without a box; 3D textures move every slice), so
     engine textures move; engine targets (kept recordings expect their old layout) and buffers (DCLF addresses) stay
     pinned. `org.defrag` stays off: campaigns of 201-522 moves free no block, with about 2,300 pinned allocations spread
     through every block. The defrag design (pinned allocations in blocks of their own, follow paths for buffers and
     targets, moving sealed textures during play, campaign accounting) goes to the user. The upscaler's XeSS default needs
     an Intel adapter.

526. **The DCLF capture traces native menus** (lead menucap, `feat/menu-capture`, [menu-capture.md](menu-capture.md)). For a
     user report of native Vulkan menus with elements missing or drawn as white boxes (no evidence yet), the capture's
     `ui/` folder records the UI replays of its first 3 presents: every UI draw (drawn or left out, with the reason), its
     shader kinds, blend, stencil and textures; each display texture's serial, origin and init failure, glyph-cache
     uploads against the draw's stream, how the commit declared the read and any binding failure, native format, swizzle
     and ownership (`tripwire_wraps` for a handle over another device's texture); refused displays and segments; a census
     of live UI textures; the device's A8/RGBA8/BC support; and capped PNG dumps of the textures read, glyph caches first.
     `ui/README.txt` walks from a missing element to its cause. Off, each hook is one relaxed atomic load. Testers take one
     from the CS menu on top of a game menu (`docs/dclf-test-build.md`). Validated on inventory and journal (all textures
     resolved); not reproduced, also with A8 forced to R8 (the no-maintenance5 path).

527. **FlickerScope lands beside flicker-watch, not in its place** (lead flickerscope, `feat/flickerscope`,
     [flickerscope.md](flickerscope.md)). A reprojected A-B-A detector on the clean scene, with crops, event association
     and a test injector, for test runs only (not in release-profile builds), about 0.18 ms a frame. A transposed camera
     matrix had made it blind under translation (it tested 0.2% of the flight's cells); with the fix it tests about 70%.
     Static recall 0.968 with no false events; camera sweep 0.935 with 3. On the cellfly flight it finds about 1,100 local
     events where flicker-watch finds none, and about 17 of 30 sampled are a new open defect: objects entering by distance
     drawn opaque for one frame before they fade in from 0, mid-screen. Blips while moving (35/96) and wind-blown foliage
     (about 11 false events a minute) miss their targets, so burst and flicker-watch stay; combat is out of scope (its
     moving shadows trip the detector by nature).

528. **Tripwire caches where other plugins' handle patches lead** (lead patchcache, `fix/patch-cache`,
     `patch-cache.md`). Decision 522's patch check walked both vtables with unwind lookups on every call from
     another plugin: 1.6-4.6 µs a call, up to 0.17 ms a frame with CinematicDoF's binds and dispatches. A `PatchMap` per
     state of the device and context slots and of CS's method heads (so inline detours count) is published through an atomic
     pointer and rebuilt only when a slot changes; a mutex guards only the list of states already seen, taken on a change.
     Each thread caches call-site verdicts, and the stack walk stops at the depth where the patch's caller was last found.
     Calls from another plugin now cost about 0.5 µs, and calls through HitchHunter's patches 1.6-3.0 µs (the stack walk);
     the path with no mods is unchanged. Each new slot state is logged once. `pc-hitch5` and `pc-nomods` pass. Post-processing
     `SetupResources` throwing on a failed create stays: it matches how resource-creation failure is handled generally.

529. **Relocation design adopted; its verification and content lifetimes land first** (lead bufmove,
     `feat/buffer-relocation`, [relocation-design.md](relocation-design.md); ORG 9ee5f6c `feat/move-buffers`, BasicRHI 0d39d77
     and ORGModuleServices 199f86b `feat/content-lifetime`). Defragmentation is to run during open-world play with no
     hitches: a worker plans moves and prepares the new locations, the copies run in one relocation submission at the frame
     boundary through ORG's external client (drained first, the copy's reads declared exclusive, a queue fence around it in
     native), and old ranges go through the publication and lease path. An independent review's 12 findings are each fixed,
     detected or ruled out at the frame boundary (design section 3.9). This step adds the verification: an overlap check for
     batches admitted out of GPU order, raced by an uploader or not waiting for a reader on another queue; poisoning of
     released ranges; a stress switch; and the `reloc-sync` config with sync validation, all off by default. Every resource
     creation now states a content lifetime (Transient, History, Persistent, Static), required by BasicRHI and ORG; sealed
     resources are Static. Stress runs pass in native Vulkan, native D3D12 and guest with no overlap misses. The relocation
     submission sits at the frame boundary, not before post-processing (moving it there would lose post-processing's history
     writes); revisit it with post-processing overlap. Every ORG resource is to hold versioned backings (design section 14),
     adopted alongside the moves. Nothing moves yet; `org.defrag` stays off.

530. **New fade roots stay hidden until their fade is stepped; flights replay by segment** (lead fadepop, `fix/fade-pop`,
     [fade-pop.md](fade-pop.md)). FlickerScope's cellfly flight showed objects entering by distance drawn opaque for one
     render, then faded in from 0, mid-screen. On a new listing's first render the builds read the seed or row fade, and a
     node no fade update had reached held its constructor's fade of 1 without FadedIn; the engine's first OnVisible snaps such
     a node to 0 and fades it in. A seed or row fade of 1 with neither FadedIn nor Settled now reads as faded out until
     FadeStateCS steps the listing (BuildDrawsCS `SeedState`, `DCLFAlphaFadeFrom`, the fade track); the mirror carries the
     node's fade bits (OnVisible pushes on a change of the bits alone; a fade reset records the bit its store leaves). Cellfly
     pops 145/167 to 65, mostly branches passing the camera; native D3D12 matches. Open: roots relisted under new slots whose
     nodes no update reached are hidden for one render (31 on the full flight, most at segment warps), and one-render shadow
     patterns on snow and a rock drawn without its snow are unattributed. cs-test's `fly` replays a segment of a flight
     (`--set fly.segment=N`, 20 s each) and maps a run's events to flight time and segment. FlickerScope labels events held
     near the camera (`near_hold`) without gating them.

531. **Relocation phase 3: moves finish one at a time, mapped memory has its own group, backings are versioned** (lead
     bufmove, [relocation-design.md](relocation-design.md); ORG 17a3c5f, BasicRHI a036c17). BasicRHI finishes defrag moves one
     at a time (open-move counts per block, a block-set generation cursor, planning-lock statistics), keeps the immovable-block
     count per block vector (it was shared), and stops replanning an immovable lone block; campaigns now end with nothing
     left to move. Mapped memory goes in `MemoryGroup::Mapped` pools. Publications pin a `BackingVersion` with a moved-away
     flag, made lazily at the first capture of each generation, in place of `Service::MovedFrom` (design section 14, steps
     1-2). Every graph `Options` states a lifetime (no default); an engine-target table replaces the frame-placed hand lists;
     lifetimes replace `kPreviousFrame`, and the read-order check exempts reads kept across frames. Writes to sealed resources
     are refused at each graph's plan and in the writable-view setters (fatal in development builds; device-address writes and
     copies outside the graphs are not covered); `Seal` refuses resources with UAV, RTV or DSV views. cs-test fails a run that
     refuses a creation. Stress, sync validation and quick pass in all three modes with no overlap misses. The planning lock is
     held up to 7.3 ms a pass at a door load (42-50 blocks), so phase 4's worker plans from a snapshot. Nothing moves during
     play yet.

532. **Fade seeds carry the engine's first update when it jumps** (lead fadepop, `fix/fade-pop`, [fade-pop.md](fade-pop.md)).
     Decision 530 hid some reseeded or relisted roots for one render: the same root slot and node with a new generation (a
     reseed after a placement snap, or a relisting into the same free slot), whose seed read fade 0 while FadeStateCS's first
     step gave 1, because the node's last-visible frame was stale and the engine's next OnVisible would jump it. At frame start,
     where the seed copies the node, `FadeState::FirstUpdateSnap` runs the CPU port of OnVisible on a copy with the frame's fade
     inputs, for a node last visible more than a frame ago that is not a leaf or tree node (their LOD step stamps the frame, so
     they step); the seed carries the resulting fade and faded-in flag, which FadeStateCS's first step matches. Decision 530's
     faded-out rule now applies only to rows read without a seed. Object dropped 101/60/31 to 0/57/17 (Vulkan segment 2, segment
     6, flight), D3D12 53 to 4; snapped in 1463 to 22 on segment 2, faded in unchanged. What drops remain are plants reseeded
     while fading in, at fades around 0.02. Full-flight hold-1 events vary from 44 to 110 between runs; most are branches near
     the camera, tree shadows on snow and trunk lighting for one render. Two rocks drawn without their snow for one render are
     unattributed.

533. **Relocation phase 4: a mover moves Static textures during play; the block census points at the streaming pool**
     (lead bufmove/bufmove2, [relocation-design.md](relocation-design.md); ORG 58620fb, BasicRHI c463694). A worker at
     below-normal priority snapshots the device-local blocks one read lock at a time, picks the sparsest blocks whose live
     allocations are all Static and prepares each move off the render thread; one batch (32 MB, 64 moves) at a time goes to
     the frame-boundary commit, which replaces the loading-screen defragmentation. The uploader is locked out of a resource
     being moved (one atomic per resource: queued uploads plus a relocating bit; the owner thread never waits for the
     uploader). The relocation client has room for 256 submissions. Vulkan wait-only submissions are carried into the queue's
     next submission. Overlap check 4 flags moves of imports, mapped or per-frame buffers and resources with an attached API
     representation. With a move every frame, flight p99 is unchanged (23.8-25.1 ms against 24.0-25.8 ms); the pickup on the
     render thread averages 0.84-1.12 ms and peaks at 3.1-5.6 ms, mostly in draining the submission thread, and the batch takes
     0.02 ms on the GPU. Only about one resource can move today. A census at the Dragonsreach door load finds the slack mostly
     in texture streaming's own pool (14 blocks, 816 MB, holding 133 MB on Vulkan; 18 blocks, 1,016 MB, holding 185 MB on
     D3D12), whose windows have no relocation record; the main pool is 76% (Vulkan) and 58% (D3D12) full. Shader-only engine
     textures created with contents are committed images outside ORG's allocator; other engine textures are ORG's and Written,
     which the idle defragmenter of decision 525 could move. `org.defrag` stays off.

534. **Texture windows are compacted by placement and rebuild, not relocation** (lead streamcompact, `feat/stream-compact`,
     `stream-compact.md`; BasicRHI 8dfd505, ORG d220627). BasicRHI's `PlanSpillDrain` marks the spill
     pool's sparsest blocks as draining (at most half full, emptiest first, only while the rest of the pool holds their
     contents with 25% to spare, always keeping one block). Ordinary allocations try other blocks first but fall back into a
     draining one before making a new block, and an empty draining block is freed at once. The streamer builds each shown
     window in a draining block again at its resident top through the normal build and install path, with
     `AllocationFlagCompaction` (never a new block, never system memory; a refusal leaves the old window). Budget 16 MB a tick,
     32 builds in flight. No GPU copy, relocation submission or new lock. Relocation was rejected because windows are DXVK
     imports with no relocation record whose raw bindless index DCLF caches (review finding 6). At the Dragonsreach door load
     it frees 9 blocks on Vulkan (544 MB) and D3D12 (496 MB) within 10-25 s, 17 blocks (1,008 MB) in guest by Riverwood, and
     7-8 blocks in a 60 s flight segment. Paired flight p99 is unchanged (Vulkan 23.5 against 23.6 ms, D3D12 23.5 against
     24.2 ms), with no validation, overlap or poison regressions. On by default; `org.texture_compact=false`
     (`CS_ORG_TEXTURE_COMPACT=0`) turns it off. Windows no texture shows, likely DCLF import entries of replaced windows, can
     keep a draining block until they go.

535. **The grid-update task hang is an engine race, not the lane** (lead lanehang, `fix/lane-task-hang`,
     `lane-task-hang.md`). The main thread spun in IOManager's task wait (AE 75637) under
     `TES::UpdateGridCells` (AE 13288) for a queued wolf 3D load already running on a background thread (state 3). That
     thread was inside `Actor::Load3D`'s navmesh search (AE 20554), which reads cells from the worldspace's `cellMap` without
     a lock and spin-locks cell+0x120 (AE 19069, 13663). The grid update's buffer purge (AE 13721 -> 20461) had deleted that
     cell; its memory now held a `BSLightingShaderProperty` whose floats never read as a free lock. The engine pauses the
     background loader only around a whole-grid reload, not the cell-by-cell shift and purge. A widening probe
     (`CS_TEST_CELL_RACE`, uncommitted, `_notes/lanehang/cell-race-probe.patch`) reproduces the same signature with the lane
     in lockstep, so the lane's split is not needed. No fix built: pausing the loader around the purge adds a main-thread
     wait, and deferring the freed cell's memory until the loader's task in flight ends needs a careful read of the cell
     destructor first. That deferral is the next step if the hang recurs.

536. **The grid hang's planned fix defers only the purged cell's memory** (lead cellfree, `re/cell-free-defer`,
     [cell-free-defer.md](cell-free-defer.md); plan only, not built). The grid purge deletes a cell in one place (AE 20461 /
     SE 20027, from UnloadCell). The loader's walk reads the cell's reference table under the cell's spin lock (AE 20554 ->
     19069 -> 19221), not its navmesh, and reads only the form flags and exterior data before the lock. The destructor
     already releases the references and `loadedData` under that lock, unregistration and `LoadCell` never reuse a form,
     so the hang needs only the freed block being reused over the lock word. The planned `CellFreeDeferFix` (an isolated
     `EngineFix` in `src/EngineFixes/`) runs the destructor at once and defers the free of the cell block (0x148 / 0x140)
     and its 0x28-byte exterior data until no `BackgroundProcessThread` task that started before the drop is still running
     (an epoch slot around the task call, AE 13049 +0x1AA / SE 12902 +0xFA); with the loader idle the free is immediate.
     No main-thread wait, no shared lock. Deferring the whole delete was rejected: it would leave land, navmeshes and
     references registered for a fast reload to reuse. Open: Papyrus readers of `cellMap` are unverified, `kTemporary`
     cells skip the locked reference release, and the walk's unlocked read of `cellMap`'s bucket array is a separate race.

537. **CellFreeDeferFix keeps a purged cell's memory until the loader's tasks in flight end** (lead cellfix,
     `fix/cell-free-defer`, [cell-free-defer.md](cell-free-defer.md); `src/EngineFixes/CellFreeDeferFix`). Fixes the grid
     hang of decision 535. The drop (AE 20461 / SE 20027) runs the cell's destructor at once; when a
     `BackgroundProcessThread` task that began before the drop is still running (epoch slots set around the task call, AE
     13049 +0x1AA / SE 12902 +0xFA), the cell block and its 0x28-byte exterior data block are kept and freed at a later drop
     once those tasks end; with the loader idle the free is immediate. Drops run on any thread (in lockstep the purge runs on
     the simulation lane), so the pending list is a mutex among dropping threads only; the loader shares only the atomic
     slots and never waits. All patch sites are byte-checked on AE and SE and the fix stays off on a mismatch. Widened probe
     at 150 ms: 0 stale cells and 8 absorbed hits over 8 flights (D3D12 lockstep and decoupled, Vulkan, guest), peak 17
     cells / 6 KB pending; normal flights leave nothing pending. Temporary cells cannot reach it in shipped content (no
     engine path marks a cell `kTemporary`; no CELL record in the masters carries flag 0x4000), so they are only counted.
     Papyrus reads `cellMap` only through `Actor.UnlockOwnedDoorsInCell`, on interior cells the purge never drops,
     frame-synchronised; a census saw no other thread in the lookup during a drop. SE was byte-checked, not run. Out of
     scope: the unlocked read of `cellMap`'s bucket array during a map grow.

538. **Streamed texture windows move under the relocation mover as re-versions, behind `org.window_moves` (off)** (lead
     winreloc, `feat/window-relocation`, [window-relocation.md](window-relocation.md); BasicRHI 65d9045, ORG e317d51).
     Native keeps the windows' D3D11 wrap: DCLF matches a window by the shell's SRV, Scaleform reads UI textures through
     shells, and DCLF's install-race fallback reads the D3D11 view. A move is a re-version, not an in-place switch or a DXVK
     F2 retarget: the worker makes a new window (compaction allocation, wrap without data, import), the batch copies each
     mip, and at the commit the shell shows the new window; DCLF sees a replaced window and its import entries keep the old
     one alive. Windows are sealed after install. The mover drains the spill pool's `PlanSpillDrain` blocks. For moves in
     place, the old backing's parts and descriptor leases are held one extra commit (review finding 6, general). The
     relocation batch is one submission (pickup batch submission 3.9-5.7 to 2.4-3.2 ms on Vulkan); pickup on a 64-move
     commit averages 2-4 ms, peaks 7-10 ms, at loads only; the rest of its cost (the external client's publication) is
     written up, not done. Freed by Riverwood: Vulkan 11-14 blocks, D3D12 17 (decision 534: 9-11), guest 11-12 against 17,
     though guest ends with less memory in use (1744 against 1904 MB). Paired flight p99 unchanged in all modes; reloc-sync
     clean. The streamer's rebuild compaction (534) stays the default until guest meets its bar; `org.window_moves` turns it
     off. `IndexCache` and `JournalCursor` are removed (windows were their only user). Not confirmed: GPU-assisted
     validation (it turns itself off at the first device-generated-commands pipeline and the run crashed), and guest has no
     fence after the batch for an undeclared non-graphics reader of a new window.

539. **Window moves are the default and are ordered against undeclared readers on every queue** (lead winmoves,
     `feat/window-moves-default`, [window-relocation.md](window-relocation.md) "Ordering against undeclared readers"; ORG
     3d19a23, BasicRHI d97ef67). `org.window_moves` defaults on; the streamer's rebuild compaction (`Compact()`, the
     `compact` upload flag, `org.texture_compact`) is deleted, replacing decision 534. A device-scope barrier orders only
     the batch's own queue, and the batch's exit barrier was not a full memory barrier on Vulkan (Common lowers to access
     mask 0). One rule in `Service::Commit` / `SubmitCopies` (ORG `Resources/Relocation.cpp`) now covers guest and native:
     the batch ends with `rhi::FullMemoryBarrier()` (same-queue readers: DXVK draws and all DCLF raster); every graph queue
     waits on the batch's graphics progress before adopt, in every mode (guest skipped this), and adopt is the only place a
     new window's index is published; the old window is freed only after D3D11's last use and ORG's frontier over every
     queue (`ReleaseAfterD3D11` also holds it in `FrameArena::ReleaseAfterGpu`). With the overlap check on, an adopt
     without a fence-after counts as an overlap miss. BasicRHI parks a timeline semaphore until the queue passes the pending
     submission naming it, fixing a guest driver crash when a graph rebuild destroyed `ORG.Relocation.Slot0` under a batch
     still in DXVK's stream (it predates moves). `org.device_generated=false` (`CS_ORG_DEVICE_GENERATED=0`) is a lab switch
     that drops the native Vulkan DGC extension for GPU-assisted validation. reloc-sync passes on native Vulkan (sync
     validation), D3D12 and guest; paired flight p99 is no worse than 538 (Vulkan 21.4 against 22.1 ms, guest 22.2 against
     24.2 ms). Census by Riverwood: guest 10 blocks freed, Vulkan 9, D3D12 14. GPU-AV reached the world with no errors, then
     stalled in a lock cycle between the layer and BasicRHI's `timelinesMutex` (open defect); reader queues come from
     reading the code, so a future queue outside `CommitContext::queues` would get no fence-after.

540. **The flight's CPU stalls were game-thread stalls, and the largest two are fixed** (lead cpuperf, `cpu-stalls.md`).
     The simulation lane's pass start runs the idle callbacks (`MainTick::RunIdle`), where nothing runs beside the main
     thread. Before, a lane that steps every pass always had a tail beside the tick, so the idle join waited for it every
     100 ms: it caused 94 of the 142 flight updates over 25 ms. DCLF relinks a walked structure's index links by difference
     (`RelinkStructure`, same index contents), and `LeaveWorld` takes one lock per geometry. Cell detach fell 26% and the
     worst detach from 82 to 62 ms. Deferred-range pipeline keys are recorded in the manifest and precompiled, so water no
     longer builds on demand. BasicRHI (991c2aa) pins a timeline and makes its poll and signal semaphore calls outside
     `timelinesMutex`; the GPU-AV lock cycle is gone. `FoldAnimatedParts` keeps each root once with an update count.
     Same 270.7 s segment: updates over 25 ms 142 -> 27 and none over 100 ms, update p99 24.6 -> 18.2 ms, max 110.6 ->
     71.8 ms, on-demand pipeline builds 13 -> 0. The render thread had no hitches of its own (p99 11-12 ms). Relocation
     pickup averaged 1.3 ms per commit, max 7.5 ms. What is left of the detach cost needs the left-root redesign
     (`cpu-stalls.md` 5.1). The GPU-AV rerun reached about 9000 world frames, then hit an NVIDIA driver access violation
     in `vkCreateGraphicsPipelines` under the layer (open defect). Not confirmed: the relink's index equivalence by an
     index dump.

541. **Crash follow-ups: the kept-cell list is lock-free, a queued biped's whole 3D is pinned, and the validation layer gets
     SPIR-V** (lead crashsweep; all runs on an RX 7800 XT).
     - `CellFreeDeferFix` (537) keeps its blocks on an atomic stack: drops push whole entries and a drain takes the whole
       stack, so there is no ABA. 0 stale cells in four widened probe flights, 3 absorbed hits, 0 pending after the exit drain.
       The grid hang's original configuration passed three times without the probe: 79 of 180 drops were held back and all
       were freed. The hang was seen once, on an RTX 5080.
     - `BipedRootLifetimeFix` (507) caused the GarbageCollector crash of `1211-134623-...-lockstep-4`. It pinned the skeleton
       root, which kept a bow attached, but not the fade node above it, which the bow's shader names by raw pointer. It now pins
       both. In one flight with half the bipeds on each pin, 18 of 240 armed bipeds on the old pin had lost their 3D root, and
       0 of 225 on the new one. The crash itself was not reproduced, and section 2's bone holder is still unidentified
       (`oneoff-crashes.md`).
     - BasicRHI 3b077fc skips the module identifier and pipeline binary stores when the validation layer is on. Earlier
       GPU-AV and core validation results on NVIDIA did not cover pipelines made from either store.
     - `reloc-sync` with window moves passes GPU-AV on AMD, in a thin run of about 900 frames. GPU-AV is unreliable there:
       two of four runs ended in a driver crash and a hang.
     - Deferred until an NVIDIA card is in: the driver crash in `vkCreateGraphicsPipelines` (lab config `gpuav-start`).
     - New open defect: core validation errors outside pipeline creation (clears, barriers, timestamps, image layouts).

542. **Detach can become a ticketed leave job: design only** (lead asyncdetach, `async-detach.md`). The detaching thread
     takes a ticket, marks the root as left and queues one entry, an estimated 1 us whatever the subtree's size. A job on
     the composer lane later takes the subtree out of DCLF's index, working from the index and never from engine nodes, and
     removes only what was seeded before its ticket. When an object stops being drawn does not change. Measured over a 31 s
     flight segment (RX 7800 XT): 570 ms of main-thread detach handlers, 79 ms in the worst update; a prune that holds the
     index locks stalled one seal for 12.6 ms; 1007 ms of reference drops on the main thread. Over 45 000 detaches the index
     held everything the live walks find. Six steps, each landing alone; the savings are estimates. Building it and moving
     attach's `SeedAttached` after it are the user's decisions.

543. **Relocation batches are submitted straight from the ledgers, and phase 5 is not built** (lead relocwritten,
     `window-relocation.md`, `relocation-design.md` section 12).
     - `ExternalClient::SubmitExclusive` (ORG 3c5cce1) takes a batch's barriers and waits from the state and access ledgers and
       builds no publication. Average pickup on an RX 7800 XT, three pairs a mode: Vulkan 3.4-4.5 -> 1.8-2.1 ms, D3D12 3.2-4.6 ->
       1.6-2.4 ms, guest 3.3-3.5 -> 1.3-1.6 ms. Flights show no measurable change. The ordering rules of 539 are unchanged.
       Submitting on the submission thread was rejected: the uploader lock-out could deadlock behind the queued batch.
     - The batch's texture barriers had named no range since the first moves, so mips and slices past the first were copied in
       the wrong layout: 776 core validation errors in a run, now 0. Compare validation messages by resource name, not by id.
     - Phase 5 (moving written resources) would free 0-3 blocks, at most about 190 MB, now that the windows move. It stays a
       design until something other than memory needs it.
     - Not confirmed: why one batch in six costs 1.5-2 ms more. Base 9e08f9f62f exited silently once in flight
       (`1211-182007-relocwritten-base-...-b2`), with no dump and no repeat. Guest ran on the DXVK DLLs of 9 December.

544. **Core validation outside pipeline creation is clean on native Vulkan, and the lab's `core-validation` config guards it**
     (lead vkcore, RX 7800 XT).
     - CS declares a context clear as a clear, not as an attachment or shader write (`NativeDeviceContext.cpp`). BasicRHI
       (32b603b) resets timestamps in the command list, so a replayed list resets them too, and names only the present modes it
       uses. With 543's barrier range, the tour's only error left is FSR's.
     - **FSR and 4 frames in flight:** FidelityFX's Vulkan backend destroys dispatch N - 3's image views while it records dispatch N.
       Its other rings hold 4 frames at our use: one upscaler dispatch a frame, descriptor sets rewritten after 40 dispatches and
       constants after 691. So the frame clock stays at 4, and `sl.fsr` keeps the views for 8 evaluated frames (Streamline
       455ce89). Streamline is pinned to the fork's `main`, which now holds everything the pins used from its branches, and
       `Streamline.cpp` asserts `FrameClock::kSlots` against `sl::kFSRHostFramesInFlight`.
     - Not measured: frame generation's rings, which advance twice a frame and which the wrapper does not cover. Open defects: frame
       generation's and guest's layout errors, both also on the base.
     - A default `TextureSubresourceRange` means the first mip of the first slice. Only the relocation batch had been caught by
       it. Proposed, not done: a whole-resource default or a required range.

545. **FSR frame generation's inputs are tagged so that Streamline copies none, and guest's present markers go through DXVK's
     stream** (lead fgguest, RX 7800 XT).
     - **Speckled lines in generated frames:** for `eOnlyValidNow` tags Streamline copies the input into an image it leaves in
       UNDEFINED on Vulkan. CS now tags depth and motion vectors until the evaluate and the hudless until the present, the last
       in the layout it rests in. The tag change alone removes the lines, and the base plugin DLLs show them too. DLSS-G's tags
       still make copies.
     - **Rings (with 544):** frame generation destroyed the prepare's views one frame later and optical flow's after three, so
       `sl.fsr_g` keeps views for 8 frames like `sl.fsr`. Descriptor sets are reused after 5 frames at the least, constants after
       721; D3D12 constants after 237. The frame clock stays at 4. A higher count needs these margins checked again.
     - `sl.fsr_g` moves the presented image from PRESENT_SRC to SHADER_READ_ONLY before FFX's swap chain reads it
       (Streamline 8a86cd5, on the fork's `fix/fsr-view-retire`).
     - **Guest:** turning frame generation on could hang, because the present marker ran ahead of the tags DXVK's CS thread
       records and Streamline's recycling loop never ended. The markers now keep their place in DXVK's stream. The CPU pipeline
       declares the reflection cube it draws into. DXVK b87c6f61 enables two optional device features.
     - `core-validation` covers frame generation and passes in native Vulkan and guest.
     - Not confirmed: a GPU-bound run; the marker change with Reflex and DLSS-G (needs NVIDIA); the tag change on plain D3D11
       (built, not run). The hang depends on timing: five guest runs since show none.
