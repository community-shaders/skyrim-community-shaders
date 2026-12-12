# Drawcall Limit Fix: open defects

This file lists Drawcall Limit Fix's open defects, failing checks, open crashes and accepted differences. Each entry says how
to reproduce it or which check shows it, and what to do next. How DCLF works is in [dclf-architecture.md](./dclf-architecture.md).
Design-level debts (mechanisms that exist only because something underneath is unsafe or unchecked) are in
[dclf-architecture-defects.md](./dclf-architecture-defects.md).
The switches and report lines named here are described in [dclf-validation.md](./dclf-validation.md).

History belongs in the decision log ([plans/render-thread-decisions.md](plans/render-thread-decisions.md)) and the plan notes,
not here. A fixed entry keeps one line pointing at its decision. Out of scope: defects of plain D3D11 (`CS_ORG=0`), whose path
will be removed (it stays the visual reference); issues listed in [known-mod-issues.md](known-mod-issues.md); and loads that
wait on shader compiles after a settings change, which the cache design intends.

## Fixes waiting for a confirming run

These fixes are merged. Each still needs the check named.

-   Native D3D12 kept inline late lists: D3D12 again keys and resubmits inline replayable late batches as Vulkan does
    (decision 413's re-recording workaround removed, by the user's decision; decision 520, `plans/d3d12-kept-lists.md`). The
    hang it worked around (a submission that never finishes seconds after a settings change, a load or a camera cut, in the
    sun glare's or Atmosphere and Fog's draw; `plans/d3d12hang.md`, `listlife.md`, `keptlist.md`, `keptlist2.md`) was never
    explained, and was last seen 1 in 48 runs on f60112fc8. **Check:** watch native D3D12 for a stall or 0x887A0006 after
    settings changes and loads; on one, keep the run: the stall report's crash markers name the stuck list and label, and
    `org.kept_list_check=1` names what changed under it. No hang in 20 runs on the fix (clouds-layers, attach-loop,
    switchin-stress, vram-loads, quick).
-   **Native Vulkan: dev fatal "uncovered epoch" tap error, the shadow epoch with "recording none"** (2026-12-03 on
    `diag/shadow-trace`, and 2026-12-09 on `feat/render-camera`). A restage of every DCLF graph (here the profiler going idle:
    "recording timestamps switched") froze the attached graphs while the snapshot builder still worked from inputs naming them.
    The shadow shape changes nearly every frame, so its new recording was asked on the frozen build and dropped. The remake
    from the same inputs found the drop kept (`AfterDrop::KeepUntilNewKey`) and sealed a revision without the shadow recording;
    the frame adopted it with the old builds and the shadow epoch was uncovered. `AssembleRevision` now waits while the inputs
    name a build other than the one the host records on (`StaleInputBuild`). See "Revision assembly waits on the frame's graph
    builds" under "Timing windows". **Check:** toggle the profiler or a DCLF capture on and off while moving in a lit exterior
    (the shadow shape must change each frame), native Vulkan with `CS_ORG_MISMATCH_FATAL` on: no fatal. A
    `waits for new inputs: they name the ... segment's build` line shows the window was hit. A
    `sealed without the ... epoch's recording` warning means a drop still reached a seal by another path. If an uncovered tap
    fires again, its `recording none, none at its seal: ...` text names why.

-   **Effect particles as DCLF scene objects** (`plans/particleshader.md`). Detect Life's particles and a fire hit's flames are
    main-scene members drawn by the forward epoch in every graph mode. Checked in `membranes` (fire shot) in guest, native-vulkan
    and native-d3d12. **Check:** the forward pipelines' second target for write mode 1 against the engine's (the TAA mask): a
    flame over the water shows no trail. Also an SE 1.5.97 run: the writer's vtable slot 0x2C and the root's address are
    unchecked there.

-   **Simulation lane on AE 1.7.104** (decision 431, `plans/lane17104.md`). Sites, struct offsets, job lists and the rewritten
    garbage job were compared in code only. **Check:** a 1.7.104 native run: `[Lane] installed` and `[Lane] tail:` lines, no gate
    line, no fatal.

-   **Native sun glare at the eave** (decision 379, `plans/sunglare.md`). Native and guest draw the sun and its glare, and
    graph occlusion counts are real. **Check:** `sun-glare`'s eave shot (partial occlusion); native's glare is a little dimmer
    there than D3D11's.
-   **Startup pipeline builds queue behind play's** (decision 383, `plans/guestload.md`). **Check:** a load with a cold
    pipeline cache and no shader compile, with the skip key pressed (otherwise a load now waits for the whole step,
    `plans/precompile.md`). The hold should end well before `pipeline precompile: done`, and that line's "moved
    ahead" count should be above 0. cs-test throws away a slot's shader cache when another run updated the shared one ("slot N's
    not kept"), so a cold combination can stay cold across runs.
-   **Land seams after a neighbour's land loads** (decision 376, `plans/loadframes.md`). A rebuilt quad keeps its last
    complete seam value until its new textures are bound. **Check:** `stall-run` with a burst at a cell's edge while cells load
    shows no ground losing its seam blend for a frame.
-   **Sky and clouds flicker while running** (decision 378, `plans/skyflicker.md`). The drawn camera is now the frame's eye.
    **Check (user):** the user's movement tests (interp-walk, interp-light and similar) show no sky or cloud flicker.
-   **Water reflections slide and snap back while the camera pitches** (user, 12-03, the river at Honningbrew; decision 411,
    `plans/waterrefl.md`). Native's SSR ray march took its water normal from the snapshot camera while depth came from the drawn
    camera, so late look's pitch tilted every reflection; fixed. The lab did not reproduce the user's slide before or after that
    fix (late look, interpolation and DLSS each checked). **Check (user):** the river at distance with a pitch, third person,
    DLSS at about 2x the update rate. If it still slides, a short screen recording tells which layer moves.
    presinterp2: slow input pitch now moves late look from the first count, and the water scroll and timer are presented; the
    lab's third-person river bursts show the reflections and the bank moving together on every Present.
-   **Stood-in BSTreeNode trees on the tree manager's list** (`TreeAnimation`, `skyrim-engine-notes.md`, "Tree manager list
    (T7b5)"). DCLF writes each stood-in tree's multibound result around the list's loop. **Check:** the `tree animation list`
    line's "loops given DCLF's verdicts" above 0. **Blocked:** the test load order has no `BSTreeNode` (its trees are Nature of
    the Wild Lands', and Oculory's LOD adds none). Confirmed 12-10 (`plans/tree-sway.md`): at Riverwood the stood-in BSTreeNode
    count is 0, and the 1764 owned nodes off the manager's lists are `BSLeafAnimNode`s, which the engine puts on the animation
    list only. `CS_DCLF_TREE_LIST_ALL` stays off until a load order with such trees shows the comparison clean.

-   **The player's shadow in a bind pose** (user, 12-04, `plans/shadowpose.md`). Periodically the player's shadow showed a
    rigid, unrotated A-pose in the autoload save's guard fight, native Vulkan. Not reproduced on `77ec79fb5` (decision 407):
    idle and fight bursts showed nothing, and the per-slot audit found no skinned caster drawn unskinned in 18,000 fight
    frames. The pre-407 defect gives stretched junk, not a rigid pose. **Check (user):** which build it was seen on, and on a
    build with 407, whether it repeats. If it does, take a DCLF capture while it shows and run with `dclf.shadow_skin_audit=true`.

-   **Tree Wind sways object-LOD trees in DCLF** (`Features/TreeWind/TreeLodWind.cpp`). DynDOLOD's 3D tree LOD shapes are
    DCLF's since decision 321, and DCLF's Lighting stages compiled Tree Wind out. Now the LOD capture copies each tree shape's
    positions and indices (`CaptureLodShape`, classified by `TreeShapes::Classify`); a table family gives each resident one a
    block in the tree LOD wind buffer (t99), named by record word 6 (`DCLFTreeParams.z`); a background lane builds the bend
    data with `TreeShapes::BuildBendData` per LOD block, trunks before crowns; and the depth commit latches
    `TreeWind::FrameWind()` into the buffer's first rows, so depth and colour read one frame's wind. The pulled and pulled-vertex
    Lighting stages sway a vertex only when its record names a block whose data is in, with `precise` maths in both. The shapes
    never cast, so Utility is unchanged. **Check:** a native Vulkan and a guest run at a DynDOLOD 3D tree LOD view (an exterior
    with object LOD past the loaded cells, windy weather forced): the `tree LOD wind` line shows shapes listed and "with bend
    data" above 0, with no sends deferred once the buffer grows, and a short burst shows the distant crowns moving like
    D3D11's. A depth/colour mismatch would show as speckled or z-fighting crowns. Tree Wind off: the crowns stay still.

## Fixed recently

Confirmed in game; details in the decision named.

-   Core validation errors outside pipeline creation (clears and zero-fills in attachment layouts, `kREFLECTIONS` among them,
    clear barriers with shader access, timestamps not reset in replayed lists, present modes without their feature, and streaming
    windows relocated with barriers on mip 0 alone): none in `core-validation` on an RX 7800 XT; decision TBD.
-   Tripwire: judging a call through another plugin's handle patch walked both vtables with unwind lookups for every
    foreign call (1.6-4.6 us); a patch map per slot state and per-thread call-site verdicts bring it to 0.5 us (1.6-3.0 us
    through a patch, the stack walk); decision 528 (`plans/patch-cache.md`).
-   Native: fade roots listed for the first time (objects entering by distance during a flight) were drawn opaque for one render,
    then faded in from 0. A fade of 1 without the faded-in or settled flag now reads as faded out until FadeStateCS steps the
    listing, with the flags carried by the mirror; decision 530 (`plans/fade-pop.md`). Its side effect, roots relisted or reseeded
    with a seed of 0 hidden for one render where the engine jumps them to 1, is fixed by seeds carrying the step-free first update
    (`FadeState::FirstUpdateSnap`); decision 532.
-   Native: another plugin's patch of a device handle's vtable slot (HitchHunter on `CreateTexture2D` and `CreateBuffer`)
    made CS's and the game's creates through it look like that plugin's, so they went to the side device: CS's icons,
    `UiResources` and ColorGrading's curve SRV failed (user report colorgrading_crash). Calls through a patch are judged by
    the patch's caller (`Tripwire::Detail::ThroughPatches`); decision 522 (`plans/mod-repro.md`).
-   Guest: another plugin's copy into an engine handle (CinematicDoFStandalone's DoF result into `kMAIN`) ran at once,
    before its deferred dispatch, and blackened the world under the HUD (user report dxvk_game_blackscreen). Such writes are
    dropped, as its clears of handles are; decision 523 (`plans/mod-repro.md`).
