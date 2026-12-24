# Drawcall Limit Fix: open defects

This file lists Drawcall Limit Fix's open defects, failing checks, open crashes and accepted differences. Each entry says how
to reproduce it or which check shows it, and what to do next. A fixed entry leaves this file. How DCLF works is in
[dclf-architecture.md](./dclf-architecture.md). Design-level debts (mechanisms that exist only because something underneath is
unsafe or unchecked) are in [dclf-architecture-defects.md](./dclf-architecture-defects.md).
The switches and report lines named here are described in [dclf-validation.md](./dclf-validation.md).

Out of scope: defects of plain D3D11 (`CS_ORG=0`), whose path will be removed (it stays the visual reference); issues listed in
[known-mod-issues.md](known-mod-issues.md); and loads that wait on shader compiles after a settings change, which the cache
design intends.

## Fixes waiting for a confirming run

These fixes are merged. Each still needs the check named.

-   **Game updates stop for good while rendering goes on: the loader waits for the NPC load it is running.** The engine took
    the stale position of a weapon's collision body for the NPC's, unloaded the NPC inside its own load, and waited for that
    load to end. Seen once, in a player's game. `LoadingActorMoveFix` skips that move while the NPC loads. **Check:** the
    case can't be forced. Look in the log for `Loading Actor Move: actor ... kept in place`, then whether that NPC stands
    where it should with its weapon in hand: the weapon's wrong position itself is not corrected.
-   **Native D3D12 on NVIDIA: the graphics queue stopped for good**, with the GPU idle, mostly as a map or another menu
    closed. NVIDIA's driver stops at a kept command list that runs again in one `ExecuteCommandLists` call behind another
    list than before, after it swapped in a pipeline it recompiled in the background. It needs a quiet CPU, because that
    recompiling runs on idle cores. BasicRHI now begins a new call at such a list (`Dx12StartsNewCall`). **Check:** watch
    native D3D12 for a stall or 0x887A0006 after menus, loads and settings changes; `native-d3d12+map-trips` on a quiet PC
    repeats it best. On one, keep the run and repeat it with `BASICRHI_DX12_BACKGROUND_WORK=0`. With a new NVIDIA driver,
    `BASICRHI_DX12_SPLIT_CALLS=0` shows whether the split is still needed.