-   Native: other plugins' hooks on Renderer::End's timer call (BobbingFramework's Havok update, the ImGui menus) ran on CS's
    render thread beside the game (user report crash_coc_whiterun). They run on the game thread at the routed update's end,
    where Main::DrawFrame calls End; decision 524 (`plans/mod-repro.md`).
-   The upscaler's hardware default picked XeSS on any card Streamline loads it for ("Intel GPU detected" on an RX 9070 XT,
    test4 swapchain_create_fail): it now needs an Intel adapter (`IsXeSSHardwareAccelerated`); decision 525
    (`plans/vram-trim.md`).
-   `CS_ORG_DEFRAG`'s Pin cause (decision 422): a move left the new image in CopyDest. ORG now leaves moved resources in
    Common, D3D12 copies whole BC mips without a box, 3D textures move every slice; engine textures move, engine targets and
    buffers stay put for named reasons. The switch stays off: it frees no block. Decision TBD (`plans/vram-trim.md`).

-   Water in cells that streamed in drew nearly transparent in the graph modes (user, Save105, after a flight; a straight
    load was fine): the cell's water is captured before `TESWaterSystem::AddWater` and the cell attach's flowmap setup
    store its plane, offsets and water flags inline, so the mirror kept a zero plane and flags 0xc4. SWF hooks both writers
    (`SWF_HOOK_WATER_ADD`, `SWF_HOOK_WATER_FLOWMAP`, ABI minor 12) and the water port pushes the property update;
    `water-save105` shows the surface after the flight in all three graph modes; decision 515 (`plans/water-opacity.md`).
-   Tracy held 0.8-0.9 GB in every mode and build while no profiler was connected (on demand): a queue producer for every
    thread at thread attach (600-630 MB), and every module's symbols loaded by the symbol worker at startup (230-270 MB of
    dbghelp heap). The Tracy port's new `delayed-init` feature makes producers on first use, and the worker loads symbols
    at the first connection. d3d11 private bytes `fly-start` 11,416 to 10,853 MB, native-vulkan 12,599 to 11,975 MB, and
    the symbol tables gone; decision 516 (`plans/memory-survey.md`).
-   DXVK (d3d11, guest) kept worst-case inline storage in objects that live for the session: 32-entry binding lists in every
    pipeline library and pipeline (12.6 KB each), eight stream-output slots in each of the cache's 134,560 LUT keys, and
    32-entry I/O lists per shader. The fork (`37696e69`, `perf/dxvk-memory`) embeds 4, none and 16; the process heap held
    still is 105-120 MiB smaller. memsurvey's IR builders were heap commit counted twice (none live), and the hang
    checkpoints are already off in shipping builds; decision 521 (`plans/dxvk-memory.md`).

-   `quick` failed its reference shots in every mode by chance (27-37 wrong tiles against a limit of 33; native-d3d12 on
    lightness): "autoload" loaded the lab character's newest save, and the user's play saves (Save104, 2026-12-09) moved the
    scene away from Save95's guard fight, where the references were taken. base.toml pins `game.autoload_save` to Save95, and
    `quick` stops the fight and shoots 6 s in (D3D11's shot had fallen in the fade-in); 2 passes a mode with 0 wrong tiles;
    decision 513 (`plans/quick-refs.md`).
-   VRAM Budget unloaded the cells a flight was about to enter, and kept stepping when the unloads freed nothing: it now
    keeps the cells around the grid and ahead along the player's heading, and holds off (2 s doubling to 128 s) after a
    step that frees less than a quarter of the excess. Seed-1 flight, native Vulkan: 441 cells unloaded and 161 reloaded
    by the grid on the main thread (frames up to 159 ms) before, 19 and 0 after; decision 509 (`plans/vram-budget-cells.md`).
-   Graph modes' Effects11 sky kept a small blue excess (kMAIN +0.9% red and green, +2.2% blue): the ORG FX chain
    colour corrected in an R16G16B16A16 Original where FX11 works in kMAIN, which is R11G11B10. Original now takes kMAIN's
    format; all four modes match within 0.5; decision 511 (`plans/e11-sky-blue.md`).
-   Game-state writes from the render half (Physical Sky's thunder and lightning ground pick, Horizon Fix's settings,
    bLensFlare, native's screen size after a resize) ran inline at a d3d11/guest Present or Prepass beside the frame's jobs,
    as the test runner's weather lock did before decision 506. Every CS write now goes through `GameThread::Write` with a
    catalogued `GameWrite`; the DrawFrame and Present hooks queue writes to the main tick; engine setters assert
    (`unsafe_engine_writes`); `tools/check-game-writes.py` flags direct mutators. Decision 512 (`plans/present-writes.md`).
-   Guest crash in the Sky update under Improved Camera (run `fc2-gv3b`): the test runner's `weather` step ran the weather
    lock's `Sky::ForceWeather` inline at Present while the Sky job updated the sky, which read the weather ResetWeather had
    cleared. Test commands' engine writes now go through the game-thread queue; decision 506 (`plans/oneoff-crashes.md`).
-   World frozen in the grid update (once, run `1211-115946-streamcompact-native-d3d12-sc-defrag-sc-off-d12`, RTX 5080): the
    engine's background model loader spun on the lock of a cell the grid had purged, whose block was already reused
    (`plans/lane-task-hang.md`). Cell Free Defer Fix keeps the block until the loader's tasks in flight end; decision 537
    (`plans/cell-free-defer.md`). The original configuration passed three times without the probe (on an RX 7800 XT), with 79
    of 180 purged cells held back. A non-zero `temporary` or `slot_overflow` in the exit report's `cell_free_defer` means a
    cell the fix did not cover.
-   Guest crash in the Garbage job during a flight (run `cc-probe2-g-s4`): a queued biped's destructor looked a weapon's bone
    up on its root after the root's own queue entry had released it, with the weapon's bone still held. Biped Root Lifetime
    Fix keeps the root until the biped is destroyed; decision 507 (`plans/oneoff-crashes.md`). Who held the bone is not known.
-   D3D12 crash in the Garbage job's biped teardown (run `1211-134623-...-fix-race150-lockstep-4`), caused by that fix: it kept
    the skeleton root alive but not the fade node above it, which a skinned weapon's shader property names by raw pointer, so
    taking the bow off the biped read freed memory. The fix now keeps the actor's 3D root; decision 541
    (`plans/oneoff-crashes.md`, section 3).
-   Native drew no rain or snow: a frame ticket part now carries the precipitation geometry to the family's client, and the
    rain's raindrop texture is imported directly. Decision 508 (`plans/native-precip.md`).
-   Rain fell inside Dragonsreach (d3d11, guest) under the CS weather lock: the lock forced its storm back over the cell's own
    weather in a sky-showing interior. The lock now holds only outside interiors; decision 502 (`plans/interior-rain.md`).
-   Native particle quads faced by the game's camera, not the drawn one: decision 504 (`plans/particle-camera.md`).
-   Guest stopped on Cloud Shadows at Riverwood in SkyrimOvercastWar (fatal tap error, `ORGCloudShadows.cpp:703`): a sky
    draw whose texture was still streaming in failed its batch, so a reflection face's cloud layer went to the engine's D3D11
    draw. Such a draw is now left out until the texture is in; decision 499 (`plans/guest-cloudshadow.md`).
-   Native and guest's kMAIN sky was brighter and bluer than D3D11's under Effects11 (93 / 121 / 179 against 69 / 88 / 132,
    NAT 3.1.1C): Effects11 settled its preset after the volumetric rays' graph programs resolved `ENABLE_LL`, so the rays
    took the horizon colour through the sRGB EOTF. The preset now settles before any program resolves its defines, and the
    rays resolve theirs again at each Effects11 shader cache clear. Decision 500 (`plans/e11-sky.md`).
-   Guest flights crashed in the terrain manager update's land blend pass (AE 18789, `TES::InitDistantTextureBlending`):
    the main thread was attaching a grid cell's land, whose first quadrant node was stored but had no geometry yet. Grid
    land attaches now hold the terrain manager's lock, which the update holds around the pass. Decision 501
    (`plans/cellload-crash.md`).
-   Guest stopped at frame 167 with "ISSimpleColor ... in a menu's 3D scene has no CS pass" when the startup data load
    outlasted the intro movie: `Util::SetTemporal` reached the TAA flag through a global set at kDataLoaded, so the startup
    loading screen's model drew with TAA on. It now reads the engine's ImageSpaceManager, and an explicit Render's native
    step keys from the targets its caller bound. Decision 495 (`plans/guest-menu.md`).
-   Native flights still crashed in the water collision update after decision 489 (AE 32089 to 75852, 2 of 4 flights): a
    cell leaving the exterior buffer frees its water current array while a water phantom in its list still points at it
    and stays in the world (an engine bug, seconds long in native, a few frames in guest). ExtraWaterData's destructor now
    clears those pointers, and in an async step the water update runs at the join on the main thread. Decision 497
    (`plans/fly-crash.md`, "Recurrence after 489").
-   Near trees did not sway in graph modes: the tree table listed only `BSTreeNode`s, but the load order's trees are
    `BSLeafAnimNode`s (which the engine's tree animation reads alike), so every tree drew the nodeless wind entry while DCLF
    kept it off the tree manager's list. Leaf-anim nodes are now listed and clocked by the animation list's rule. Decision
    498 (`plans/tree-sway.md`).
-   Tree clocks restarted, and trees drew their listing's wind for a frame, when the tree buffers grew: the clocks and
    wind carry across growth as fade states do. Engine-draw family rebuilds that fail after a shader cache clear keep the
    previous program and log once, instead of ending the session. The carry is unproven in game: the lab's tree table
    held at most one tree. Decision 491 (`plans/tree-clocks.md`).
-   AE 1.7.104 stopped at the first load: the blood flare point's Address Library id (AE 106384) is not in 1.7.104's
    library, and CommonLib failed the lookup. 1.7.104's id 527758 is given: decision 492, `plans/ae17-start.md`.
    `tools/re/address_audit.py` now checks every id the source uses against the three libraries at `cs-test stage`:
    decision 503, `plans/idaudit.md`.
-   Graph modes held 5-8 GB more private memory than D3D11 on long flights: the engine retire lane backed up (about 50,000
    entries a second), so frame tickets and water captures stayed alive for seconds behind it. Writers' holds now drop at
    once when not the last reference, and single references share lane entries; decision 496 (`plans/flight-memory.md`).
-   Native modes rose about 500 MB/s for 15 s after a fast flight ended (24.7 GB held still against 18.3 GB at the
    flight's end in native Vulkan): DCLF's frame tickets, with their material records, scene tables and water captures,
    waited behind the engine lane's backlog of released scene objects. Frame holders now retire through their own lane,
    drained first; engine shader bytecode and DCLF stage binaries are no longer held twice. Held still after
    `flight-mem-quick`: 13.8 GB (Vulkan) and 14.0 GB (D3D12) against D3D11's 11.8 GB; decision 517 (`plans/graph-memory.md`).
-   Native first person drew the arms and weapon from the world camera's eye, not the first-person eye (DrawWorld's
    first-person node position), which is about 17 units ahead of it while the player runs: the arms sat farther away,
    smaller and upright. The eye is now the drawn camera plus the game half's offset: decision 487, `plans/fp-arms.md`.
-   Native: objects blinked to their listing fades for one frame each time the fade root buffers grew (every listed root
    fell back to its seed; 7,738 roots at one growth on the cellfly flight), seen as flicker on cell load after moving around.
    FadeStateCS and the builds now carry the last published states across the growth; decision 488 (`plans/cell-flicker.md`).
-   Native, decoupled: fast flights crashed in the tail's Cell animations job (the water collision update, AE 32089 to 75852).
    Main::Update's entry flushed the Havok world's queued adds and removes beside it; the flush now waits for the tail's join:
    decision 489 (`plans/fly-crash.md`).
-   Native and guest with Effects11 looked bluer than D3D11 (final B/R 0.778 against 0.700 at Whiterun, NAT 3.1.1C). DCLF's
    engine-draw family programs were built before Effects11 settled its `EFFECTS11` define and never rebuilt, so the native
    reflection faces' sky skipped Effects11's treatment and its image-based lighting went bright and blue. The define is
    now settled first, and a shader cache clear rebuilds the families' programs; decision 490 (`plans/native-tint.md`).
-   Native: the water reflection's faces ignored `bReflectLODLand`/`Objects`/`Trees`, and with `bReflectSky` off the cube never
    updated. The faces now draw the LOD roots the engine's update adds, and native draws no-sky faces on the update's clear
    colour; decision 493 (`plans/reflect-gaps.md`).
-   Native: single frames showed the scene at the render size in the top-left of the screen, without cast shadows and
    with the sky drawn over tree tops, then about ten frames of fogged upscaler history. A game-thread reader of
    `FrameCamera::View()` (DCLF's particle snapshots in `GameFrameStart`) made the frame camera build the render frame's
    blocks off the render thread, with no jitter and dynamic-resolution ratios of 1, while the render thread drew from
    them; the frame's passes then read its render-size targets as full size. Only the render owner builds the frame camera
    now; another thread gets the blocks as they stand, and the first such read is logged as an error (`[Snapshot] the
    frame camera was read off the render thread`). The glitch-record scenario (the campin scene unpinned, with
    `flicker-watch`) caught it in about three runs of four before, and in none of 9 after (2026-12-10). The same pass also
    moved native's dynamic-resolution readers off the engine's `dynamicResolutionLock` and ratios onto the frame's record
    (`FrameCamera::DynamicResolution`: `BeginRender` fixes the ratios, only CS's render-side hooks move its phase:
    `SetLocked`, `OnFullResolution`, `LockScope`).
-   All modes but D3D11: loading a save with a missing plugin locked the game at the main menu. The load hold kept the
    startup close of the loading menu, which has no world behind it, and the game's "content not present" message box waits
    for that close. The hold now keeps the close only when the load put the player in a cell; decision 466 (`missing-plugin`).
-   Native: the Wood Elf loading model often lost the top of its face. The native menu scene drew the face's paint, brows and
    hairline (blended decals) in scene order, writing depth, so when they came before the face it failed its depth test. Decals
    now draw in the engine's decal groups; decision 465 (`loadscreen-woodelf`).
-   Native D3D12 on the RX 6600 lost the device (0x887A0007) after the window resize, with no TDR: the AMD driver removes it
    near 2048 command allocators holding command memory, and ORG gave each D3D12 list its own (about 1700 lists with the
    clouds on). D3D12 lists now share allocators, 16 to a shard, peak 256; window-resize passes 5 of 5. Decision 455
    (`plans/d3d12rm6.md`).
-   Guest's cold pipeline step cost 3.5x native's under `DXVK_DEBUG=hang`: capture names made every pipeline's stages unique;
    661 s -> 164 s, decision 450 (plans/guestpso.md).
-   Guest dropped the loading screen model's draws at the first load: a menu-scene draw whose texture was still streaming in
    refused the rest of its batch to the engine, which drops it in a graph frame. The guest capture now leaves only that draw
    out, as native does (decision 446, `plans/guestdraws.md`).

-   RX 6600 guest device fault (a read past the sampler heap, Cloud Shadows' occlusion copy) and guest/native binary eviction: the
    Vulkan pipeline cache and binary files were shared by DXVK's and native's devices, which build incompatible pipelines; now
    one set of files per device configuration; decision 444 (plans/guestfault.md).
-   Native window resizes left each replaced `Engine::kSAO_CAMERAZ` in video memory (+15.7 MiB a round): ORG's ExternalClient
    publication cache held its allocation; decision 447 (plans/resizevram.md).
-   Native Vulkan: a promoted exempt texture (the main menu's) left in TRANSFER_DST after context writes while DCLF's raw view
    reads it as shader-read; a second submission moves it back; decision 444 (plans/vkloss.md).
-   Native D3D12 validation errors: FSR wrote its output as a UAV in COMMON, render targets zero-filled on the copy queue stayed
    uninitialized (id 1422), and a promoted exempt texture was read in COPY_DEST by DCLF's raw view; decision 441
    (plans/d3d12val.md).
-   A grey world after a load whose window builds backed up (first cold launch, slow disk): texture imports queued behind the
    window builds on the blocking lane; decision 439 (plans/greyworld.md).
-   **AMD cold DCLF pipeline step held the main menu for minutes** (decision 440, `plans/precompile.md`): now behind the menu,
    6 workers wide, saved every 30 s; native Vulkan cold 277 s -> 160 s with the menu at 51 s.
-   The sun's occlusion batch was recorded again on the submission thread each frame (a record key never repeated); it keeps its
    list now: decision 437 (plans/recinline.md).

-   Lab runs compiled shaders again ("artifact invalid"): the cache merge skipped a pack the game still held open: decision 435
    (plans/cachefix.md).
-   Skipping hook sites (DCLF exact-target calls, slots and detours, native StealthLights, SideEffects, RenderScene, WaterEffects,
    FaceTint, EngineJobs) stopped the game or left DCLF off on another plugin's hook: decision 433 (plans/chainhooks.md, chain2).
-   IED's and Simple Dual Sheath's epilogue writes to actor 3D raced the lane tail with no read window; plugin hooks skipped with
    CS's skipped calls went unlogged: decision 429 (plans/epiwindow.md).
-   Native presentation interpolation, round 2: late look never learned its pitch gain from slow input (under one count of y an
    update), so input pitch stepped at the update rate; the water normal scroll and reflection timer held on repeats: decision 423,
    `plans/presinterp2.md`. Left: FrameValues onto `Presented` costs a third more blend time (not merged).
-   ORG frame placement (switch on) published a new version 10-78 times a second, each with the same layout, and every graph
    re-planned for each; multi-epoch candidates the version declines no longer count as uncovered: decision 424, `plans/placement.md`.
-   The standing player sank between lane steps on decoupled passes (the lane's foot IK clear reached the player between its
    animation and its next movement); the ground hold is gone: decision 420, `plans/groundhold.md`.
-   Graph mode logged and went on after soft failures (guest device, graph resources, bindings, shared constants, revision host,
    in-stream epochs) and waited on bounded timeouts (submit 10 s, frame pace 250 ms, Physics cut and polls, CopyGroup 100 ms):
    now fatal or waits on the real signal; decision 422, `plans/failloud.md`. Left: the defrag Pin's cause.
-   Native presentation interpolation: game-driven camera pitch stepped at the update rate, game time and time-driven shader values
    (caustics, fog noise, stars, grass and tree wind, cloud scroll) held on repeats, and the first-person pass drew with the engine
    camera instead of the drawn one: decision 414, `plans/presinterp.md`.
-   Post Processing's DoF blurred the whole screen on the graph (its near layer had no alpha), and a saved choice equal to the
    Baseline pack's value was not written, so it came back when the base changed: decision 409, `plans/ppdof.md`.
-   Grass bending several paces ahead of a running player on the graph (DCLF's grass drew with a collision frame's values up to
    tens of frames old): decision 408, `plans/grasscol.md`.
-   A far-cascade slab of false shadow in some view directions (a new shadow key slot kept the old shape, so an Argonian head read
    a human head's vertex layout and was flattened across the cascade): decision 407, `plans/shadowslots.md`.
-   Physical Sky's dense clouds 8-16 brighter on the graph (the air added twice): decision 405, `plans/densecloud.md`.
-   Native frames after a window size change showed the render-size image top-left with grey around: decision 404, `plans/nativeresize.md`. Left: the post schedule lacks `cs.upscaling` for tens of frames after a drag, so those frames take the engine's upsample instead of the SDK upscaler.
-   Player not drawn after a long teleport (Bleak Falls Barrow's terrace): decision 402, `plans/bfbplayer.md`.
-   Graph water started SSR rays at the river bed (dark water under structures, blotches on Lake Ilinalta): decision 400.
-   End-of-frame effects stretched the image during a drag with an SDK upscaler: decision 401.
-   Physical Sky's voxel clouds unshadowed on the graph: decision 399.
-   Native load holds ended by the stall release with 426 water objects waiting on "pipeline": decision 396.
-   Graph water ripples sharper and darker than D3D11 (point-sampled frame textures): decision 394.
-   Light Limit Fix's visualisation replaced the user's Shader Defines, and defines changes did not reach graph programs:
    decisions 395 and 398.
-   Native Skylighting probes read open sky (sky map drawn into the precipitation target): decisions 387 and 390.
-   Physical Sky's graph clouds darker than D3D11: decision 391.
-   Vulkan sun region brighter (3D textures copied slice 0 only, so fog history stayed empty): decision 389.
-   Guest drew no sun glare: decision 384. Native drew no sun: decision 379.
-   A refraction toggle's first "on" drew the skin opaque: decision 385. The remainder is under "Graph-mode port gaps".
-   NPC focus shadows flickered in crowds: decision 377 (not yet looked at by the user).
-   Native's grey world after a freezing menu: decision 347.
-   Actor effects' particle glow and native world membranes: decision 337. The remainder is under "Graph-mode port gaps".
-   Fade seeds, never-fading animated roots, and object LOD shapes without the LOD flags: decision 321.

-   Native modes held each shader binary 2-3 times (about 1.37 GB in native Vulkan, 1.0 GB in native D3D12 after a short
    flight): engine DXBC in SIE's blobs, every shader's `ShaderDescription` and the native Tripwire handles (the last two
    unread), DCLF programs' copies of every stage binary, and ORG programs' compiler memory cache. Descriptions and handles
    keep no bytecode, SIE marks a shader compiled by its status and reads the bytes back from the store when the disk
    cache is on, DCLF programs share the stage cache's artifacts (`StageBinary`), and ORG programs read stages back from
    the store. `flight-mem-quick` held-15 private: native Vulkan 13.5 to 12.3 GB, native D3D12 12.7 to 11.6 GB, D3D11's
    187 MB of blobs gone; decision 519 (`plans/shader-blob-once.md`).

## Graph-mode port gaps

Known gaps in the ORG ports of Community Shaders features, from the 2026-11-18 hard ports.

-   **Native, 8 GB: GPU time 26 -> 120 ms over budget** (`plans/test4-issues.md`, user report
    lowfps_after_unfocused_for_a_while). The process sits at 7.93 GB against a 7.54 GB budget, and
    `cs.shadow-mask.world.draws` takes 88 ms, `cs.dclf.shadow.frame-values-scatter` 8 ms: paging. The allocator's 1.2 GB of
    slack is free space inside its 63 blocks, none of them empty (`plans/vram-trim.md`): an interior load frees the
    exterior's resources and every block keeps a few pinned survivors (lab: 43-55% of the blocks free in Dragonsreach after a
    flight). Empty blocks are now released near the budget and on refocus (decision 525), which frees nothing here; the
    loading-screen defragmenter moves engine textures correctly now but frees no block. **Next (user decision):** the defrag
    design in `plans/vram-trim.md` (pinned allocations in blocks of their own; follow paths; read-only moves in play).

-   **Native: an NPC invisible but pickable** (`plans/test4-issues.md`, user report invisible_npc, 696cd7684, before
    decisions 488 and 509). Idolaf in Whiterun: node `currentFade` 0 in `fades.json` for 21 actors, VRAM Budget unloading
    cells at 7.0 of 7.0 GB. Cause unconfirmed. **Next:** a repeat on a current build, with a capture next to the actor.

-   **Native Vulkan: menu elements or text missing, or drawn as white boxes** (user report, no evidence yet;
    `plans/menu-capture.md`). Not seen in the lab (RTX 5080). A capture now traces the menu (`ui/` in the zip: every UI
    draw, the textures it names and what each resolved to, upload state, permutation and blend, segment refusals, PNG dumps
    of the glyph caches). A device without `VK_KHR_maintenance5` stores the A8 glyph caches as R8 with a swizzle
    (`summary.txt` format support; `native_stored_format` in `textures.csv`); forced on in the lab, it draws correctly. **Next:** a capture from the user taken
    with the menu on screen (steps in `dclf-test-build.md`), read with the `ui/README.txt` checklist.

-   **Native D3D12 reports about 1 GB more non-local memory than native Vulkan after a flight**
    (`plans/d3d12-flight-memory.md`, `plans/d3d12-kept-lists.md`). Decision 514 took `flight-mem` from 5.9 to 3.3 GB
    (Vulkan 0.8 GB). With inline late lists kept on D3D12 (decision 520) they record in kept shards of their own, and dead
    recordings at held-15 on `flight-mem-quick` fall from about 700 to about 415; non-local 1.85 GB against Vulkan's 0.85 GB.
    The rest is live command memory (about 1,450 live lists, about 0.7 MB a recording), which D3D12 counts as non-local and
    Vulkan does not: D3D12's working set (7.9-8.0 GB) and private bytes (12.6-12.7 GB) are below Vulkan's (8.9, 13.5) there.
    Live D3D12 allocators about 300 -> 375-400 (AMD limit near 2048). Left: kept shards hold about 4 lists each (kept groups
    split across shards) and idle allocators are not retired.
-   **Every engine mesh buffer takes its own buffer view ref pair.** In graph mode each static engine vertex or index buffer is
    its own ORG buffer (`Engine/Buffers/EngineBuffers.cpp`), and its pair lives as long as the game keeps the buffer. Pairs now
    take slots from ORG's 1,000,000-slot heap like any other descriptor (decision 460), so a large load order no longer runs into
    a fixed pool. But descriptor use still grows with the number of loaded meshes, two slots per buffer. BasicRenderer avoids
    this by suballocating geometry from a few large buffers (`PagePool`). **Next:** suballocate static engine geometry from a
    few large ORG arena buffers, so a mesh's ref is the arena's slot plus an offset (`BufferRef` already carries the offset).
    This needs guest D3D11 buffers over a sub-range of an arena (our DXVK fork's `WrapBuffer`), range frees when the game
    releases a buffer, and a defragmenter rule for arenas. It loses per-mesh bounds (an overrun reads the next mesh, not a
    null view) and the pair-level fault attribution.

-   **A cold loading screen can lose its frame schedule.** With a cold shader store and a load that outlasts the intro movie, the
    UI stage's build after the targets are registered again is staged together with the post build, which compiles about 75
    ImageSpace programs one by one through `GetNow` at the graph's build ("Setup did not queue it"). That took 40 s in batch 16,
    and frame 167 of the loading screen had a kMAIN clear with no place in the schedule. Warm stores do not show it.
    **Next:** address with the shader precompile overhaul (queue the programs at Setup and compile them in parallel).
-   **Menu scenes with TAA on are not ported.** CS keeps the engine's TAA flag off while menus draw, so this does not run.
    With it on (forced by giving the startup loading screen TAA: `gm-bonly-aff2`), UI3DSceneManager::Render's mask fill
    clears rt85 (`kTEMPORAL_AA_MASK`) with no place in the loading screen frame, and a loading model (scheme 4) runs the
    world TAA form (the helper from kMAIN into the framebuffer, or inside the menu's end-of-frame effects), which MenuSteps
    has no step for. `taa-ui.toml` does not exercise the UI form for the same reason. **Next:** only if a mode wants TAA in
    menus (`plans/guest-menu.md`).
-   **Intermittent crash in DCLF's material capture during a load (guest).** `guest+resize` on build `2fcb06441` crashed at the
    loading screen (2026-11-19 12:12, `crash-2026-11-19-12-12-42.log`): the render thread executed `0x1ffff`, with
    `MaterialPort.cpp:68` (`Capture(*a_material, ...)`) under `SceneCapture.cpp:707` on the scanned stack. Two reruns passed. A
    guess, not proven: a material whose reference count is still above zero while it is being destroyed (its vtable already
    gone). **Next:** check the material's lifetime against the capture in `SceneCapture`, and catch it with a hang/crash dump.
-   **Native Vulkan: Physical Lens's ghosts and starburst lose the device on the RX 6600.** Seen in `cs.pp.physical-lens.request-plans`
    with frame generation off (step 6's lead, `native-vulkan+fg-fx`, 2026-11-19). The lens image mapping and Camera FX are fine.
    **Next:** reproduce with `DXVK_DEBUG=hang` and the RGD crash flow on Vulkan only.
-   **Guest's open water is about 4 brighter than D3D11 and native, with or without SSR** (leads ssrgap, guestwater;
    `plans/ssrgap.md`, `plans/guestwater.md`). On `river-match` with Dynamic Cubemaps' SSR off: guest 129.1-129.7, native Vulkan
    124.7-126.2 (three runs each, `gw-base*`), D3D11 126.1. **Cause narrowed to Skylighting's probe field:** with its minimum
    visibilities at 1 guest and native match (125.7 against 125.4, `gw-slvis`), and so does the low wall (107.9 against 108.0).
    The water draw's inputs, its pre-exposure, ISWaterBlend, the post-water composite and the post chain match, and so do
    Skylighting's constants as the water reads them. The gap sits where the water reflects the mill: guest's Skylighting specular
    visibility there is higher, so the reflection takes more of the sky cube (final water +7.6 in that band, within 2 below it).
    **Next:** compare the sky-direction occlusion map (not the zenith capture skyprobe checked) and the probe SH at the mill,
    guest against native. With upscaling off guest water still has about 8% more fine detail.
-   **`ORG_FRAME_PLACEMENT=1`: the image goes wrong after a frame placement change (open gap in ORG; placement stays off).**
    In `native-vulkan+resize` (2026-11-22) the `grid` shot came out dark (mean 45 against 94) or green with lens-flare sparkles
    after a version change. Cause (lead placement, `plans/placement.md`): every native epoch is revision-driven, and FrameAnchors
    switches each epoch's recording on its own. Placement versions are published from any thread and taken per graph at its next
    recording, and the re-placement moves resources in place. So a frame can mix recordings of several versions. A resource
    several epochs share (frame-placed engine targets, declared transients) is then written at its old backing and read at its
    new one, which enters from Undefined. Versions also share heap bytes, so old recordings write offsets the new layout gave to
    other resources. Native D3D11 handles follow only at the seal. Eye adaptation spreads the garbage frame. The version churn
    that made it frequent (10-78 versions a second, from "uncovered" multi-epoch candidates the version declines to place) is
    fixed (decision 424). Today the grid change does not reproduce it in 5 runs, since moves now come only at heap growth.
    **Next:** the design is in `plans/placement-design.md` (lead placedesign): every placement change adopted atomically as a
    frame revision input, with a planner that keeps unchanged entries in place; it waits on the user's answers there.
    `ORG_FRAME_PLACEMENT` and the non-placement transient paths stay until it lands.
-   **Subsurface Scattering has no face rect on the graph: its passes run over the whole render area.** Upstream #3276 (sync
    batch 18) runs the SSS passes only over a padded screen rect around the faces drawn this frame. D3D11 builds the rect in
    the `BSLightingShader_SetupSkin` hook: each facegen pass adds its geometry's world bound to `SubsurfaceScattering::skinBounds`,
    and `GetDispatchRect` projects the spheres, padded by the blur reach, to the screen. Native and DCLF draw skin indirectly,
    so `SetupSkin` never fires for those faces. DCLF's colour commit only marks the frame `skinBounds.fullScreen`, and the ORG
    port (`ORGSubsurfaceScattering`) dispatches the whole area in every graph mode, guest included. The image is the same as
    D3D11's; only the saving is missing (user decision Q1, 2026-11-29).
    **Next:** DCLF publishes the world bounds of the facegen objects it drew this frame, from its node records, as a per-frame
    output. The ORG commit projects them with the snapshot's frame camera (`Snapshot::FrameCamera`, not `frameBufferCached`),
    with the same padding, and dispatches that rect with its origin in `PerFrameSSS.DispatchOrigin`. Worth doing only if SSS
    shows up in native GPU timings.
-   **Linear Lighting's common defines are not in the defines revision** (decision 398). A Shader Defines change now reloads
    the graph programs that name a changed define, but a change of Linear Lighting's common defines does not move the
    revision. **Next:** add them to `GetDefinesRevision`, or show that every path that changes them already reloads.
-   **Light Limit Fix's lights visualisation draws darker on the graph than in D3D11** (decision 398, `llf-vis-defines`).
    **Next:** compare one shot's light tiles guest against D3D11.
-   **A cold refraction toggle waits for Lighting pipelines it never draws** (decision 385). A reference's parts switch to
    refraction together, but a cold toggle still waits for the keys' Lighting pipelines. **Next:** stop requiring them for a
    refraction key (test with `CS_DCLF_COLD_REFRACTION_MS`).
-   **A shader effect's glow shows late the first time a key is used** (`plans/particleshader.md`). A particle shader geometry
    joins once its pipeline is built. A depth-tested key not in the pipeline manifest yet was built on demand, about 0.85 s
    after the effect started (`membranes`, native-vulkan). Guest draws nothing for it meanwhile: the engine's pass is withheld
    from the join on. **Next:** check the key is in the manifest after one run, so the second run joins at once.
-   **New objects wait 5-15 frames for a frame to adopt them right after a load's hold** (`plans/playerhead.md`,
    `plans/guestdraws.md`). Seen as the player's head parts after the first load: about 20 game steps after the world's
    first frame a mod's `Actor::DoReset3D` (AE 40255, through SKSE's Scaleform functions) makes a new `BSFaceGenNiNode`.
    The attach reaches DCLF's event scene and the coordinator's claims in the same step. The frame adopts the publication
    that holds them 5-15 steps later: in the first ~40 steps after the release ORG's frame versions change about 9 times
    (Skylighting volumes, SSGI targets, the Post Processing chain, DCLF's buffers growing back), each makes DCLF's epochs
    record again on ORG's host, and the snapshot builder waits 60-250 ms for each set ("lease behind"). Guest drops the new
    head's engine draws in that window (180-310); the shots show no gap. The second face tint is the new head's, in both
    modes. A reset inside the hold leaves nothing. The particles (`pFireballCore05`, `smoke08`) are not traced yet.
    **Next (user decision):** let features switch in under the hold, or make DCLF's recordings depend only on the versions
    each epoch reads. Waiting in the hold for the player's 3D is not a fix: the reset's timing belongs to the mod.
-   **Objects still late after a load** (`CS_DCLF_STATS`, `[DCLF] admission latency` and `the slowest`). Two items left from
    the 2026-11-23 measurements: one untracked `Land` object stayed undrawn about 267 frames in the river route, and on native
    D3D12 the first shadow techniques' Utility stages came back from the disk cache after about 3 s. Pipeline lowering no
    longer costs a warm start (module identifiers, `plans/psocache.md`). **Next:** re-measure both on the river route; the
    D3D12 item may be gone with decision 366.

-   **Shading rows have no owner generation.** A reused object slot keeps the previous owner's shading row when the new owner's
    shading read misses or the object is out of the world. **Next:** decide what a new owner shows on a missed read (zeroing
    `BindlessShading` changes alpha and fade), then add a per-row generation.

-   **Native's no-sky reflection faces draw their LOD at full light** (`plans/reflect-gaps.md`, item 2). D3D11's mode 0x19
    faces draw it much darker (down face 0.09 against 0.96 with the sky); the cause in `FUN_1414b2b90`'s group renderer path
    was not found. Silhouette faces (mode 0x1B, off by default) are still not drawn in native.

## Lighting and light coverage

-   **Statics have no room for 1-3 frames after an interior load (`light data parity MISMATCH`, `DCLF room -1`).** DCLF copies
    Light Limit Fix's room map at EarlyPrepass, before Light Limit Fix rebuilds it in Prepass, so a room that gains a light
    reaches DCLF's draws one to three frames late. With room -1 a portal-strict light is not gated, so it can light those
    objects through walls for those frames. The first report after a load into Dragonsreach or Bleak Falls Barrow shows 400-3,000
    such draws; the next is clean. **Next:** resolve the room on the GPU in the frame. Designed, not built (decision 376,
    `plans/loadframes.md` section 2): a stable key slot per room or portal node, and a slot to Light Limit Fix index table
    filled after Light Limit Fix's Prepass. Several hundred lines across core, three graph modes and five shader families.
-   **Shadow lights past the light mask's 32 are culled whole by the engine.** DCLF tracks a light's bits in a 32-bit mask
    (`LocalLightCull`'s `TakeOrdinal`), so a light past the 32nd gets the engine's whole cull (`WholeCull::Reason::PointPastMask`
    / `SpotPastMask`, `<- WHOLE ENGINE CULL`). None was counted in the 2026-11-08 runs. **Next:** a scene with more than 32
    shadow lights in one frame; then widen the mask (`NoteMainRegistration`, `SphereBits`, the accumulators' light bit) or give
    such a light DCLF's views and an empty cull without a bit.
-   **Engine-only shadow casters cost the light culls about as much as a whole cull.** Measured 2026-11-08 in Dragonsreach with
    every skin left to the engine: point lights' `Accumulate` 42-47 ms per 600 calls with the engine-only subset, under 1 with
    empty culls. Nearly all of it is the engine registering those casters into each light. In normal play no caster was
    engine-only there. **Next:** find which shapes are engine-only in users' load orders (the log's `'...' stays the engine's
    (<reason>, ...)` lines and `skin shape left to the engine`, `Eligibility::EngineCasterReason`), and fix each reason.

## Crashes and hangs

Graph-mode crashes are under "Graph-mode port gaps" above. The ones below are pick-up-on-a-repeat.

-   **Native, RX 9070 XT: the startup presentation replacement cannot make its swap chain** (`plans/test4-issues.md`, user
    report swapchain_create_fail, AE 1.7.104). Vulkan result 13, D3D12 result 16 (`AccessDenied`) after Streamline's "native
    swap chain still has refcount 3": the old swap chain still holds the window. The lab replaces it fine on NVIDIA.
    **Next:** on AMD, log the native swap chain's refcount after the release and the raw `VkResult`/`HRESULT`.

-   **Guest/d3d11: Landscape Seams Fix releases dropped land geometry at Present, beside the frame's jobs**
    (`plans/present-writes.md`, audit). A last release runs engine destructors there, the kind of release decision 139 moved
    off native's capture. Not seen to fail. **Next:** on a crash in land geometry or the cell lists in guest, move the release
    (`State::WriteCsEngineState`) to the main tick.

-   **RX 6600: native Vulkan device loss at the world's first frame after a mixed cold precompile, a read at 0x10000b000**
    (`plans/vkloss.md`, run `1205-052835-...-d3d12val-vk1`). The address is the descriptor-buffer range's bottom + 1408 x 32:
    a zero set-0 offset. The rebuilt sl.fsr.dll is ruled out, and the CPU-side unbound-heaps check never fired. Likely
    the pipeline binaries shared across the native and guest devices (guestfault's key fix). **Next:** on a repeat, run with
    `org.unbound_heaps_check=1`.

-   **Native Vulkan device loss at the first world frame: a GPU write to a page no live buffer holds.** Once, 2026-12-02, run
    `1202-092143-snapevent3-native-vulkan-crowd-anim-ca-free2` (`held-frame`, frame 769, before any lane step).
    `VK_EXT_device_fault`: invalid write at `0x23f6dce000`, between two live owned buffers; no descriptor heap holds it. Last
    checkpoints: `command list end` and `copy Engine::kPLAYER_FACEGEN_TINT to Native::Texture2D`. The same build passed the
    config before and after. **Next:** on a repeat, check the facegen tint copy's destination extent and lifetime.

-   **Access violations at exit.** Twice, 2026-12-03, user runs on `diag/shadow-trace` crashed while the game closed, on
    worker threads in engine code (`plans/shadowslots.md`). It looked like a shutdown race; not verified. **Next:** on a repeat,
    check whether a CS or DCLF thread still ran while the engine tore down.

These have no DCLF or Community Shaders frame on the stack. They are recorded so that a repeat is recognised, and are not
chased unless one recurs with a DCLF or CS frame on the stack:

-   **Navmesh path build access violation, `SkyrimSE+0x119A670` (AE 90350 +0x20)**, on a pathing thread. Four times, the last
    `1202-025106` q-a2 (crowd-anim, `CS_HAVOK_SPLIT=async`; 8 later async runs were clean). **Next:** on a repeat with the
    split off and a dump, read what the path build dereferences.
-   **Corrupt heap in Engine Fixes' tbbmalloc** (large-object cache: `getFromLLOCache`, `putToLLOCache`), under Havok, the
    Papyrus VM or a behaviour graph. A fast flight (`tcl` at 24 units a frame) crashed this way at the same rate with DCLF on,
    with DCLF off and with texture streaming off (2026-11-06), so that speed is no test of DCLF. Hunt DCLF crashes at walking or
    riding speed.
-   **Boot can hang inside overlay Vulkan layers (RTSS, OBS)** (`Streamline.cpp`, `ProbeDLSSGHardware`).
    The probe's own `vkCreateInstance` loads implicit layers; twice in the lab (runs `fc2-v2`, `fc2-d3`, native Vulkan and
    D3D12) it waited forever in RTSS's layer (`RTSSVkLayer64`, under OBS's `graphics-hook64`) while several games booted
    at once. A guest run (`gm-fm2-aff2`, at the main menu) hung in the same layer at a swapchain rebuild: DXVK's
    `vkDestroySwapchainKHR` through RTSS's layer sat in the driver's allocation destroy while the data-loaded thread's
    `vkAllocateDeviceMemory` waited on the driver's lock (stacks in that run's `hang-41424-stacks.txt`). Users running
    RTSS or OBS could see the same start hang. The lab leaves both layers out (`base.toml`).
    **Fix:** run the probe without implicit layers (`VK_LOADER_LAYERS_DISABLE` for the probe's instance, or
    `vkCreateInstance` through a loader that skips them), or bound it with a timeout that falls back to no DLSS-G.
    The guest hang is not the probe's, so the probe fix alone does not cover it. **Check:** boot native and guest with
    RTSS running, several times, and with two games starting together.

-   **Native exits silently at a load start with 2 CPUs** (run `1210-140238-guestmenu-native-vulkan-quick-gm-nvk-quick-aff2`).
    The process ended at load start with no crash log, after the startup loading screen. The run still loaded RTSS's
    layer (before f0eb579485). Not reproduced in three repeats with the layers left out (`cc-nvkq-aff2-1` to `-3`, all
    passed; `plans/cellload-crash.md`): taken as the overlay layer. A native D3D12 flight (`fc2-d3b`)
    also vanished at a load start with no fault recorded; not repeated yet.

-   **The NVIDIA driver crashes in `vkCreateGraphicsPipelines` under GPU-assisted validation, and the crash looks like a hang.
    Deferred: needs an NVIDIA card**
    (once, 2026-12-11, RTX 5080, run `1211-172638-cpuperf-fix-gpuav-start-cp-gpuav2`: watchdog stack report and dump,
    CrashLogger log, layer log `C:/Modding/CS-AB/vvl-cp-gpuav2.txt`). Not retested on NVIDIA.
    - Setup: native Vulkan, `org.device_generated=false`, precompile off, layer 1.4.357 with GPU-AV only. About 9000 frames
      into the world, a DCLF on-demand Lighting build on a task worker read address 0x8 in nvoglv64.
    - Pipeline: key `vs 00000002 ps 06000001 flags 1CE0B101 runtime 06000202 00406200`, Lighting pass 06406202 (hair), vertex
      layout 0005B00070650400, 8 colour attachments.
    - **From the dump:** BasicRHI was building it from module identifiers (`VK_EXT_shader_module_identifier`): two stages with no
      module, an 8-byte identifier each, and `FAIL_ON_PIPELINE_COMPILE_REQUIRED`. No field of that create info looks invalid.
      The layer did not pass it on: it passed its own modified copy, with one stage marked as instrumented.
    - **The same pipeline from SPIR-V is valid on AMD:** core and stateless validation on, GPU-AV off, RX 7800 XT
      (`1211-190021-crashsweep-final-corevalid-long-cs-core2`). The same key was built on demand, among 424 on-demand builds, with no
      pipeline or shader module message. This does not check the identifier form that crashed.
    - **Likely cause, not proven:** the layer put its instrumented module beside that stage's identifier, which the spec forbids,
      and the driver followed it. The modified stage array is not in the dump.
    - **Change:** BasicRHI skips the module identifier and pipeline binary stores when the validation layer is on, so the layer
      always gets SPIR-V. This also closes a gap: that run made 2743 pipelines from identifiers, and the layer saw none of their
      shaders, so earlier clean GPU-AV results on NVIDIA don't cover them.
    - CrashLogger's handler then blocked in msdia on the heap lock while symbolizing. The process froze and the render thread
      spun in `Direct::detail::Await` for a culled batch, so the watchdog reported a hang after 150 s.
    - **On an RX 7800 XT** GPU-AV runs finish with the change (`plans/window-relocation.md`). That says nothing about the NVIDIA
      driver. They don't finish every time: see the next entry.
    - **When an NVIDIA card is in** (check the adapter in the run's log), run the lab config `gpuav-start`, which repeats the
      crashed run's setup for 12000 frames at the start location:
      1. On a build from before the BasicRHI change, with a warm shader cache (the module identifiers are
         stored in it). It should crash.
      2. On the current build. It should not.
      3. If the first run crashes, the create info above and the layer's copy in the dump are the facts for a layer report.

-   **GPU-assisted validation stops some runs on an RX 7800 XT** (2026-12-11, layer 1.4.357). Two of four runs passed; the other
    two, both at the start location with relocation stress, each ended differently. No message pointed at DCLF or BasicRHI. Not chased.
    - `1211-184252-crashsweep-final-gpuav-reloc-start-cs-gpuavreloc1` crashed in the loading screen: amdvlk64 read address 0x10
      under the layer's own queue thread (`gpuav::QueueSubState::Retire` -> `WaitForFences`).
    - `1211-185115-crashsweep-final-gpuav-reloc-start2-cs-gpuavreloc2` hung: the render thread waited in `Direct::detail::Await` for
      a culled batch for 150 s while the layer's queue threads were idle (stacks and dump in the run).
    - **Next:** only if GPU-AV is needed again. For the hang, find the cull job `Await` waits for in the dump.

-   **FSR frame generation with core validation reports wrong layouts** (2026-12-11, RX 7800 XT, native Vulkan, the
    unchanged base, run `1211-194040-crashsweep-final-native-fg-core-vkcore-fgbase`). `core-validation` runs without frame
    generation, so it does not cover these.
    - `VkImageMemoryBarrier-newLayout-01198`, and `vkCmdDraw-None-09600` on `nv.sl.common.clone.tagVolatile.*`: the copies of the
      tagged depth, motion vectors and HUD-less colour are in another layout than their commands expect. They are made in
      `sl.common`, which our Streamline build does not rebuild. Unchanged on the fixed build (run
      `1211-195718-vkcore-native-fg-core-vkcore-fgfix`).
    - `vkCmdDraw-None-09600` on the swapchain images, every frame: a command buffer expects SHADER_READ_ONLY while the image is in
      PRESENT_SRC. It carries BasicRHI's name "Swapchain Initial Layout 2", but BasicRHI submits that one only for an image's
      first use. A reused handle, recorded by FFX's swap chain, would explain that. Not traced.
    - `vkAllocateDescriptorSets`: a pool without storage buffers (warning). Its caller was not traced.
    - **Next:** check whether CS's tags name the layouts the images are in.

-   **Guest: `kREFLECTIONS` is drawn in the wrong layout** (`vkCmdExecuteCommands-commandBuffer-00001`, 2026-12-11, RX 7800 XT,
    runs `1211-194656-vkcore-guest-core-validation-vkcore-guest` and, on the base,
    `1211-195014-crashsweep-final-guest-core-validation-vkcore-guestbase`; at the layer's limit of 400 in both). A secondary command
    buffer expects COLOR_ATTACHMENT for the cube's faces (mip 0) while the image is in SHADER_READ_ONLY. Native Vulkan does not
    show it. The recorder was not traced.
    - The guest runs also report `VkShaderModuleCreateInfo-pCode-08740` (DotProduct capability without its feature).
    - **Next:** find who records that secondary buffer, DXVK's deferred recording or the interop, and who leaves the cube readable.

-   **FidelityFX destroys image views a frame too early** (`vkDestroyImageView-imageView-01026`, 2026-12-11). Its Vulkan backend
    destroys dispatch N - 3's views while it records dispatch N, and CS allows 4 frames in flight, so the GPU may still use them.
    The fix is in the Streamline fork, not yet pinned: `sl.fsr` keeps the views for 8 evaluated frames (branch
    `fix/fsr-view-retire`). Until it is pinned, `core-validation` fails on this id.
    - The upscaler's other rings hold 4 frames. Measured on AMD's DLL (RX 7800 XT, native Vulkan, run
      `1211-201307-vkcore-fsr-native-vulkan-tour-vkcore-ring-native2`): one dispatch a frame and at most 3 earlier ones unfinished
      when the next is recorded; a descriptor set is rewritten after 40 dispatches at the least, constants after 691, and a view is
      destroyed after 3. Nothing else is destroyed during a dispatch. Guest has the same set and view distances and at most 1
      unfinished (`1211-200809-vkcore-fsr-guest-tour-vkcore-ring-guest`).
    - Not measured: the D3D12 backend, whose source destroys nothing per frame, and frame generation. `sl.fsr_g` hands the same
      Vulkan backend to frame generation, whose interpolation context moves the view ring twice a frame, and `sl.fsr`'s wrapper does
      not cover it; no run has shown the error there.
    - **Next:** pin the fix, then measure frame generation's rings the same way.

-   BasicRHI held `timelinesMutex` across `vkGetSemaphoreCounterValue` / `vkSignalSemaphore`, a lock cycle with GPU-AV's
    queue thread. Both calls now run unlocked on a pinned timeline (BasicRHI 991c2aa). The layer's own semaphore timeouts
    remain, but they stop only the polling thread. Decision 540, `plans/cpu-stalls.md` 4.4.

-   DCLF `FoldAnimatedParts` grew without bound while the render thread stalled: a folded batch now holds each root once with
    its update count (`c12eee4285`). Decision 540, `plans/cpu-stalls.md` 4.5.

## Parity checks and tooling

-   **No lab config makes a scene mirror miss fatal.** `CS_DCLF_MIRROR_STRICT` is set by hand
    (`--set dclf.mirror_strict=true`, `engine-mirror.md`), though its comments say cs-test sets it. A normal run only counts and logs
    misses. **Next:** set it in the lab's base config once a run of each mode is clean with it, or correct the comments.
-   **The scene mirror seems to keep records of detached objects that are neither nodes nor geometry** (lights, cameras): the
    live walk at a detach never names them (3777 over 45 000 detaches; `plans/async-detach.md`, 8.1). Their class was not
    checked. Listing the subtree from the mirror (step 5 there) would end it.
-   **Native: one-render shading and shadow changes on a flight** (FlickerScope, cellfly segment 6, run
    `1211-032634-...-fp-seg6-fix5`). A rock drawn tan, without its snow, for one render while it stays in place (event
    `fe6e68c2c4e2d45d`, the first render of snapshot 1698), and a rock coming into view drawn dark, without its snow, for one render
    between frames with snow (`eda2f26d9df5f382`, first read as a shadow pattern). Tree shadows on snow that show for one render
    and tree trunks lit lighter or darker for one render are most of the hold-1 events left on segment 2 after the fade fixes
    (`1211-041731-...-fp-seg2-snap`). Not attributed: the hold frame falls on both first and repeated renders of a snapshot, and the fade
    track sees nothing on those frames. **Next:** replay segment 6 (`--set fly.segment=6` on `flickerscope-cellfly`) with a
    DCLF capture armed at the event's present, and compare the rock's material and the shadow cascade's casters on the hold
    render against the frames around it.
-   **FlickerScope** (`src/FlickerScope/`, steps `flicker-scope`/`flicker-scope-stop`, `cstest.flickerscope`). Injector recall:
    static scene 0.968 (0 false events), camera sweep 0.935, cellfly flight 0.834. The flight misses its blip target: 35 of 96
    8x8-pixel blips are found, 37 never pass the GPU threshold at analysis scale 0.5, and the CPU gates can't recover them
    without doubling the events. Thin branches passing near the camera in a flight are about a quarter of its events (physical,
    not defects); events held by geometry within 600 units of the eye carry `near_hold` (47 of the cellfly-inject flight's 597
    false events, none of its found injections; `plans/fade-pop.md`); wind-blown leaves give about 11 false events a minute in the flicker scenes. Run-to-run, about half the flight's events repeat at the same eye (494 of about 1080), as streaming timing
    varies. `burst`, `flicker-watch`, `flicker.py` and `revisit.py` are kept until FlickerScope's false events on a flight are
    lower (moving objects in fights are out of scope by decision).
-   **DoF focus differs by path (unchecked).** D3D11 tracks focus with `TexPreviousFocus`; the graph uses `OrgResetFocus` and
    `RWFocus` (dof.cs.hlsl 198-209 and 404-407; DoF.cpp:829 against ORGDoF.cpp:384). It may show as a focus difference against
    the reference. Noted by cleanup-feat (plans/cleanup-feat.md); not measured.
-   **Re-baseline the parity suite.** The parity flags recorded in October came from runs before the simulation publication,
    the removal of the read windows (decision 360) and the event-driven scene. Several checks have been removed since (walk,
    accumulated, Skylighting and LOD gate parity). Flags still in the code with old, unattributed reports: set parity's
    `<- SET PARITY` (below), extras parity `<- DIFFER` on terrain and object LOD in the first windows after a load or `coc`
    (component 7 or 11, largest difference 262144), mirror parity's small misses (`node current fade`, `node hidden`, late fields
    under the lane), `<- FADE`, `<- NO CASCADES`, and capture parity's "tracked but excluded". **Next:** run `dclf-parity` and
    `dclf-capture-parity` in guest and native on the current build, and file what still fires as its own entry.
-   **Set parity: freed object slots stamped drawn by the GPU (`<- SET PARITY`).** In October moving runs, about half showed
    "drawn outside the set" for one or two windows while cells streamed: slots with no geometry in the snapshot's tables, in
    pairs. BuildDraws writes a visibility word only from an input's `objectIndex`, so the GPU's input list named slots the CPU's
    builds did not, and the word did not come from the installed publication's inputs as copied. If real, it draws freed objects'
    records for those frames. **Next:** see whether it still fires after the re-baseline; the per-segment writer records are in
    git history (before `refactor(dclf): drop set parity TEMP records`).
-   **Capture parity: loaded terrain blocks drawn with another technique** (`CS_DCLF_CAPTURE_PARITY` with
    `CS_DCLF_PARITY_BOTH`). `Block (x, 0)` draws with DCLF's MTLandLODBlend (19) where the engine's pass is MTLand (8):
    permutation parity's `vertex 1B000000`, about 900 draws a window. A real difference, not chased. Not attributed: `pixel
    800000` (about 7.5k draws), `feature 1C0`, PerGeometry on facegen tint parts and TextureProj, and character light t11 on NPC
    armour. Expected: every reflection face draw differs, since face draws do not match the main rows.
-   **Tracked-set parity reports missed detaches (`dclf-parity`).** On native Vulkan, a missed detach of an arrow without any
    branch change; `rd`'s script-fade runs tripped it on a face overlay and a marker (2026-12-01, `plans/rd.md`). Not chased.
-   **`<- UNPINNED FADE NODE` fires for requests still in flight at the report.** It should fire only for a request left
    unanswered across reports.
-   **Material rows: a latent packing conflict and no byte readback.** `MainRows::materials[m]` is one row per material slot,
    packed against the pair's pipeline, so two permutations of one pass with different `PerMaterial` offsets would keep the last
    pair's packing. There is no evidence that it happens, and the old `<- ROW PACKING CONFLICT` guard is gone. Nothing reads back
    a backing's material rows (or the texture transforms' `animated-material-rows` copy) to compare with the kept rows, which
    would catch a part the four-part journal (`kMaterialRowParts`) failed to send. **Next:** a readback check under
    `CS_DCLF_PARITY`; if packing ever conflicts, key rows per (material, packing).

## Outside DCLF and waiting on others

-   **SE 1.5.97: legacy FullScreenBlur adapters are not installed.** Every SE 1.5.97 run logs "Legacy FullScreenBlur
    stage-count opcode contexts do not match the verified 1.5.97/1.6.1170 sequences", with or without DCLF. **Next:** compare
    the opcode contexts against the SE executable (`ShaderTools/LegacyGraphicsCompatibility.cpp`).
-   **Physical Sky washes the scene out without Linear Lighting.** With Post Processing in Vanilla mode, Physical Sky's
    linear-calibrated output lands in the gamma buffer unscaled: a bright cream haze. Same in upstream (2.0.0-rc.1). A
    candidate fix that turns Physical Sky off without Linear Lighting is on `fix/physsky-washout` (`2e0fdec49`), not merged.
    **Waiting** on the feature author on whether the combination is meant to work.
-   **AMD validation items** (Radeon integrated GPU, `amdval.env`, 2026-11-06). FidelityFX writes `rw_luma_history` with an
    Rgba8 storage format over an R16G16B16A16 view, inside the pinned `amd_fidelityfx_vk.dll` (check a newer runtime). And
    `kMAIN` was sampled in COLOR_ATTACHMENT_OPTIMAL for a few frames at the first graph build; resting layouts (2026-11-08)
    likely removed that window. **Next:** one `amdval.env` run to confirm.
-   **RX 6600 native Vulkan: the process's video memory (OS counter) rises 100-170 MB per window resize round** while CS's and
    ORG's allocations and the driver's own usage (VK_EXT_memory_budget) stay flat (`plans/resizevram.md`, run
    `1205-074507-...-rv-trace`). Between the AMD driver and the kernel; command memory is part of it. **Next:** a Radeon Memory
    Visualizer trace across a few resizes (`resize-vram` config).
-   **BasicRHI's `frontCCW` under Vulkan.** `frontCCW` has D3D's meaning on both backends. SARP and BasicRenderer set it true
    for glTF content and have not been run under Vulkan since the mapping changed.

-   **DCLF's stage cache keeps every compiled stage for the process** (255 MB native Vulkan, 118 MB native D3D12 after
    `flight-mem-quick`), including precompiled stages no program uses yet; since the shader-blob change it is the only
    copy of each SPIR-V/DXIL stage. Dropping a stage's bytes once its programs are built and reading them back from the
    store would cost a store read on the pipeline lane per new key. **Decision TBD** (`plans/shader-blob-once.md`).
-   **DXVK holds about 0.9 GB in d3d11**: dxbc-spirv IR builders' metadata layers 260 MB, shader cache LUT and loaded shaders
    310 MB, pipeline libraries 190 MB, hang checkpoints 72 MB (`DXVK_DEBUG=hang`). In the DXVK fork. **Decision TBD**
    (`plans/memory-survey.md`).
-   **The NVIDIA Vulkan driver charges commit for device-local memory**: 32 MB write-combined private regions, almost never
    resident, 4.2 GB in d3d11 and 3.4 GB in native-vulkan. They count in private bytes (the memory baselines) but not in the
    working set. Not ours to free; the baselines should report working set beside private bytes. **Decision TBD**
    (`plans/memory-survey.md`).

## Timing windows

DCLF fixes do not wait a number of frames or seconds; each wait ends on an event or an ordering. These are left.

-   **A load's hold releases after two settled frames in a row** (`kSettledFrames` in `Core/Render/LoadHold.cpp`). A frame is
    settled when the load's publication is fresh, no object waits on a transient reason, the claims are the same as last frame's,
    and nothing else waits. The second frame is a debounce against claims that change once more. **Fix:** release on an event
    instead: the scene pump reports that the coordinator has no pending work (no queued events, no scheduled writes, no deltas)
    and that its newest publication and claims are installed. That needs a quiet-state signal from the pump
    (`Coordinator::ScenePump`, `DeltasPending`). Every load's release depends on it, so check it with the load-heavy configs
    (`native-vulkan+guestfault-cocs`, `guest+lane-tour`) and compare the hold lengths in the `load hold: ... settled` lines.
    The 5 s and 30 s stall limits in the same file stay: they are a watchdog that releases a stuck hold and logs what still
    waits, not a fix.
-   **Revision assembly waits on the frame's graph builds** (`AssembleRevision` in `Core/Render/Revision/Assemble.cpp`). Two
    waits make the snapshot builder seal nothing until the render thread posts new inputs at its next build point:
    `producer.buildWanted`, when the requirement pass asked the frame for a graph build (`Requirements.cpp`), and
    `StaleInputBuild`, when the inputs name a build that a staging since replaced. While either holds, the frame keeps the
    previous revision, so new scene changes reach the drawn scene at least one frame later, and every DCLF epoch's revision lags
    at a restage. Both are counted in the `scene buffers: ... makes sealed no revision` report line. The second wait is also
    logged as `waits for new inputs`. **Fix:** assembly should not depend on the render thread. Two directions: record on the
    host's builds as the builder reads them (`GraphHost::BuildsOf`) instead of the posted `epochBuilds`, so a staging cannot
    leave the inputs stale; and have the builder ask for and receive the builds it needs without waiting for the frame's build
    point. Either must keep the invariant the waits protect: a revision is only sealed with recordings made on the builds it
    names, and those builds attach with it.

-   **Game-thread posts run at about 10 Hz in native while the lane tail overlaps** (`MainTick::AddIdle`, `kIdleStarvedMs`).
    `GameThread::Post` runs in the idle callbacks, which a tick skips while the simulation lane's tail runs beside it and
    forces after 100 ms. In motion every pass steps the lane, so posted work lands every ~100 ms. The fly command stepped
    this way and jittered (decision 494, `plans/fly-jitter.md`); the CS Editor's and light editor's posts (moving a light
    or reference, the free camera's speed) do too, so a dragged light updates in steps. **Fix:** let a post that only
    writes its own state run at the next tick's front (`AddFront`-like) when it touches nothing the tail reads, or end
    the tail early when a post is queued. **Check:** drag a light in the light editor in native while moving.

## Accepted differences

These differences from the engine are known, measured and left as they are. Each entry names what would remove it.

### Checked and not a defect

-   **Animated references' live bounds in native's S7** never read torn (decision 382, `plans/animvis.md`). If an S7 verdict
    ever needs the published bound, the object family's records give it.
-   **The sheathed war axe twitches for one update after a load.** The engine puts it there, and D3D11 draws it too (decision
    393, `plans/armpose.md`).
-   **The tundra's flame-like red and yellow grass** is the grass's own texture (decision 380, `plans/grassfire.md`).
-   **Texture transforms before the Z-prepass**: no earlier epoch reads the main rows (decision 381, `plans/texxform.md`).
    Shadow rows take an alpha-tested caster's transform from the newest buffer, at most one lane step behind; not visible.
-   **Native frame brightness does not follow the game camera** (decision 505, `plans/camera-brightness.md`). Pinned, with
    exposure settled, turning or pitching the game camera moves the frame and the main target by no more than their noise,
    indoors and out, in native Vulkan and D3D12. particle-camera's change was exposure still adapting after the load and the
    player's torch light, which turns with the player.

### Reflection faces take the main pass's lighting

The engine draws its reflection faces in `Main::RenderWaterEffects`, before the frame's Sky update job, so their DirLight and
DALC are one sky update older than the main pass's. DCLF's faces use the main pass's frame lighting. Time stopped, they match
exactly (`plans/reflect-gaps.md`, item 3, cp2). Removing it needs per-view frame lighting sampled at the face update.

### Objects reach the drawn scene one to three frames after their event

In graph modes an object is invisible until DCLF admits it. An event pushed during a frame's update is walked by the pass
that frame's inputs wake, published during its render and adopted at the next `Renderer::Begin` (p50 2 frames). After a
load, objects the engine's cull first reaches after the hold take 3 to 10 steps. Adopting mid-frame would break the frame
revision, so this stays. `[DCLF] admission latency` (`CS_DCLF_STATS`) measures it per object.

### Frame row sets wait for a revision to grow

A frame row set's buffer is a scene set registration (`plans/fvgrowth.md`), so rows past the frame's version wait for the
revision whose set holds them, usually the next. Meanwhile:
-   a shading field that names such a row (seams' quads, water and skin materials) keeps its earlier value (`HoldFields`);
-   texture transforms whose list outgrew the version patch nothing, so their draws read the installed rows for one or two
    frames.

Never an out-of-bounds read. The frame values line counts both ("held back past the versions"); they are non-zero only while a
set grows. Accepted: the alternative is copying each frame's rows into a bigger private buffer, which is what was removed.

### A root seen again is drawn for one frame with its old fade

**What.** The engine updates a fade root only when its cull reaches it (`BSFadeNode::OnVisible`). A root seen again after
more than a frame unseen is re-evaluated on that same frame, before the draw, and a root that should have faded out meanwhile
snaps out and is never drawn. `FadeStateCS` runs a frame ahead: builds read the previous frame's published states
(`FadeScene::FadeStatesRead`). So on the frame a stood-in root comes back into view, DCLF draws it with the state from when it
was last seen, and it disappears on the next frame.

**Measured** (teleport route with the camera turning). Over five 10-second reports, 2,126 roots were seen again with a fade
above 0, and 1,291 of them snapped out on that frame, each a one-frame draw under DCLF. At a fixed position, none snapped.

**Not covered here.** A root listed or reseeded is not drawn with a stale fade: its seed carries what the engine's OnVisible does
before the first draw when that update jumps (a node last visible more than a frame ago, not a leaf or tree node;
`FadeState::FirstUpdateSnap`), and a row without a seed reads a fade of 1 without the faded-in or settled flag as faded out
(BuildDrawsCS's `SeedState`; decisions 530 and 532, `plans/fade-pop.md`). That case entered by distance in mid-screen,
where the reason below does not hold.

**Why it is accepted.** A root comes back into view when its bounding sphere first touches the frustum. The sphere encloses
the mesh with a margin, so on that frame the mesh itself has usually not reached the screen yet.

**What would remove it.** The depth build reading this frame's `FadeStateCS` output, ordered after the pass in the same epoch.
The snap out by distance is already applied: BuildDraws' first phase applies the fade-out distance test (`kObjectFadeTest`)
to every input whose root has no serviced `OnVisible`. That part has not been measured on the teleport route.

### Shading that changes during a frame is drawn from the next frame

**What.** An object's shading (MaterialData, EmitColor, SSRParams.w, Linear Lighting's emissive multiplier) comes from
FrameValues (`BindlessShading`, PS t121), sampled at the frame's start for the slots the walk named by their shading events.
The engine's own draw reads the property when it sets the draw up. So a value written after the frame's start reaches DCLF's
draws a frame later than the engine's:
-   a controller on the animation job, which runs alongside the render thread (a candle's flickering emissive);
-   a cull's `GetRenderPasses`: the alpha it leaves on a non-member's property, and the LOD fades a held fade node keeps on the
    property. A member's LOD fades are the draw's own (LodFadeFrame).

The same race shows in the checks: `<- MATERIAL PORT`'s one difference a window on an effect's FalloffData, and the texture
transforms' frame variables drifting by small amounts (a controller writing a declared frame variable inside the window).

**Measured** (the Riverwood bridge, the camera turning). About 25 of 40,000 slots per check changed after the frame's start,
and every one was named by an event for the next frame. Capture parity counts the affected draws on their own line
("shading changed since the frame's start sampled it").

**Why it is accepted.** It is the user's decision: a frame's delay on an animated emissive or fade is not visible, and it
keeps the render thread out of the shading.

**What would remove it.** Sampling the named slots again just before the colour epoch, on the pool, into the frame's shading
version. That puts a pool job back on the colour epoch's critical path.

### Tree LOD instances the engine leaves hidden after `allVisible`

**What.** The terrain manager's node update (`FUN_140510730`) sets a tree LOD block's `allVisible` (`+0x82`) when the block
no longer needs per-instance hiding (its flags' bit 14 clear), then calls the block's update (`FUN_140503f70`). That update
refills only the groups whose `shaderPropertyUpToDate` (`+0x24`) is clear, and nothing cleared it. So the engine keeps
drawing the records it packed before: every instance that was hidden (scale 0) stays hidden, although `allVisible` says
every instance should show. DCLF draws by the intended rule: when the update finds `allVisible` set, DCLF repacks those
groups with every instance shown.

**Measured** (teleport route, three runs). 10-52 shapes differed in the reports after each load, and none once the camera
had stayed at one place.

**Why it is accepted.** The engine's records are stale, not intended: hiding is for instances whose full tree is loaded,
and `allVisible` is the block saying none are. If the engine's behaviour is visible, it shows as holes in the tree LOD where
full trees have since unloaded, which DCLF does not reproduce.

**What would remove it.** Nothing in DCLF, since the behaviour is the engine's. It has not been confirmed visible on screen.
To look: start at `FUN_140510730`'s `allVisible = 1` write (the branch on the node flags' bit 14) and its call of
`FUN_140503f70` (`0x1405108ff`); with DCLF's tree LOD off, teleport away from a forest and look back for gaps where trees
were loaded.

## Removed in the 2026-12-03 cleanup

Each line: the entry, and why it left. The old text is in git history.

-   Freed child detached during cell streaming (`DetachChild2At`): October, not reproduced, set aside; its route switch is gone.
-   Vertex-stage faults at load (DXVK, shader `0xfb2df49047e00dfa`): last seen 2026-10-21, shelved after 11 clean soak launches.
-   Use-after-free in actor teardown on a save load, and its skin teardown form: October, no repeat.
-   Hang after the shadow epoch's builds became one dispatch: once, 2026-10-21, no repeat.
-   Null list in a geometry's render setup (`SkyrimSE+0x14fceb4`): once, 2026-10-22, during a deploy into the mod folder.
-   ORG "Previous synchronous admission has not terminated": twice on 2026-10-28, not in 53 cell changes since; the error now
    names the pending admission's owner if it comes back.
-   NVIDIA driver fault in `ShadowViewPass::Record`: none since the shadow views' rework on 2026-11-03.
-   Copy group fatal "group N waits for barrier round M": D3D11 only (decision 388).
-   Combat group null target array, face morph heap corruption, phantom collision null shape, Havok null write at
    uGridsToLoad 21: engine crashes from October, seen once or under stress, no repeat.
-   First save load never finishes with `set resync` flooding: once, 2026-11-02, about 105 clean launches since.
-   Admission latency's fixed sub-items (face snapshots, texture base windows, shader stages behind builds) and "pipeline
    builds lower every module each launch": fixed (module identifiers give 0 lowered modules warm, `plans/psocache.md`). The
    structure is now an accepted difference; the two open items are under "Graph-mode port gaps".
-   VRAM retention after leaving an exterior: October numbers, `CS_ORG_PINNED_IMPORTS` is gone, and VRAM has been measured
    again since (per-load growth and pool work in the plan notes).
-   LOD gates: the flipped incoming geometry's `<- GATE HOLE` (check removed) and "a hold's known effects" (unmeasured, no
    symptom reported).
-   Grass drawn by the engine on the first takeover: D3D11 only (graph frames drop engine draws).
-   Build parity's decal check, accumulated parity, walk parity's cooking spit, moved-only sampling rows, `<- FADE STATE`,
    `<- FADE INPUT`, `<- CANDIDATES`, `<- COMMIT`, `<- GATE COVERAGE`, `<- CUT`: their checks or switches are gone.
-   "Not reproduced on the Whiterun save" and the particles freezing after a first-person toggle: refer to removed checks, or
    seen once in October.
-   Mirror parity's three small-miss entries, extras parity's two entries, and the long-standing flags: folded into
    "Re-baseline the parity suite".
-   Texture transforms' frame variable drift and the `<- MATERIAL PORT` FalloffData race: folded into "Shading that changes
    during a frame".
-   Flickering fog-coloured bands in first person: one user report before 2026-11-18, not seen since. Reopen on a repeat.
-   Light Limit Fix's local shadow cache off while DCLF is loaded: no longer true. The cache's hooks install with its setting,
    and it has a graph port (`ORGLocalShadows`, configs `llf-local-shadows*`).
-   Plain D3D11's second render target creation: D3D11 only.
-   FSR-FG startup hang: once, not reproduced in 31 `fgboot` runs (`plans/fginn.md`).
-   Frame generation after graph epochs: no corruption in 6 runs; the workaround is documented in `render-graph.md`.
-   Vanilla post processing's cold load hold, guest with Skylighting disabled at boot on the loading screen, and the clouds'
    cold boot: cold shader compiles after a settings change are intended (decisions 386, 392, 394).
-   Skylighting parity lags while roots start fading (accepted difference): `CS_DCLF_SKYLIGHT_PARITY` is gone.
-   The fixed and built entries' histories (ssrgap, dynresize, ripples, sunglare, guestload, loadframes, skyflicker, and the
    rest of "Fixed and confirmed in game"): now one line each above; their decisions hold the detail.