-   **Native Vulkan: fatal "uncovered epoch" tap error, the shadow epoch with "recording none".** A restage of every DCLF
    graph (the profiler going idle, for example) froze the attached graphs while the snapshot builder still worked from
    inputs that named them, so a revision was sealed without the shadow recording. `AssembleRevision` now waits while the
    inputs name a build the host no longer records on (`StaleInputBuild`; see "Revision assembly waits on the frame's
    graph builds" under "Timing windows"). **Check:** toggle the profiler or a DCLF capture on and off while moving in a
    lit exterior (the shadow shape must change each frame), native Vulkan with `CS_ORG_MISMATCH_FATAL` on: no fatal. A
    `waits for new inputs: they name the ... segment's build` line shows the window was hit. A `sealed without the ...
    epoch's recording` warning means a drop still reached a seal by another path. If an uncovered tap fires again, its
    `recording none, none at its seal: ...` text names why.
-   **Effect particles as DCLF scene objects.** Detect Life's particles and a fire hit's flames are main-scene members
    drawn by the forward epoch in every graph mode. **Check:** the forward pipelines' second target for write mode 1
    against the engine's (the TAA mask): a flame over the water shows no trail. Also an SE 1.5.97 run: the writer's vtable
    slot 0x2C and the root's address are unchecked there.
-   **Particle systems that emit by distance** (`BSPSysLODModifier`). The modifier scales emission and particle size by the
    LOD metric on the system's fade node. DCLF wrote that metric only with a fade's events, so a system last seen from afar
    emitted nothing up close. The modifier's hook (`Features/Fades/FadeWriters.cpp`) now stores the current metric first,
    for every system with the modifier. It was only seen working on Karstaag's torches. Nobody has counted which common
    effects carry the modifier, or compared any of them with D3D11. **Check:** search the game's meshes for
    `BSPSysLODModifier` blocks (torches, fires, waterfalls, spells). Then, in one scene, walk up to two or three of those
    effects from far away in D3D11, guest and native: the same amount and size of particles up close. Particles are
    random, so compare the look, not pixels.
-   **Simulation lane on AE 1.7.104.** Sites, struct offsets, job lists and the rewritten garbage job were compared in
    code only. **Check:** a 1.7.104 native run: `[Lane] installed` and `[Lane] tail:` lines, no gate line, no fatal.
-   **Native sun glare at the eave.** **Check:** `sun-glare`'s eave shot (partial occlusion); native's glare is a little
    dimmer there than D3D11's.
-   **Startup pipeline builds queue behind play's.** **Check:** a load with a cold pipeline cache and no shader compile,
    with the skip key pressed (otherwise a load waits for the whole step). The hold should end well before `pipeline
    precompile: done`, and that line's "moved ahead" count should be above 0. cs-test throws away a slot's shader cache
    when another run updated the shared one ("slot N's not kept"), so a cold combination can stay cold across runs.
-   **Land seams after a neighbour's land loads.** A rebuilt quad keeps its last complete seam value until its new
    textures are bound. **Check:** `stall-run` with a burst at a cell's edge while cells load shows no ground losing its
    seam blend for a frame.
-   **Sky and clouds flicker while running.** The drawn camera is now the frame's eye. **Check (user):** the user's
    movement tests (interp-walk, interp-light and similar) show no sky or cloud flicker.
-   **Water reflections slide and snap back while the camera pitches** (user report, the river at Honningbrew). The SSR
    ray march now takes its water normal and its depth from the same camera, and late look follows slow pitch input from
    the first count, and the water blend's history alternates by render, not by snapshot, so skipped and repeated snapshots
    read the last render's water (`water-tilt` shows it). **Check (user):** tilting by the river, with the frame rate
    below the update rate and at about 2x it. If it still slides, a short screen recording tells which layer moves.
-   **Stood-in BSTreeNode trees on the tree manager's list** (`TreeAnimation`, `skyrim-engine-notes.md`, "Tree manager
    list (T7b5)"). DCLF writes each stood-in tree's multibound result around the list's loop. **Check:** the `tree
    animation list` line's "loops given DCLF's verdicts" above 0. **Blocked:** the test load order has no `BSTreeNode`:
    its trees are `BSLeafAnimNode`s, which the engine puts on the animation list only. `CS_DCLF_TREE_LIST_ALL` stays off
    until a load order with such trees shows the comparison clean.
-   **The player's shadow in a bind pose** (user report). Now and then the player's shadow showed a rigid, unrotated
    A-pose in the autoload save's guard fight, native Vulkan. Not reproduced: the per-slot audit found no skinned caster
    drawn unskinned in 18,000 fight frames. **Check (user):** whether it still shows on a current build. If it does, take
    a DCLF capture while it shows and run with `dclf.shadow_skin_audit=true`.
-   **Tree Wind sways object-LOD trees in DCLF** (`Features/TreeWind/TreeLodWind.cpp`, DynDOLOD's 3D tree LOD). **Check:**
    a native Vulkan and a guest run at a DynDOLOD 3D tree LOD view (an exterior with object LOD past the loaded cells,
    windy weather forced): the `tree LOD wind` line shows shapes listed and "with bend data" above 0, and a
    short burst shows the distant crowns moving like D3D11's. A depth/colour
    mismatch would show as speckled or z-fighting crowns. Tree Wind off: the crowns stay still.
    `lod-sway` takes these bursts; it has not completed a run yet.

## Graph-mode port gaps

Known gaps in the ORG ports of Community Shaders features.

-   **The world map behind an interior's local map has no terrain** in guest and native Vulkan: a plain grey-blue background
    where D3D11 draws the land (`map-local-interior`, Dragonsreach, both times the map is opened). The local map itself is the
    same in all three. The background is the main view with the map's camera, not the local map's own draws, so it has
    nothing to do with how those are lit. From an exterior it is drawn right (`map-local`). **Next:** look at what the main
    view draws when the map opens while the player is in an interior: the worldspace's LOD terrain and how it gets into
    DCLF's tables.
-   **A menu scene's kMAIN copy tapped twice in one loading-screen frame** (guest, a user's capture on 696cd7684b, RTX 2070
    SUPER, a large UI mod list). In an 87 s startup loading screen, frame 2464 logged "the EngineCopy step ran again in one
    segment run"; the skeleton's kMAIN copy run then "did not execute" and the menu scenes' colour draws were not drawn in
    that frame, which fell in a window with a 424 ms present. Later errors of the kind are counted, not logged, so whether it
    repeated is unknown. Not reproduced: the lab reaches the main menu with a 2 s loading screen, and `guest+menu-main-load`
    logs no tap error. **Next:** on a repeat, tell apart two menu scenes in one frame (a mod's 3D menu beside the loading
    screen's model) from two engine scene renders with no `Renderer::Begin` between them.
-   **A streamed texture's pin is never released.** `TextureStreaming::PinFull` keeps a texture at full size until the game
    unloads it, even after its last draw. An item shown in the inventory leaves its textures at full size in the world,
    however far away they are then. The pin is taken by whatever resolves through `GpuTextures::ResolveBinding`: grass, tree
    LOD, sky, water, precipitation, blood splatter, menu models, the shadow mask's and image effects' own textures. The cost
    in video memory is not measured; `dclf:tex-stats` gives the number of pinned textures and the resident size. It matters
    most on 8 GB cards. **Next:** measure it. Then either release a pin with its last holder, or, better, let these draws
    take part in the streaming feedback like the world's objects, so that no pin is needed: they would report the detail
    they sample and follow a texture's new window instead of keeping the first one. The local map already takes whatever
    window is loaded (`Family::SlotWindow::Current`), without reporting any demand.
-   **Native, 8 GB: GPU time goes from 26 to 120 ms over budget** (user report). The process sits at 7.93 GB against a
    7.54 GB budget, and `cs.shadow-mask.world.draws` takes 88 ms, `cs.dclf.shadow.frame-values-scatter` 8 ms: paging. The
    allocator's 1.2 GB of slack is free space inside its 63 blocks, none of them empty: an interior load frees the
    exterior's resources, and every block keeps a few survivors that can't move (43-55% of the blocks free in Dragonsreach
    after a flight in the lab). Releasing empty blocks frees nothing here. **Next (user decision):** put allocations that
    can't move in blocks of their own, let more kinds of resource move, and move read-only ones during play
    ([relocation-design.md](plans/relocation-design.md)).
-   **Native: an NPC invisible but pickable** (user report, not repeated on a current build). Idolaf in Whiterun: node
    `currentFade` 0 in `fades.json` for 21 actors, VRAM Budget unloading cells at 7.0 of 7.0 GB. Cause unconfirmed.
    **Next:** a repeat on a current build, with a capture next to the actor.
-   **Native Vulkan: menu elements or text missing, or drawn as white boxes** (user report, no evidence yet). Not seen in
    the lab (RTX 5080). A capture traces the menu (`ui/` in the zip: every UI draw, the textures it names and what each
    resolved to, upload state, permutation and blend, segment refusals, PNG dumps of the glyph caches). A device without
    `VK_KHR_maintenance5` stores the A8 glyph caches as R8 with a swizzle (`summary.txt` format support;
    `native_stored_format` in `textures.csv`); forced on in the lab, it draws correctly. **Next:** a capture from the user
    taken with the menu on screen (steps in `dclf-test-build.md`), read with the `ui/README.txt` checklist.
-   **Native D3D12 reports about 1 GB more non-local memory than native Vulkan after a flight** (1.85 against 0.85 GB at
    held-15 on `flight-mem-quick`). It is live command memory (about 1,450 live lists, about 0.7 MB a recording), which
    D3D12 counts as non-local and Vulkan does not: D3D12's working set and private bytes are below Vulkan's there. About
    375-400 D3D12 allocators are live (an AMD card removes the device near 2048). **Next:** kept shards hold only about 4
    lists each (kept groups split across shards), and idle allocators are not retired.
-   **Every engine mesh buffer takes its own buffer view ref pair.** In graph mode each static engine vertex or index
    buffer is its own ORG buffer (`EnginePorts/Buffers/EngineBuffers.cpp`), and its pair lives as long as the game keeps the
    buffer. Pairs take slots from ORG's 1,000,000-slot heap like any other descriptor, so descriptor use grows with the
    number of loaded meshes, two slots per buffer. BasicRenderer avoids this by suballocating geometry from a few large
    buffers (`PagePool`). **Next:** suballocate static engine geometry from a few large ORG arena buffers, so a mesh's ref
    is the arena's slot plus an offset (`BufferRef` already carries the offset). This needs guest D3D11 buffers over a
    sub-range of an arena (our DXVK fork's `WrapBuffer`), range frees when the game releases a buffer, and a defragmenter
    rule for arenas. It loses per-mesh bounds (an overrun reads the next mesh, not a null view) and the pair-level fault
    attribution.
-   **A cold loading screen can lose its frame schedule.** With a cold shader store and a load that outlasts the intro
    movie, the UI stage's build after the targets are registered again is staged together with the post build, which
    compiles about 75 ImageSpace programs one by one through `GetNow` at the graph's build ("Setup did not queue it").
    That took 40 s once, and a frame of the loading screen had a kMAIN clear with no place in the schedule. Warm stores do
    not show it. **Next:** queue the programs at Setup and compile them in parallel.
-   **The first launch compiles for a long time before it can show the loading screen.** With an empty shader store, every
    program the loading screen needs is compiled on the player's machine: the ImageSpace, interface and post-processing
    programs, and the features' compute programs. None of these depend on the player's load order, only on the settings.
    **Next:** compile them when the package is built and ship the compiled SPIR-V and DXIL, so a first launch compiles only
    the variants that a load order or a changed setting really needs.
    -   The store finds an artifact by the contents of its source files, not by machine or file time, so artifacts built with
        the package's own shaders stay valid once installed. `Data/ShaderCacheORG/pack` already ships read-only manifests and
        the store never writes there: it would need to look a program up in a shipped, read-only pack before it compiles.
    -   Decide which settings the shipped set covers (the defaults, both backends, HDR on and off), and have the package
        build fail when a program the loading screen uses is missing from it.
    -   The driver still builds its own pipelines from the shipped code on a first launch. Measure what that leaves.
-   **The loading screen's model is darker than in its reference pictures.** `menu-loading` in native Vulkan fails on it
    (mean lightness 79 to 81, reference 103), and guest draws the same darker model, just inside its limit. The references
    are from 2026-12-01 and show a bright, clipped model, so either the picture got darker by mistake or they are out of
    date. **Next:** compare with a loading screen in plain D3D11 (`menu-loading` waits for a held frame, which only graph
    mode has), then fix the light or accept new references.
-   **Intermittent crash in DCLF's material capture during a load (guest).** Once in three `guest+resize` runs, at the
    loading screen: the render thread executed `0x1ffff`, with `MaterialPort.cpp` (`Capture(*a_material, ...)`) under
    `SceneCapture.cpp` on the scanned stack. A guess, not proven: a material whose reference count is still above zero
    while it is being destroyed (its vtable already gone). **Next:** check the material's lifetime against the capture in
    `SceneCapture`, and catch it with a hang/crash dump.
-   **Native Vulkan: Physical Lens's ghosts and starburst lose the device on the RX 6600.** Seen in
    `cs.pp.physical-lens.request-plans` with frame generation off (`native-vulkan+fg-fx`). The lens image mapping and
    Camera FX are fine. **Next:** reproduce with `DXVK_DEBUG=hang`. AMD's crash capture can't be used (see "AMD's crash
    capture" under "Crashes and hangs").
-   **Guest's open water is about 4 brighter than D3D11 and native, with or without SSR** (`river-match`, Dynamic
    Cubemaps' SSR off: guest 129.1-129.7, native Vulkan 124.7-126.2, D3D11 126.1). **Narrowed to Skylighting's probe
    field:** with its minimum visibilities at 1, guest and native match. The water draw's inputs, its pre-exposure,
    ISWaterBlend, the post-water composite, the post chain and Skylighting's constants match too. The gap sits where the
    water reflects the mill: guest's Skylighting specular visibility there is higher, so the reflection takes more of the
    sky cube. **Next:** compare the sky-direction occlusion map (not the zenith capture) and the probe SH at the mill,
    guest against native. With upscaling off guest water still has about 8% more fine detail.
-   **Frame placement: an epoch's first use of a placed texture can mix one to four submissions.** When an epoch starts to use a
    texture that the layout in use places for other epochs, the texture leaves its place at once, while the others still run
    (`moves '...' out of frame placement`, and "Frame placement check" with `org.frame_placement_log`). Layouts keep uses that an
    epoch had before, so this takes a use not seen earlier in the session, for example a feature turned on for the first time.
    **Next:** find the new use when the graph is built and hold its attach for the layout that knows it.
-   **A new plain transient that two epochs use loses its contents for one frame**, with or without frame placement. The first
    epoch's graph places it, and the second one's first plan gives it memory of its own (ORG test `staged`, the `relay` buffer).
    **Next:** know at the build that another epoch uses it.
-   **`native-vulkan+placement-resize` fails with "declared view mismatch: cs.dclf.z.texture-transforms reads 'frame value pool 2'"**,
    with frame placement on and off.
-   **Subsurface Scattering has no face rect on the graph: its passes run over the whole render area.** Upstream #3276
    runs the SSS passes only over a padded screen rect around the faces drawn this frame. D3D11 builds the rect in the
    `BSLightingShader_SetupSkin` hook: each facegen pass adds its geometry's world bound to
    `SubsurfaceScattering::skinBounds`, and `GetDispatchRect` projects the spheres, padded by the blur reach, to the
    screen. Native and DCLF draw skin indirectly, so `SetupSkin` never fires for those faces. DCLF's colour commit only
    marks the frame `skinBounds.fullScreen`, and the ORG port (`ORGSubsurfaceScattering`) dispatches the whole area in
    every graph mode, guest included. The image is the same as D3D11's; only the saving is missing. **Next:** DCLF
    publishes the world bounds of the facegen objects it drew this frame, from its node records, as a per-frame output.
    The ORG commit projects them with the snapshot's frame camera (`Snapshot::FrameCamera`, not `frameBufferCached`), with
    the same padding, and dispatches that rect with its origin in `PerFrameSSS.DispatchOrigin`. Worth doing only if SSS
    shows up in native GPU timings.
-   **Linear Lighting's common defines are not in the defines revision.** A Shader Defines change reloads the graph
    programs that name a changed define, but a change of Linear Lighting's common defines does not move the revision.
    **Next:** add them to `GetDefinesRevision`, or show that every path that changes them already reloads.
-   **Light Limit Fix's lights visualisation draws darker on the graph than in D3D11** (`llf-vis-defines`). **Next:**
    compare one shot's light tiles guest against D3D11.
-   **A cold refraction toggle waits for Lighting pipelines it never draws.** A reference's parts switch to refraction
    together, but a cold toggle still waits for the keys' Lighting pipelines. **Next:** stop requiring them for a
    refraction key (test with `CS_DCLF_COLD_REFRACTION_MS`).
-   **A shader effect's glow shows late the first time a key is used.** A particle shader geometry joins once its pipeline
    is built. A depth-tested key not in the pipeline manifest yet was built on demand, about 0.85 s after the effect
    started (`membranes`, native-vulkan). Guest draws nothing for it meanwhile: the engine's pass is withheld from the
    join on. **Next:** check the key is in the manifest after one run, so the second run joins at once.
-   **New objects wait 5-15 frames for a frame to adopt them right after a load's hold.** Seen as the player's head parts
    after the first load: about 20 game steps after the world's first frame a mod's `Actor::DoReset3D` (AE 40255, through
    SKSE's Scaleform functions) makes a new `BSFaceGenNiNode`. The attach reaches DCLF's event scene and the coordinator's
    claims in the same step, but the frame adopts the publication that holds them 5-15 steps later: in the first ~40 steps
    after the release ORG's frame versions change about 9 times (Skylighting volumes, SSGI targets, the Post Processing
    chain, DCLF's buffers growing back), each makes DCLF's epochs record again on ORG's host, and the snapshot builder
    waits 60-250 ms for each set ("lease behind"). Guest drops the new head's engine draws in that window (180-310). The
    particles (`pFireballCore05`, `smoke08`) are not traced yet. **Next (user decision):** let features switch in under
    the hold, or make DCLF's recordings depend only on the versions each epoch reads. Waiting in the hold for the player's
    3D is not a fix: the reset's timing belongs to the mod.
-   **Objects still late after a load** (`CS_DCLF_STATS`, `[DCLF] admission latency` and `the slowest`). One untracked
    `Land` object stayed undrawn about 267 frames in the river route, and on native D3D12 the first shadow techniques'
    Utility stages came back from the disk cache after about 3 s. **Next:** re-measure both on the river route.
-   **Shading rows have no owner generation.** A reused object slot keeps the previous owner's shading row when the new
    owner's shading read misses or the object is out of the world. **Next:** decide what a new owner shows on a missed
    read (zeroing `BindlessShading` changes alpha and fade), then add a per-row generation.
-   **Native's no-sky reflection faces draw their LOD at full light.** D3D11's mode 0x19 faces draw it much darker (down
    face 0.09 against 0.96 with the sky); the cause in `FUN_1414b2b90`'s group renderer path was not found. Silhouette
    faces (mode 0x1B, off by default) are still not drawn in native.
-   **Membranes are not complete in graph modes.** A membrane that is lit, uses projected UVs or has a block-out
    texture is refused and logged once (`MenuScenesNative.cpp`).
-   **After a window drag, the post schedule lacks `cs.upscaling` for tens of frames** (native). Those frames take the
    engine's upsample instead of the SDK upscaler. **Next:** find why the post build without it is taken first.
-   **Short scripted moves slide in native instead of popping.** Presentation interpolation blends a `SetPosition` or
    `MoveTo` of less than 1024 units over one period, since nothing marks it as a jump. **Next:** a discontinuity flag
    from SceneWriterFramework for these writers.

## Lighting and light coverage

-   **A focus mark can shadow pixels its actor does not cover.** The marks (`AddFocusMarkViews`, `Sites.cpp`) skip the main
    view's cull and pass anywhere in front of the main depth, so a member the main view leaves out still sets the stencil, and
    the sun mask shows the actor's outline as a shadow on whatever lies behind it. It takes a skin far from its row's bound:
    a palette that breaks its presentation blend (a bone turning more than 75 degrees between two samples) while the actor
    moves fast. No run has shown it. **Next:** mark only where the main depth holds the member's own surface.
-   **Statics have no room for 1-3 frames after an interior load.** DCLF
    copies Light Limit Fix's room map at EarlyPrepass, before Light Limit Fix rebuilds it in Prepass, so a room that gains
    a light reaches DCLF's draws one to three frames late. With room -1 a portal-strict light is not gated, so it can
    light those objects through walls for those frames: 400-3,000 draws after a load into Dragonsreach or Bleak Falls Barrow. **Next:** resolve the room on the GPU in the frame. The record
    would hold a stable slot per room or portal node, given at the join and freed when the node leaves the scene, and a
    small per-frame table, filled after Light Limit Fix's Prepass, would map slots to its indices. The shaders'
    `RoomIndexOf()` then reads through the table. Several hundred lines across core, three graph
    modes and five shader families, since no table is written that late in the frame today.
-   **A shadow caster DCLF refuses casts no shadow.** In Dragonsreach no caster was refused in normal play. **Next:** find which
    shapes are refused in users' load orders (the log's `'...' under '...' is not drawn: <reason>; nor is its shadow` lines and `skin
    shape left to the engine`), and fix each reason.
-   **Placed lights that cast shadows do not light the first-person arms** in guest and native. A draw takes such a light only
    through its shadow mask, which the cull makes from the frame's shadow volumes, and first person's cull view
    (`ViewSetCullView`, and the view latch's `localShadowOffset` on the GPU) has none. In HelgenKeep01's fire room the
    fire's light rims the arms in D3D11 only, likely for this reason (the light itself was not checked). Lights without
    shadows reach them. **Next:** give first person's view the main
    colour view's volumes. They are laid out for the colour commit and first person's list is culled at the depth commit, so
    check that they are final by then.
-   **Some glacier ice near Winterhold has another colour in native.** At Tamriel 112000,128000 it is blue-violet in System
    D3D11 and teal in native Vulkan. Guest and native D3D12 were not looked at. **Next:** capture one ice shape in both and
    compare its technique, textures and ambient light.
-   **World map rivers are dark in native after snow.** When the map is opened after snow, System D3D11 draws the rivers blue
    and native Vulkan draws them dark. In clear weather both draw them dark. **Next:** open the map in snow and compare the
    water's colours and reflection inputs in the two modes.
-   **The sky never knows the camera's room in guest and native.** `Sky::Update` (AE `0x14040ab40`, SE id 25682) asks
    `0x140649ee0` (AE id 36616) for the room the camera stands in, to light the place with that room's lighting template. The
    answer comes from the engine's portal walk, which the graph modes skip, so it stays null and a room with its own
    template is lit with the cell's values. Shown in HelgenKeep01: `Sky`'s current room follows the camera in D3D11 and is
    always null in native. Its rooms there gave the same ambient light in both, so no picture that differs is known yet.
    **Next:** find one in a cell whose rooms' templates differ from the cell's (Bleak Falls Barrow, Honningbrew Meadery's
    lower level), then answer that one call with the camera's room from DCLF's own portal walk (`PortalViews`).
-   **Hair under an armour spell's shell is darker in native.** With Ebonyflesh on the player in third person, D3D11 shows part
    of the blond hair through the shell, and native Vulkan draws all of it dark. Seen in the `membranes-fp` config's
    `third-flesh` shot. **Next:** compare the hair's membrane pass in both modes: its alpha test, its blend and the order
    against the hair's own blended draw.
-   **Land loses some sheen toward the sun with the terrain virtual texture on.** Looking toward the sun, land drawn from the
    pages is darker than land drawn without them, by about 8, 10 and 14 of 255 in red, green and blue. D3D11 and both native
    modes lose the same, and so does upstream, whose look the pages match on purpose. The setting (Extended Materials) is off
    by default. The cause is not known. **Next:** compare the specular power and gloss a page stores (`TerrainVTBakePS` in
    `Lighting.hlsl`: block-compressed (BC3), with the power scaled down for the variation of the normals under a texel) with the values the
    direct land draw uses for the same pixel.

## Crashes and hangs

Graph-mode crashes are under "Graph-mode port gaps" above. The ones below are picked up on a repeat.

-   **Native, RX 9070 XT: the startup presentation replacement cannot make its swap chain** (user report, AE 1.7.104).
    Vulkan result 13, D3D12 result 16 (`AccessDenied`) after Streamline's "native swap chain still has refcount 3": the
    old swap chain still holds the window. The lab replaces it fine on NVIDIA. **Next:** read a tester's
    log from that card: BasicRHI logs the references left at the release (D3D12) and the raw `HRESULT`/`VkResult` with
    the window, size, format and flags of a swap chain it could not make.
-   **Guest/d3d11: Landscape Seams Fix releases dropped land geometry at Present, beside the frame's jobs.** A last
    release runs engine destructors there, which native's retire queue keeps on the main tick. Not seen to fail. **Next:**
    on a crash in land geometry or the cell lists in guest, move the release (`State::WriteCsEngineState`) to the main
    tick.
-   **RX 6600: native Vulkan device loss at the world's first frame after a mixed cold precompile, a read at
    0x10000b000.** The address is the descriptor-buffer range's bottom + 1408 x 32: a zero set-0 offset. The CPU-side
    unbound-heaps check never fired. Pipeline binaries were then still shared between the native and guest devices, which
    may have been the cause. **Next:** on a repeat, run with `org.unbound_heaps_check=1`.
-   **Native Vulkan device loss at the first world frame: a GPU write to a page no live buffer holds.** Once.
    `VK_EXT_device_fault` reported an invalid write between two live owned buffers, and no descriptor heap holds the
    address. Last checkpoints: `command list end` and `copy Engine::kPLAYER_FACEGEN_TINT to Native::Texture2D`. **Next:**
    on a repeat, check the facegen tint copy's destination extent and lifetime. The fault report names the placed image or
    gap and any recently destroyed image.
-   **Native Vulkan: frames after an upscaler switch still show the scene zoomed by the upscale ratio, or the render-size
    image top-left with grey around (RX 7800 XT, 3440x1440).** 120 frames after the switch, 3 or 4 of 4 shots per run
    (FSR on, FSR to TAA), on the unchanged base too; 300 frames after, the picture is right. It reads like the menu-close
    zoomed frame and the size-change frames, held for longer. **To repeat it:** a river config with `upscale` steps and
    shots 120 frames after each.
-   **The device is lost under heavy texture moves, in the first load (RX 7800 XT, native Vulkan and guest). Set aside.**
    3 of 61 runs with 64 forced texture moves a frame, 0.4 to 0.5 s after the world first showed behind the
    loading screen. None of 24 runs with normal moves or none, which is too few to clear normal play.
    - Windows logged event 141 (a GPU engine stopped answering) within seconds of each loss, so the stuck work dates from the
      loading screen. The graphics queue still seemed to finish frames, which points at the copy or compute queue. That is
      inferred: the crash markers were off in all three runs (`dxvk.debug = ""`), so nothing named the work.
    - Validation with the same load and the synchronization checks was clean.
    - **To repeat it:** a build that forces 64 texture moves a frame (cs-test has no switch for it), `game.uncapped=true` and `run.exclusive=true` that exits 400
      frames after `world-ready`, about 40 s a run. Keep `dxvk.debug = "hang"` on. About 60 runs are needed to be 95 % sure of
      a loss. Each loss resets the GPU, so ask whoever uses the PC first.
    - **Next:** start with native Vulkan, where every command list is ours. If the markers show every list idle, BasicRHI's Vulkan
      backend needs a record of its last submissions for each queue, as its D3D12 backend has (`BASICRHI_DX12_SUBMIT_LOG`), and
      more than its 1,024 marker slots, which later lists reuse.
-   **AMD's crash capture (the menu's "Crash dump (RGD)") doesn't work with the game on Vulkan. Set aside.** RX 7800 XT, driver
    32.0.32029.2010, RadeonDeveloperPanelCLI 3.5.1. Other cards and drivers weren't tried. No capture was ever written.
    - With an integrated AMD GPU's Vulkan driver installed too, the game froze in `vkCreateDevice`. With only the card's driver
      visible (`VK_DRIVER_FILES`) it got past that.
    - Then the driver crashed under `vkCreateGraphicsPipelines`, 3 of 3 runs. A 100-line Vulkan program with one pipeline crashed
      at the same address, so the fault isn't ours. The profile and memory modes passed with that program.
    - The PC itself bugchecked (0x3B, in `amdfendr.sys`, AMD Crash Defender) as the tool was started again after about 30
      sessions, nearly all ended by killing it. That the tool caused it is likely by timing, not proven.
    - The menu still offers the mode. **Next:** only with a newer driver or tool, and not on a PC somebody needs. Try the small
      program first. Until then use the crash markers (`DXVK_DEBUG=hang`).
-   **NVIDIA: a thread spins in `vkResetCommandBuffer` while every queue's progress is complete.** Twice (`menu-scenes`,
    `land-cocs`), both times in the first frame after another thread took the rendering over. No ordering fault was found
    on CS's side. **Next:** on a repeat, find the hang report's "has been in vkResetCommandBuffer" line. If the submission
    that list last ran in is complete with every wait reached, the driver's tracker is stuck: report it to NVIDIA with the
    dump. If a wait says "NO SIGNAL SUBMITTED", a producer of ours never signalled.
-   **Access violations at exit.** Twice, while the game closed, on worker threads in engine code. It looked like a
    shutdown race; not verified. **Next:** on a repeat, check whether a CS or DCLF thread still ran while the engine tore
    down.
-   **Freeze after a loading screen: engine jobs deadlock on the queued level checks lock.** Once, a user's report: native
    Vulkan, RX 9070, AE 1.6.1170, build `2e72124b1`, a long mod list. It froze 4 s after a loading screen ended, with both
    Vulkan queues idle.
    - Host worker 0 holds `ActivateRef`'s lock (AE 19796, lock 401080) and waits in `MoveRefToNewSpace` for the level checks lock
      (AE 41343, lock 404440). Workers 1 and 2 wait for `ActivateRef`'s lock. Worker 4 waits for the level checks lock under
      `WarpToRecord`. The main thread waits for these jobs in the frame-job wait.
    - No thread's stack is in a function that takes the level checks lock, except the two that wait for it. So it was probably left
      locked, perhaps long before: its owner can take it again without noticing. Who did is unknown. The engine's paths that were
      read all release it, CS doesn't name it, and no access violation was logged in the 71 minutes before.
    - SLID's and Baked Goods' hooks are on the waiting stacks and seem only to pass the call on. `cetweaks` patches the engine
      too. None was tested.
    - The picture froze as well: the submission thread waits for a late recording whose inputs never came (`JoinLateRecording`,
      `WaitReady`). Probably the scene's culls wait for the frame values' job, and that for a sampling job that starts at a point
      of the engine's update. That is read from the code, not shown by the dump.
    - **Next:** on a repeat, read the `[HANG] engine lock` lines for the owner and find its stack. Ask for a run without `cetweaks`,
      then without Baked Goods. Separately, find which input the late recording waits for, so that a stuck game side doesn't stop
      the render thread.
-   **FSR-FG hung once at startup** in 7 runs, with a forced focus change in the same second as the swap chain recreate;
    not in 31 `fgboot` runs since. **Next:** on a repeat, keep the hang dump's stacks.

These have no DCLF or Community Shaders frame on the stack. They are recorded so that a repeat is recognised, and are not
chased unless one recurs with a DCLF or CS frame on the stack:

-   **Navmesh path build access violation, `SkyrimSE+0x119A670` (AE 90350 +0x20)**, on a pathing thread. Four times, the
    last with `CS_HAVOK_SPLIT=async` (8 later async runs were clean). **Next:** on a repeat with the split off and a dump,
    read what the path build dereferences.
-   **Main thread and background loader deadlock on engine locks during a flight.** Once: the main thread in
    `ProcessQueuedLevelChecks` (Main::Update +0x7BE, AE 41294) held the queued level checks lock and spun on the player's
    cell lock (AE 19032), while `BackgroundProcessThread` spun on that level checks lock (AE 41343). **Next:** on a
    repeat, check whether the loader holds the player's cell lock there without CS too.
-   **Guest can hang in the driver at a swap chain rebuild.** Once, at the main menu, with 2 CPUs and other games running: DXVK's
    `vkDestroySwapchainKHR` sat in the NVIDIA driver's allocation destroy (`NtGdiDdDDIDestroyAllocation2`), while the data-loaded
    thread's `vkAllocateDeviceMemory` waited on the driver's lock. RTSS's layer was on the stack but only passes the call on. It
    holds its mutex meanwhile, so other Vulkan programs with the layer wait for this one: a game that starts then leaves the
    layer out (`Util::VulkanLayers`), one that already runs waits at its next swap chain. **Next:** on a repeat, take all stacks.
-   **Native exits silently at a load start.** Once with 2 CPUs, with no crash log, after the startup loading screen,
    while the run still loaded RTSS's layer; not in three repeats without it. A native D3D12 flight vanished the same way
    once. **Next:** a repeat with the layers left out is a defect of its own.
    - Again without those layers, native Vulkan on an RX 7800 XT: gone 2 s into the cell flight, 174 frames after
      world-ready, while a second game ran beside it. No error line, no crash log, no Windows event (Windows logs none for
      this game). Cause unknown. 21 repeats of that start under a debugger flew on. Four other starts ended while loading with
      exit code 0x80000003, which may be the debugger's own breakpoints. **Next:** let cs-test log the game's exit code.
    - And on an RTX 5080, native Vulkan with those layers off, at the loading screen of a flight segment, 178 frames in.
-   **Constant geometry moves fill video memory during a long loading screen.** Only when every object moves each frame (a stress build). With D3D12
    validation on, the loading screen waits about 50 s for pipelines, and the places meshes left aren't let go meanwhile: 496
    pages (7.9 GB) for 116 MB of meshes, still so 18 s after world-ready. Without validation the pool stays at 13 to 17 pages.
    **Next:** find who holds the old places while the world isn't drawn, and why they went late afterwards.
-   **`DclfObjectRecordsTests` doesn't compile.** `ObjectRecordsTests.cpp` uses `ObjectRecord::previousTransform`, which is gone,
    and `ObjectRecords.h` needs `RE::NiPoint3` through `BillboardRow.h`. The other 17 CPU tests build and pass.

-   **The NVIDIA driver crashes in `vkCreateGraphicsPipelines` under GPU-assisted validation, and the crash looks like a hang.
    Deferred: needs an NVIDIA card**
    (once, RTX 5080, run `1211-172638-cpuperf-fix-gpuav-start-cp-gpuav2`, which keeps the dump). Not retested on NVIDIA.
    - Setup: native Vulkan, `org.device_generated=false`, precompile off, layer 1.4.357 with GPU-AV only. About 9000 frames
      into the world, a DCLF on-demand Lighting build on a task worker read address 0x8 in nvoglv64.
    - Pipeline: key `vs 00000002 ps 06000001 flags 1CE0B101 runtime 06000202 00406200`, Lighting pass 06406202 (hair), vertex
      layout 0005B00070650400, 8 colour attachments.
    - **From the dump:** BasicRHI was building it from module identifiers (`VK_EXT_shader_module_identifier`): two stages with no
      module, an 8-byte identifier each, and `FAIL_ON_PIPELINE_COMPILE_REQUIRED`. No field of that create info looks invalid.
      The layer did not pass it on: it passed its own modified copy, with one stage marked as instrumented.
    - **The same pipeline from SPIR-V is valid on AMD:** core and stateless validation on, GPU-AV off, RX 7800 XT. The same
      key was built on demand, among 424 on-demand builds, with no
      pipeline or shader module message. This does not check the identifier form that crashed.
    - **Likely cause, not proven:** the layer put its instrumented module beside that stage's identifier, which the spec forbids,
      and the driver followed it. The modified stage array is not in the dump.
    - **Change:** BasicRHI skips the module identifier and pipeline binary stores when the validation layer is on, so the layer
      always gets SPIR-V. This also closes a gap: that run made 2743 pipelines from identifiers, and the layer saw none of their
      shaders, so earlier clean GPU-AV results on NVIDIA don't cover them.
    - CrashLogger's handler then blocked in msdia on the heap lock while symbolizing. The process froze and the render thread
      spun in `Direct::detail::Await` for a culled batch, so the watchdog reported a hang after 150 s.
    - **On an RX 7800 XT** GPU-AV runs finish with the change. That says nothing about the NVIDIA
      driver. They don't finish every time: see the next entry.
    - **When an NVIDIA card is in** (check the adapter in the run's log), run the lab config `gpuav-start`, which repeats the
      crashed run's setup for 12000 frames at the start location:
      1. On a build from before the BasicRHI change, with a warm shader cache (the module identifiers are
         stored in it). It should crash.
      2. On the current build. It should not.
      3. If the first run crashes, the create info above and the layer's copy in the dump are the facts for a layer report.

-   **GPU-assisted validation stops some runs on an RX 7800 XT** (layer 1.4.357). Two of four runs passed; the other
    two, both at the start location with relocation stress, each ended differently. No message pointed at DCLF or BasicRHI. Not chased.
    - One crashed in the loading screen: amdvlk64 read address 0x10
      under the layer's own queue thread (`gpuav::QueueSubState::Retire` -> `WaitForFences`).
    - One hung: the render thread waited in `Direct::detail::Await` for
      a culled batch for 150 s while the layer's queue threads were idle.
    - **Next:** only if GPU-AV is needed again. For the hang, find the cull job `Await` waits for in the dump.
-   **A movie played in the world is fatal in the native modes.** Its ticks come on the game thread, which does not own rendering
    there, so its draw has no path (`BinkHooks.cpp`, "it plays on thread ..., which does not own rendering"). The intro movie
    is fine. `native-vulkan+bink` and `native-d3d12+bink` fail on it 60 frames after the world is ready. Release builds log it
    and go on, without the movie. **Next:** hand the decoded frames to the render thread through the frame ticket.

## Parity checks and tooling

-   **No lab config makes a scene mirror miss fatal.** `CS_DCLF_MIRROR_STRICT` is set by hand (`--set
    dclf.mirror_strict=true`, `engine-mirror.md`). A normal run only counts and logs misses. **Next:** set it in the lab's
    base config once a run of each mode is clean with it.
-   **Native: small one-render changes left on a flight** (FlickerScope, `flickerscope-cellfly`, segments 2 and 6). Most
    hold-1 events are branches passing near the camera. Not attributed: dark streaks on a river's rapids for one render
    (segment 2, eye x 95500 to 97900, the same places in every run). **Next:** replay both segments on an RTX 5080, where
    a rock without its snow was first seen: the fixes for the large shadow and snow flickers (tree sway read only from
    tree forms, root rows uploaded before the shadows, reused palette blocks restarted) were confirmed on an RX 7800 XT
    only. The tree sway flicker depended on the heap's contents, so compare runs of the same lab slot.
-   **Native: a distant sunlit area dark for one render** (far roofs and treetops near Whiterun). Two old builds showed it; 16
    loads on six later runs of the same places did not. In those captures, shadowed pixels below a world height become lit
    and nothing above it gets sun, with a ramp of about 20 units; it held for 144 frames, then changed with every render. The
    affected set follows the receiver's shape and pipeline, and no dumped engine target matches it. Ruled out: a missing or
    false caster, a swapped cascade bias or cascade, objects missing from the mask's depth, a race with the depth draws, the
    mask's frame placement, the skylighting volume. A fix since then (the first cascade face keeps its clear) may have ended
    it. **Next:** on a repeat, turn on `dclf:shadow-map-watch=1` with `CS_DCLF_SHADOW_TRACE=1`, burst `kSHADOW_MASK`, and
    name the caster slots with `dclf:slot-table=<name>`.
-   **Native: tree trunks near the camera lose the sun for one render** on a flight (`flickerscope-cellfly`, segments 7, 8 and 11).
    Seen at eb5f949941, and not among the worst events of later builds. **Next:** none until a run shows it again.
-   **FlickerScope** (`src/FlickerScope/`, steps `flicker-scope`/`flicker-scope-stop`, `cstest.flickerscope`). Injector
    recall: static scene 0.968 (0 false events), camera sweep 0.935, cellfly flight 0.834. The flight misses its blip
    target: 35 of 96 8x8-pixel blips are found, 37 never pass the GPU threshold at analysis scale 0.5, and the CPU gates
    can't recover them without doubling the events. Thin branches passing near the camera in a flight are about a quarter
    of its events (physical, not defects); events held by geometry within 600 units of the eye carry `near_hold` (47 of
    the cellfly-inject flight's 597 false events, none of its found injections); wind-blown leaves give about 11 false
    events a minute in the flicker scenes. Run-to-run, about half the flight's events repeat at the same eye (494 of about
    1080), as streaming timing varies. `burst`, `flicker-watch`, `flicker.py` and `revisit.py` are kept until
    FlickerScope's false events on a flight are lower (moving objects in fights are out of scope).
-   **DoF focus differs by path (unchecked).** D3D11 tracks focus with `TexPreviousFocus`; the graph uses `OrgResetFocus`
    and `RWFocus` (dof.cs.hlsl 198-209 and 404-407; DoF.cpp:829 against ORGDoF.cpp:384). It may show as a focus difference
    against the reference. Not measured.
-   **Re-baseline the parity suite.** The recorded parity flags came from runs before the simulation publication and the
    event-driven scene. Flags still in the code with old, unattributed reports: set parity's `<- SET PARITY` (below),
    extras parity `<- DIFFER` on terrain and object LOD in the first windows after a load or `coc` (component 7 or 11,
    largest difference 262144), mirror parity's small misses (`node current fade`, `node hidden`, late fields under the
    lane), `<- FADE` and `<- NO CASCADES`. **Next:** run `dclf-parity` in guest and native on the current build, and file what
    still fires as its own entry.
-   **Set parity: freed object slots stamped drawn by the GPU (`<- SET PARITY`).** About half of the moving runs showed
    "drawn outside the set" for one or two windows while cells streamed: slots with no geometry in the snapshot's tables,
    in pairs. BuildDraws writes a visibility word only from an input's `objectIndex`, so the GPU's input list named slots
    the CPU's builds did not, and the word did not come from the installed publication's inputs as copied. If real, it
    draws freed objects' records for those frames. **Next:** see whether it still fires after the re-baseline.
-   **Set parity counts no draws at all in native Vulkan (`<- SET PARITY`).** With `dclf.parity=true` every window says the
    whole set is "drawn by nobody" (about 8,000 objects a frame) with "0 depth draws, 0 colour draws", while the picture is
    right. The check, not the drawing, looks broken. Seen on one build on an RX 7800 XT, cause not looked for. **Next:**
    see whether anything still writes the visibility words the check reads back in this mode.
-   **Loaded terrain blocks drawn with another technique than the engine's.** `Block (x, 0)` draws with DCLF's MTLandLODBlend (19) where
    the engine's pass was MTLand (8), about 900 draws a window when both drew the frame. A real difference, not chased.
-   **Native D3D12 reports writes in flight on two queues, and `core-validation` still passes.** One run logs 1,000 to 8,000
    of message id 1047: "still referenced by write GPU operations in-flight on another Command Queue", for
    `CS described buffer`, `BasicRHI packed buffers` and `BasicRHI crash markers`, between the graphics and compute queues.
    Several resources share each of the first two, so writes to separate ranges would also be reported. **Next:** find the
    ranges both queues write. Then either fix the overlap or filter the message for those buffers alone, and make the config
    fail on the rest.
-   **Some writers of shown dismember partitions have no hook** (read in the engine's code, not seen in a run). AE id 37641,
    `0x1403835a0`, `0x140384ed0` and `0x1403d2600` store the visibility inline when a limb is cut off or restored, so the
    scene mirror can keep the old one. **Next:** cut off a limb under `CS_DCLF_PARITY`, and hook what the check reports.
-   **`tools/cs-test/stall.py` fails on current runs.** It reads newer float columns of `stall-renders.csv` as integers.
-   **`<- UNPINNED FADE NODE` fires for requests still in flight at the report.** It should fire only for a request left
    unanswered across reports.
-   **Material rows: one packing per material slot, and no byte readback.** `MainRows::materials[m]` is one row per material
    slot. When two resident pipelines read `PerMaterial` variables at different offsets, the one the row was packed for keeps it
    (`MainBuild::RowHolder`); the other's draws are left out with a "material slot ... is packed for a pipeline that reads its
    constants at other offsets" warning. If a run shows that warning, key rows per (material, packing). Nothing reads back a
    backing's material rows (or the texture transforms' `animated-material-rows` copy) to compare with the kept rows, which would
    catch a part the four-part journal (`kMaterialRowParts`) failed to send. **Next:** a readback check under `CS_DCLF_PARITY`.

## Outside DCLF and waiting on others

-   **SE 1.5.97: legacy FullScreenBlur adapters are not installed.** Every SE 1.5.97 run logs "Legacy FullScreenBlur
    stage-count opcode contexts do not match the verified 1.5.97/1.6.1170 sequences", with or without DCLF. **Next:**
    compare the opcode contexts against the SE executable (`ShaderTools/LegacyGraphicsCompatibility.cpp`).
-   **Physical Sky washes the scene out without Linear Lighting.** With Post Processing in Vanilla mode, Physical Sky's
    linear-calibrated output lands in the gamma buffer unscaled: a bright cream haze. Same in upstream (2.0.0-rc.1). A
    candidate fix that turns Physical Sky off without Linear Lighting is on `fix/physsky-washout` (`2e0fdec49`), not
    merged. **Waiting** on the feature author on whether the combination is meant to work.
-   **AMD validation items** (Radeon integrated GPU, `amdval.env`). FidelityFX writes `rw_luma_history` with an Rgba8
    storage format over an R16G16B16A16 view, inside the pinned `amd_fidelityfx_vk.dll` (check a newer runtime). And
    `kMAIN` was sampled in COLOR_ATTACHMENT_OPTIMAL for a few frames at the first graph build; resting layouts likely
    removed that window. **Next:** one `amdval.env` run to confirm.
-   **RX 6600 native Vulkan: the process's video memory (OS counter) rises 100-170 MB per window resize round** while CS's
    and ORG's allocations and the driver's own usage (VK_EXT_memory_budget) stay flat. Between the AMD driver and the
    kernel; command memory is part of it. **Next:** a Radeon Memory Visualizer trace across a few resizes (`resize-vram`
    config).
-   **BasicRHI's `frontCCW` under Vulkan.** `frontCCW` has D3D's meaning on both backends. SARP and BasicRenderer set it
    true for glTF content and have not been run under Vulkan since the mapping changed.
-   **DCLF's stage cache keeps every compiled stage for the process** (255 MB native Vulkan, 118 MB native D3D12 after
    `flight-mem-quick`), including precompiled stages no program uses yet; it is the only copy of each SPIR-V/DXIL stage.
    Dropping a stage's bytes once its programs are built and reading them back from the store would cost a store read on
    the pipeline lane per new key. **User decision pending.**
-   **DXVK holds memory in d3d11 that it could drop**: the shader cache's LUT and loaded shaders (310 MB), pipeline
    libraries (190 MB) and, with `DXVK_DEBUG=hang`, hang checkpoints (72 MB). In the DXVK fork. **User decision pending.**
-   **The NVIDIA Vulkan driver charges commit for device-local memory**: 32 MB write-combined private regions, almost
    never resident, 4.2 GB in d3d11 and 3.4 GB in native-vulkan. They count in private bytes (the memory baselines) but
    not in the working set. Not ours to free; the baselines should report working set beside private bytes. **User
    decision pending.**
-   **Blue fog comes and goes after entering an interior (likely base CS, cause unknown).** After `coc
    WhiterunDragonsreach` from Whiterun by day, the room looks right at first. Some seconds later a blue haze covers
    what is far away, while near objects stay clear, and after a while it is gone again for good. Seen in d3d11 (CS on,
    DCLF and the render graph off) and in native Vulkan, and in play before. When it comes differs from run to run. Not
    known: whether it is in the game without CS. The haze grows with distance, which points at the fog's colour or
    distances, perhaps the outdoor weather's, and not at colour grading alone. **Next:** the same steps without CS; if
    it is clean there, turn features off by halves (those that read the sky or the weather first), and log the fog
    constants and the sky's weather and transition each frame from the load on.
-   **LOD is drawn over large references that did load, in cells with a removed one.** Outside the loaded cells, the engine takes a
    large reference off its cell's list when the last plugin that changes it has no master flag. An engine bug in the removal leaves
    the list's count too high, so the cell never counts as loaded and its large reference LOD never hides
    ([LOD covers](./dclf-architecture.md#lod-covers-loaded-cells-over-lod), "Removed large references"). DCLF does the same on purpose
    (`HasUnresolvedLarge` in `Features/Lod/LodCovers.cpp`): the LOD can be the only thing that shows the removed object, and hiding it
    made Windhelm's palace disappear. Tree LOD and the loaded cells are not affected. **Shown by:** `native-vulkan+lod-pines` and
    `lodcoverage.py`'s "LOD over loaded large references": 297 cell seconds, 40 with the LOD hidden. For the palace, stand near
    `cow Tamriel 31 6` with `SR Exterior Cities.esp` and look north. **Next:** CS's LOD generator should put an object into the
    `-LargeRef` shapes only when the engine will load it as a large reference: it is on its cell's list and the last plugin that
    changes it has the master flag. Everything else goes into the normal shapes. It must mark its files, so that the cover ignores
    the zeroed entries for that LOD only; LOD from other tools keeps today's rule. Not tried: stopping the engine's removal, so the
    real object loads at a distance. Why the engine leaves these objects out is not known, and it would cost memory.

## Timing windows

DCLF fixes do not wait a number of frames or seconds; each wait ends on an event or an ordering. These are left.

-   **A load's hold releases after two settled frames in a row** (`kSettledFrames` in `SceneRenderer/Render/LoadHold.cpp`). A frame
    is settled when the load's publication is fresh, no object waits on a transient reason, the claims are the same as
    last frame's, and nothing else waits. The second frame is a debounce against claims that change once more. **Fix:**
    release on an event instead: the scene pump reports that the coordinator has no pending work (no queued events, no
    scheduled writes, no deltas) and that its newest publication and claims are installed. That needs a quiet-state signal
    from the pump (`Coordinator::ScenePump`, `DeltasPending`). Every load's release depends on it, so check it with the
    load-heavy configs (`native-vulkan+guestfault-cocs`, `guest+lane-tour`) and compare the hold lengths in the `load
    hold: ... settled` lines. The 5 s and 30 s stall limits in the same file stay: they are a watchdog that releases a
    stuck hold and logs what still waits, not a fix.
-   **Revision assembly waits on the frame's graph builds** (`AssembleRevision` in `SceneRenderer/Render/Revision/Assemble.cpp`).
    Two waits make the snapshot builder seal nothing until the render thread posts new inputs at its next build point:
    `producer.buildWanted`, when the requirement pass asked the frame for a graph build (`Requirements.cpp`), and
    `StaleInputBuild`, when the inputs name a build that a staging since replaced. While either holds, the frame keeps the
    previous revision, so new scene changes reach the drawn scene at least one frame later, and every DCLF epoch's
    revision lags at a restage. Both are counted in the `scene buffers: ... makes sealed no revision` report line. The
    second wait is also logged as `waits for new inputs`. **Fix:** assembly should not depend on the render thread. Two
    directions: record on the host's builds as the builder reads them (`GraphHost::BuildsOf`) instead of the posted
    `epochBuilds`, so a staging cannot leave the inputs stale; and have the builder ask for and receive the builds it
    needs without waiting for the frame's build point. Either must keep the invariant the waits protect: a revision is
    only sealed with recordings made on the builds it names, and those builds attach with it.
-   **Game-thread posts run at about 10 Hz in native while the lane tail overlaps** (`MainTick::AddIdle`,
    `kIdleStarvedMs`). `GameThread::Post` runs in the idle callbacks, which a tick skips while the simulation lane's tail
    runs beside it and forces after 100 ms. In motion every pass steps the lane, so posted work lands every ~100 ms. The
    CS Editor's and light editor's posts (moving a light or reference, the free camera's speed) do too, so a dragged light
    updates in steps. **Fix:** let a post that only writes its own state run at the next tick's front (`AddFront`-like)
    when it touches nothing the tail reads, or end the tail early when a post is queued. **Check:** drag a light in the
    light editor in native while moving.

## Accepted differences

These differences from the engine are known, measured and left as they are. Each entry names what would remove it.

### Checked and not a defect

-   **Animated references' live bounds in native's S7** never read torn. If an S7 verdict ever needs the
    published bound, the object family's records give it.
-   **The sheathed war axe twitches for one update after a load.** The engine puts it there, and D3D11 draws it too.
-   **The tundra's flame-like red and yellow grass** is the grass's own texture.
-   **Texture transforms before the Z-prepass**: no earlier epoch reads the main rows.
    Shadow rows take an alpha-tested caster's transform from the newest buffer, at most one lane step behind; not visible.
-   **Native frame brightness does not follow the game camera.** Pinned, with
    exposure settled, turning or pitching the game camera moves the frame and the main target by no more than their noise,
    indoors and out, in native Vulkan and D3D12. Exposure still adapting after a load, or the player's torch light, which turns
    with the player, can look like it.
-   **With the sky hidden (console `ts`), shade stays lit in guest and native and is nearly black in D3D11.** The command sets
    the sky's mode to none, so Skylighting's prepass does not run. D3D11 then draws with no probes bound: visibility reads 0
    and takes the ambient light away. The graph keeps the last probes bound, so shade stays as lit as with the sky. D3D11 is
    the wrong one. No worldspace of the game and its add-ons shows it: those whose lighting template turns the sky off
    count as interiors, where Skylighting does not darken.
-   **The local map's land is black in D3D11** with Physical Sky on, and moderately lit, with its roads, in guest and native.
    Physical Sky's transmittance table (`TexTrLut`, t61) is not bound where `LocalMapRenderer::Render` draws, so Lighting.hlsl
    multiplies the sun by zero. D3D11 is the wrong one: with the lighting features off it draws the land as guest and native do.
-   **Detect Life's particles (spell shader 146) are brighter in guest and native than in D3D11.** Particle.hlsl leaves the
    vertex colour of a greyscale technique alone, because it is a coordinate of the palette. The engine draws every Particle
    technique from 0 to 3 with vertex shader 0, so D3D11's vertex stage has no greyscale define and converts the coordinate
    to linear, which reads a darker part of the palette. DCLF builds the vertex stage with the technique. D3D11 is the wrong
    one.

### Reflection faces take the main pass's lighting

The engine draws its reflection faces in `Main::RenderWaterEffects`, before the frame's Sky update job, so their DirLight and
DALC are one sky update older than the main pass's. DCLF's faces use the main pass's frame lighting. Time stopped, they match
exactly. Removing it needs per-view frame lighting sampled at the face update.

### Objects reach the drawn scene one to three frames after their event

In graph modes an object is invisible until DCLF admits it. An event pushed during a frame's update is walked by the pass
that frame's inputs wake, published during its render and adopted at the next `Renderer::Begin` (p50 2 frames). After a
load, objects the engine's cull first reaches after the hold take 3 to 10 steps. Adopting mid-frame would break the frame
revision, so this stays. `[DCLF] admission latency` (`CS_DCLF_STATS`) measures it per object.

### Frame row sets wait for a revision to grow

A frame row set's buffer is a scene set registration, so rows past the frame's version wait for the
revision whose set holds them, usually the next. Meanwhile:
-   a shading field that names such a row (seams' quads, water and skin materials) keeps its earlier value (`HoldFields`);
-   texture transforms whose list outgrew the version patch nothing, so their draws read the installed rows for one or two
    frames.

Never an out-of-bounds read. The frame values line counts both ("held back past the versions"); they are non-zero only while a
set grows. Accepted: the alternative is copying each frame's rows into a bigger private buffer.

### A root seen again is drawn for one frame with its old fade

**What.** The engine updates a fade root only when its cull reaches it (`BSFadeNode::OnVisible`). A root seen again after
more than a frame unseen is re-evaluated on that same frame, before the draw, and a root that should have faded out meanwhile
snaps out and is never drawn. `FadeStateCS` runs a frame ahead: builds read the previous frame's published states
(`FadeScene::FadeStatesRead`). So on the frame a stood-in root comes back into view, DCLF draws it with the state from when it
was last seen, and it disappears on the next frame.

**Measured** (teleport route with the camera turning). Over five 10-second reports, 2,126 roots were seen again with a fade
above 0, and 1,291 of them snapped out on that frame, each a one-frame draw under DCLF. At a fixed position, none snapped.

**Not covered here.** A root listed or reseeded is not drawn with a stale fade: its seed carries what the engine's OnVisible does
before the first draw (a jump for a node last visible more than a frame ago, one step for a leaf or tree node;
`FadeState::FirstUpdate`) and whether that OnVisible drew the node (a node at `fadeAmount` 0 is not), and a row without a seed reads a fade of 1 without the faded-in or settled flag as faded out
(BuildDrawsCS's `SeedState`). That case entered by distance in mid-screen,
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

**Why it is accepted.** A frame's delay on an animated emissive or fade is not visible, and it
keeps the render thread out of the shading.

**What would remove it.** Sampling the named slots again just before the colour epoch, on the pool, into the frame's shading
version. That puts a pool job back on the colour epoch's critical path.

### Tree LOD instances the engine leaves hidden after `allVisible`

**What.** The terrain manager's node update (`FUN_140510730`) sets a tree LOD block's `allVisible` (`+0x82`) when the block
no longer needs per-instance hiding (its flags' bit 14 clear), then calls the block's update (`FUN_140503f70`). That update
refills only the groups whose `shaderPropertyUpToDate` (`+0x24`) is clear, and nothing cleared it. So the engine keeps
drawing the records it packed before: every instance that was hidden (scale 0) stays hidden, although `allVisible` says
every instance should show. DCLF draws by the intended rule: when the update finds `allVisible` set, DCLF repacks those
groups with every instance shown. It draws them at full alpha, since each record's alpha is also left from
while its full tree faded.

**Measured** (teleport route, three runs). 10-52 shapes differed in the reports after each load, and none once the camera
had stayed at one place.

**Why it is accepted.** The engine's records are stale, not intended: hiding is for instances whose full tree is loaded,
and `allVisible` is the block saying none are. If the engine's behaviour is visible, it shows as holes in the tree LOD where
full trees have since unloaded, which DCLF does not reproduce.

**What would remove it.** Nothing in DCLF, since the behaviour is the engine's. It has not been confirmed visible on screen.
To look: start at `FUN_140510730`'s `allVisible = 1` write (the branch on the node flags' bit 14) and its call of
`FUN_140503f70` (`0x1405108ff`); with DCLF's tree LOD off, teleport away from a forest and look back for gaps where trees
were loaded.
