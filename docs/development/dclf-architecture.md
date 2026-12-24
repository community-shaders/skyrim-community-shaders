# DCLF architecture

How Drawcall Limit Fix (DCLF) works: the order of a frame, the data from engine events to GPU draws, how it draws them
in place of the engine, every object class and view it draws, and the reason behind each standing decision. It describes the
present only.

-   [dclf-layout.md](./dclf-layout.md) is the code layout as it is, the extension points and contracts features build on, and
    the rules `tools/dclf-layout-check.py` enforces. This document names code by file and symbol; the tree is there.
-   [dclf-validation.md](./dclf-validation.md) has the switches, the parity checks and what each report line means, the run
    procedure, crash triage, and the bugs parity found in the engine and in other features.
-   [dclf-open-defects.md](./dclf-open-defects.md) lists the defects and limitations still open.
-   The engine behaviour DCLF depends on is in [skyrim-engine-notes.md](./skyrim-engine-notes.md); the render graph on DXVK
    is [render-graph.md](./render-graph.md).

DCLF runs on Skyrim SE 1.5.97, AE 1.6.1170 and AE 1.7.104 (`DrawcallLimitFix.cpp`: it does not install on another runtime). Every
engine address in the code is an `Engine::Offset` (Address Library ids; [skyrim-engine-notes.md](./skyrim-engine-notes.md#game-versions-and-addresses));
the addresses in comments and below are AE 1.6.1170's.

## Contents

-   [Overview](#overview)
-   [The frame](#the-frame)
-   [Threads](#threads)
-   [The scene mirror, events and membership](#the-scene-mirror-events-and-membership)
-   [The scene lane and publications](#the-scene-lane-and-publications)
-   [Payloads, FrameValues and pooled versions](#payloads-framevalues-and-pooled-versions)
-   [Epochs and the graph](#epochs-and-the-graph)
-   [GPU culling](#gpu-culling)
-   [Ownership](#ownership)
-   [Shading: materials, constants, rows and bindless](#shading-materials-constants-rows-and-bindless)
-   [Fades and LOD cross-fades](#fades-and-lod-cross-fades)
-   [Object classes](#object-classes)
    -   [Opaque Lighting objects](#opaque-lighting-objects), [Ordered nodes](#ordered-nodes),
        [The forward epoch](#the-forward-epoch), [Refraction](#refraction),
        [The Effect shader in the forward epoch](#the-effect-shader-in-the-forward-epoch), [Particles](#particles),
        [Billboards and aligned particles](#billboards-and-aligned-particles), [Decals and pass layers](#decals-and-pass-layers),
        [Skinned objects](#skinned-objects), [Trees and actors](#trees-and-actors),
        [Terrain and ProjectedUV](#terrain-and-projecteduv), [LOD](#lod)
-   [Views](#views)
    -   [Shadows](#shadows), [The occlusion maps, drawn by DCLF](#the-occlusion-maps-drawn-by-dclf),
        [Water reflections](#water-reflections), [First person as a view bit](#first-person-as-a-view-bit),
        [Portals](#portals)
-   [The CPU-driven pipeline (experiment)](#the-cpu-driven-pipeline-experiment)
-   [What the engine still draws](#what-the-engine-still-draws)
-   [Trusted and parity](#trusted-and-parity)

## Overview

### Standing policies

1.  **DCLF owns all culling, on the GPU.** No design may rely on the engine's culling or registration results. The places that
    still read them are transitional; nothing new reads them.
2.  **No per-view lists.** The scene is one persistent list. What an object takes part in is a per-object bitmask of view types,
    tested by each view's GPU cull; the CPU never builds a list or a cut per view.
3.  **The normal path trusts its producers.** Checks are parity-only observers. The build is incremental, with no caps and no
    fallbacks: a fixed capacity that overflows is fixed by making it grow, never by a limit or a hand-back.
4.  **Events, not polls.** State that mirrors the engine's follows the engine's writers, deterministically. A change the events
    miss is a defect the parities find, never something a periodic re-read hides.
5.  **Lock-free by construction.** Data moves between threads as immutable publications, messages and pooled versions. No
    pipeline waits on a mutex in the normal path, and none is tuned faster instead of restructured.
6.  **The engine renders nothing in the graph modes.** Community Shaders is a full port of the engine's rendering there. An engine
    draw that gets through is a gap to close, and one that no check reports is a defect too.
7.  **One owner, one code path.** DCLF owns the data of what it has taken over, and nothing reads the engine's copy of it. There is
    no second way to get the same result: no copy made when something first asks, no switch that brings an old path back, no
    reader that tries one source and then another. What the one path can't do is fixed there.

The CPU-driven pipeline, an experiment behind `dclf:pipeline=cpu`, suspends policies 1 and 2 while it runs
([The CPU-driven pipeline](#the-cpu-driven-pipeline-experiment)).

### The model

The game draws each object with its own draw calls after culling it on the CPU. DCLF keeps a persistent mirror of every object
it can draw, fed by hooks on the engine's writers; a scene lane off the render thread turns the events into tables and
publishes immutable snapshots of them; a snapshot builder turns each into GPU payloads and a scene revision (the graph epochs'
recordings, made ahead). Each frame adopts the newest complete snapshot and
submits the revision's epochs on DXVK's Vulkan device through the render graph: a GPU cull over the one scene list per view,
then indirect draws. The engine's render of the world is not entered: an object DCLF does not draw is drawn by nobody, and the log
names it ([The DCLF set](#the-dclf-set)).

### What DCLF draws

-   **The main pass:** the Z-prepass (two-phase HZB occlusion), the deferred colour pass, decals and pass layers, and blended
    objects, refraction, effects, particles and billboards in a forward epoch.
-   **Every shadow view:** the sun's cascades and their volumetric lighting copy, spot lights, point lights' paraboloids and the
    focus shadows.
-   **The occlusion maps:** the precipitation mask with or without Skylighting, and Skylighting's sky occlusion map while it is
    loaded.
-   **The water reflection's** plain cube faces, and **the first-person** view (on by default).
-   **Lighting with or without Light Limit Fix:** without it each draw takes its point lights from the frame's point light table
    ([Point lights without Light Limit Fix](#point-lights-without-light-limit-fix)).
-   **Object classes:** static and dynamic Lighting geometry, terrain, trees (with GPU tree wind), skins of any number of
    partitions, actors and NPC faces, effects, particles, billboards, decals, and object, terrain and tree LOD.

-   **With Community Shaders' features**, each through its integration (`Integrations/IntegrationList.cpp`): Advanced Skin, Cloud
    Shadows, Dynamic Cubemaps, Exponential Height Fog, Extended Translucency, IBL, Light Limit Fix, Linear Lighting, Skylighting,
    Subsurface Scattering, Terrain Blending, Terrain Helper, Terrain Shadows, Terrain Variation, TruePBR, Volumetric Shadows and
    Water Effects. An integration supplies the feature's frame textures, material feature textures, per-object values and held
    groups as data; a feature's shader setup is never called per DCLF draw. A hook on a shader setup function must not assume every
    call is a real draw.

What stays the engine's is listed in [What the engine still draws](#what-the-engine-still-draws). Every object class a feature
takes is DCLF's: there is no switch or toggle that leaves a class to the engine. DCLF installs only in graph mode, and stays on
for the session once installed.

## The frame

### A frame, by thread

The render thread captures what only it can read and submits the epochs; it builds nothing. The scene is kept on DCLF's scene
lane and pool, and every frame draws the newest complete snapshot of it.

| Point in the frame | Render thread | Scene lane and pool | GPU |
| --- | --- | --- | --- |
| `Main::Update`'s entry (main thread) | The frame's engine writes, at the one safe point: `kAccumulated` (`IndirectDraws::WriteAccumulated`), the fade write-back's stores, then the owned roots' observers ("Main::Update's entry", below) | | |
| The game update's capture (main thread, `Snapshot::Capture`) | Pushes the held detaches | | |
| `Main::Draw`, before the main cull (`FrameDriver::SceneFrameStart`, the shell's `Main_Draw_Early` thunk; [The frame start](#the-frame-start)) | **Game half** (`GameFrameStart`, once per game update, makes the `FrameTicket`): opens the copy group; applies the toggles; captures the frame globals and posts the frame inputs; the camera cut; hands over the snapshot the frame revision adopted at this frame's `Renderer::Begin` (`FrameView::HandOverAtFrameStart`), never waiting for a newer one; installs the claims; serves the scene lane's requests (switch catch-ups, the category capture, mirror capture requests); decides the draw families (tree LOD); publishes the scene-list filter; takes the frame values' inputs and samples first person. **Render half** (`BeginFrame`, every render, from the ticket): the graph's build point (`IndirectDraws::BuildPoint`); the coverage decision; kicks the frame values (`FrameValues::Kick`); the frame payload | **Scene pass** (`Coordinator::RunSceneWork`, whenever its producers wake the pump): events applied, walk, joins, `CommitSet`; then, at the snapshot builder's pace, `PublishScene`. **Snapshot builder** (`IndirectDraws::PostSnapshotWork`): payloads built, revision made and sealed, payload published as pooled versions. **FrameValues' producer**: placements, palettes, shading | The frame values' uploads on the upload queue; the payload's catch-up |
| CS's caster selection (`Features/Shadows/Native/NativeCasters.cpp`, game half) | The sun's and the local lights' cameras and the lights kept; the entries DCLF has whole brought up to the frame (`EntryOwnership::Update`); the views listed from the selection (`ShadowCastersSelected`) | | |
| `BeforeShadowMaps` | The shadow views' revision inputs and frame; then, before the shadow maps, the occlusion maps DCLF draws this frame taken and set up (Skylighting's `RenderOcclusionAtShadowMaps`: `OcclusionReady`, the camera, `OcclusionView`) | | The maps' clears |
| Each shadow light's `Render` | `DrawLightMaps`: the engine's bookkeeping, and each of the light's views captured (`CaptureShadowView`) | | Nothing |
| `AfterShadowMaps` | The **shadow epoch** (trigger `shadow-maps.after`), the occlusion maps taken with it | | Every view's casters, culled per view; the occlusion maps' occluders |
| `EarlyPrepass` | Posts the accumulate inputs for the next scene pass; answers the last pass's captures | | |
| `Main::RenderDepth`, world drawn | `FrameDriver::DepthCommitted`: the **Z-prepass epoch** (trigger `depth.committed`), the reflection's faces and the first-person depth committed inside its commit (it hosts their passes) | | Tree wind and fade state (compute queue), texture transforms, phase 1, the reflection's faces' cull, HZB, phase 2, the first-person cull, the faces' draws, the first-person depth and forward sort, visibility events |
| RenderDepth's first-person draw | The first-person subtree's culled bits (`NoteFirstPersonCulled`); the engine's residue | | |
| Skylighting's `RenderOcclusion` (the engine's occlusion point) | A map the shadow epoch did not draw, cleared so that it holds no occluders (`OcclusionDrawn`) | | |
| `Prepass` | Latches the accumulator; refreshes the camera-dependent frame constants; Light Limit Fix's light culling epoch | | |
| The main pass's opaque batches | `BeforeOpaquePass`: `CaptureMainPass`. `AfterOpaquePass`: the **colour epoch** (trigger `opaque.after`) | | The drawn set into the G-buffer, depth EQUAL; decals; Terrain Blending's terrain |
| The engine's blended draw | The **forward epoch** (trigger `blended.draw`) | | Blended objects back to front; refraction normals |
| `Main::RenderFirstPersonView` | The **first-person colour epoch** | | |
| `Present` (`FrameDriver::EndFrame`) | Binds what the frame read to its last submission (`BindAdopted`, `FrameValues::EndFrame`); writes the reports | | |
| The end of `Main::Update`'s call of `Main::DrawFrame` (main thread) | The update's game-side end (`FrameDriver::UpdateEnd`: native's late-pose check) | | |
| The frame-job wait after it (main thread, `MainTick`) | Lets go of the retire queue's engine lane (DCLF's engine references among them): no engine job runs beside it | | |

An epoch's position matters to the work after it. Streamline's upscalers and frame generation must not run on the GPU directly
behind an epoch: see [render-graph.md](./render-graph.md), "Hazard: external Vulkan work directly after a graph epoch"
(`Upscaling::SeparateFromGraphEpochs` separates them). Check that before adding an epoch or moving one late in the frame.

### The schedule

The frame's epochs and their passes are one table, `Schedule/Frame.cpp` (`kTriggers`, `kEpochs`, `kFrameOrder`); the pass keys,
owners and rules are [dclf-layout.md](./dclf-layout.md), "The schedule".

| Epoch | Trigger | Segment | Passes |
| --- | --- | --- | --- |
| `shadow` | `shadow-maps.after` | `ShadowView` | latched copies, index pool, build draws, the views' draws, cull counters (with `CS_DCLF_STATS`); the shadow views' and the occlusion maps' (their views after the placements) |
| `main.depth` | `depth.committed` | `ZPrepass` | latched copies (the reflection's and first person's too); tree wind (next frame); fade state, fade events; texture transforms; phase 1 build, index pool, tree LOD cull, depth draw; the reflection's build draws and tree LOD face cull; HZB, phase 2 build, tree LOD retest, rescues' depth; first person's build draws; the reflection's faces; first person's depth and forward sort; tree LOD counts; visibility events and readback |
| `reflection` | `depth.committed` | (hosted by `main.depth`) | its passes are the depth epoch's (`reflection/view.build-draws`, `reflection/tree-lod.faces-cull`, `reflection/view.faces`): a shape, no segment, recording or submission of its own |
| `fp.depth` | `depth.committed` | (hosted by `main.depth`) | its passes are the depth epoch's (`fp.depth/view.build-draws`, `fp.depth/tree-lod.faces-cull`, `fp.depth/view.depth`), after the HZB and both phases' depth: a shape (`fp.colour` shares it), no segment, recording or submission of its own |
| `light-culling` | (Light Limit Fix's, live) | `LightCulling` | Light Limit Fix's clusters; not a revision's |
| `main.colour` | `opaque.after` | `MainOpaque` | latched copies, build draws, sort scan and scatter, forward sort, colour draws |
| `forward` | `blended.draw` | `Forward` | blended draws, refraction normals (shares `main.colour`'s shape, gated by the forward class) |
| `fp.colour` | `fp.colour-render` | `FirstPerson` | colour, forward (shares `fp.depth`'s shape) |

`main.depth`, `main.colour` and, while its class is on, `forward` decide the frame's claims (`EpochDef::claims`): a frame whose
claims name an object must run the epoch that draws it.

**A hosted epoch** (`EpochDef::hostedBy`: `reflection` and `fp.depth`, in `main.depth`) is a shape and its passes without an ORG epoch
of its own. Its keys sit in its host's list, prefixed with its id (`reflection/view.faces`), where the host's extension makes them from
the view's resources (`Resources::views`, each view while its target is imported: `ViewPassesReady`), so its passes keep the table's
order among the host's. The host's latched copies copy every hosted view's lists too (one pass). Its shape is a revision slot like any
epoch's, which a later epoch may share (`fp.colour` records against `fp.depth`'s). The host's recordings are requested with the shapes
of its hosted epochs that have one (`RevisionRecordings::hosted`), each such epoch a dimension: for every subset of them absent (none
absent first), each of the host's own variants with the present ones' work and none of the absent ones' (their passes prepare nothing,
record nothing). The depth epoch has 2 own variants (with and without the index pool's dispatch), so 8 recordings with both hosted
shapes, 4 with one (first person's is dropped when none is made; the reflection's stays once made), 2 with none; a hosted epoch
never committed in a frame records nothing in the recording submitted, whichever others did. The host's commit runs the views' work
inside its own epoch's execution (`IndirectDraws::CaptureDepthPass`'s hosted work: `ViewPoint::DepthCommitted`, in view order), whose
`SubmitViewEpoch` commits into the host's commit (`Impl::CommitHostedView`: its latch in the host's frame slot, its owners held with the
host's execution, a bit each); the host then submits the recording with exactly the committed ones' work
(`RevisionRecordings::IndexOf`). A frame whose depth epoch did not commit runs the work after it: nothing is committed (`NoRevision`).
A hosted epoch is covered with its host's recordings while they carry its shape (`DecideEpochCoverage`, `RevisionRecordings::Carries`).
It is in neither order. Why: the reflection's own epoch cost its external entry and exit barriers (about 3-4 us each), its latched
copies (about 4 us) and their barriers, every frame it drew; first person's depth epoch the same, every frame in first person.

### The frame start

DCLF is persistent: once a frame installs claims, no frame hands drawing back to the engine until the user switches DCLF off.

-   **Two halves and a ticket** (`SceneRenderer/Render/FrameTicket.h`). `FrameDriver::SceneFrameStart` runs
    the game half (`GameFrameStart`), which reads and writes the engine once per game update inside the live-read detector's capture
    scope, and makes a `FrameTicket`: the frame globals, the scene step, the installed publication's sequence, `loading`, the utility
    shader's presence, the late-pose plan and the frame values' one-shot inputs (placement plans, shading items and fields, the
    first-person samples). Then the render half (`BeginFrame`) runs from the ticket alone, inside `EngineReads::FrameStartScope`, so
    the detector's `frame-start read site` lines list any engine read left in it. Today both run at the same point, game half first.
-   **Cadence.** A repeated render of a snapshot (`Snapshot::Render().repeat`) renders its ticket again: no game half, its own scene
    step (`FrameView::StepRepeat`), a producer with no new inputs. The scene source takes no new fragment meanwhile
    (`FragmentSource::takes`, `FrameDriver::HoldsScene`), so the installed publication stays the ticket's; a frame revision adopted
    with a held scene can still bring a newer one, and then the ticket is made again (counted). An update the cadence renders no frame
    for runs the game half all the same (`Snapshot::RegisterUnrenderedUpdate`); its ticket retires unused when the next is made, and
    its one-shot inputs go to the next ticket, oldest first. Tickets retire through the retire queue's engine lane (their plans hold
    engine references). `[DCLF] frame-start tickets` counts them.
-   **Claims are the game half's.** The game half installs the installed publication's claims while DCLF draws. The first installation,
    and the first after a stop, waits for a render whose coverage of the claims epochs passed (`coveredLast`, set by the render half,
    cleared when a revision leaves DCLF's scene), so DCLF's first drawn frame is one render after its first covered one. The render half
    decides coverage and reports an uncovered frame while drawing as a tap error, as before.

-   **No claims** (DCLF draws nothing) only before DCLF's first covered frame (`FrameView::NotDrawingYet`: the tables,
    the main resources and the first revision being made; the first installation applies the whole set), under a load screen
    (the set does not survive a load: `NoteLoadingScreen`), or when `failed`. Every other frame draws the installed publication's
    claims (`FrameView::InstallClaims`), and after the first installation no claim is ever withdrawn: later installations replay
    the publications' join and leave notes.
-   **Adoption at Begin.** DCLF's scene is a member of the frame revision (`Frame/Revision.cpp`). At each main-thread
    `Renderer::Begin`, inside the adoption point, the revision takes DCLF's newest posted scene. A scene recorded for the revision
    in preparation is held and adopted with it; a scene of the adopted frame versions is adopted alone (`AdoptSceneAlone`). Before
    adoption, the scene's staged builds attach, so the graphs that run are the ones its recordings were made on.
    `IndirectDraws::InstallScene` installs it. A scene that cannot be adopted is handed back (`IndirectDraws::DropScene`: recorded
    against other frame versions, on a replaced build, refused staged builds, or superseded) and the builder makes a new one.
-   **No frame-start wait.** The frame start only hands over what was adopted (`HandOverAtFrameStart`). If a newer
    snapshot is not ready, the frame draws the adopted one, recorded on the graphs that run. DCLF's builds are staged and attach
    with a scene, never inline.
-   **Inputs that cannot change once DCLF draws.** New main resources (a new render size or frame buffers), new target formats
    and a new shadow format are a `DclfInputChanged` tap error after DCLF first draws (`IndirectDraws::NoteInputChanged`).
    Before that they build like any DCLF build. A main-resource remake is refused after DCLF draws.
-   **The one uncoverable frame** is one whose colour pass made new main resources before DCLF drew: no revision it adopted is
    for them, so its colour epoch is not drawn (logged as `main resources made at frame N's colour pass`); a later Begin adopts
    a snapshot made for them.
-   **Shader reload** waits for nothing. Every graph build pins the pipeline versions its recordings bind, so a
    reload's new versions change no graph or kept recording. Every graph is built again on the build lane, and the frame revision
    that carries the new `ShaderGeneration` adopts the rebuilt graphs with DCLF's scene recorded on them while DCLF draws. Until
    then frames keep DCLF's adopted scene and the old pipelines ([dclf-hot-reload.md](./dclf-hot-reload.md)).
-   **Starvation.** Scenes dropped for their builds more than `kRestageStarvedAfter` times with no new build state are a
    `Starved` tap error.
-   **Explicit builds.** While revisions draw, an extension added or removed waits for the build point
    (`GraphHost::SetExplicitBuilds`, `BuildIfRequested`), the first thing the frame start does, so the graph a frame's
    recordings were made on runs through the whole frame. The build point also serves the revision code's owner-thread requests
    (`ServeRevisionRequests`) and posts the revision inputs (`PostRevisionInputs`).
-   **Tickets for recordings.** A live epoch's recording waits for the slot its unsubmitted ticket holds. The build point gives
    back the tickets of epochs the last frame did not submit (no water in view) while recordings are outstanding
    (`ReleaseTicketsForRecordings`, `GraphHost::ReleaseEpochTicket`).
-   **Revision-driven epochs.** DCLF draws only from scene revisions' recordings, which ORG's async, revision-driven epochs
    make. They are always on in the graph modes.
-   **A toggle withdraws nothing.** It takes effect for the frames only when a publication committed under it is installed
    ([Ownership](#ownership)).

### The render thread

Every DCLF hook is a `Hook` of the render-thread budget (`SceneRenderer/EngineAccess/RenderThreadBudget.h`), reported every 300 frames. Its
time is split into buckets: `Exchange` (snapshot adopted, publication installed), `SceneCaptures` (globals, categories, mirror,
switch catch-ups), `Capture`, `Submit`, `OrgOverhead`, `EngineBoundary`, and `Other`, which names work that belongs off the
render thread. Per-draw hooks and the engine hooks DCLF edits on job threads are not counted there.

DCLF's render-thread time is about 1.06-1.14 ms a frame in a motion run (measured at Riverwood with the profile on, which costs
about 0.3 ms itself).

### Frame data through the render thread

Every byte a commit writes for the GPU is counted where it goes (`SceneRenderer/Gpu/FrameData.h`), at the three ways it can:
-   a latched copy (`LatchedUploads`, `latched: <target>`): the commit stores into the epoch's latch block and the epoch's first
    pass copies it to the buffers the draws read (`MakeLatchedCopiesPass`, `SceneRenderer/Render/Passes/Common.cpp`; used by the main
    epochs, the views and the shadow epoch). A counter is zeroed from a never-written zero block. The copies are
    recorded with the revision's recording, so the commit records no copy commands;
-   a staged upload (`CommitUploads`, `staged: <target>`);
-   a latch-block write (`LatchWrite`, `latch: <what>`).

Per-publication latch bytes (the main commit's bucket map and tables, the shadow commit's map rows) are written once per frame
slot and again only when their key moves or the host cleared the region (`Draws::LatchRegionsHeld`,
`SceneRenderer/Render/Payload/Latched.h`). This needs the main, shadow and view latches to keep their values across a published copy's
submissions, so they are registered `Unwritten::Keep` (`EnsureRevisionLatches`); every other block reads zeros where its commit
wrote nothing. The shadow arena is
staged only in the 256-byte chunks that differ. Pool and FrameValues uploads are not the render thread's and are not counted.

### Main::Update's entry

All the main thread's engine writes happen at `Main::Update`'s entry (`EntryOwnership::AtUpdateEntry`, from a detour on
`Engine::kStagesReset`, the function Main::Update's first call goes to): the last frame's job cycle has been waited for and this one's has not started, so no cell
animation or animation job runs. In order:
1.  `IndirectDraws::WriteAccumulated` (the `kAccumulated` bits, [below](#kaccumulated-from-visibility-events));
2.  the owned roots' observers' `updateEntry`: `RoomVisibility::SetLive`, then Features/Fades' fade writers last
    ([The fade write-back](#the-fade-write-back));
3.  `afterWrites`: Features/Actors' animation stamp (`UpdateActorRate`).

The hooks and order are `Api/EngineEvents.h`.

### Load screens

A load is scene events like any other. While it holds (`Scene::Channels::loadingSeen`), the coordinator's passes run once a
Present and frame start and apply their batches as usual: the unloading world's detaches erase what it tracked, and the loading
world's attaches track what comes. There is no rescan. The tables are not written while the load is up (`BuildScenePhase`), and
the first category capture after it is forced: the cells that came are walked from it, the ones that went are dropped. A load
screen's frames are claims-less whatever their snapshot. The engine references the load's passes let go wait in the retire queue
until the main thread's first capture after the load (it is inside the load meanwhile).

**The hold** (`SceneRenderer/Render/LoadHold.{h,cpp}`, 5.5.1). The loading screen stays up after every load until DCLF draws the load's
objects, so nothing pops in and no frame is black.
-   **The menu is kept open.** The load coordinator (SE 13214 / AE 13363) ends a load by posting the loading menu's close
    (+0x211: `UIMessageQueue::AddMessage("Loading Menu", kHide)`, before `SetLoadingScreenActive(false)` at +0x401). The hold keeps that
    message and posts it itself when it ends. The menu keeps presenting through the engine's own path (the main thread's frames draw
    it over the world, as during its fade-out), and it pauses the game (its flags 0x20803: kPausesGame, no kFreezeFrameBackground, so
    `Main::Draw` still renders the world under it: AE `FUN_140643c00` takes the freeze-frame branch only for flag 0x20). The HUD
    drops its messages while the loading menu is open unless the menu's close is queued, and the coordinator queues the HUD's refresh
    with the close, so `UIMessageQueue`'s search (SE 80060 / AE 82168) answers that the kept close is queued.
-   **The world's frames run under it.** From the world's first frame start under the kept menu (`LoadHold::OnFrameStart`), the load
    is done: `FrameView::IsLoadingScreenUp` answers false (`LoadHold::MenuHeld`), so those frames build the tables, the coordinator
    walks the load's cells, the culls' membership joins and the claims are published and installed as in any frame. The loading
    screen's own iterations (the serving thread's) still read as a load until then.
-   **Nothing else draws them meanwhile.** The engine's render of the world is not entered, so what DCLF cannot draw yet is drawn by
    nobody. The occlusion maps are kept without occluders (`NoteHeld`).
-   **Settled** (`LoadHold::OnFrameEnd`, two world frames in a row): the installed publication is built and was committed two frames
    after the world's first one (its pass joined the first frame's culls; a load that changed nothing counts after eight frames); none
    of its slots waits on a transient reason (`ScenePublication::TransientWaiting`, `kSetTransientWaits`: pipeline, material, shadow
    mask, shared lookups, geometry, shadow pipelines, constants, the scene buffers' growth, a shadow diffuse); the claims are installed
    and the same as the last frame's; no draw family waits for its pipelines or recording (`IndirectDraws::DrawFamiliesWaiting`); no view
    was held; no family that computes the engine's draws (the sky, the water, the shadow masks, ...) left one out for a program still
    building or a texture still streaming in, and none of their programs is building (`LoadHold::NoteLag`,
    `EngineDrawPrograms::ProgramCounts`); and the adopted scene holds every geometry the world had at its first frame. Then the close is posted (the menu fades out at the UI's next pass), and the frames from there draw the adopted snapshot
    that carried it. The reasons left out (decal slot, layer partner, the reflection's forward pipeline, the refraction pipeline) wait
    on what a load does not bring.
-   **A cold shader cache, a first start.** The families ask for their programs at setup from the manifest a start before wrote, or the
    one CS ships. A key neither has is asked for at its first draw, in the world frames under the hold, so the hold waits for it too. A
    key first met during play (another weather) is drawn once it is built, and a warning names it.
    A manifest names the key layout it was written for; another build's starts empty. A key only the manifest asked for that fails to
    compile is logged and dropped from it. A key the scene draws with stays fatal.
-   **Bounded.** A hold whose waiting does not shrink for 5 s (30 s while builds are in flight) ends too, and logs what still waits by reason
    (`[DCLF] load hold: released after ...`). It hands nothing back: what is not ready is not drawn until it is.
-   **A load with no loading menu** (the coordinator showed none: TES +0x137/+0x138) holds the presents instead: the frame before the
    load stays on screen, the frame's work flushed as a present would send it (`DrawcallLimitFix::LoadHoldsPresents`, `Hooks.cpp`);
    not with frame generation. A loading screen that starts during a hold ends it
    (`SetLoadingScreenActive(true)`, +0x11A): the new load posts its own close.
-   **A re-entry** holds the presents the same way (`LoadHold::BeginReentry`), only for the map menu's camera cut: opening or
    closing the map, whose set was culled for the other camera. It ends as a load's hold does;
    one that ended at a stall is not started again until a frame without its condition. Frame generation is not held.
-   **Undrawable shadow views, occlusion maps and reflection faces** (`LoadHold::NoteUndrawable`: an unstaged graph rebuild or no host in
    `IndirectDraws::ShadowViewCapacity`, the shadow epoch not recorded in `DecideShadowCoverage`, an occlusion map DCLF cannot
    draw in `FrameDriver::OcclusionReady` and `OcclusionDrawn`, a reflection face whose LOD roots DCLF cannot draw yet in
    `ReflectionFaces::DrawRecorded`) are held during a hold, which then waits for them. In a world frame outside a hold
    they are a tap error (`Uncovered`). A tour with save, load, `coc` and the map never hit them. The shadow maps
    are imported once, when the placements are built: the engine target set keeps their textures for the session.
-   **The settled signal** is the coordinator's (`ScenePublication::settled`: its pass built the scene and no slot waits on a
    transient reason); the render thread adds the draw families, the views' coverage and the claims.
-   **Grass stands down** during a hold (`GrassShared::SetDclfOwned`, from the family's `Owned` callback), whether or not DCLF
    owns the family yet: Grass Optimizations and Grass Collision do not run.
-   **The world against the scene** (`SceneRenderer/Render/SceneCoverage.h`): the geometries under the scene's categories in the scene tree's
    newest version, against the ones the adopted publication's pass had tracked (`ScenePublication::tracked`, copied only while a hold
    or its first 10 s want it). One that is missing would be drawn by nobody. The hold compares last, when all else is settled; after
    it, a background job compares every 100 ms for the 10 s. Guest and native run the same code, and no engine passes are read.
    Only what was in the world at its first frame under the hold is waited for: scripts attach objects all the time (the flags of
    Dragonsreach's war map come one by one), and each is in the scene a few frames later.
-   **References in two rooms** (`CommitSharedPieces`): the cell's attach takes such a reference out of its room and queues it for the
    portal graph's always-render list. The engine commits the queue in an update that the open loading menu stops, so walls of
    Dragonsreach would come into the world only after the hold. The hold runs the engine's commit at the world's first frame.
-   **Shortening it:** while the load is up, each batch's records' diffuse views (`PropertyRecord::diffuseHeld`, a reference the
    capture holds) are asked for early: their base mips (`TextureStreaming::RequestBase`) and their imports
    (`Coordinator::PrewarmLoadTextures`). The imports are kept until the hold ends, so the bindings the tables make after the load
    are answered from the import registry. Pipeline keys are not: they come from the joins, and the lane keeps every key it was
    asked for the session.
-   Lines: `[DCLF] load hold: started (...)`; `the world's first frame under the kept loading menu, T ms after the load's end`;
    one at the end, `[DCLF] load hold: N frames, T ms (the loading menu kept open), settled; ...; waited for: the load's
    publication N frames, waiting objects N frames (at most: pipeline N, ...), claims changing N frames, draw families N
    frames, a family's programs or textures N frames, a view not covered N frames, geometries not in the scene yet N frames (at most N)`; `[DCLF] load prewarm: N diffuse textures asked for during the load, ...`. Outside
    loads, at most every 10 s while anything is: `[DCLF] not ready, not drawn: objects waiting, at most: ...; N of M frames with a
    draw family waiting`. 10 s after a hold, one of `[DCLF] after the load hold the scene held every geometry the world had at
    the release, in N comparisons; of those attached since, ...` and `[DCLF] not in the scene yet after the load hold: at most N of the
    geometries the world had at the release, ...`, which names the first ones and their references.
-   One line a load: `[DCLF] load hold: N frames, T ms (the loading menu kept open), settled; ...`. The test harness's frame counts
    skip the hold (`FrameView::LoadShown`), so a run and its `CS_DCLF=0` baseline stay in step.

## Threads

### The design

DCLF runs on CS's shared executor (`RenderGraph::Frame::Executor`, `RenderGraph/Async/Lanes.h`; `SceneScheduler`
holds DCLF's scope and state graph on it), started on first use and never torn down. The frame's revision and programs lanes and
the graph and program builds run on it too:
-   **The coordinator:** one serialized thread for the frame's jobs.
-   **The serial thread** (`Executor::Scene`): the scene pump's passes, so a long pass never holds up the coordinator.
-   **The preparation pool:** `hardware_concurrency - 2` threads (at least 1), below normal priority: the
    passes' shards, FrameValues' producer, the snapshot builder (one at a time), leased frame-start jobs (`FrameStartJob`), the
    visibility decode and the fade write-back's judging.
-   The coordinator and the serial thread run above normal priority. Lanes are `SerializedTaskPump`s made by
    `RenderGraph::Frame::MakeLane`, never destroyed.
-   **The state graph** (`SceneRenderer/Runtime/SceneGraph.h`, `SceneArtifact`): DCLF's `org::async::StateGraph` on the executor. Four
    kinds have producers: `BufferVersion` (growth, `PostGrowth`), `PayloadPart`, `TextureWindow` and `TextureGate`. The scene's state,
    its frame values and its publications are not artifacts: the scene pump makes publications, and nothing in the graph waits on one.

The render thread runs the hooks, `FrameDriver`, `Scene::FrameView` (the render thread's half of the scene), the engine-side
views and each epoch's commit and submission. Engine threads (loaders, Havok, animation) run the hooked writers, which
push events.

### The copy group

When a worker may read engine memory (`Snapshot/CopyGroup.h`): only as a member of the update's copy group. The game half
opens the
group (`FrameDriver::GameFrameStart`) and the update's game-side end seals it, after which it takes no more members. A
member asked
for while no group collects joins the next one, so nothing is refused or dropped.
-   **With the simulation lane** (the usual case) members read what the lane published and CS's own mirrors, so the engine's
    writers never wait for the group.
-   **Without the lane** (an unchecked runtime, or another plugin patched `Main::Update`'s sites) members read the engine, and the
    engine's later writers are held until the last member ends.
-   **The scene is not still meanwhile.** The engine writes `currentFade`, billboards and texture transforms during a
    render, and some
    update writers (Havok node transforms, `Update3DPosition`, `AnimationGraphPlace`) run then too. So per-frame values are
    sampled by
    FrameValues and structural ones come from events into the mirror.
-   **The scene lane reads no engine memory**: it reads the mirror. The engine's read paths call `CopyGroup::Touch`, which
    counts and
    names an access from a scene-work thread that runs no member. Plain field reads of pinned objects are not caught.

### Engine references

-   **Pins.** An attach's capture (`CaptureAttached`, on the attaching thread) holds every object it records and their
    ancestors; the batch keeps them until the retire queue lets it go on the main thread. The scene work's engine references are
    copies of pins (`HoldProperties`, the root owners). A key the mirror names that nothing pins is refused: a key is never turned
    into a reference.
-   **Pins only in the world.** A pin is taken only on an object in the world (`SceneCapture::InWorld`), where its parent holds
    it. Out of the world an object may have no reference at all: the engine keeps a clone's root at refcount 0 while it builds it,
    and the projectile clone pool keeps its master clone by a raw pointer for its whole life (`FUN_14021c800`, destroyed directly
    by `FUN_14021d140`). A pin on such an object frees it at Present under its owner. Leaf updates (`PushLeafUpdate`) are dropped
    out of the world, as the mirror's records are; the subtree is captured whole at its world attach.
-   **Releases.** No engine object's last reference is dropped on a DCLF thread. The scene work hands references back
    (`EngineReleases`, on the snapshot retire queue's engine lane, `Snapshot/Retire.h`: let go on the main thread once the update's frame jobs are joined (after Main::DrawFrame), once
    the GPU finished the newest frame begun at the push; `HandBack`); `CS_DCLF_RELEASE_GUARD` observes it. A retired batch carries its
    last publication, and `EngineReleases::Alive` turns false for it only once it is let go. Why: engine
    destructors run Havok teardown and crash off the main thread.
-   **Anything keyed by an engine node pointer holds the node** (`NiPointer`) for as long as a snapshot names it: the sun
    candidates hold their entry nodes (`EntrySpace::held`). Detached roots are freed before the frame starts, while something made
    earlier may still name them.
-   **A buffer address is never an identity.** DXVK reuses a freed address at once: index pool ranges are per geometry slot,
    and `GpuResources::Prefetch` holds a reference while a buffer is cached.
-   **Engine materials are released through the engine's manager** (`Coordinator::MaterialReference`, `FUN_1414f7a40`,
    `Engine::Address::kMaterialRelease`), never through a `BSTSmartPointer`, whose release deletes the material without removing
    it from the material database (a later load crashes).
-   **Plain references go to a worker.** The main thread's drain of the engine lane is the only point known to come after every reader
    of a batch, so a batch is let go there, in order. It hands the references on to one worker task, which drops each with a
    compare-and-swap that fails at a count of 1: the test and the decrement are one operation, so the last reference is never dropped
    on a worker, even when the engine drops another at that moment. A last reference returns to the lane, and a later drain runs the
    destructor on the main thread.
-   **GPU resources by thread domain** (`SceneRenderer/Gpu/GpuResources.h`): `GpuResources::Scene()` (the scene work's geometry buffers)
    and `GpuResources::Frame()` (the render thread's tree LOD meshes), each its maps' only user. Lookup and texture owners are
    cleanup-queue owners (`ResourceCleanupQueue::Make`, `ExecutionResourceLease`), so the last drop anywhere destroys nothing
    there.
-   **Moved buffers** (`SceneRenderer/Gpu/MovedBuffers.h`). A buffer under a lease can get a new place in memory; the old one keeps the same
    contents until its last lease goes. Each registry logs the moves, and every user that keeps refs across frames reads the log with
    a cursor of its own; one that fell behind the log checks all it keeps. The scene tables (`FollowMovedGeometry`, through
    `BufferSlots`, buffer to slots) and the grass and tree LOD mirrors (`FollowMoves`, every commit, also when their tables do not
    fit) lease again, write the new refs into their rows in place and retire the old leases behind whatever still names them.
    - Only the geometry row changes. The objects' draw templates (`SceneTables::draws`) keep the place they were made with, and
      nothing may take it from there: a mesh shared by thousands of objects costs one row.
    - The index pool keeps the slot's range and copies nothing, since `GeometryBuffers::indexContents` did not change. It takes the new source
      first, because a relayout copies every range again.
    - A kept revision stays (`SceneTables::geometryShapes`, the witness's word, does not change). The CPU pipeline's scene lists do embed
      the refs and the index address, so they write every sequence of the slot's objects again.

### Messages, not shared state

What passes between the frame and the coordinator outside a publication is a message: a `LatestSlot` (latest wins, with a declared rule for a value nobody took,
`RenderGraph/Async/LatestSlot.h`), an `EventQueue`, or the publication log. The frame inputs, the ahead context (`TakeAheadContext`),
the room map and the pipeline frame are posts
the pass takes at its start. Replaced publications return to the coordinator, which drops them (`retiredPublications`).

-   `EventQueue` (`src/RenderGraph/Async/EventQueue.h`) is a bounded Vyukov ring that spills to a lock-free stack when full. It never drops
    an event, because no consumer can rebuild what a lost event would have told it.
-   Lock-free publication by reader count and atomic pointer (`VisibleSetHold`, the particle snapshot table, the writer tables).
    Not `std::atomic<std::shared_ptr>`, because MSVC's takes a lock.

## The scene mirror, events and membership

```
engine writers ──events──▶ mirror ──scene pass──▶ tables ──publication──▶ snapshot builder ──▶ payload + revision ──▶ epochs
 (hooks, any thread)        (scene lane)            (scene lane)            (pool)                                 (render thread, GPU)
```

### What is tracked

Everything under attached cells' Static, Dynamic, MultiBound and Actor category nodes, plus:
-   **the portal graphs' parentless roots.** An interior portal graph's `alwaysRenderChildren` (`+0x58`) roots have no parent.
    `RefreshCategoryNodes` files each one under its graph's shared portal node (`alwaysRenderRoots`), and `FindCategoryNode`
    returns that node for anything whose walk up ends at such a root. The list's writers report each root that enters or leaves it
    (SWF's always-render family, `AlwaysRender`): an entry seeds the root's records as an in-world attach does, and the root counts
    as in the world (`SceneCapture::InWorld`) while it is listed;
-   **`TES::lodLandRoot`**, listed as a category root while either LOD class is on (`Api::ObjectClassContribution::categoryRoot`,
    `RootListing`);
-   **the first-person root** (`player->Get3D(true)` when it is not the third-person root), a parentless category root filed
    under itself ([First person as a view bit](#first-person-as-a-view-bit)).

Markers and water are not tracked. The render thread makes the category capture (`Scene::Channels::CategoryCapture`; the scene
work reads no TES, cell or portal graph), and makes it again only when the category signature moves, a pass saw a detach, or a
load ended. The signature (`ReadCategorySignature`) folds in each portal graph's list, and it is recomputed only on a watched edit
(`SceneTracker::WatchCategoryNodes`, `CategoryEdits`). The unheld roots (the particle manager's masters) are not in it: an edit of
their owner's array (`SceneTracker::UnheldEdits`) makes a capture that is the last one with those roots gathered again
(`DeriveUnheldCapture`). `Coordinator::RefreshCategoryNodes` diffs it. Tracked entries are indexed
by category node (`categoryMembers`), so a cell going away drops its members without a scan.

### The scene mirror

The scene lane reads no engine memory (`SceneRenderer/EngineAccess/Capture/SceneCapture.h`, `SceneRenderer/Scene/Model/SceneMirror.h`). A hook captures
the changed value on the writer's thread; the event applies it, in order, to the mirror.
-   Records hold no references (keys are addresses), only in-world objects are captured, and a detach drops the records.
-   Only what holds still between writer events is a record. Per-frame values (transforms, bounds, `currentFade`, LOD level,
    palettes) are FrameValues' ([FrameValues](#framevalues)).
-   Every classification, record write, join and verdict reads the mirror (`SceneMirror::Leaf`, `SceneCapture::LeafView`).
-   `SceneMirror::Prepare` copies an attach capture's records by kind on the pool; `Apply` moves them into the maps. A capture's
    replays of the updates numbered after it walk an update log (`SceneMirror::Recent`), and a capture numbered after every kept
    update looks nothing up. An update applied after a later one of the same record has the later ones applied again, so the order
    of the numbers decides, not the order of the pushes. One walk of the batch indexes it for the steps after the mirror (`BatchIndex`).
-   **A changed record finds its readers by its fields.** The mirror compares what a capture or an update wrote into a geometry,
    property or alpha record with what the record held (`SceneMirror::TakeChanges`). `Coordinator::FollowRecordChanges` has a table
    from each field to what depends on it: the entry's classification, its kept binding (a field `MemberBindingStands` does not
    compare), or the shading row. So a writer only pushes the fields it wrote, and a new record field needs a line in that table.
    `PushPropertyChange` and `PushAlphaChange` add a key: it wakes the pass, and covers a change no record field shows. Node records are
    not compared, since each of their changes has an event of its own.
-   **An attach writes its parent.** The capture records the attached subtree alone. Its event also carries an update of the
    parent's record (`CaptureChildEdit`): the child in its slot, with the capture's number, so the two are applied together and
    the edit is replayed onto an older capture of the parent like any other update. A child is listed only under the parent its own
    record names. The ancestors are pinned, not recorded. The world root, which nothing attaches, is captured by the first
    attach in the world. An attach whose parent has no record waits until every older capture is in; then the parent came by no
    hook, which is a counted miss (fatal under `CS_DCLF_MIRROR_STRICT=1`), and the render thread captures it at a frame's start
    (`ResolveUnparented`, `AttachRetake`).
-   **Stale records.** An out-of-world attach naming an object the mirror holds means it left by no hooked detach
    (ShadowSceneNode's queued light removal): the record and subtree are evicted (`SceneMirror::Evict`).
-   **Fade nodes without a pin.** Clones point shared properties at the newest clone's fade node, and a property's fade node is
    set after its geometry's attach (`PropertiesSetFadeNode` pushes a leaf update with pins). `AcquireFadeNode` takes the pin,
    else the node's root owner, else asks the render thread (`FadeNodeRequest`), which reads the property as `GetRenderPasses`
    would and posts the reference back. Fade nodes are reached through `AsFadeNode` (vtable), which some
    `netimmerse_cast<BSFadeNode*>` uses miss.
-   **Frame globals** (`SceneRenderer/Shading/FrameGlobals.h`): the engine globals the scene reads are one immutable capture the render
    thread takes at the frame start (loading screen, interior test, decal bias, the LOD fade settings,
    `SetupTechniqueDescriptor`'s bytes, the shadow global, the fade update's constants, the main camera, the tree wind,
    `cullHidden`, the technique inputs). A pass binds its frame's capture (`FrameInputs`).
-   **Render-thread captures for the pass**, at the frame start (`ServeFrameRequests`, `SceneRenderer/Scene/FrameView/FrameRequests.cpp`):
    switch catch-ups, the category capture, the portal roots' captures, the mirror's capture requests and the fade-node answers.
    The pins walk and the fade-node answers run in a leased pool job (`FrameStartJob`).

### Events, not polls

Hooks on the engine's writers push events from whatever thread makes the change; the scene lane drains them in each scene pass,
which their pushes wake; the render thread drains none. Nothing about an object is re-read on a schedule. Measured at Riverwood:
about 2% of the tracked set moves a frame, always the same 2%, and property, material, buffer, alpha and hidden state changed 0
times in 1,200 steady frames.

-   **Structural events** (`SceneRenderer/EngineAccess/Capture/SceneEvents.h`, `SceneTracker`): a subtree attached or detached, pushed lock-free
    from any thread. Node classes that implement child edits themselves (`BSParticleSystemManager`, `BGSDecalNode`,
    `BSFaceGenNiNode`) are detoured, as is `NiAVObject::SetCollisionObject` (`SceneEvents.cpp`, `Features/Decals/DecalHooks.cpp`).
    So is the engine's remove-all (`FUN_140d1d630`, `SceneTracker`'s `RemoveAllChildren`), which lets every child go without the
    `DetachChild` slots: `Actor::DetachArrow` (the nocked arrow at the release; without it the arrow stayed drawn where it was
    loosed), `Actor::RemoveWeapon` and `BSTaskPool`'s queued removal.
-   **Moves are not exits.** The engine moves physics objects between a cell's dynamic and static nodes, each move a detach then an
    attach. A geometry back under a tracked category node by the end of the event batch keeps its entry (`detachMoves`; about
    3,000-10,000 moves per 5 s at Riverwood).
-   **Property events**: `BSShaderProperty::SetFlags`, `SetMaterial`, `NiObjectNET::PrependController` and
    `BSLightingShaderProperty::SetMaterialAlpha` (vtable `0x31`) take the property's dependents again (`propertyDependents`). A
    detour on vtable `0x2A` (`LodFadeRenderPasses`) pushes the property when `specularLODFade` or `envmapLODFade` moved. The
    `Sky::SetColor` detour, and the one of the cell's emittance update (for light forms), push an external emittance colour that
    moved (`emittanceEvents`). `SetExternalEmittance`'s re-point of an effect property is a property event.
-   **A change that is a record and a key** (a property's, a node's or a switch's, and the features' channels) is pushed record
    first, and a pass drains the keys before the records (`ChangeOrder.h`). A key used up before its record arrives would leave the
    object classified by the old values until its next write. The records go on a stack (`PushStack`, `SceneTracker`'s), which shows
    a pass every finished push. An `EventQueue` can hide one behind a cell that another thread has claimed and not filled, so it
    carries only keys, and other events that lose nothing by coming a pass later.
-   **Node events**: Havok node writes and controller additions. A mirror update of a node's body or controllers, or of a
    geometry's skin or renderer data, reclassifies its dependents (`ApplyMotionUpdate`). A sun entry node's membership change takes its
    other dependents (`rootDependents`).
-   **Fade resets**: 11 inline stores of `currentFade` outside any hooked function (cell and sky placement among them) are patched
    by SceneWriterFramework (`SWF_EVENT_FADE_RESET`, `OnFadeReset`), so the mirror's `currentFade` misses none. A placement snap (`FUN_14147aa20`) is an event
    (`fadeSnapEvents`).
-   **Materials**: a write captures the material ([Material writes](#material-writes)).
-   Moves, hidden bits and switch selections, below.

What else follows its event rather than a poll:
-   **Frame values.** The producer samples only the kept set's movers and roots whose keys moved (particles every frame), and
    calls `UpdateSkin` only for those skins.
-   **Materials and residents.** `RefreshMaterialSignatures` evaluates every signature only when the frame's material witness
    (`FrameComponentsWitness`) changes; `KeepResidentsAlive` refreshes the geometry template only for the pipelines whose
    membership changed.
-   **Publication.** Each candidate snapshot carries its change log (`EntrySpaceChanges`; readers call `ChangedEntriesByLog`).
-   **Visibility decode.** `PrepareWrites` visits only the slots an event, the expiry list, the change log, the fade-root journal
    or the candidate log names (`VisibilityDecode`).
-   **First-person hidden bits** follow `SubtreeEvents`, looked up in a published member set (`WatchSubtreeMembers`), so the
    hooks never walk parents.
-   **Ownership.** Fade and tree ownership take joined and left deltas (`TreeAnimation::UpdateOwned`).
-   **Commit.** `SyncPipelines` skips an unchanged `pipelinesStamp`.
-   **Stats.** The colour and shadow cull counters are read back asynchronously (`CounterReadback`), with no D3D11 `Map`.

Two things are sampled rather than evented, deliberately: Advanced Skin's wetness is a render-thread capture at the frame start,
because `Skin::GetWetness` advances an actor's fade on its first call each frame and is not thread-safe (an evented version
would cost the game threads more than its ~1 us a frame); and the per-frame values FrameValues samples. Measured when the polls
became events (60 s motion): p99.9 frame 63.4 to 30.0 ms; scene work evaluates 245-303 entries a frame instead of 620-820.

**Plugins' direct writes.** A plugin that stores into scene objects itself is reported through SWF's `NotifyWritten` (`OnWritten`,
`SWF_EVENT_WRITTEN`; swf.h lists the object each `SWF_FIELD_*` names): materials and per-object values, shader flags, property swaps,
skins, transforms. RaceMenu (skee64) is the known writer that does not report yet (what it would change:
external-mod-requirements.md):
-   **Body morphs** store a deep-copied skin partition, with new vertex buffers, into `NiSkinInstance::skinPartition`, and its overlay
    relink stores a cloned skin instance into the geometry. A detour on `NiObject::CreateDeepCopy` (`SkinPartitionWatch`) names
    each skin partition being copied, and until a capture records the copy or it is freed, every kept item holding its source is
    due (`MarkDue`), moving or not: a still actor's morph is seen too. The sampling job only names those items
    (`SkinPartitionWatch::NoteHolder`); the main thread, where skee stores, compares each one's partition with the plan's
    (`PlacementPlan::Item::skinPartition`) at the frame values' input point (`CheckHolders`) and captures the geometry again.
    Without it DCLF drew the old partition until the actor's 3D was attached again. A moving actor's publish (`WriterPublish`,
    `SkinReplaced`) sees the store too. The new partition's buffers are DYNAMIC (skee's `bBodyMorphRebind`), which DXVK cannot
    import; a partition RaceMenu morphed (a live deep copy, or its shape carries "SHAPEDATA") draws from a DEFAULT copy of its CPU
    vertices instead (`SkinMesh::Capture`). RaceMenu writes every morph into a new partition,
    so a copy keyed by the partition never goes stale; a writer that maps a buffer in place stays native (`UnstableBuffer`).
-   **Overlays** (body, hand, feet and face paint) copy their base's skin, so they share its partition, vertices and depth. They are
    blended decals (RaceMenu forces the decal flag), which DCLF's decal group 2 draws after the base. Two things kept them unseen:
    -   *Shown flags.* A dismember skin's partitions draw only while shown (`SkinMesh::ListOf`), and the flags are the skin
        instance's, but each geometry record holds a copy. An overlay captured while armour hid the body kept the armour's flags after
        RaceMenu relinked it to the new body skin, so it drew only the neck. A `kSkin` update now brings the new instance's flags, and
        a dismember update, which names only the skin, reaches every geometry on it, one captured later with an older number
        included (`SceneMirror::geometriesBySkin`, `UpdateSharer`). A skinned decal, which draws its own buffers whole, takes neither
        the flags nor the mesh (`GeometryRecord::ownBuffers`). The skin's partition is shared the same way: the newest one
        captured through any geometry goes to the others (`ShareSkinPartition`), since the watch above ends with its first capture.
    -   *Material alpha.* RaceMenu stores an overlay's alpha into its material with no setter. The texture load that follows rewrites
        the material's values, which captures it, but the property record caches the alpha (`PropertyRecord::materialAlpha`) and the
        shading row samples it only when told. A Lighting material's capture now updates the records of the properties on it
        (`SceneMirror::propertiesByMaterial`) and samples their shading again (`DrainMaterialCaptures`).
-   **NiOverride values** (overlay and skin colours, alpha, glow, glossiness) are stores into the material or property with no engine
    call after them. They are taken when a texture change follows (skee then calls `FUN_1414ad420`, whose
    `ReceiveValuesFromRootMaterial` is hooked), as a preset load does. A value changed alone, such as a RaceMenu colour slider, stays
    at its last capture until RaceMenu reports it (`NotifyWritten(property, SWF_FIELD_MATERIAL)`).

### Movers by event

A static reference never moves in place: a script or console move is `Disable` then `Enable`, a detach and an attach. So what
moves is actor-owned, controller-animated or Havok-simulated: the movable set (`SceneRenderer/Scene/Coordinator/Walk.cpp`).

-   **Move writers push a key** after the write (`MoveEvents`, `SceneEvents.h`): actors through `FUN_14066afa0` (every animation
    path), `TESObjectREFR::Update3DPosition` and Features/Actors' reserved writers (`Actor::UpdateActor3DPosition`, the sky cell's
    skin job, the ragdoll job); other references through the cell's animated references' and dynamic node's
    `UpdateSelectedDownwardPass` patches and graph-animated references (`FUN_1402f75a0`); node events name the reference above the
    node; particle systems through Features/Particles' snapshot thunks. An entry's key is the one reference on its chain
    (`MoveKeyOf`). `PushMoved` feeds FrameValues' own queues (`FrameValueMoves`) as well.
-   **A per-frame entry is evaluated only when one of its keys moved this frame or the last** (`Tracked::moveKey`,
    `moveKeyOuter`; `Coordinator::MoverDue`). The per-frame set (`PerFrameTraitsOf`): face shapes, actor-owned entries, skins,
    entries under a switch, and movers of a geometry type that moves every frame (particles). Actors and faces take the light path:
    an actor's record is kept while its classification and frame verdict stand (`Coordinator::FrameVerdictKept`); only placement
    and palette move.
-   **Placement plans are deltas** of the mover and root set, emitted only when that set changes (`Placements.cpp`): `movers` and
    `roots` joined or changed, `moversLeft`, `rootsLeft`, `dependentsLeft`, and `reset` for a set made anew. FrameValues applies
    every plan, in order, to its kept set; a coalesced delivery concatenates plans, never keeps the newest alone. So motion alone
    publishes nothing. A root whose reference moved this frame or last is read again (`movedKeys`), and `TakeRoot` writes the
    root's bound into its dependents' sun entries.
-   Not capturing transforms or palettes in the writers' hooks, because a writer cannot know it is its subtree's last of the frame
    (the order varies across job threads): FrameValues samples at its kick.

### Hidden bits by event

Every store that can change `kHidden` (bit 0 of `NiAVObject::flags`, `+0xF4`) is an event: SceneWriterFramework's
`SWF_EVENT_HIDDEN`, which `Features/HiddenNodes/HiddenStores.cpp` subscribes to (see [Scene writer framework](#scene-writer-framework)).
-   About 464 sites are patched with a call to a stub: every `or` that may set bit 0, every `and` that may clear it, every `mov` to
    `[reg+0xf4]` (two RSP-based sites left out). The stub reads the dword, runs the store, fires the event with the base register as
    the key when bit 0 changed, and re-runs an idempotent `or`/`and`; a `mov` is never re-run. The stubs live just past the module
    image (a `call rel32` must reach them). A false positive is a key no entry lists, never dereferenced. There is no off switch.
-   Every entry lists its node chain once, at classification, from the leaf up to (not including) its category node
    (`ListHiddenChain`, `hiddenDependents`). A hidden-bit event on a listed node reclassifies the entries under it
    (`DrainHiddenEvents`); an event on a category node takes every entry under it. Measured in Whiterun: actor frame verdicts taken
    again fell from about 1,260 to 21-32 a frame.
-   **An actor entry's hidden event stays owed until a walk evaluates it** (`Tracked::hiddenEventOwed`, set by
    `DrainHiddenEvents`, cleared by `MergeEntry`), and an event on a listed node numbered after a pass's capture is announced again
    by the first pass whose capture is newer (`hiddenAhead`, `FrameGlobals::cullHiddenSequence`).
-   **Render-time hides are not scene changes.** `TESWaterReflections::Update` hides the player's 3D and water objects around the
    cube faces, `Main::Draw` hides the first-person skeleton, and `GetRenderPasses` leaves each camera's alpha on the property.
    These are captured with the frame (`FrameGlobals::cullHidden`, `Api::CullHiddenSource`), and their pushes do not wake a pass
    inside the read window (`TakeScenePassDeferred` counts them).
-   A flip that lands between the hidden drain and the walk's read is taken a frame late, not missed (the behaviour graph's
    visibility controller, `BShkVisibilityController`, toggles NPC `SHIELD` and `Symbol` nodes from behaviour jobs).
-   A hidden static's geometry is left out of its entry (`Eligibility::OwnVerdict`), and its unhiding is an event that reclassifies it.
-   The same stubs carry the LOD gates' show veto (`Api::ShowVeto`, [LOD gates](#lod-gates-the-scene-side)), registered as SWF's
    show filter (`SWF_FILTER_SHOW`).
-   Not hidden members keeping their records with a per-object hidden bit: the bit would travel in the same publication as
    membership, so it could not be faster, and a hidden member keeping its claim would leave a shown object undrawn until the
    publication.

### Scene writer framework

The engine's scene writers belong to SceneWriterFramework (`extern/SceneWriterFramework`, `SceneRenderer/EngineAccess/Capture/SceneWriter.h`), not
to DCLF. Every plugin that embeds it, or installs its standalone DLL, sees the same writes. SWF owns:
-   the patched stores: hidden bits, switch indices, fade resets;
-   NiNode's child edits (`SWF_EVENT_CHILD_ATTACHED` / `SWF_EVENT_CHILD_DETACHING`, and for the scene tree `SWF_EVENT_CHILD_DETACHED`, `SceneTracker`) and NiSwitchNode's own
    (`SWF_EVENT_SWITCH_STRUCTURAL`);
-   the movers (`SWF_EVENT_MOVED`);
-   the engine writers DCLF compares around: fades, node fields, shader properties, geometry and the materials' controllers and
    rewrites. Each fires `SWF_EVENT_CALL(SWF_HOOK_*)` before and after the call with its arguments. `SceneEvents.cpp` and
    `MaterialWrites.cpp` subscribe one handler each, keeping the values they compare in the call's scratch;
-   the features' writers: the placement snap (`Fades/FadeEvents.cpp`), the actors' alpha and move writers (`Actors/ActorEvents.cpp`),
    the decal arrays (`Decals/DecalHooks.cpp`), object LOD's segment writers (`Lod/LodSegmentHooks.cpp`), tree LOD's refill and
    instance groups (`TreeLod/TreeLodHooks.cpp`), the tree manager's animation list (`TreeWind/TreeAnimation.cpp`) and the effect
    controllers and material (`Effects/EffectWrites.cpp`). The effect controllers' handler keeps its before-image on a per-thread
    stack, since it outgrows the scratch. The animation list's remove is a filter (`SWF_FILTER_CALL(SWF_HOOK_TREE_ANIM_REMOVE)`):
    for a node DCLF holds off the list, the filter lets it go and vetoes the engine's remove.

How it runs:
-   Each copy of SWF in the process is a candidate. At SKSE `kPostLoad`, CS runs the election if DCLF will install
    (`DrawcallLimitFix::PostLoad`). The newest copy that supports the game hooks the engine and serves the API to everyone.
-   The provider checks every site before it writes any of them: store bytes, call-site bytes, and each vtable's RTTI name. A family
    whose sites another plugin changed is not installed, and its capability bit stays clear.
-   `PostPostLoad` requires `SceneWriter::kRequiredCaps`: every family except the cell placement calls, which serve a diagnostic, and
    interface 1.14 or newer. Without them a graph mode stops at load with the missing families' names. `SceneWriter::Follow` subscribes
    a handler, and a refusal is fatal.
-   SWF dispatches events synchronously on the writing thread, so DCLF's handlers push the same mirror updates its own hooks pushed.
-   At `kDataLoaded` (`DrawcallLimitFix::DataLoaded`), once every plugin has installed, SWF's integrity check reads every patch back.
    It logs each one another plugin rewrote, with the module the new bytes lead into. The DCLF menu's "Scene writer framework" node
    lists them, along with the provider and its families. A later hook that calls on still reaches SWF; one that replaces the call
    without calling on hides those writes from DCLF, and this report is where that shows up.
-   The hooks that take over engine behaviour, rather than observe a write, stay DCLF's. These are:
    -   the LOD gates (`LodGates`);
    -   the fade writers' `OnVisible`s and the animated-fade gate (`Fades/FadeWriters.cpp`);
    -   tree LOD's block-update repack, and the tree list's loop;
    -   the particle and face snapshot producers.

    They chain with SWF's hooks on shared targets. SWF installs at `kPostLoad` and DCLF at `kPostPostLoad`, so DCLF's hook is the
    outer one.

### Switch nodes

Leaves under an `NiSwitchNode` (trees' variants, harvestables) are DCLF's while every switch on their path selects their branch
(`Coordinator::SwitchSelects`; `Features/SwitchNodes/SwitchNodes.h`). Core keeps the selections, because it
owns whole roots and so follows every switch below them. Selections follow events:
-   **The index stores** (`NiSwitchNode +0x12C`: `BSTreeManager`'s LOD selection, the local map's, harvesting, a harvestable's 3D
    setup) are patched with Xbyak stubs that call `SwitchIndexStore`: the stub stores the index and pushes an event when the value
    changed. `NiSwitchNode`'s own child edits (vtable slots `0x35`, `0x37`-`0x3C`) push a structural event
    (`PushSwitchStructural`). Every site's bytes are checked first; if one differs none is patched and DCLF fails to install
    ("without these hooks DCLF cannot run"). Measured at Riverwood: the per-frame set fell from 1,707 entries to 1,057.
-   **Only the render thread's writes make events** (`switchEventThread`). A loader thread's subtree is not in the scene yet, and
    its attach brings the switches up to date; holding a node a loader is still assembling is not safe.
-   **The tree manager's loop is held** (`Extensions::SwitchEventHold`, around `FUN_140437e50` in `TreeList`). The loop stores a
    tree's LOD switch twice in one pass: the full model, then the LOD child for every tree past the near cap. Each store's event
    captures the index, so a scene pass that woke on the first store would publish the full model, and trees past the cap would
    swap levels for a frame (visible with NotWL's animated trees, hundreds of `BSTreeNode`s). The hold keeps the loop's events and
    pushes one per switch, with the index the loop left, when the loop returns.
-   **Catch-up.** `FrameView::CatchUpSwitches` makes `NiSwitchNode::OnVisible`'s write outside the cull, for every switch an event
    names and every switch under an attached root: when the selected child is out of date, SWF makes it
    (`SWF_WRITE_SWITCH_CHILD_CURRENT`: `childRevID.SetAt(index, revID)`, `FUN_140d29990`, and the child's `UpdateDownwardPass`,
    vtable `0x2C`, with `{ savedTime +0x130, flags bit 1 }`) and raises `SWF_HOOK_SWITCH_CHILD_UPDATE`, as it does for the engine's
    own cull. Its handler publishes the child's placements and pushes the switch.
    `Coordinator::ApplySwitchEvents` then reclassifies every tracked entry under a changed switch, so a selected child is never out
    of date when the scene work classifies it.
-   The per-member bit `EntryOwnership::Cut::memberLive` (every switch on the member's path selects it) is read in full for a new
    snapshot or a resync, otherwise only for the entries a switch event names (`FrameView::TakeSwitchChanges`).
-   **Read the switch fields at AE's offsets** (`Engine::ReadSwitch`, `Engine::SwitchSelects`): CommonLib's `NiSwitchNode` members,
    and any declared after a runtime-sized base, sit at the wrong offsets in a multi-runtime build (once, every tree selected
    nothing).
-   **Child indices run to `_freeIdx`** (`NiTArray::free_idx()`), null entries included, as the engine's loops do; CommonLib's
    `size()` counts only non-null entries. Every DCLF walk over children follows this: `SceneTracker`'s detach by
    index, the ownership plan's switch children, the category lookup and the decal order's child index.

### Material writes

A write captures the material (`MaterialPort::PushCapture`), and the scene lane evaluates its records again from the capture
(`SceneRenderer/Shading/MaterialWrites.h`, `MaterialSources.h`). The hooks: `BSLightingShaderPropertyFloatController` and
`ColorController::Update`, the engine material vtables' `CopyMembers`, `OnLoadTextureSet`, `ClearTextures` and
`ReceiveValuesFromRootMaterial`, the effect controllers (`Features/Effects/EffectWrites.cpp`), `BGSTerrainChunk::Prepare`, which
stores the terrain noise texture without a setter (`Features/Lod/LodSegmentHooks.cpp`), and CS's PBR writers through
`NoteMaterialWritten` / `MaterialWriteScope`. A capture holds a reference and goes onto a lock-free stack (`PushStack`); the lane
keeps the newest per material. The event that names a material, an attach's or a swap's, is pushed after the material's capture, and
the lane takes the events first and the captures after. So it needs a container where a finished push is always visible: in a ring
queue, a thread stopped in the middle of a push hides the finished ones behind it. A join whose material has no capture is counted as
a mirror miss (`LiveReads::Miss::Material`) and tried again each pass until one arrives. A capture or controller write confined to the frame-owned bytes (the texture transforms
and a port's declared frame spans, `Extensions::DifferOutsideFrameSpans`) captures nothing and rewrites no record.

**Report, never repair.** A record found stale points to a write the events do not cover; repairing it silently is what hid the
missing events before.

### Eligibility and classification

-   **Verdicts** are `Ineligible` (`SceneRenderer/Shading/LightingDescriptors.h`, names in `kIneligibleNames`); the pure verdicts are
    `SceneRenderer/Scene/Model/Eligibility.h`. Parent reasons combine by strength: a billboard (whatever its leaf) outranks a switch
    (decided per frame), which outranks an ordered node (decided by the leaf).
-   **The pass descriptor is derived from the property**, not taken from registration (`DeriveLightingDescriptors`, following
    `GetRenderPasses` and `SetupTechnique` with TruePBR's changes). The runtime bits (`kRuntimePassBits`): ShadowDir (13) and
    DefShadow (14) are set wherever the sun may apply and dropped on the GPU on a cascade miss
    ([the colour pass's sun test](#the-colour-passs-sun-test)); DoAlphaTest (20) is always added in batch lists 1, 3 and 4
    (`DrawnPassDescriptor`), because the engine's bit comes and goes with the early-Z global, blending and the last build's fade
    while the pixels do not change.
-   **The batch list** (`subPass`) is derived too (`SubPassOf`): the engine's classifier (`FUN_1414f4790`) reads only the property
    flags and the alpha property: bit 54 means list 4; otherwise bit 36 counts 2, plus 1 for alpha testing.
-   **The derivation cache** (`Tracked::Derived`): an object's positive derivation (descriptors, static flags, pipeline key,
    geometry, pipeline and material slots), valid while its witnesses hold (TriShape, property and material pointers, fade state,
    interior, alpha below one, technique, sub-pass, hint, decal bias, the slot tables' generation). A slot is checked against its
    key before it is served. A classification (`Tracked::candidateReason`), a refusal too, stands until an event takes it again,
    and is then made anew from the records: nothing of an earlier refusal is reused. A full evaluation (`BuildFullOrder`) runs
    only after a reset, a load or a live toggle that enters the classification.
-   **Two phases.** The scene phase (`BuildFrame(Phase::Scene)`) writes the records; the accumulate phase
    (`BuildFrame(Phase::Accumulate)`) joins them to their membership passes. The scene phase decides nothing that needs the pass:
    `Eligibility::DeferredToAccumulate` defers `Ineligible::Decal` to the join (rejecting decals early dropped 452 accumulated
    objects).
-   **Membership passes.** Nothing registers passes. DCLF builds a member's pass from the mirror (`BindByMembership`,
    `SceneRenderer/Shading/MembershipPass`: `MakeMembershipPass`, `MakeMembershipLayerPass`, cached per tracked entry). A member written again
    keeps its slot and membership unless what its binding reads changed (`MemberBindingStands`).
-   **Shadow-only objects.** A walked object that fails main eligibility only for a reason the shadow views ignore becomes a table
    object with `kObjectShadowOnly`, when the caster rule accepts it (`Eligibility::ShadowOnlyReason`): `Technique` (a technique
    the main pass does not take), `UnsupportedParent` (a blended leaf under a `BSOrderedNode` the forward epoch
    does not take) and `MultiIndex`. A geometry refused under a billboard is never shadow-only: it has no turned
    place to cast from.
-   **The engine's empty fade node is no root** (`Engine::EmptyFadeNode`). `BSShaderProperty`'s
    constructor points `fadeNode` at a static `BSFadeNode` (the pointer at `0x14332a2a0`) that the engine reads as null; terrain,
    object LOD and some references keep it. Such geometry takes its plain entry root instead, and every reader compares the value,
    not the global's address.
-   **Every value in a persistent slot is fixed or refreshed on purpose.** Frame-sourced values never sit in a slot as if constant
    (learned from the technique constants, drifting floats, and a pointer into a map whose storage moved).

### The DCLF set

An object in the DCLF set is drawn by DCLF in every phase it is a member of, and the engine never draws it in a view of that
phase (`SceneRenderer/Scene/Model/SceneSet.h`, `SceneRenderer/Scene/Coordinator/SceneSet.cpp`).

-   **Phases** (`SetPhase`): `kSetMain` (the Z-prepass and colour pass), `kSetCaster` (plain and clamped shadow views: sun
    cascades, spot lights), `kSetCasterPoint` (paraboloids), the occlusion maps' two bits (`kSetOccluderSky`,
    `kSetOccluderPrecipitation`, Features/OcclusionMaps'), and the feature views' (`kSetReflection`, `kSetFirstPerson`).
    `kCoreSetPhases = kSetMain | kSetCaster | kSetCasterPoint`; a feature's bit is checked against Core's by `Features/Manifest.cpp`.
-   **Participation** (`Coordinator::SetParticipation`): main unless `kObjectShadowOnly`; casters unless `kObjectNoShadow`; the
    reflection's only for LOD lighting techniques; a first-person slot its view alone, and only if opaque, alpha-tested or forward.
    The phases DCLF can draw are `Coordinator::SetCapability`.
-   **Membership is decided once per scene pass**, after the joins (`Coordinator::CommitSet`). An object is a member when it is
    eligible, takes part in the phase (main: bound; shadow and occlusion: casts or occludes) and is ready (pipeline compiled,
    textures imported, shadow mask and shared lookups resolved, geometry and decal slot; for the shadow and occlusion phases
    `IndirectDraws::PhaseReady`). Every eligible object is a member: fading objects, skins with no partition shown or
    none at their LOD level, and decals too.
-   **A claim is the whole object**: it joins the set in every phase it takes part in once everything every one of them draws it
    with is ready (`MainReady`, `PhaseReady`), and leaves all of them together.
-   **Readiness is judged by events and readiness sources, never a scan.** A drawn member being rebound keeps its record, its claim
    and its current binding while its next binding is not drawable yet (`Coordinator::StageBinding`, which references and keeps used
    the next pipeline and material so they are built and resolved). The joins switch it once `MainReadyWith` holds for the next
    binding: it then leaves (`LeaveSet`, `MarkSetApply`) and is readmitted by the same pass's commit, so the publication that carries
    the new record draws it and no frame lacks it. A layered record still leaves while it rebinds. A moved source requeues the slots
    waiting on it; the scene buffers' fit also requeues the members past it, since the fit can shrink (a newly adopted set naming
    smaller buffers, as at startup) and a member past it has no build input (`CommitReadinessSources`).
-   **`ApplySet`** applies the commits inside `PublishScene` into `Tables::setPhases`, the record's `kObjectMember` and the lacking
    counts; a slot freed or reassigned since takes no phase. Records and `setPhases` change only there.
-   **A claim is never taken back.** The commit runs in the pass that publishes, right before the publication, and judges every slot the
    change log named since the last one (a structural change always carries a cause the commit reads). Nothing writes the tables
    between them, and the snapshot builder makes the draws, payload and revision from that publication's own tables. So every claim
    is one its publication draws. `CheckClaimsDrawable` checks this from the change log and reports a claim the records do not draw
    (`<- UNDRAWN CLAIM`); it hands nothing back to the engine.
    -   No claim is taken back for a structural change in the same publication: an object joins in the pass that writes its
        record, and taking its claim back would leave a caster drawn by nobody in the shadow views the engine no longer culls
        (a one-frame shadow flicker). Havok clutter that moves between a cell's nodes as it wakes and sleeps is re-tracked on
        every move, so such a rule would hit it constantly.
-   **The claims** (`SetSnapshot`, read through `FrameView::FrameClaims`) are installed with the revision from the same publication, so a
    frame draws exactly the set its claims name.
-   **An object DCLF cannot draw yet is drawn by nobody.** A bound, eligible object that waits (`setWaiting`: a pipeline compiling, a
    texture importing, a buffer to grow) is published with the claims as pending (`SetSnapshot::pending`, `Coordinator::FillPending`),
    with the phases it takes part in. It shows the frame DCLF draws it: a delay, never an engine draw. The same goes for a draw
    family that waits for its pipelines, and for an object attached since the last publication.
-   **An object DCLF refuses is drawn by nobody either.** The coordinator names the first ones of each lasting reason as it classifies
    (`NoteRefused`, `Eligibility::LastingReason`: `[DCLF] '...' under '...' is not drawn: <reason>; ...`) and says whether its shadow is
    drawn. Hidden, fading and unselected objects are not named: they come back by themselves. The menu's list counts every object by
    reason.
-   **A claim follows what the CPU submitted, not what the GPU rasterised.** An occluded member stays a member.

The set is checked by `CS_DCLF_PARITY` ([dclf-validation.md](./dclf-validation.md)).

## The scene lane and publications

### One scene pass

The scene pass (`Coordinator::RunSceneWork`, `SceneRenderer/Scene/Coordinator/SceneSet.cpp`) runs on the scene lane, in order: take the
ahead context, drop returned publications, `RecycleRetired`, the coordinator's and the joins' inputs (`TakeCoordinatorInputs`,
`TakeAccumulateInputs`), the category capture, the components' queues, `CollectEvents` and `ApplyEvents`, the constants posts,
`RefreshTechniqueRows`, `RefreshMaterialRecords`, the walk (`BuildFrame(Phase::Scene)`), the joins (`BuildFrame(Phase::Accumulate)`,
`MakeNewPipelineConstants`), the bindings, `ResolveLookups`, `CommitSet`, `PublishScene`. A record bound in a pass is committed in
it. While DCLF does not run, a pass applies events only.

-   **Per-frame work once a frame.** The per-frame entries are walked only by the first pass after a frame input; later passes of
    the same frame take what their events schedule (`DeltaWalk`).
-   **A pass that changed nothing publishes nothing** (`PublicationNeeded`, `PublishKey` in `SceneRenderer/Scene/Model/Publication.h`).
-   **Parities sample by pass**: the coordinator's parity checks run every 60th pass (`ParityDue(passSerial, k)`), so a burst does
    not repeat them and a frame with no pass does not skip them.

### The scene pump

A `SerializedTaskPump` (`SceneRenderer/Scene/Coordinator/ScenePump.cpp`) runs a pass on the scene lane whenever a producer wakes it, any
number of times a frame or none. It is level-triggered and lock-free: a wake during a pass queues exactly one more. The frame
neither kicks nor joins it.

**Wakes by source** (`SceneRenderer/Scene/SceneWake.h`, `WakeScenePass`): `FrameInput` once a frame (the frame start folds its posts into
one wake, `ScenePassWakeBatch`); otherwise only inputs wanted before the frame's own pass: an attach in the world, a detach, a
hidden bit, a leaf's property or alpha swap, property and alpha values, a property event, a switch, a material answer, a texture
reply, a new catalog, load drains, the render thread's captures, an engine channel (the LOD gates). Per-frame queues,
LOD segment writes, value updates, attaches out of the world and material writers' captures never wake. The hidden, leaf, value
and property sources wake only while no copy group is open or running, because during a render the engine sets and undoes
them for its own
views; the event is still pushed, only the wake waits.

### Prepare on the pool, apply on the lane

The lane does O(changed) bookkeeping: it drains events, applies what the pool prepared, and publishes. Each phase is a pure
prepare over frozen inputs (the mirror, `Tracked` read only, the pass's snapshot: `ShardScope`) that writes only its chunk's
results, then a serial apply, in chunk order, that stores slots, logs and counters. Journals stay single-threaded: the chunks
collect their marks and the apply makes them. Counters go to one `EvalCounters` per chunk, merged in chunk order.

-   **Fan-out** (`FanoutMode`: the pool from 128 entries on the scene lane): the walk's rounds (`EvaluateEntry`, then
    `MergeEntry` in index order), the joins (`EvaluateJoin`) and `AddSubtree` (`PrepareSubtree`, `MergeSubtree`). The walk's
    merges stream (chunk k merged as soon as it is done); the joins' do not (a join merge writes what a layer's evaluation reads).
    `Policy::SerialFanout()` runs every one on the lane for the parities.
-   **Attach merge.** `PrepareGeometry` (pool) takes everything a geometry's merge needs (`GeometryPrep`: pins, held property
    keys, the sun entry, the gate token, LOD segments); `AddGeometry` only inserts, appends and attaches its identity.
-   **Walk scheduling.** The delta walk is the only walk. Its dirty roots are scheduled light (`ScheduleRoot(root, false)`): the
    root's motion is read again and its dependents reclassified only if that verdict moved. The dependents lists are indexed
    (`*DependentsAt`, `List`/`Unlist` in `Internal.h`). `FinishDeltaWalk` keeps kept slots' geometry slots current.
-   **Materials.** A material captured several times in a pass is held once (`HeldMaterial::listed`); its evaluation
    (`EvaluateMaterial`, `PrepareMaterials`, `PrepareJoinMaterials`) runs on the pool. A material lookup holds its texture and
    feature owners and its ORG lease in one immutable owner block (`Lookups::MaterialOwners`), whose identity moves exactly when an
    owner does. `ResolvePipelineLookups` is witness-driven. The held snapshots age once a frame.
-   **Shading.** `NameShadingKeys` is prepared by chunks of keys on the pool and applied in key order.
-   **Candidates.** The candidate tables' pooled snapshots (`EntrySpaceTable::pool`) are spares a pool job catches up from the
    published snapshot's log; the lane runs one itself only when it finds it unstarted.
-   **Shadow sets.** `RefreshShadowSets` applies the journaled slots. The index is rebuilt only when forced or when
    `shadowIndexNeedsRebuild` is set (a table reset, a full walk).
-   **Buffer descriptions.** `GpuResources::Prefetch` returns at once: DXVK's batched describe (`dxvkGetInteropResourceInfos`,
    callable from any thread) runs on the pool. The first `Acquire` that needs an answer runs the batch if no worker started it,
    or waits for it. Answers last through one more `BeginFrame`.

**The executor.** `ParallelFor`'s chunks are fixed (`[k * grain, min(count, (k + 1) * grain))`; callers index results by
`a_begin / grain`). A helper running an above-normal caller's chunk runs at the caller's priority and is restored after
(`Executor::ThreadPriority`), so the engine's normal-priority threads do not preempt work the lane waits on.
`GetParallelForStatistics` gives, per name, the time callers were blocked on
chunks a helper had claimed. Measured (motion, Tracy): the scene lane busy 1.74 ms a frame mean, the snapshot builder 1.61 ms;
frame time is unchanged by either, since the worst frames are outside the lane.

### Persistent draw state

Every structure built from the tables follows what changed, by log, and sends GPU holders only the runs changed since what they
hold (OMS `ORGModuleServices/Async/KeptState.h`, aliased into DCLF by `SceneRenderer/Runtime/KeptState.h`). One implementation each:

-   **Slot tables** (OMS `ORGModuleServices/Async/SlotTable.h`). The shared tables (geometries, pipelines, materials) keep slots with generations
    and reference counts. Liveness is by reference, never by idle time: `DrainUnreferenced` frees a slot after a complete batch of
    reference changes, in the batch where the last reference went. A freed slot is retired and returns to the free list only once
    no publication names it. References: an object's geometry slot while it has a record, its pipeline and material slots while it
    is bound, a chain's range by the range before it (`UpdateSlotReferences`, from the logs), a staged binding, a fade
    companion and a hidden object's pipeline. Each holder keeps a `SlotReference` and counts for itself. When the logs do not
    continue, every record is compared with what it was counted with; the counts are never made again.
-   **Dependents** (`State/DependentIndex.h`). An entry's listing carries the index's epoch, so clearing the property or hidden
    index ends every listing at once. A full evaluation clears both and classifies every entry again. Development builds then
    compare each index with its entries and each slot count with its holders (`AuditRelations`); a fault is a `SceneMismatch`
    tap error.
-   **Object slots.** Every tracked eligible geometry keeps one object slot for as long as it has a record (`AcquireObjectSlot`,
    `FreeObjectRecord`: a free slot is `kObjectFree | kObjectNoBindings | kObjectNoShadow` with a null geometry). Every per-object
    table is slot-indexed; loops skip free slots by their flags. The per-object index lives in the tracked entry
    (`Tracked::objectStamp`, `objectId`).
-   **The change log** (`Tables::changeLog`, a `SharedEventLog<Change>` in `SceneRenderer/Scene/Model/Tables.h`). Each entry is a slot and its
    `ChangeCause` bits: `kChangeBindings`, `kChangeAncestorValue` (Light Limit Fix's room index), `kChangeSkin`, `kChangeExtras`,
    `kChangeShadow`, `kChangeGeometry`, `kChangeMembership`. There is no placement, palette or shading cause:
    those are FrameValues', never a column. `Tables::NoteChange` notes only non-empty causes; writers in full compare columns
    before and after (`ColumnsOf`, `CausesBetween`, `NoteWrite`). `InvalidateChangeLog` makes every reader resync.
-   **Other logs**: `geometryLog` (geometry slot writes, which `GeometryStore` repacks by), `materialLog` (material version moves),
    `publicationLog` (published columns no change-log consumer reads), `extrasBlockLog`.
-   **`EventLog` / `SharedEventLog`**: append-only logs with absolute positions. `SharedEventLog` keeps its entries in 4,096-entry
    chunks every published snapshot shares, so copying and trimming cost O(chunks).
-   **`LogCursor`**: a reader's position and tables generation. A reader behind the base, or on a new generation, rebuilds from the
    tables.
-   **`ChangeJournal`**: `(contentEpoch, range)` entries after a floor. A holder (a GPU buffer at some content epoch) is sent the
    coalesced runs changed since its epoch, or everything when it is below the floor or new. There can be several holders.
-   **Kept arrays** (`KeptArray`, `KeptView`, `KeptRegion`): elements in copy-on-write chunks of about 16 KB; the first write to a
    chunk a view still holds copies that chunk alone. `KeptWholeArray` keeps one vector, for FrameValues' arrays, which need
    contiguity and are written from many threads after one `Mutable()`.
-   **Stable offsets.** Each skin has its own palette block while its slot keeps a palette of that size (`Tables::PlaceBones`,
    grown in `kBoneGrowRows` steps), and each record its own extras block (`AllocateExtras`), so one skin appearing moves no other
    record.
-   **Version-gated constants.** `Tables::pipelineConstantsVersion`, `pipelineBindingVersion`, `materialFrameVersion`, and
    `Lookups::NextVersion` per lookup entry: a pipeline or pair whose versions are unchanged is not looked at.

The kept stores built on these are the object records (`ObjectRecordStore`, `SceneRenderer/Render/Payload/KeptStores.h`: a record is
rebuilt only for a log entry naming a cause it is built from, and kept only when its bytes differ), `ExtrasStore`,
`GeometryStore` (repacked from `geometryLog`), `DrawBoundStore` (the scene's draw bound, `SceneDrawBound`), the resident region
([Persistent resident draws](#persistent-resident-draws)), the main rows (`MainRows`) and the shadow epoch's state (`ShadowKept`).
Measured at Riverwood: slots made the walk 0.89-1.00 ms against 1.44-1.55 ms for a dense walk.

### Publication

**The publication** (`ScenePublication`, `SceneRenderer/Scene/Model/Publication.h`) is immutable. It carries the tables, claims, lacking
counts, lookups and the catalog they were resolved from, the sun and light candidates, the category nodes (copied only when they
change), the toggles, a `RevisionRequest`, the oldest event it is the first publication of (`eventNs`, `eventFrame`), and a
`sequence`. `Scene::Coordinator` owns the working tables and is their only writer.

-   **A revision is its publication's alone** (tables, lookups, catalog); it never reads what the frame installed. Not a revision
    made from a publication's tables with the frame's installed lookups: it lags a publication and starts a self-sustaining loop of
    superseded revisions.
-   **The publication log** (OMS `ORGModuleServices/Async/PublicationLog.h`, forward-linked, one producer, one consumer; nodes are
    `PublicationDeltas`): each publication's claims changes (joined, left) and the frame inputs its passes made: placement plans,
    shading names, seed requests, switches applied, retired imports, class membership changes, light-entry changes, component
    deltas (gate flips). The frame start walks the frame inputs up to the newest publication taken and the claims changes up to the
    installed one, so a publication the builder skipped loses none of them. Light entries travel as changes, never copies.
-   **Lookups** (`Lookups`, `LookupChunks`: a `KeptChunkStore` of 64 entries a chunk, copy-on-write by a stamp, `KeptSharing::kByStamp`): a publication shares every chunk not
    written since the last; unchanged lookups (`Lookups::ChangeKey`) republish the last copy. What a build needs from the render
    thread's services is resolved ahead (the pipeline set indices and shader constant tables; the texture and sampler descriptor
    indices), so a build never calls the engine, D3D11 or ORG.
-   **Pacing.** A pass with something to publish publishes only when it runs inline, took new frame inputs (the frame's backbone
    pass), finds the snapshot builder has taken the previous publication (`IndirectDraws::SnapshotWorkTaken()`), or nothing was
    published yet. Otherwise it defers: `CommitSet` runs every pass, and `ApplySet`, the claims, the deltas, `PublishTables` and
    `PublishLookups` run in the next publishing pass. The claims snapshot (`publicationClaims`) is pooled and replayed from the
    phases log (`setPhaseLog`).
-   **`PublishTables`** brings the pooled snapshot nearest the tables up to date by replaying the change, geometry, material and
    extras-block logs by slot, and copies the rest whole; the pipeline family only when `pipelinesStamp` moves. The replay is
    collected once on the lane and copied as `ParallelFor` jobs over disjoint columns and record ranges, by contiguous runs. A
    column a change cause covers (lights, tree animation, extras, skin, shadow) is copied for a slot only when a note of the slot
    carries that cause, so every writer of such a column notes its cause. The geometry columns stay on the lane (an import lease
    the snapshot drops is let go there). `RefreshIdleTables` brings them up to date in the free snapshots too, each pass, because
    their leases would otherwise keep the places that meshes moved out of.
-   Not copy-on-write chunked table columns for O(1) publication, because they break contiguous uploads and every reader for no
    gain: publication replays logs into a pooled snapshot.

### The retirement chain

Nothing is logically freed while a publication that names it lives (OMS `ORGModuleServices/RetirementChain.h`, `RetirementChain`). Each
publication holds the chain node opened with it. A node's batch (object, tree, fade-root, extras, bone and face-stream slots, the
slot tables' slots, lookup retirements, geometry buffer owners, material references, engine references) returns to the
coordinator's free lists (`RecycleRetired`, first in each pass) once no publication up to it lives. GPU memory has its own,
exact clock ([Pooled versions and the retirement clock](#pooled-versions-and-the-retirement-clock)).

## Payloads, FrameValues and pooled versions

### The snapshot builder

The snapshot builder (`SnapshotBuilder`, a `SerializedTaskPump` on the pool; `SceneRenderer/Render/Snapshot/Snapshot.cpp`) takes the newest
publication (`IndirectDraws::PostSnapshotWork`), makes the revision first, builds the draws ahead with every versioned address from
the sealed set (`AddressesOf`), builds the payload's next versions, waits for them and its recordings without a thread, and posts a
`SceneSnapshot` (publication, draws, revision lease, generations). Every epoch's frame owners hold the adopted snapshot, released
on ORG's host thread after the slot completes, through the cleanup queue.

A build is a pure function from the tables and lookups to a payload: the rows it wrote, the draw inputs and the kept stores'
changes. `BuildMainPayloads` (`SceneRenderer/Render/Payload/MainBuild.cpp`, both main segments in one build) and `BuildShadowPayload` are
the two builders, the main build first. `MainBuildStages` splits the main build so the stream views are made beside it
(`RunAhead`); the shadow build's exclusions and `CountModeDraws` run on the pool.

### Persistent resident draws

Each main segment's `ResidentRegion` (`SceneRenderer/Render/Payload/MainBuild.h`, one per segment in its `BuildCache`, built by
`MainBuild::BuildResidentRegion`) keeps the whole scene's draw inputs across builds: every object the loop would draw as one input
with its pair's record, the depth segment's cull-only candidates, decals (the colour segment's, with their ordinal; a drawable
decal is `kRegionDecal`, its sequence in its group's range) and face shapes with their position streams.
-   It changes only through the change log (its own `LogCursor`), a pipeline's set index changing, or a pair's record failing or
    recovering.
-   The per-frame loop (`loopList`) holds only what the region cannot: a decal with no ordinal or with several ranges, and a
    shape whose stream is missing.
-   The payloads share the inputs copy-on-write, and the inputs part's next version uploads only what changed since the last.
-   The shadow build writes its words into the same region's entries (`sharedRegion`, `sideOf`).

**Pairs by witness and by event** (`MainBuild::UpdateRegionPairs`, `ResidentRegion::Pair`). Each (material, pipeline) pair keeps a
witness of what its resolution read: the pipeline's half (`PipelineWitness`), the material's versions (`Lookups::materialVersions`),
and the region's frame-slot masks and segment. Only the pairs of the material slots `Tables::materialLog` or `Lookups::materialLog`
names are checked, plus new pairs and those of a pipeline whose witness moved (`pipelinePairs`); every pair is checked when the
frame witness moves or a log cannot be read on. Each pair knows its objects, so a moved verdict rewrites only their entries.
`Pairs.Resolve` runs on the pool (`KeptArray::PrepareWrites`, `WriteParts` in the chunks, `MarkParts` in order). The binding
owners' bundle is kept by count (`ownerCounts`, `frameRegisterCounts`) and made again only when an owner joins or leaves; a
pipeline's constant-table hash is kept per lookup entry version (`tablesHashes`). Whether a pair can draw - a texture, sampler or
constant block the pipeline reads that the row lacks - is checked per build from what each row holds (`MainBuild::AssembleRecord`).

### The payload

The scene payload is seven versioned buffers (`SceneRenderer/Render/Payload/PayloadVersions.{h,cpp}`, `PayloadPart`: objects, extras,
geometries, material rows, pipeline rows, inputs - the scene list - and shadow rows), each a chain of versions built on DCLF's
state graph (`SceneArtifact::PayloadPart`, ORGModuleServices' versioned-buffer producer) into a pool of its own. A frame adopts
the newest ready snapshot's versions and catches nothing up. No recording binds them, and the draws embed none of them: the epochs
take the parts by value.

1.  **Publication.** Once the snapshot's draws are built the builder makes their `PayloadSource`: where each part's rows are (the
    publication's stream views, its newest main payload and its shadow payload, held with its draws, which are immutable:
    copy-on-write chunks and journal snapshots), their units and the scene list's layout.
2.  **The parts' versions** (`PayloadPools::Post`, `SceneGraph::PostPayloadPart`). A part that changed - its journal moved, its
    units changed, or a tailed part (geometries' stream rows, the main and shadow frame inputs) has a new source - posts its next
    version; the others keep theirs. Version N+1 is built from version N (`BuildVersionedBuffer`): the
    backing it leases is GPU-copied from N's what it lacks (the journal's runs since the version it holds, or N whole for a fresh
    or grown backing), less this version's own writes, and only those writes are uploaded. Each change crosses PCIe once; the
    copies run on the dedicated upload queue (`IUploadService::QueueTrackedStreamingCopyRanges`). A part's builds are a serial
    chain: the next is posted only once the last is GPU ready, so its predecessor is the part's newest version. The rows hold no
    addresses (the draws push their blocks' addresses), so a version's bytes are the same in every backing.
3.  **The gate.** Only a snapshot the frame will adopt is published. The frame must have taken the last posted snapshot, and that
    frame's scene pass must have ended (`IndirectDraws::NoteScenePassDone`), since a publication it makes replaces the one waiting.
    The snapshot is posted once every part it posted is GPU ready (the graph's `AwaitExact` wakes the builder). A kept publication
    (the same draws made into a new snapshot) keeps its versions. A failed build is reported once; the snapshot goes without a
    payload (it draws nothing) and the next publication tries again from the parts' last versions.
4.  **Adoption.** The adopted snapshot's `ScenePayload` (its versions, layout and products) is installed with the draws; a covered
    frame needs one and an upload queue that copies (`PayloadPools::Available`). The frame's payload
    (`IndirectDraws::MakeFramePayload`, `InstalledPayload()`) names the versions' backings: the BuildDraws latch's payload block
    (`inputsIndex`, `geometriesIndex`, the rows' addresses), the shadow and occlusion latches, and the frame record's object and
    extras registers. Every frame binds the installed versions at its end (`BindAdopted`), and a replaced version is bound at the
    adoption that replaces it; its backing returns to the pool once the clock passes the last frame that read it.
5.  **Trimming.** A part's journals keep their changes back to the oldest version a backing of its pool holds, as that version's
    journal epoch (`PayloadPools::OldestContentEpoch`, published by the producer after each build); with nothing held, everything
    may go.

### FrameValues

FrameValues(N) are the values a frame's draws need to be its own (`SceneRenderer/Gpu/FrameValues.h`): the placements, palettes and shading,
made on the pool while the frame runs, and waited for by the GPU. The scene tables hold none of them, but the buffers that hold them
are the scene set's.

-   **Row sets.** Three built-in row sets (`kBuiltInPools`: placements, `BindlessPlacement`, 160 B; palettes, `float4` rows; shading,
    `BindlessShading`, 96 B; placements and palettes each with a late twin), then one row set per feature registration
    (`Api::FrameRowSet`: texture transforms, tree seeds, Features/Fades' seeds and others). Each is a buffer of the scene's set,
    sized on the snapshot builder (`RequireSceneTables`; a registered row set's `require`, which reads the tables or the count its
    `postRows` posted with the revision's inputs). A frame has one version of each, the adopted set's, written in place.
-   **The scatter.** The upload job gathers what each version lacks (its journal since the version's confirmed epoch, all of it
    for a new version) and writes it as a chunk table, then the rows, into staging that `Kick` made (below). `FrameValuesScatterCS`
    copies them in, first in the shadow and main depth schedules. Its header (the chunk count, the view and place of the table, and
    one `BufferRef` per target) is found through a 16-byte per-run latch, which `LatchScatter` writes just before the first
    submitting commit after `Kick`, so every other run reads zero and copies nothing. An upload's epochs are confirmed only when the
    next `Kick` sees its header taken by a submit; a frame that no epoch scattered is sent again.
-   **Staging is made at `Kick`, never by the job** (`ReserveStaging`). The scatter's batch is submitted waiting for the job's CPU
    signal, and the GPU reads memory made after a submission only in later submissions: a region the job made itself faulted on
    first use (a page fault at a fresh arena chunk's first byte). No send passes its version's rows, so the scattered versions'
    bytes bound any upload. Each upload gets a region of its own, twice the recent peak (about 4 MB in a city), and `Kick` lends it
    the overflow region, which holds the bound (about 32 MB), when no earlier upload may still read it; otherwise the own region
    holds the bound. A delta whose runs outgrow its table is sent whole, which always fits. The own regions are in the frame arena's
    memory, device-local where the device has it (host memory costs about 3x the scatter's GPU time); the overflow is in host memory, since only a load's whole writes or a burst use it.
-   **Growth.** Rows past a version's size wait for the revision that holds them; nothing is copied to a bigger buffer by
    FrameValues. A shading field whose value names another row set's row (`ShadingFieldContribution::rowsOf`, `rowWord`) keeps its
    earlier bytes while the frame's version lacks that row (`HoldFields`), so a draw never reads past a version. The frame values
    report counts both ("held back past the versions").
-   **Rows a shading value names are reused late.** An upload sends its own ticket's shading rows, but a game-side row set as its newest
    sampling job left it, which can be a later ticket's: a render repeated over an older snapshot draws that mix. So a row that no
    value names any more keeps its contents until every upload draws values without it (`Api::FreeRows`, by
    `FrameValues::SettledSample`). A row set named by a shading field takes its free rows from it.
-   **GPU-written row sets** (`gpuWritten`: Fades' pixel rows, texture transforms' animated material rows) have no sample or send;
    their pass declares the write (`FrameValues::DeclareRowSetWrite`) and rewrites every row it reads each frame.
-   **The producer** applies the publication log's placement plans in order onto its kept set, samples movers and roots whose keys
    moved this frame or the last, a skin's palette after the engine's palette update (`FUN_140e4ff90`, per skin), and the slots
    named for shading; it settles a written slot by sampling again until its transforms agree.
-   **The GPU waits, the render thread never does.** The upload job signals the host's frame-wait timeline to the frame's sequence
    number from the CPU when its staging is written (`Timeline::HostSignal`), always, also after a failure. A CPU signal orders no
    memory, so everything the scatter reads exists before its batch is submitted (the staging above). Only the scatter
    declares the late-bound frame-wait buffer (`FrameValues::FrameWaitBuffer`, `GraphHost::Desc::scopedFrameWait`), so only its
    batches wait; every reader follows the scatter through the access ledger, because it declares the buffers the scatter writes.
    A late producer costs GPU idle, never render-thread time.
-   **What the render thread samples itself** at `Kick`: the fade nodes' seeds (before the frame's culls update the nodes,
    [Fades on the GPU](#fades-on-the-gpu)), the tree seeds (the near-list test reads a cull result, `TreeStaticOfNode`), the
    claimed first-person rows and palettes (before `Main::Draw` moves the skeleton into its root's space,
    `FrameValues::SetRootViewClaims`), and the shading fields only it may read (Advanced Skin's wetness).
-   **The ordered-node interleave key** (`BindlessPlacement::forwardSort`) is sampled here too ([Ordered nodes](#ordered-nodes)).
-   **Late poses** (`Api/LatePoses.h`, `SceneRenderer/LatePoses/LatePoseOverrides.h`). Improved Camera hides the first-person head (its
    neck node), arms, bow and quiver after the shadow maps: it sets those nodes' local scale to 0.001, updates the world
    transforms, and puts the scale back by the next frame's start. At the depth commit the render thread searches the contributed
    roots for that sign: a node's world scale far below its parent's. At the next frame's start the search becomes a plain-data
    plan: a scale about each hidden node's world position (its hidden world scale over its world scale then), and the skin bones
    and rigid geometry under it. The frame's own producer applies it to the
    rows it draws, which are blended to the render's presentation time, so it carries the node's position from the sample's matrix
    to the drawn one (`Shrink`), and sends them to the placements' and palettes' late twins (set buffers that always exist), with the plan's
    rows spliced into the frame's runs (copies of one batch must not overlap). The next build marks those rows changed, so the
    journal stays true for both. At the depth commit, if every planned node is hidden now, `UseLatePoses` points the epochs from
    there at the late twins; the shadow epoch keeps the plain rows. No second producer, no extra signal and no wait. A hide shows one frame late; a hide that ends
    does not. It stands in for an API that sets view masks on geometry.

### The scene index

`ScenePublish` (`SceneRenderer/Gpu/ScenePublish.cpp`) holds what the write hooks tell of the scene, so that nothing reads the engine for it. It has two parts:
-   **The values**: a watched node's bound and fade, a property's flags, material alpha and shading inputs, an alpha's flags, a geometry's
    properties and its placement. Write hooks read them and log them, and the composer's lane alone keeps them (below).
-   **The scene tree**: who hangs under whom, and so where a geometry sorts (its own section).

FrameValues' jobs and the fade bounds read **the scene table**, and the portal judge reads **the scene tree**.

**A write hook** (`SceneRenderer/Gpu/SceneValueLane.h`) runs on the thread that wrote, after the engine's write, and takes no lock:
-   **It takes a number, then reads.** Every read of a value takes that value's next ticket (`ReadOrders`, `SceneRenderer/Gpu/SceneWrites.h`) before it
    reads the engine. Of two hooks that race, the one with the higher ticket has read both writes, so the lane keeps the highest ticket, whatever the
    order in which the values reach it.
-   **It logs only what changed.** Beside the ticket lies a mark: a hash of the value and the ticket that read it. A read that finds the mark of
    its own value with the ticket right before its own tells the lane nothing new. Two values that share a slot only make each other's mark useless.
-   **A publish names a key** (a reference, or a node), and the newest version of the tree says what answers to it. The thread's own attaches
    that the tree may not have yet are asked as well, since the engine moves an object right after it attached it.
-   **It reads only what is there.** The tree holds each object until no version that names it is read any more. One that left may have been freed, and
    another made at its address, so its entry no longer answers for reads (`Entry::gone`). One that another thread is taking out right now is still
    listed: the hook looks whether it still hangs under the key, since whoever works on a loose object swaps its properties freely.
-   **An object that another thread attaches at that moment can be missed.** While any attach is under way (`AttachesUnderWay`), the hook therefore
    logs the key, with a number from the attaches' counter and the version it asked. The lane compares: whoever another thread brought into the tree after that
    version, answers to the key and has no value from that publish or a later one is **owed** a read, and the main thread makes it at its
    next cut. With no attach under way the version lacks nothing that could have been read before the hook's write, and no key is logged.
-   **Logs are per thread** (ORGModuleServices' `ThreadLogs.h`). A pass of the lane marks the place up to where it will read them before it takes the
    tree's messages. So a value that was read after an object left never comes before the message that says so.

**An attach** reads the values of what it brings on the attaching thread, right after the mirror's capture, and sends them with the tree's message.
-   **Their reads take tickets too**, so a write during the attach wins or loses by its ticket, as any other.
-   **An object that comes back** takes the attach's values and drops whatever was read while it was away.
-   **A shared value stays while a geometry names it.** A property or alpha that no geometry in the world names any more goes. A swap of a property logs the new one's
    values before the pointer.
-   **Nothing walks up or sideways in the hook.** The nodes above it, what they are and which child comes first are the tree's knowledge. The particle
    manager's children and always-render roots have no capture from the mirror, so the hook makes one of their nodes.

**The scene table** (`SceneTable`) is the scene's values as of one cut: nodes, properties, alphas, geometries, placements and sky colours. The
composer's lane alone makes it. A job's table doesn't change while the job runs, so two rows of one job can't see two states of a node.
-   **What changes the lane's newest values** (`LatestValues`) goes into copies that no reader has (`ValueCopies`, `SceneRenderer/Gpu/SceneValues.h`). One that was let go is
    brought up to date from the lists of what changed since.
-   **The cut comes after the adoption** (`SendCut`). The main thread sends it when it has adopted everything the job's plans name, and goes
    on. The lane applies every message and takes every log so far before it makes the table. So a job finds each object of its plans in its table,
    and a publication doesn't have to wait for the lane. A table holds every write before its cut, and may hold one that came right after it.
-   **The sampling job waits on its chain** (`SceneRenderer/Gpu/ValuesChain.h`), without a thread: for its copy group's start and for the table, in
    either order. It is called with the table (`SceneRenderer/Gpu/SceneSteps.h`), so it can't run before there is one.
-   **A cut runs the lane itself.** The lane's own wakes are Preparation jobs, which can wait behind long ones. So each cut dispatches a
    frame-critical job that runs the lane, or has the thread that runs it look again (`RunLaneNow`). **Cuts that wait share one
    table**, the newest, so a lane that fell behind catches up in one step.
-   **A table lists what changed** since the one before: placements that were written, and kept rows whose other half (sun entry, fade node,
    forward sort) composes differently. The lane composes the kept set during the update for that second list. The job makes rows due from these
    lists. It ignores the move keys of the actor and object families for such rows: they may name a write after the cut, and a key used up on
    the older value would leave the row there for good. A job that missed a table makes every row due.
-   **The job decides when a row has come to rest.** The engine's next update copies a world to its previous world without a hook. So each
    placement carries the number of its write, and a row that finds the same write twice isn't moving any more and takes its world as its
    previous world. The rows keep this (`SampledWrite`), because neither the lane nor a table can know what was sampled.
-   **A missing value** is `OutOfWorld` when the tree says that the object left the world, or came into it after the cut; its row keeps its last
    values. Anything else is `Unknown`, a counted miss that is fatal under `CS_DCLF_MIRROR_STRICT=1`.
-   **Lights are not in it** (below).

**A detach** costs the detaching thread the same for a leaf and for a cell: its two messages to the tree. The lane takes the subtree
apart from the tree and reads no engine memory. A walk of the subtree on a worker is not an option: after `TESObjectCELL::Detach` (AE 19130)
takes the cell's node off the object root it detaches the cell's references in the same call, and a reference keeps a node's memory alive,
not its children.
-   **The detach's event is numbered last in its hook.** Another thread can still capture the subtree in place until the hook returns,
    and such a capture must not count as newer.
-   **The mirror** keeps its own copy by the same numbers: the scene pass lists a detached subtree from the mirror at the event's place
    in the batch (`Below`). A part taken out of a subtree that is out of the world, and that then comes back without it, has no detach
    of its own: `TakeOrphans` takes it out once every older detach was applied.

**Where a geometry sorts** (`SortPlace`) is its nearest ordered node, the fade nodes above it and its ordinal under each: how many geometries come
before it there. After each batch of messages the lane finds the places again under the topmost sorting node above what moved, and those that
changed are written beside the geometry's pointers (`TakeSortPlaces`).
-   **Only the order counts.** What leaves keeps its ordinal and the others keep theirs, so there may be gaps.
-   **The engine closes the gaps in a child list** when it hangs a worn model on an actor (AE 15747). That moves children to other slots and is no
    child edit, so SceneWriterFramework reports it (`SWF_EVENT_CHILDREN_COMPACTED`) and the hook sends the list's slots. Without it a child
    attached later could get the slot that the tree still has for an older one.

**The value check** (`dclf.value_check=n`, off by default) finds a write that no hook reported. At every n-th seal the main thread reads everything in the world,
each read with its ticket, and the lane compares it with what it holds once the next such read has come. A value with a higher ticket has been written since. The previous world of a placement isn't compared: the engine copies it without a write that a
hook sees. The nodes above each object are compared as well, each with its parent and its slot there.

**The lights** (`SceneRenderer/Gpu/SceneLightLane.h`) are the main thread's, because Light Limit Fix reads them there right after the seal. The hooks work as those of the values: an
index that doesn't change says which lights a key names, the hook reads them and logs what it read with an order, and the main thread keeps the highest order.
-   **A light is found late at first.** A hook that writes a light before the index has it, or has the keys that it got meanwhile, doesn't find it. So the main
    thread reads each light that is new in an index, or has new keys, once more after it published that index.
-   **Their makers write after the queue call.** The lights that were queued are therefore read again when the engine applies its light queues.

**No write hook takes a lock of the index**, and none waits for another thread. What hooks share is in logs per thread, in inboxes that are only pushed to, and in
versions that don't change. With `CS_DCLF_MIRROR_STRICT=1` a hook that takes one of the locks that are left (they serve statistics and examples) ends the process
(`Engine::LiveReads::OutsideHooks`). Beside the index, the loads' captures are in a table with a lock (`LoadedTable`), and the writers' own tables
(`WriterPublish`) have theirs.
-   **The numbers that hooks hold open** (`SequenceHold`) are in places per thread, in blocks that are only added to (`NumberHolds.h`).
-   **The always-render lists** are changed on any thread, and a change has to be seen at once. Each is pushed onto a list that whoever asks reads to its end, and the
    main thread folds it into a table once in a while (`KeyCounts.h`).
-   **The world root is read once.** The engine makes it at its start and lets it go with `Main`. A load or a new game changes what is under it. The value check
    compares it with the engine's.

**Two bounds that the engine writes away from any update of their object** have hooks of their own. A cell's multibound node takes its bound from
whichever update passes it (`SWF_EVENT_MULTIBOUND_MOVED`). A tree LOD group's shape gets radius 1 when its instances are added (`AddGroup`).

### The scene tree

`SceneRenderer/Gpu/SceneTree.h` (no engine types, no locks) keeps the scene graph as one entry per object with a link to its parent, in place of a
chain per geometry. It answers what is above an object: its owner and move keys, whether a node is on its chain, and the portal
judge's gates. The hooks send messages (`SceneRenderer/Gpu/SceneTreeLane.h`), the
composer's lane alone changes the tree, and any thread reads it from immutable versions: `Pin` holds a version, changes copy the pages they
touch (ORGModuleServices' `PinnedVersions.h` and `PagedArray.h`).

**Messages may arrive in any order**, with the same result as in the order of their numbers:
-   **An attach** carries its capture's records. The lane shares them with the scene's event, and whichever lets go last gives their
    references back. A link to a parent holds only while no newer capture of that parent leaves the child out.
-   **A detach is two messages.** `Leaving` is numbered before the engine's change. A capture on another thread can still find the child after that
    with a higher number, so `Left` is numbered after the change (SceneWriterFramework's `SWF_EVENT_CHILD_DETACHED`). It names the parent,
    and ends no link to another one.
-   **A list of slots** names a node's children where they are after the engine moved them. It is numbered after the move and links each of them like a
    capture, but describes none.
-   **Every detach is sent**, in the world or not. A subtree that comes back without a child has to lose it.
-   **Named roots** stand for what has no parent in the engine and is drawn: the world root, an always-render list's roots, the particle
    manager's masters, and the fade node that properties without one share. Only the world root has a capture, and the hooks walk the others.
-   **A listed object that leaves its parent** is sent again after the detach, under the list. An attach above on another thread may have captured it under
    the parent in between.

**An ended object goes** once no older message that gives a parent can still come. Such messages are therefore sent under a
`SequenceHold`, and the lane reads `SequenceFloor` before it takes the messages. A geometry stays known for 60 seconds longer, because plans and
kept sets can still name it. It answers with the owner it had, which walking up no longer finds, from what its entry stored: the tree lets go of
its engine reference when it leaves, once no version that has it is read any more, and doesn't wait to be the last holder (see
[lifetimes.md](lifetimes.md), rule 8). A message that names a kept object's address starts a new entry, since the engine may have made another
object there.

**A root without a parent** that an always-render list holds is under a named root, and its own reference counts as its subtree's owner and as
a move key, like any reference's. Its writers publish under that reference, so nothing under it would move otherwise.

**The portal judge keeps its answers** (`Features/Portals/PortalViews.cpp`) under `GatesVersion`, which comes from the version of the tree that
answered. A hook's own counter would move before the lane has applied the edit, and an old answer would be filed under the new number.
An object whose attach isn't in the tree yet is `Pending`: it tests nothing and is drawn, and the number moves with the next cut, so it is asked for again.

**The check** (`dclf.tree_check=n`, off by default, `SceneRenderer/Gpu/SceneTreeCheck.h`) compares the tree at every n-th cut with `PlainScene`, which gets the same
messages and applies them one after the other in the order of their numbers: what is in the world, each object's parent, slot, reference and kind,
the members of each reference, and the places that geometries sort at. It finds a fault in the tree. A message that no hook sent is missing in both, and
the value check finds that. The CPU tests run the same comparison on random engines.

### Texture transforms and frame variables

A material's `TexcoordOffset` (offset and scale) is not its record's: the record keeps the capture-time value
(`Features/TextureTransforms/`, the first feature on the extension points).
-   The feature's payload product (`Api::PayloadProduct`) lists, at the main build's `Finish`, every packed material row that
    carries one (`TextureTransformList`: the material, the row's byte offset, the component mask). The payload carries the list,
    and adoption installs it with the feature.
-   Each frame the feature's frame row set reads every entry's current buffer (`textureTransformBuffer`, the one the frame's
    shaders read) under a lease, sending only the rows that moved, and its pass `texture-transforms.apply`
    (`cs.dclf.z.texture-transforms`, `TextureTransformsCS`), first in the Z-prepass epoch before anything of the frame draws,
    stores them into **the frame's copy** of the rows; the installed payload's material rows are never written (immutable
    versions the frames in flight share). The row set's descriptor reaches the shader through the depth segment's
    `BuildDrawsLatch::stageWord` (the pass's `latchWord`).
-   **Animated rows.** The main build gives every material row a frame patch may write (`MainRows::AnimatedRows::Animated`:
    `TexcoordOffset` or a declared frame variable placed) a dense index, `MaterialRowHeader::animatedRow` (header word 0; `~0u`
    none), at `Finish` (`AssignAnimatedRows`, over the rows the build wrote, in slot order): a row keeps its index while it stays
    animated, a freed index is the lowest one taken next, and the count is the highest held plus one. The list carries the
    version's rows (`TextureTransformList::animatedSlots`), and the row set sends them after the entries (header `mask`: their count).
    The feature's second row set, `animated-material-rows` (`kMaterialRowBytes` a row, GPU-written), holds that many rows once
    the set grows for a new list (`postRows`; until then the list does not fit and the frame patches nothing); its address is every main-rows latch's `animatedRows` (`PayloadLatch`, from
    the pass's `Api::PassDef::animatedRows`; 0 without a producer or program, and in the shadow views' latches). The pass's
    first dispatch copies each animated row whole from the installed rows into the copy; after a barrier, its second stores
    the entries into their rows' copies. BuildDraws' `MaterialRowAddress` reads the installed row's `animatedRow` and points
    the draw (VS and PS b1) at `animatedRows + animatedRow * 1024` when it has one. Every animated row is copied and every
    entry stored every frame, so the copy is the frame's own, written in place in the set's version.
-   **Frame variables.** The same list, row set and pass carry a port's declared frame variables (`MaterialPortContribution::frameVariables`,
    `Api::MaterialFrameVariable`: the Effect port's `FalloffData`, `BaseColor` and `BaseColorScale`, which the effect controllers move every frame).
    The main build records where a row placed each (`MainRows::MaterialState::frameVariables`, `PlaceFrameVariables`); the list
    holds an entry per placed variable with its port's read for the row's pass (a source float, optionally times a scale float),
    and the row set reads it from the live material.

### Pooled versions and the retirement clock

The payload's versions and the scene set's growth (the frame values' row sets among them) lease their backings from ORGModuleServices
`BackingPool`s, tied to DCLF by `SceneRenderer/Gpu/PooledBackings.{h,cpp}`. All of DCLF's growable buffers are pooled versions; the
snapshot is the only source of them (no rings, no duplicate copies).

-   **The clock.** CS has one `RetirementClock` (`RenderGraph/Async/Retirement.h`, which DCLF uses), advanced from the graph host's
    completed-frame callback: the exact GPU completion of each host frame, not a frames-in-flight window. A frame binds what it
    read after its last submission (`SubmittedRetirementPoint()`); `BackingLease::Bind` keeps the latest point.
-   **Reuse.** A backing is reused once the clock has reached its bound point and no lease holds it. The acquirer prefers the free
    backing whose contents are nearest what it needs, so a catch-up is about one publication's delta. Most pools have no cap
    and keep one warm spare per game frame in flight, less one (`PooledBackings::PerFrameSpares`). The trim floor counts free
    spares: older spares rotate in, and narrowing it to the leased and newest free would make every catch-up a whole re-send.
-   **The payload's pools** keep at most `kGameFramesInFlight + 2` backings a class, without `reuseBound`: a build that finds
    none free suspends until the clock frees one (no frame waits for it; the newest ready snapshot keeps drawing).
-   **Sealed points.** Work whose signal later work of the same frame waits for may only wait for work the last present sent on
    to the device: `SealedGpuPoint()`, the graph host's `SealedPoint` (taken after each present, `RenderGraphRuntime::SealPresented`)
    and the CPU frames signalled before it. `SubmittedGpuPoint()` taken mid-frame also names the frame's own work, which may sit in
    DXVK's stream until the present: the CPU pipeline's site signals join DXVK's command list, and the GPU-driven epochs reach the
    queue at DXVK's next flush. What a frame puts in DXVK's stream must be queued before the present that sends it on: DCLF's
    `EndFrame` runs from `State::Reset`, after the present, so the CPU pipeline's frame signal goes in `FrameDriver::BeforePresent`
    (the Present hook, before the frame pace). The frame values take no part in this: their signal is a host signal and their
    upload job neither waits on the GPU nor submits.
-   **Shrinking.** One policy gives memory back for every growable scene buffer (`PooledBackings::Shrink`, `CS_DCLF_SHRINK`;
    ORGModuleServices `ElasticCapacity.h`): a capacity the scene asked at most a quarter of for 5 s (and 2 asks) goes to its growth
    policy's fresh size for that window's peak, so it is at least half used and grows back only past the peak (no thrash). It
    applies to:
    -   the scene set's registrations (`GrowableRegistration::shrink`, set by `SceneBufferSet::Make`): a smaller version in a batch
        of its own that does not hold the seal; its contents follow the registration, never a copy of the predecessor;
    -   the payload's parts and the CPU pipeline's sequences (`VersionedBufferBuildInput::shrink`; the window travels in the
        versions): a Replace into a smaller class, the predecessor copied only up to the new version's used bytes;
    -   the main layout's capacities (`MainLayoutWindows`: the slots' and Z buckets' ranges, refraction, the sequence ranges, the
        decal sub-ranges), so the sequences and sort buffers sized from them follow.

    Requirements that never fall cannot shrink anything, so the tables they come from let their top fall: `SlotTable` reuses free
    slots lowest first, and the pipeline table is cut to its last slot in use after recycling (`TrimTop`,
    `Coordinator::RecycleRetired`; the payload's pipeline rows and the layout's per-pipeline vectors follow it). Still grow-only:
    object slots (their top is not published), the bone palettes, latch and view layouts (KB), and the readback staging sets.
-   **Release.** A released backing is destroyed on the graph host's resource cleanup lane (`PooledBackings::Retire`), never on
    the thread that let it go. GPU resource destruction never runs on the
    render thread.
-   **The readback staging is not pooled**: it is GPU-to-host and rewritten whole every frame, one host buffer per frame slot for
    each list capacity a sealed set names (`RunReadback::Grow`).

### Descriptor ownership

A bindless descriptor slot is freed as soon as its last owner goes. ORG's `DescriptorHeap::ReleaseDescriptor` waits on nothing on
the GPU; a slot outlives GPU work only while something holds its owner (`GpuTextures::Binding::owner`). So the rule:

> **A descriptor index written into GPU-visible bytes is owned by those bytes' content.** It lives until that content is
> overwritten, and every execution submitted while the content is current holds it.

ORG states the same contract for `OwnedDescriptorBinding::Index()`. DCLF makes it structural:
-   **Rows name descriptors only through `OwnedRow`** (`SceneRenderer/Gpu/OwnedRows.h`, an alias of OMS `ORGModuleServices/OwnedRows.h` over `GpuTextures::Binding`). A row's descriptor fields are `DescriptorIndex`,
    which only `OwnedRow::Bind` sets, and it keeps the binding's owner with the row. A field the reader takes as "none" is
    `DescriptorIndex::Sentinel`.
-   **The uploads record content owners.** `CommitUploads` and `LatchedUploads` (`SceneRenderer/Render/Payload/Uploads.h`, over OMS `ORGModuleServices/CommitUploads.h`) take an `OwnedRow`
    and make its owners the content owners of the range it writes (`ContentOwners`, `SceneBuffers::content`). A write of plain bytes
    replaces a range's owners with none, so a freed row (sent zero) releases its bindings.
    -   Ranges are keyed as the uploads match their targets: a versioned buffer by its `Key()`, so a catch-up or growth copy keeps them.
    -   The registry (OMS `ContentOwners`) snapshots its owners with `GpuTextures::Seal` (one sealed owner, made again only after a change).
-   **Every execution's owners are made one way** (`ExecutionOwners`, `SceneRenderer/Render/Epochs/ExecutionOwners.h`): its payloads' bindings,
    the adopted snapshot, its frame textures, and what only it reads (`CommitContext::executionOwners`: retired leases, publications
    it binds). It is sealed at the end of the record step, after the commit wrote its content: `Seal` adds the content snapshot.
    The main, forward, view and shadow epochs all submit with one.

So a row one commit writes and later executions read keeps its descriptors with no per-site reasoning. Examples: a draw family's
latched draw row, written by the depth commit and drawn by the colour epoch, even on a frame whose depth epoch did not run; grass's
bucket rows, read until rewritten. The tree LOD flicker was the counter-example: its atlas's owner went to the depth execution
alone, and the colour epoch sampled a reused slot.

Not on it yet, each with its own holder:
-   the frame records' textures (`HoldFrameTexture`);
-   the views' frame textures;
-   LocalLights' and the portals' publications (pushed into every commit);
-   FrameValues' pool indices (bound to the frame's retirement point);
-   the payload's material rows (their owners travel with the immutable payload).

The `content owners` report line gives the registry's size: steady while the scene's bindings are.

### The scene's set: requirement, batch, sealed set

No GPU table DCLF keeps has a compile-time capacity: every one grows, and nothing past a capacity is dropped or falls back. Every
versioned buffer DCLF makes is a buffer of one set (`SceneBufferSet`, `SceneRenderer/Render/Resources/SceneBufferSet.{h,cpp}`, over
ORGModuleServices' `GrowableBufferSet`), and so is every latch block. No recording binds a version its snapshot's set does not
name. The scene payload is not in the set: it travels as pooled versions of its own.

1.  **Requirement.** Each revision make (`MakeRevision`, on the snapshot builder) starts a build and requires what the
    publication's tables, the frame's posted counts and the builds ahead need (`SceneRenderer/Render/Revision/Requirements.cpp`):
    `RequireSceneTables`, `RequireMain` (which updates the one `MainLayout`), `RequireIndexPool`, `RequireShadowSequences`,
    `ReserveShadowLatch`, each view's `RequireView`, the latched copies' blocks, and last `RequireLatches`. Buffers indexed alike
    are one `UnitGroup`: one requirement fans out to every member.
2.  **One batch, as state-graph work.** `Seal` names the newest ready versions when they meet every requirement. When one does
    not, it posts one growth batch for every unmet buffer on DCLF's state graph (`SceneGraph::PostGrowth`, the `BufferVersion`
    artifact), and the make waits; the batch's completion wakes the builder, which makes the revision again. Each new version is
    made into a backing leased from the set's pool (`cs.dclf.scene-buffers`), and owns its lease.
3.  **Sealed set.** A sealed set (`NamedVersions`) is immutable: every buffer's version, units, bytes, device address and SRV
    index, and every latch block. While nothing changed, `Seal` returns the very same set (its `Serial`), so every recording made
    against it stands; the shapes key (`RevisionShapesKey`) mixes that serial and the layouts.
4.  **Adoption.** The frame revision adopts the snapshot as its scene fragment (`Frame::Revision`, `IndirectDraws::InstallScene`:
    `NamedVersions::AdoptAll` and the revision), alone or with the frame revision it was recorded against. Commits
    and latch writes read the adopted set (`Impl::Adopted()`). After the frame's last submission, `BindAdopted` binds the adopted
    set's backings (`NamedVersions::Bind(SubmittedRetirementPoint())`). Nothing flows from the frame back to the producer.

Naming: `sealed` is a set the producer sealed, `adopted` the one the frame installed. A set's `serial` is its identity, a buffer's
`version` an `org::BufferVersion`, and a `contentEpoch` a journal position.

-   **Contents.** A new version holds what its registration says (`GrowableContents`): Fresh (nothing; its writers write it whole),
    Zero (zero-filled through the uploader before it turns ready: the fade states, the reported words, the tree wind) or Capture
    (laid out from immutable state; no DCLF buffer uses it now).
-   **Writers fill what they did not fill.** Every writer of a growable buffer keeps a `FilledVersion` or `FilledContents` for it
    and, on a mismatch with the version the set names, writes whole. No adoption callback resets anything. The index pool lays its
    indices out again, and sends its first indices whole, into any version the update did not fill (`IndexPool::indicesFilled`,
    `firstsFilled`).
-   **Capacities come from the named units**, never an owner's field: the shadow slots' sequences and bucket counts, the view
    blocks, the views' sequences and the index pool. Every view's plan is a requirement on the very entry its recording resolves
    (`RequireView`, `PlanViewBuckets` from the one `MainLayout`), and `Seal` refuses a set that does not hold its requirements, so
    no shape indexes past its buffer.
-   **No fixed draw limit.** Every sequence buffer is required to hold every draw the scene's tracked objects can produce
    (`SceneDrawBound`). A bound past the device's `maxIndirectSequenceCount` or the sort's 2^20 ranks is a hard failure
    (`CheckSequenceLimits`), never a silent drop.
-   **The index pool's room** is the geometry indices and a quarter more (`PoolSlack`), grown a quarter past that (`Headroom(25)`), not to a
    power of two: the pool copies the scene's indices, DCLF's largest table. A pool the frame found fragmented publishes that version's serial
    (`IndexPool::fragmentedAt`), and the next make requires a version newer than it (`RequireNewer`).
-   **Latch blocks** are the set's (`SceneBufferSet::RegisterLatch`, once): the main latch, the main segments' latched-copies blocks,
    the shadow latch, zeros and latched-copies block, and each view's latch and zeros. The producer keeps only their layouts
    (`RevisionLatchLayouts`); the reserves grow them (`ReserveMainLatch`, `ReserveShadowLatch`, `RequireView`), and
    `RequireLatches` requires each block at its layout. Another layout is a new block, so a frame in flight never reads one laid
    out anew.
-   `CS_DCLF_TABLE_START=small` starts the tables, slots and latch layouts small, to exercise every growth.

## Epochs and the graph

### Revisions and recordings

Each epoch is submitted from the selected scene revision's recording (ORG's revision-driven epochs). The commit writes the frame's
values into the revision's shape - its latch layout, bucket plan and map, latched copies - and hands the epoch the installed
payload's parts by value. A commit builds nothing, prepares nothing and compares nothing.

-   **Revision inputs** (`RevisionInputs`, one immutable post, latest wins): the main, shadow, reflection and scene resources, the
    graph's build and heaps, the targets and shadow-format generations, raster state count, shadow candidates, occlusion layouts
    (`OcclusionLayouts`), the main epochs' viewport and block sizes. `PostRevisionInputs` posts it when anything moved;
    `RevisionShapesKey` keys on it. The revision code (`RevisionProducer`, `SceneRenderer/Render/Revision/Producer.cpp`) reads only its
    request and this post.
-   **Shapes from revision inputs** (`SceneRenderer/Render/Main/Resources.h`): a segment's shape (`PassFrame`) is a function of what the
    revision names (versions, draw bound, pipeline set, lookups) and engine setup (viewport, frame block sizes), never of a frame's
    values. Max counts come from the scene's draw bound, never a frame's draws; shadow capacities from `ShadowBoundsOf`. The shadow
    shape is made from predicted view layouts (`ShadowViewLayout`: slot, mode, target, slice, rectangle, raster state): every
    placement, which `DecideShadowCoverage` predicts before the lights' `Render`, then the occlusion maps', placed
    over their whole targets at setup (`ShadowEngine::PlaceOcclusionMaps`).
-   **The revision assembler** (`AssembleRevision`, ORG's `RevisionAssembler`): one fragment per slot (the versions, a shape per
    epoch and shadow or occlusion variant, a recording per epoch). An unchanged fragment is inherited, so an unchanged revision is
    cheap. A failed or dropped recording (dropped by a graph build) makes the revision again.
-   **Recording reuse** (ORG): an epoch's recordings are kept per frame slot and submitted again while
    their shape holds; no code in a pass's `Record` runs per frame. Measured: host ticket preparation median 186 to 43 us. Kept
    recordings carry no Tracy GPU zones or ORG pass timestamps, so DCLF's GPU time is measured by frame time and Tracy.
-   **The ticket rule.** A pass's prepared invocation holds only what its recording depends on; everything a commit knows goes into
    a buffer the commit uploads (`TreeWindFrameRow`, `FadeFrame`). The passes dispatch every slot the buffers hold and the shaders
    stop at the row's count. A pass's revision is its buffers' named-version serials plus a shape, never a per-frame counter. A
    breach cost about 2.6 ms a frame of re-prepared tickets.
-   **A graph per epoch.** Each segment of the epoch order is a graph of its own (ORG's
    `extern/OpenRenderGraph/docs/persistent-epochs.md`), built from the same extensions with only its passes and their resources. A
    graph condition names the epochs it changes, so a cell or pipeline switch rebuilds those epochs alone, with no device wait. In
    the phase-2 tour, a condition change rebuilt epochs 3, 1, 2, 6 and 8 in 0.04-6.75 ms and kept light culling's.
-   **Open epochs.** An epoch leaves every resource as its last use left it, and the next takes it from there through ORG's ledgers
    (admitted at submission, predicted from the frame before). Only DXVK's images go back to their home state, on the graphics queue.
    -   The render thread's admission, handoff and commit cost about as much as closing each epoch would.
    -   The handoff lists a predicted plan needs are recorded once per frame slot and submitted again.
-   **In-stream epochs.** The async epochs' graphics work runs inside DXVK's command list ("Ordering against
    D3D11" in `render-graph.md`). DXVK's list is split only where a segment waits for compute work that waits for the stream: 1.3
    times a frame, the Z-prepass's compute entry, against 6 when every epoch was enqueued behind it.

### One epoch for every shadow view

Anything per shadow view is a dispatch or a pass inside the one shadow epoch, never an epoch of its own: one epoch per view cost
4.4-6.0 ms a frame (3.5-5.1 ms of it ORG's compile, prepare and record), against 1.65 ms for the same four views in one epoch. A
shadow view slot the shape holds with no view this frame gets a zero latch (no dispatch, no draw), counted as `slots kept with no
work` (`ShadowEpochs.cpp`). A shadow view's pipeline-map offset carries its latch slot's base (`LatchBlock::Offset(slot) + row`),
as the dispatch's `LatchOffset` does.

The culling is one dispatch for all of the epoch's views (`ShadowBuildDrawsPass`, BuildDrawsCS's `ShadowViews`; the occlusion maps'
views are rows of it): a compute pass costs 12-25 us almost whatever its work. The dispatch is two-dimensional, x over the inputs and
y over the views, a thread building one input for one view with the view's own latch and outputs, which a per-epoch table names
(`ShadowBuildView`: the view's latch within the frame slot's region, its slot's sequences, count words and bucket counts; published at
preparation by `org::PreparedTablePublisher`, its SRV and rows in the push constants' `sequencesIndex` and `countIndex`). Not a loop
over the views in each thread: BuildDraws is latency-bound, and the loop took the four views from 20.9 to 36.1 us. Each view's slot is
written as a dispatch of its own wrote it, so the views' draws, counters and readbacks are unchanged. The groups are the epoch's
(`ShadowLatchLayout::BuildDispatchOffset`), written by each commit for the variant it submits: x the list's inputs over 64, y its
views (`ShadowBuildRows`, the rows the pass's table holds unless a slot is past its bindings; a y past the rows does nothing). A zero
latch's `drawCount` of 0 skips its view.

### Queues and submission

-   **Async compute.** DXVK creates a compute-only queue and never submits to it; the interop exports it
    (`DxvkOrgInteropDeviceInfo::computeQueue`), and the host adopts it as BasicRHI's compute queue (`src/RenderGraph/RenderGraphRuntime.cpp`).
    DXVK's stream signals a host timeline at the epoch's place, which the epoch's first compute submission waits for, and waits
    for the compute queue after the epoch (`RecordDeferredEpoch`, render-graph.md "In-stream epochs").
-   ORG lets a pass leave the graphics queue only when every resource it touches is `QueueSharing::Concurrent`; every graph buffer
    is. Uses of a buffer are ordered after its last write, and a write after every use since (`OrderUse`). A texture's uses stay
    serialized.
-   **Two passes run on the compute queue, a frame ahead**: fade state (`fades.state`, `cs.dclf.z.fade-state`) and tree wind
    (`tree-wind.next-frame`, `cs.dclf.z.tree-wind`), both in the Z-prepass epoch. Each writes one of two buffers by frame parity
    and the frame's draws read the other, the frame before's. Not in-epoch compute with its consumer right behind it, because
    that makes two cross-queue hops: fade state inside the Z-prepass chain raised the depth segment from 0.986 ms to 1.110 ms.
-   **Order on the compute queue.** It runs in order, and a batch signals only when all of it completes. The Z-prepass epoch
    therefore puts the member portals' queries (which phase 1's build reads) first, right after the latched copies and the
    texture transforms. The next frame's state (tree wind, the fade roots' portal batch and states) goes after phase 1's build,
    beside the depth draws. The fade events' copy is last. Scheduled before the member portals, the next frame's state held the
    build behind tree wind and the whole fade chain. The epoch's copy passes (tree LOD's counts, the visibility and fade events'
    readbacks, the shadow cull counters) prefer the graphics queue. The graph's copy queue is a transfer-family queue,
    where each would add a cross-queue hop and, inside an in-stream epoch, a split of DXVK's list.
-   **ORG's own queues take `dxvkLockQueueSubmissions`**, not DXVK's submission lock. The compute, copy and
    upload queues are ones DXVK never submits to. DXVK holds `dxvkLockQueueSubmissions` around each of its own `vkQueueSubmit`
    calls and never across a present; its submission lock is held through presents, and frame generation's present waits there
    for the frame's GPU work, which may wait for a compute batch or an upload still to be submitted: taking that lock deadlocks
    frame generation.
    Some lock is needed: a compute submission of only semaphore operations overlapping DXVK's submission
    thread faulted the GPU at VA 0 (under the lock, 0 losses in 40 startups).
    Queue-level calls (`LockQueue`) and graphics submissions from other threads still take DXVK's submission lock. The stream's
    wait at an epoch's end is on `computeExit`, a semaphore every compute submission signals that lives as long as the device (a
    graph rebuild destroys the graph's own timelines).
-   ORG's resource tracking world (flecs) has one owner at a time (`ECSManager`): every change is posted to a wait-free queue and
    applied by whoever drains it.

### Explicit DGC preprocessing and pipeline set versions

DCLF's colour classes are device-generated commands (`vkCmdExecuteGeneratedCommandsEXT`); the Z-prepass, the shadow views, the views'
depth and the draw families use plain indirect draws, and so do the colour ranges drawn by buckets.
-   **Without pipeline sets** (`DrawPipelines::DeviceGenerated` false: AMD's RDNA2 driver 2.0.353 has DGC with no pipeline binding
    stage, Intel none) the classes get no sets or signatures and the GPU path draws every colour range by buckets: the plain switches
    are ignored, and a key whose pulled colour pipeline fails fails its build and stays native (`BuildPulledColour`), so every set
    index with draws has a bucket. A class call reaching a recording is skipped and logged (`CallDrawable`). The first-person forward
    part has no buckets; the CPU pipeline's forward site draws it. Without counted draws (`GpuDriven`, BasicRHI's
    `IndirectCommandsFeatureInfo::countedDraws`) every cell draws CPU-driven (`GpuPipelineSupported`).
-   **The pulled colour stages index descriptors per draw without `NonUniformResourceIndex`** (the instance names the draw). On an
    RX 6600 (driver 2.0.353) a probe that marked every pixel wave holding several draws' pixels marked none, in 171 Lighting
    pipelines over a view of many abutting draws, GPU-driven and CPU-driven alike: the driver does not pack draws into
    one wave there.
-   **Explicit preprocessing.** The main colour signature (pipeline index, push data - the rows, the object word and the
    geometry's two vertex buffer views, a pad and the rows' five block addresses, twenty-four words - index buffer,
    DrawIndexed; no vertex buffer arguments:
    `DrawPipelines::Impl::CreateSignature`, `SceneRenderer/Gpu/Pipelines/MainPipelines.cpp`) is created with `explicitPreprocess`. Each recording site keeps a never-submitted state list per frame slot (`PreprocessStates`,
    `SceneRenderer/Render/Main/FrameLayout.h`) holding the same BeginPass, heaps, layout, topology and push data as the execution, because
    `vkCmdPreprocessGeneratedCommandsEXT` is recorded outside a render pass but snapshots its state. Sites: the main segment, the
    forward epoch, each view's forward part. Why: implicit preprocessing cost NVIDIA about 170 us of idle GPU per call (colour pass
    1.54 against 2.10 ms).
-   **One execution set per state class.** An indirect execution set's pipelines must share every static and dynamic state, the
    fragment output interface and the use of FragDepth and SampleMask with its initial pipeline
    (`VUID-vkUpdateIndirectExecutionSetPipelineEXT-None-11040`, `-11147`, `-11098`, `-11086`). A pipeline's state class
    (`StateClassKey`, `DrawPipelinesImpl.h`) is everything but its shader modules, over both variants: rasterizer, depth-stencil and
    blend state (write masks included), targets, and its pixel stages' outputs, exports and depth deferral. Each class has its own
    set per variant and its own signature (`SetVersion::ClassSets`), and a pipeline its index in its class's set; the latch's class
    map turns a draw's set index into its class and index (`SetClassOf`, BuildDrawsCS). Every DGC range is split per class: the
    main range (the pipeline sort runs inside each class's sub-range), each decal group (every present class holds the group's
    slots; a decal writes a zero-count filler in the classes not its own, so nothing stale executes), the terrain groups and the
    forward range (ranked back to front within a class). Each (range, class) is one preprocess and one execution, classes in
    creation order. Why: with one set, about half the sessions on NVIDIA drew decals with another class's state. Cross-class order
    in the forward range and a decal group is not the engine's ("Accepted differences").
-   **Pipeline set versions** (`SetVersion`, `ShadowSetVersion`, `SceneRenderer/Gpu/Pipelines/DrawPipelinesImpl.h`): a frame shape holds the
    version its handles belong to; the pipeline lane writes new pipelines only into a version nothing references, at indices that
    version never held, then publishes an immutable `PipelineCatalog`. The frame start takes the newest and binds its set version
    for the whole frame. No recording reads or sizes preprocess memory against a set being written; when every version is held,
    admissions wait a frame.
-   **Profiling.** Every pass is a `VK_EXT_debug_utils` region named after it (`cs.dclf.*`). Nsight bills DGC draws' time to the
    barrier before them; use frame-level numbers.
-   **The draws are not slower than the native batches they replace** (measured, Save5): colour 1132 against about 1206 us,
    Z-prepass 364 against 387 us, shadow maps 2.02 against 2.08 ms. The remaining GPU gap is compute and fixed costs.

## GPU culling

### The scene list and view masks

Every view reads one list per publication: the installed payload's inputs part, laid out as `[entries | main frame inputs | shadow
frame inputs]` (`PayloadVersions::regionCount`, `mainInputsAt`, `shadowInputsAt`). A `DrawInput` is 64 bytes (`GpuLayouts.h`).

-   **One entry per object** (`ResidentRegion`). The main build writes its main part: the pipeline and rows words, the flags
    (`kInputDrawable`), the decal ordinal and the main view bits (`SetMainPart`). The shadow build writes its words into the same
    entry: the caster key, each occlusion map's key, the shadow material row and the shadow view bits (`SetShadowPart`). An entry
    stays while either part holds it (`sideOf`). The frame inputs after the entries are what each build keeps out of them: decals
    without a slot, face shapes and other second-stream positions.
-   **The view mask** (`DrawInput::ViewWords::mask`, the `kView*` bits in `SceneRenderer/Render/Resources/GpuLayouts.h`):

    | Bit | Name | Meaning |
    | --- | --- | --- |
    | 0 | `kViewMainCull` | a main-camera visibility candidate (the depth segment's inputs) |
    | 1 | `kViewMain` | drawn by the main camera (the set's main phase) |
    | 2, 3, 4 | `kViewSunCaster`, `kViewSpotCaster`, `kViewPointCaster` | the sun's cascades, the other clamped views, the paraboloids |
    | 5, 6 | `kViewSkyOccluder`, `kViewPrecipOccluder` | the occlusion maps (Features/OcclusionMaps) |
    | 7 | `kViewReflection` | the water reflection's faces (Features/Reflection) |
    | 8, 9, 10 | `kViewDecal`, `kViewForward`, `kViewRefraction` | the colour segment's decal slots, forward range, refraction range |
    | 11 | `kViewFirstPerson` | the first-person view (Features/FirstPerson) |
    | 12 | `kViewWater` | the colour segment's deferred ranges ([Deferred ranges](#deferred-ranges)) |

    A shadow entry carries the views of the modes that hold it (`ModeViewBits`). A feature's bit is checked against Core's
    (`Extensions::ResolveViewBits`, `Features/Manifest.cpp`).
-   **A view is its bits.** Each view's latch names its view bits (`BuildDrawsLatch::viewBits`), and `BuildDrawsCS` drops an
    input whose mask has none of them before reading anything else. The Z-prepass reads `kDepthViewBits` (`kViewMainCull`), the
    colour pass `kColourViewBits` (`kViewMain | kViewDecal | kViewForward | kViewRefraction | kViewWater`), a shadow view its mode's bit (the
    sun's and the spot lights' cascades apart). A shadow view also names the key word it reads (`KeyWordOf`): the caster key or
    its occlusion map's key, with the shadow row for its material.
-   **Main segments.** One build makes both segments' payloads. A pair is drawable only when both segments' shader variants are
    given what they read, so a member is drawn by both or by neither (`<- SEGMENT SPLIT` otherwise).
-   **Every view scans the whole list.** Measured against per-view lists: no frame-rate cost (median 102.4 against 103.9-106.3 fps).

### BuildDraws

`BuildDrawsCS.hlsl` culls the inputs and writes the indirect draw sequences (`Culled`, `Occluded`, `MainFrustumRejected`). The
candidates are the whole tracked active set; the engine's verdict is no input. `CS_DCLF_CULL=off|frustum|occlusion` (default
occlusion) seeds the live toggle.
-   **Frustum.** The bound's world AABB is projected corner by corner and rejected only when all eight corners are outside one clip
    plane. The tests are on homogeneous coordinates before any divide, so corners behind the eye count, and an object wholly behind
    the camera fails the near plane. A view's world-space cull planes (`CullPlaneMask`) are tested first; `MainFrustumRejected`
    then applies the portal program the root is culled through ([Portals](#portals)).
-   **DCLF projects with the engine's jittered ViewProj, bit for bit** (identical to the native main pass's b12).
-   **Final verdicts in phase 1.** Past its fade-out distance and not in view last frame, an object's draw is dropped
    (`FadeDistanceOf`, `kObjectFadeTest`; frustum-stamp bit 31, `kFrustumFadeHidden`, keeps it dropped while it stays past the
    distance); a tree above the frame's height limit draws nothing (`kObjectHeightTest`, as `BSTreeNode::OnVisible`); a member
    whose owned fade root's latest serviced `OnVisible` stopped is dropped (`kFadeVerdictServiced` without `kFadeVerdictDrawn`).
-   **The visibility stamp.** Depth phase 1 writes the frame's stamp for every candidate inside the frustum into
    `cs.dclf.frustum` (the frustum alone, never the HZB). Decal, forward and refraction inputs, which the colour segment culls,
    are stamped too (`kStampOnlyViews`: the stamp only, no draw, no visibility word, no counter). The buffer is never cleared: a
    stale stamp is not the frame's. The stamps feed [the visibility events](#kaccumulated-from-visibility-events).
-   **The engine is an oracle for the frustum test only, not for occlusion.** Its occlusion (planes, boxes, rooms and portals)
    keeps hidden geometry, so "engine kept, HZB rejected" is the expected win.

### Two-phase occlusion and the HZB

Occlusion is two-phase, in the depth segment's tail (`SceneRenderer/Render/Passes/CorePasses.cpp`):
1.  `core.z.build-draws` (phase 1) tests against last frame's HZB;
2.  the depth draw (`main-view.z.depth`);
3.  the HZB is rebuilt (`gpu-occlusion.hzb`);
4.  `core.build-draws-phase2` and the features' phase-2 passes (`tree-lod.cull-phase2`) retest phase 1's rejects against the new
    HZB;
5.  `main-view.depth-phase2` draws the rescues.

Phase 2 runs only while the HZB exists and the cull mode tests occlusion (`PassContext::PhaseTwo`). The colour segment draws exactly
the set the Z-prepass decided (the per-object visibility words), depth-tested EQUAL.

**The graph's conditions** (`SceneRenderer/Render/Epochs/GraphConditions.h`): what a frame needs decides which passes exist, since every pass
costs its dispatch and barriers with or without work. `IndirectDraws::BuildPoint` refreshes them before it builds, and a change
rebuilds the graph there, so a frame's passes always match its conditions.
-   **Interior** (`PassContext::Interior`): the current cell is an interior. Grass's and tree LOD's passes are left out (their culls,
    arguments, counts and the views' face culls). Their draw families already decide nothing to draw without content.
-   **Two-pass occlusion**: the cull mode is occlusion (`dclf:cull=`, `CS_DCLF_CULL`). Without it, the HZB and the whole phase 2 block
    are left out, and the depth epoch is portal and frustum culling, the prepass, then colour. Every phase 1 HZB test asks
    `Draws::OcclusionTested`, which also requires the graph built with the HZB pass, so no cull reads a stale pyramid.
-   Both save GPU ranges more than frame time: an interior's culls and phase 2 block are short, and phase 2 rescues little there.

**The HZB** (Features/GpuOcclusion: `HzbPass.cpp`, over OMS `Passes/HzbPass` and its `Hzb.hlsl`; the test is OMS's
`ORGModuleServices/HzbTest.hlsli`, shared by BuildDrawsCS and TreeLodCullCS):
-   Raw NDC depth, max reduction (the farthest surface). Mip 0 is half the next power of two of the depth. Texels past the rendered
    area read far (1.0); outside the domain or a level read 0 (the reduction's identity). UVs are scaled for the padding
    (`HzbView::UvScale`).
-   Built in one dispatch by AMD's FidelityFX SPD (`ffx_spd.h`, vendored unchanged): one group per 64x64 tile writes mips 0-5, and
    the last group (counter `cs.dclf.hzb-counter`) carries on to the end; a domain wider than 4096 texels splits into dispatches of
    six levels. 44 us against 97-98 us for per-mip dispatches.
-   The test projects the bound's cube, picks a mip whose four taps cover it, and compares with `kDepthMargin = 1e-4`, because the
    HZB holds stored depth under the viewport range while the bound is in raw clip space. `HzbScreenExtent` keeps any bound with a
    corner at w <= 1e-4.
-   The HZB leaves the first-person model and the rooms' stencil draws out (fewer occluders, never more).
-   Without the feature, or when its program fails, culling is frustum-only.

### Draw outputs

-   **The colour segment** writes DGC sequences (`DrawSequence`, 136 bytes, `SceneRenderer/Scene/Model/Records.h`: the pipeline index, the
    five-word Constant argument, vertex buffer slots 0 and 1 - slot 1 a face shape's positions - the index buffer and
    DrawIndexed). The main buffer's ranges (phase 1 and colour, phase 2, one per decal group) travel in `BuildDrawsConstants`
    (`phaseTwoBase`, `decalBase`, `decalStride`). Each indirect draw's max count is its epoch's own draws, grown as a power of two
    so the recording settles.
-   **The sort by pipeline** is a counting sort (`DrawSort`, OMS `SortScatter.hlsl` and `Passes/PrefixSumPass`): BuildDraws
    stages each sequence and counts it per pipeline; the prefix sum turns the counts into each pipeline's first slot; the scatter
    writes each sequence at its pipeline's first slot plus its rank (the rank word: pipeline in the top 12 bits, rank in the low 20;
    `kSortRankLimit = 1 << 20`). It covers phase 1 and the colour segment, not phase 2's rescues. Not for the shadow views:
    sorting them gained no measurable draw time and the scan costs more than it saves.
-   **The Z-prepass** draws with plain `DrawIndexedIndirectCount` per bucket; the buckets are the depth pipelines' groups
    (`ZPipelineKey`: the pulled stages' SPIR-V and the depth variant's cull, depth write, compare and bias; the pixel stage is left
    out when it cannot defer the depth test, `FragmentDefersDepth`). The slots-to-buckets map is in the latch
    (`BuildDrawsLatch::bucketMapOffset`); a slot without a published pipeline maps to no bucket. Decals and layers get no
    Z-prepass capacity, and the Z-prepass has no sort. Plain draws took the depth segment from 0.953 to 0.906 ms. Not the Z-prepass
    split into opaque and alpha-tested calls: it only added a call (0.46-0.47 against 0.35 ms).
-   **The index pool** (`Draws::IndexPool`, `SceneRenderer/Render/Resources/IndexPool.h`, `IndexPoolCS.hlsl`) copies every geometry slot's
    16-bit indices into one buffer, so plain draws bind a single index buffer; the Z-prepass and the shadow views share it.
    `UpdateIndexPool` follows the geometry log with its own cursor, and the frame's first drawing commit reassigns the logged
    slots' ranges before its draws. Ranges are per slot, never shared by buffer address (DXVK reuses a freed address at once:
    sharing drew another mesh's indices after cell loads), and every logged slot gives back its range before any new range is
    handed out. A revision records the Z-prepass twice, the second without the pool's dispatch (`RevisionShapes::depthWithoutIndexPool`):
    the depth commit submits that one when its own update gave out no range (the shadow epoch's took the frame's, or none changed).
-   **Depth range.** DCLF draws both main epochs with the main pass's viewport depth range (`[0, 0.999998]`,
    `SceneRenderer/Render/Main/FrameLayout.h`), not the engine's depth pass's (`[0, 0.999968]`), so their depths agree.
-   **Winding.** BasicRHI's `frontCCW` has D3D's meaning on both backends; DCLF passes the engine's own winding
    (`DrawPipelines::Impl::EngineFrontCCW`, and the view's state for shadow pipelines). Cross-backend gaps are closed in the RHI.

## Ownership

A frame draws an object only while the installed publication claims it, and the publication's payloads draw every claim. The engine's
render of the world is not entered (the frame driver, `RenderGraph/Native`, runs CS's own passes), so there is nothing to
withhold. The phases DCLF claims for are a capability (what DCLF has set up, `Coordinator::SetCapability`; the shadow
state catalog is enumerated at setup), not the views a frame happens to have.

### Toggles

The menu's toggles (`SceneRenderer/Settings/Toggles`: the cull mode, the pipeline, the CPU pipeline's options and plain snow's sparkle)
change while the game runs, applied at adoption.
-   A writer edits the requested set and commits it (`Toggles::Commit`) as an event on the `DclfToggles` frame variable. The
    frame revision that carries it applies it at its Begin (`Toggles::ApplyAdopted`), and the frame
    inputs carry the applied set to the scene side
    (`FrameInputs::toggles`): the whole scene pass evaluates, commits and publishes under that set (a `ToggleSnapshotScope` over
    `RunSceneWork`), and the publication carries it (`ScenePublication::toggles`), its revision made for it
    (`RevisionProducer::toggles`).
-   The frames keep the installed publication's set (`FrameToggles`, `Toggles::InstallFrame` at `HandOverAtFrameStart`): until one
    committed under the new toggles is installed they draw and cover exactly as the installed one's toggles say, and
    nothing is withdrawn.
-   `ActiveToggles()` is the pass's set inside a scene pass and the frame's everywhere else; the scene side's producers that run
    outside a pass read the newest (`SceneToggles`).
-   A classify input (`Api/ClassifyInputs.h`: a CS feature switched on or off that holds objects back) drops the cached
    verdicts at the next pass.

### The entries DCLF has whole

`EntryOwnership` (`SceneRenderer/Handoff/EntryOwnership.{h,cpp}`; always on, no switch or toggle). An entry is a reference's root. No engine cull
runs for the main camera, so DCLF makes what the engine's cull of a root would leave on it: `kAccumulated`, the fade, the tree
update. It makes them only for a root it knows whole.
-   **The plan** is made on the coordinator from the mirror (`PlanFromMirror`) and travels with the candidate. It judges nodes and
    geometry by their `OnVisible` slot (vtable `0x34`, read at install: `WideOnVisible`). Accepted: `NiNode`'s (and subclasses that keep
    it), `BSMultiBoundNode`, `NiSwitchNode` (non-root, followed by event), `NiBillboardNode` (DCLF turns what is under one itself),
    `BSOrderedNode` (DCLF orders forward members itself), a fade, leaf or tree node at the root only; geometry: `BSGeometry`,
    `BSDynamicTriShape`, `BSSubIndexTriShape`, `BSSegmentedTriShape`. Anything else is rejected, and the report names the class.
-   **Admission by readiness alone.** An entry is admitted once every DCLF member it shows is in the frame's set (`RunAdmission`,
    `Cut::pendingAdmission`). Only events check it: a new snapshot's entries, an entry a member joined, and, retried each frame, an
    entry with a member not tracked yet. Admission carried across snapshots is keyed by the root's member set (`MemberSignature`).
-   **The update** runs in the game half as the casters are selected (`Update`): it takes the adopted candidates and the switch
    changes, plans only the entries that moved, admits, and tells the observers which roots came and went
    (`Api/EngineEvents.h`: fades, tree wind).
-   The render side and the main thread read only the adopted publication and published tables, never the coordinator's live maps.

### kAccumulated from visibility events

No engine cull runs for the main camera, so the `kAccumulated` bit (NiAVObject flag bit 26) of the owned roots is DCLF's to write,

#### What kAccumulated means

The bit DCLF writes means what the engine's main-camera cull means: in the main camera's view (frustum, plus the portals and
occlusion planes PortalViews reproduces), not app-culled, and for a geometry, not under a root whose `OnVisible` stops (faded
out). DCLF's HZB occlusion is not part of it, because the engine's cull has none. Its readers are the animated references' update
gate (`FUN_1402cff60`), the tree clock (`BSLeafAnimNode`), and the dynamic lights' receivers (every level down to the geometry).
-   A root's bit keeps the engine's meaning: the engine sets it on a faded-out root too; readers test the fade themselves
    (`FUN_1402cff60`: `currentFade <= 0`). "Not faded out" applies only to the geometry.
-   A root without a portal program follows `BSCullingProcess::Process1` (`FadeStateCS.hlsl`, `FrustumInView`, `EngineInView`):
    preprocessed roots (bit 12) pass unless `kNotVisible`, always-draw roots (bit 11) pass untested. A preprocessed root is tested
    against the main camera's frustum alone (the actor pre-cull's test, `BSFadeNodeCuller`), never a room program.

#### The visibility events

`VisibilityEventsCS.hlsl` (pass `core.z.visibility-events`, after both phases; `SceneRenderer/Render/Passes/VisibilityEvents.cpp`) turns the
verdicts into change events. A root's verdict is FadeStateCS's `kFadeVerdictInView`; an object's is depth phase 1's frustum stamp,
which carries the fade drop (`kVisibilityBitFadeHidden`). One thread per root slot, then per object slot, compares the verdict
with its last reported word and appends only changes after a header (count, run stamp, reset epoch). A root's word is keyed by its
listing's generation; an object's by its slot. A change that does not fit stays unreported and is appended again next frame; the
overflow count grows the list. Nothing is dropped or capped.

The GPU's words and the decoder's verdicts are two halves of one state, so they start again together:
`VisibilityReadback::resetEpoch` is raised when a world ends and when the reported words grow, the depth commit writes it into the
list's header, and each reported word carries the epoch it was written in. The pass takes a word of an earlier epoch as never
reported, and the decoder drops its verdicts at the first batch of a new epoch.

**The readback** (`SceneRenderer/Render/Readback/Readbacks.h`, a `RenderGraph::RunReadback` list, `VisibilityReadback`; `Visibility.cpp`):
the readback pass copies the whole list into its stable run's region, in the buffer set of the revision's list capacity. Sets are
append-only and kept (a kept recording may name any of them). The depth commit (`RunReadback::CommitList`) reads the region's last
run first (its lease retired; DCLF waits for nothing), then stamps the list header with the run's stamp and arms the region with its
frame and tables. A region is read only when its copy holds the stamp of the run last committed there.
Batches are heap copies, never dropped, decoded in frame order by one task on DCLF's executor, never joined. A frame whose epoch did
not run is counted missed; the GPU appends its changes again. Only the render thread lets go of a batch's tables. The same
list scheme carries the fade write-back's events. The decoder keeps `RootVisibility` per root slot and `ObjectVisibility`
per object slot, applying each batch against its own frame's tables.

#### kAccumulated written by DCLF

-   **The write rule** (`PrepareWrites`, from the newest batch's tables). For every listed root, every geometry under one (layers
    excepted) and every plain entry root (an entry with no fade root: a reference's root or a terrain block's multibound node), the
    bit is set when the slot was in view in either of the last two decoded frames, when a root's listing has no verdict yet, or
    when a camera cut has no batch of its frame or later decoded yet; otherwise it is cleared. Only changes from the last write are
    written; a full write follows a reset, a cut's first batch, or a refresh request. A plain entry root is visible when any of its
    geometries is. A geometry DCLF does not draw (no main input) is not written.
-   **The camera cut** (`SceneRenderer/Render/FrameDriver.cpp`, `kCutDistance` 256 units, `kCutTurnCosine` 30 degrees; `IndirectDraws::NoteCameraCut`):
    until a batch of that frame or later is decoded, every DCLF-written root and its geometry is set.
-   **The write** (`IndirectDraws::WriteAccumulated`, at [Main::Update's entry](#mainupdates-entry)): an atomic read-modify-write on
    `+0xF4`, skipped when already right. For each geometry written visible, the nodes between it and its root are set too
    (`SetChain`). `CellRoots`: every non-hidden child of the object root is set at the entry. Coming into view the write lags the
    GPU verdict by the readback's frame slots plus one frame; going out of view is covered by the two-frame window.
-   `IndirectDraws::AccumulatedVerdict` keeps each listed root's last-written verdict (`rootVerdicts`), for the tree manager's list
    loop.

### Room visibility, the tree list, the actor stamp

The engine's other readers of cull results are answered by DCLF, so none depends on a cull that no longer runs:
-   **`Main::IsRoomVisible`** (`Features/Portals/RoomVisibility.*`): its three calls (managed nodes, `Actor::UpdateRefLight`,
    `FUN_140771520`) are detoured. While DCLF runs and a set is published, the answer is `RoomVisibility::DclfAnswer` from the
    newest `PortalViews::VisibleSet` (the walk's rooms, the shared nodes of crossed portals, and the shared node of every portal of
    every popped room; immutable once published, lock-free by `VisibleSetHold`). With DCLF off the engine answers.
-   **The tree manager's list loop** ([Owned trees off the tree manager's animation list](#owned-trees-off-the-tree-managers-animation-list)).
-   **The actors' animation stamp** (`Features/Actors/ActorRate.cpp`, `UpdateActorRate`, at `afterWrites`): for each high actor whose
    3D's world bound is inside any of the last scene frame's shadow views (the sun's full-frustum planes and cascade culls, a spot
    light's planes, a point light's sphere), it stamps the skin property's `lastAccumulatedFrameCount` (`+0x80`, via
    MiddleHighProcessData `+0x178`) with this frame's `gFrameCounter`. No cull result is read. Why: the engine stamps it only in its
    depth and shadow registrations, which do not run.

### Accepted differences

-   **Lag.** An object joins DCLF a frame or more after it appears, and is not drawn until then. A leaving member is drawn from its
    retained record until the publication without it is installed. A structural change (material, pipeline) shows when its
-   **Shading is sampled at the frame start**, so a value written while the frame renders (a controller on the animation job) is drawn
    from the next frame.
-   **Cross-class order in the forward range and the decal groups.** A DGC call executes one state class
    ("One execution set per state class"), so the forward range is drawn class by class, back to front within a class. A decal
    group is drawn pipeline by pipeline in the engine's pass order (its plain buckets, `LayOutSetClasses`), each pipeline's decals in
    the engine's order; pipelines of one pass, and the classes of a group without plain buckets, keep no order between them. Overlapping blended draws of different classes can composite in
    another order than the engine's; order-independent transparency will replace the sort.
-   **Fade verdicts lag one frame** (fade state runs a frame ahead). The engine's readers of a node's fade see it at the write-back's
    milestones, not every step.
-   **Tree clocks always advance**, while the engine advances only visible trees within its budget, so out-of-view trees' phase
    differs (measured: the engine's clock runs at 0-1x the GPU's, by fraction in view).
-   **Equal-depth pixels across compilers.** The native shaders (FXC through DXVK, invariant positions, fused `precise` mads) and
    DCLF's (DXC) differ by a few D24 units on near objects. No correctness gate may depend on the two compilers agreeing bit for
    bit; DCLF owns the depth of what it draws. HLSL shared by both must not depend on a degenerate division, which the compilers
    round differently (`GetTerrainShadow` divides only where the penumbra exceeds 1e-3); input parity cannot catch such a
    difference.

## Shading: materials, constants, rows and bindless

### The material port

Material records are ported, not evaluated by the engine (`SceneRenderer/Shading/MaterialPort.h`, `MaterialPortVanilla`, `MaterialSources`,
`GeometryPort`): a record is `MaterialPort::Evaluate(MaterialSnapshot, MaterialFrame)`, `SetupMaterial` reconstructed as a pure
function that runs on any thread. The scene lane keeps the newest capture per material and evaluates records itself
(`RefreshMaterialRecords`, `RewriteCapturedMaterials`). The engine's evaluation runs only as parity (`<- MATERIAL PORT`).

Where each material input comes from (`SceneRenderer/Shading/MaterialSources.h`):
-   the material's own fields: the write captures;
-   `TexcoordOffset` (VS 11): the frame's, patched on the GPU ([Texture transforms](#texture-transforms-and-frame-variables));
-   the shader object and globals (PS 6, `SnowRimLightParameters`, `CharacterLightParams`, `LODTexParams.z`,
    `LandscapeTexture5to6IsSnow.zw`): one evaluation per signature (`MaterialSources::Signature`, `ApplyFrameComponents`),
    written only when `FrameComponentsWitness` moves (`RefreshMaterialSignatures`);
-   `IBLParams` (PS 29) and `FogColor`'s colour: read by no Lighting stage and drifting with the time of day, so a record keeps its
    first value (`KeepUnreadFloats`, `KeepTechniqueFog`); re-versioning them re-resolved every pair every frame. `IBLParams` comes from
    the `BSLightingShader` object, not the material. The forward stage does read `FogColor.w`, the fade (`invFrameBufferRange`), which
    the record keeps too: it read 0.8333 throughout one exterior session, and nothing checks that it never moves;
-   the character light's t11: a frame register (below); the record keeps only its sampler modes. `CopyFrameComponents` copies t11
    whole, because its index is -1 while a cell loads.

**Feature textures.** Every register a feature's material setup binds is a material-record feature texture (TruePBR's t80-t91,
Advanced Skin's t71/t74; `MaterialRecord::featureTextures`, `Extensions::FeatureTextureRegister`); an unlisted register falls
through to the frame record, which is empty there (TruePBR terrain was drawn black in shadow). Advanced Skin's are
`Skin::MaterialTexturesOf`, one rule for its hook and for DCLF; Extended Translucency's material model is
`ExtendedTranslucency::MaterialModelOf`, likewise.

**Supported techniques.** Parallax occlusion (7) and multilayer parallax (11) are supported (`IsSupportedTechnique`);
`SetupTechniqueDescriptor` ports the remap (7 draws as 0 unless the global at `0x142035500` is set, 18 as 9 unless the one at
`0x142032fdb` is). The Lighting shader instance is the engine's (`kLightingShader`); a registered Lighting pass naming another
shader is `<- LIGHTING SHADER`.

### Frame components and the geometry port

-   **PerGeometry blocks are ported** (`FrameView::RefreshFrameConstants`, `SceneRenderer/Scene/FrameView/FrameConstants.cpp`):
    `GeometryPort::PipelineGeometryConstants` makes a pipeline's block from the frame's sample without running engine code. It is made
    whole when the slot is new, at the first refresh, or when the pipeline inputs move; otherwise
    `GeometryPort::RefreshFrameValues` writes the per-frame values in place (the sun, the ambient, the ambient specular, and
    `EyePosition` by the port's rule). `MakeNewPipelineConstants` makes a new pipeline's block on the coordinator, so it is in the
    publication that makes the slot drawable. SSE Engine Fixes' BSLightingAmbientSpecular patch (PS 6 written in SetupGeometry) is
    detected by its instruction and ported.
-   **The tables copy the frame's eye into every pipeline whose `SetupGeometry` writes `EyePosition`** (`WritesEyePosition`).
-   **Technique rows** are the coordinator's (`TechniqueRowFor`, `RefreshTechniqueRows`, `Tables::techniqueConstants`);
    `EvaluateTechnique` reads only `TechniqueKey`, pure over `FrameGlobals::technique`, once a frame per key.
-   **Constant tables come from SPIR-V reflection** (`ConstantTableOf`, `SpirvReflection`) of DCLF's own modules; ShaderCache's
    tables are the parity (`<- CONSTANT TABLE`).
-   **Constant blocks are compared bit for bit** (`ConstantBlock::SameBits`): components the engine does not write hold
    `kUnwrittenBits`, a NaN, and upload as zero.

### Frame constants

-   **The pass-wide blocks** (`SupplyFixedBlocks`, `SceneRenderer/Render/Epochs/MainEpochs.cpp`): the PerFrame block from CS's frame camera, SharedData
    and the feature data from CS's state. No bound D3D11 constant buffer is read.
-   **`ConstantMirror`** (`SceneRenderer/EngineAccess/Capture/ConstantMirror`) keeps CPU copies of the structured buffers the main pass binds at t16 and
    up and the graph does not supply (CS's dynamic ones), fed by the immediate context's Map/Unmap and UpdateSubresource.
-   **The frame lighting** (`DCLFFrameLighting`, PS b13, frame slot `kFrameSlotLighting`): `DirLightDirection`, `DirLightColor`,
    `DirectionalAmbient`, `AmbientSpecularTintAndFresnelPower`, merged per component from the frame's evaluations, because
    techniques differ in what they write.
-   **Vertex fog** is the frame's: `DCLFFrameFog` (VS b13), latched by every main commit from `FrameCapture::fog` (`MergeFrameFog`).
-   **Extras rows** hold only static parts (LandBlendParams, TextureProj, ProjectedUVParams); the frame parts are an `ExtrasFrame`
    each main commit latches, and the shader completes them from the placement row (`DCLFTextureProjOf`).
-   **The character light's noise** is the frame register t125 (`DCLFCharacterLightNoise`, `kCharacterLightRegister`), from a
    character-light signature's live sample (`MaterialSources::CharacterLightView`). Not a second pipeline layout, because an
    indirect pipeline set needs one layout for all its pipelines (BasicRHI `IndirectPipelineSetDesc`).
-   **The sampler table** is a copy of the renderer's own D3D11 sampler states, read at its AE address (`GpuTextures.cpp`).

### Point lights without Light Limit Fix

The engine gives each Lighting pass its own point lights in PerGeometry (`SetupGeometry`'s point light routine, AE `0x1414df650`:
`PointLightPosition`, `PointLightColor`, `ShadowLightMaskSelect`, the count in `NumLightNumShadowLight`). A DCLF pipeline's
PerGeometry block is shared by every object it draws, and its template pass has the sun alone, so without Light Limit Fix (whose
clustered lights replace them) a DCLF Lighting draw had no point lights. Now:
-   **The table.** Every commit latches the frame's point lights into PS b3 (`LatchFrameRows`, `Common/DCLFPointLights.hlsli`: a count,
    then up to `kPointLightTableLights` rows of position and radius, colour, flags). The size has one source, `GpuLayouts.h`'s
    `kPointLightTableLights` (128); DCLF's program build passes it to the shaders as `DCLF_POINT_LIGHT_TABLE_LIGHTS`. PS b3 is Light
    Limit Fix's `StrictLightData` register, unused without it. The table is the light volumes contribution's
    (`Api::LightVolumesContribution::pointLights`, Features/LocalLights' `LocalShadowLights::SamplePointLights`), active while the
    "light limit fix" classify input is off. It holds the lights the engine's light selection (`FUN_1414fcf80`) can give a pass,
    valued as the point light routine writes them: the shadow lights, the selection's kept lights after the sun, with their mask
    indices; then `ShadowSceneNode::activeLights` in order, less a frustum-culled light (`+0x5C` 0xFF) or a hidden one. Colour is
    the diffuse times the NiLight's fade and the BSLight's `lodDimmer`; positions are absolute, as the object rows. The plain lights are
    captured on the game thread after the queued lights and the shadow casters (`LocalShadowLights::CapturePlainLights`, where Light
    Limit Fix's capture runs with it loaded) and handed over with the prepared world frame. The render side blends their positions to
    its presentation time, so a light on an actor moves with the body.
-   **Shadow rows first.** A shadow light has a channel (its mask index + 1) only for mask indices 0-3, the four bits of
    `DCLFLocalShadowMask`. `SamplePointLightTable` stable-partitions the rows: the lights with a channel first, then every other
    light, a shadow light with a mask index of 4 or more among them as a plain light. The shader counts a draw's first
    `ShadowCount` lights as its shadow lights and reads `shadowColor[channel - 1]` for them, so a plain row before a shadow row
    would read `shadowColor[0xFFFFFFFF]` (it did before the partition).
-   **Each draw's lights** (`DCLFSelectPointLights`, in `Lighting.hlsl` under `DCLF_POINT_LIGHTS`): a shadow light when its channel is in
    the draw's shadow mask (`DCLFShadowLightMask`, BuildDrawsCS's volumes: the engine's mask bits), then a plain light when its sphere
    meets the object's bound (the placement row's), at most seven, in the table's order. The vanilla light loop then runs with each
    light's position less the view's `CameraPosAdjust`.
-   **Its cost.** The selection's inputs are the draw's (its object's bound and shadow mask), so its result is the same for every
    pixel of the draw, but the pixel stage makes it: up to the table's 128 rows for each wave of pixels. The selection belongs
    once per object: BuildDrawsCS already selects the object's shadow lights there from the same bound, and
    the vertex stage is the worse place (the loop for every vertex, and two more flat interpolants, which cost the pulled terrain
    shader a warp of occupancy before).
-   **PS b3's place.** The shared light slot holds two blocks: its first half starts with the zero block the main shadow layout reads
    (`MainShadowLayoutPush`), and its second half is PS b3 (`kSharedLightBlockOffset`): zeroed once with Light Limit Fix loaded,
    the table without it.
-   **Accepted differences.** The engine's light assignment (`FUN_1414a1540`) fills a geometry's light list from its rooms and
    portals and in its own order; DCLF's test is the bound against the light's sphere, in `activeLights`' order, so a draw near a
    room boundary or under more than seven lights can take other lights than the engine's pass. A non-shadow light takes a landscape
    draw only when it affects land (`+0x61`), the rule the engine applies to shadow lights. First-person draws take the world's lights,
    as they do with Light Limit Fix; the engine's first-person passes take the first-person scene's.
-   **Not covered.** The Effect shader's Lighting variant without Light Limit Fix (`kEffectVariantLightingNoLlf`) stays native; it
    reads its own PerGeometry lights and could read the same table.

### Rows and bindings

**Per-object rows** (`SceneRenderer/Shading/LightingConstants.h`, read by `package/Shaders/Common/DCLFObjects.hlsli` as structured buffers by
the draw's object index):

| Register | Row | Size | What |
| --- | --- | --- | --- |
| t127 | `BindlessObject` (`DCLFObjectRecord`) | 64 B | structure only: ancestor value (Light Limit Fix's room index), record flags (bits 8-31 the fade root slot + 1), alpha test reference, LOD fade flags, an 8-word feature block (tree wind's slot and generation), bone palette offsets and rows, extras offset |
| t126 | extras | 16 B rows | the record's static extras, at its extras offset |
| t123 | `BindlessPlacement` | 160 B | FrameValues': World and PreviousWorld as absolute 3x4, bound, sun entry, LOD fade node, forward sort |
| t122 | palettes | `float4` rows | FrameValues': a skin's block holds its current then its previous palette (`PaletteRowsOf`), and particles' corners |
| t121 | `BindlessShading` | 96 B | FrameValues': MaterialData, EmitColor (w = SSRParams.w), Advanced Skin's wetness, Linear Lighting's emissive multiplier, a written mask, a feature block (tree shading) |
| t124 | tree wind | 3 `float4` an entry | [Tree wind on the GPU](#tree-wind-on-the-gpu) |
| t120, t119 | fade states, fade roots | 48 B states | [Fades on the GPU](#fades-on-the-gpu) |
| t118 | Effect soft depth | | `kPOST_ZPREPASS_COPY`'s view, for soft effects |

Records are absolute: `Lighting.hlsl` and `Utility.hlsl` subtract the drawing view's `CameraPosAdjust` (c40) and
`CameraPreviousPosAdjust` (c41) as `BonesPivot`/`PreviousBonesPivot`, `precise`. That is why one set of rows serves every view, and
why no build reads the eye. Palettes are absolute too, so the pivot comes off each bone before the blend.

**Main pass** (`SceneRenderer/Gpu/Pipelines/DrawPipelines.h`, `kDrawPush*`):
-   **per draw:** twenty-four push words (`kDrawPushWords`, all of them the Constant argument: the sequence's bytes 4-99): the
    pipeline row's address (words 0-1), the material row's (2-3), the object word (4), the geometry's vertex buffer view (5-8:
    address, size, stride) and its second stream's (9-12), a pad (13: BasicRHI needs a pushed address 8-byte aligned), then the
    rows' blocks: PS b0 (14-15, pipeline row + 256), VS b2 (16-17, + 512), PS b2 (18-19, + 768), b4 (20-21, + 1280, both stages)
    and PS b1 (22-23, material row + 256). VS b0 and VS b1 are the rows' own addresses. The layout reads every block from push
    data (`LayoutRangeSource::PushAddress`), so no row holds an address. `DCLFObjects.hlsli`'s `DCLFPushData` places its members
    on words 0-12. `BuildDrawsCS` computes the addresses from the input's `y` (`RowsOf`: the pipeline slot in the high 16 bits,
    the material slot in the low 16; `MaterialRowAddress`, which points an animated row at the frame's copy), the rows' strides in
    its constants and the tables' bases in its latch (the installed payload's `materialRowsLo`, `pipelineRowsLo`). The object
    word holds the object index (bits 0-25), the local shadow lights BuildDrawsCS selected (26-29, Light Limit Fix's
    `ShadowBitMask`) and `kObjectSunMiss` (bit 31). A sequence is 136 bytes (`DrawSequence`, `SceneRenderer/Scene/Model/Records.h`).
-   **per material slot** (`MaterialRow`, `kMaterialRowBytes` 1024): the vertex and pixel `PerMaterial` blocks (b1), then a header
    with t0-t15, s0-s15, the projected textures and the feature textures. A material slot is keyed by (material, pass descriptor),
    and the pack tables depend only on the technique, so the row is packed once for every pipeline and both segments.
-   **per pipeline slot** (`PipelineRow`, `kPipelineRowBytes` 2048): the technique blocks (b0), the PerGeometry template (b2), the
    permutation (b4), the shadow mask (t14, s14) and the vertex layout.
-   **per pass:** the frame push (binding 191, `kFramePushVS`, `kFramePushPS`): the frame slots' addresses (PS b3 shared lights, PS
    b13 frame lighting, ...) and the frame record (`DrawBindings`, 800 bytes: every other texture and sampler, and the payload's
    object and extras tables).

Row blocks sit at fixed 256-byte offsets, so a row table is an array of constant buffers; a row's header holds only indices
(and a material row's `animatedRow`), so its bytes are the same in any backing. The rows
are kept across frames (`MainRows`, a chunked `KeptArray` each): a row is written again only when its key changes (a material row
by part). Under `DCLF_BINDLESS` the PerGeometry block is per pipeline; b3 (Light Limit Fix's room index and shadow mask), b11 (the
alpha reference) and b8 (Linear Lighting's emissive multiplier) come from the object and shading rows. The permutation block keys
on the pipeline alone, because `SuppressExternalEmittance` is read only by `Effect.hlsl`. The registers' namespaced constant
buffers go through `Common/NamespacedCBuffer.hlsli`, because DXC scopes cbuffers declared in namespaces differently from FXC; its
`NSCB_ALIAS` statics redirect `RoomIndex`/`ShadowBitMask` to the object record without touching Effect, Particle, Water or RunGrass.

**Shadow views** (`kShadowPushWords`): a draw's words name its material row (`ShadowMaterialRow`, one 256-byte block: the Utility
vertex shader's `PerMaterial` b1 and the diffuse's index for t0) and the object word; pushed once per view: the view's
`PerTechnique` (b0) and `VS_PerFrame` (b12) blocks, the zero block, `SharedData` (b5), `FeatureData` (b6) and the frame record.
Shadow material rows live in one growable table every view reads (the payload's shadow rows part, `GrowableRows`); the view's
blocks go in push data. Nothing caps the materials.

**Push-data tokens.** BasicRHI's Vulkan backend splits push data into tokens of at most 16 bytes (`kMaxPushDataTokenBytes`), so the
thirteen-word draw argument is four tokens: a 20-byte token lost the device on NVIDIA GA102. The layouts' push data (the draw's
fourteen words and the frame push's: 184 bytes) must fit the device's `maxPushDataSize`; BasicRHI refuses a larger layout, and the
indirect pipelines are then unavailable.

**Scene tables.** One set of object records, extras rows and geometry rows - the installed payload's parts - and one face positions
buffer (`SceneBuffers::facePositions`, the set's) serve every epoch. The set requires the face positions at the highest face region,
and the per-object buffers - the visibility and frustum words, the reported verdicts - as one unit group at the tables' objects
(`RequireSceneTables`), so a segment or a mode never has more inputs than its buffers hold.

### Frame graph textures

A CS feature ported to ORG writes its output in an anchor epoch and publishes it (render-graph.md, "Publishing a graph resource to
other epochs"). Its integration lists the ids its register can hold (`Api::FrameTexture::graphResources`, beside `view`). One
rule then decides each read:

> A commit reads the graph resource when the view it resolved is the export of a published id its passes declared. Otherwise it
> imports the view.

`Extensions::GraphTextureIndex` is that rule. The colour commit (`ResolveFrameTextures`), the reflection faces
(`ResolveViewFrameTextures`) and grass's collision texture (`BindCollision`) all call it. The view is what the commit resolved:
the registration's `view`, or the captured view when it has none or its null view leaves the captured one. Nothing reads the
producer's state at resolve time: a commit resolves after the capture, and by then the producer may have bound something else.

-   **Declared by registration.** The colour passes declare every registered id that is published
    (`Extensions::DeclareGraphTextures`, `PublishedResources::IsRegistered`). Every id is published before the first graph build, so
    the set never grows during play.
-   **The faces** declare only the ids of frame textures with a view (`FacesGraphTextureIds`). A registration without a view reads
    null there. Their epoch is earlier in the frame than most producers', so they read the previous frame's contents.
-   **Grass** reads Grass Collision's texture (t100) from its draw row. Its main passes declare `GrassShared::kCollisionGraphId`
    (`MainDeclare`), and the depth commit applies the rule to the texture Grass Collision handed over.
-   **More than one id.** A register that can hold either of two textures lists both (Dynamic Cubemaps' t30: the reflections
    cubemap, or the environment one in frames without a water reflection). Each id is declared once, also when two registers read
    one texture (Cloud Shadows' t25 and t26).
-   **No view.** A register DCLF reads only as the captured view (Screen Space Shadows' t45, Light Limit Fix's t102 and t103,
    Terrain Blending's scene depth at t17, Cloud Shadows' self-shadowing input at t26) registers without a `view`. The colour
    commit reads the captured view, which on the producer's ORG path is its export. The local contact shadows at t21 have no
    export: their registration names its id (`graphId`), and the faces read null.
-   **The log.** Each change of path is logged once per reader and register: `[DCLF] frame texture <name> (t<n>) reads the graph
    resource '<id>' (descriptor <i>)` or `... reads its D3D11 view`; the faces' lines start `[DCLF] the faces' frame texture`, and
    grass's `[DCLF] grass collision`. A colour commit that imports a published export logs `[DCLF] t<n> reads the D3D11 export of
    the published '<id>'` once per register and id: its integration does not list that id.

LLF's culling buffers use the same idea for buffers (`Api::FrameGraphBuffers`), registered by its own extension. A buffer twin can be
published the same way, and its `indices` callback then answers with `PublishedResources::ShaderResourceIndex`.

Switching an integration when its feature is ported:

1.  The feature creates its output as a non-aliased twin (`History` or `Persistent`, or exported while D3D11 readers remain).
2.  It names the id in its ORG header (`static constexpr std::string_view kXxxId`) and calls `PublishedResources::Publish(twin)`
    after creating it and right after every `Resize`, and `Withdraw(id)` in its client's `onFailed` and whenever it leaves its ORG
    path.
3.  The integration adds the id to its registration's `graphResources`. `view` stays as it is: on the ORG path it must answer the
    export, since the rule compares views. A register with no view of its own registers without one.
4.  Check one run's log for the `reads the graph resource` line and compare `dclf:shot` images with the feature's switch on and off.

A path change mid-scene does not make new main resources. Switching paths while a cell is loaded is less tested than a run that
starts on either path: check it on AMD before a producer flips its graph path at run time.

### Object rows

The object row (`BindlessObject`) is 64 bytes, structure only; what moves per frame is in the placement and shading rows. The shaders
read it as the structured buffer at t127, indexed by the draw's object word. Reading it as a constant buffer at its address instead
(a per-draw push address written by `BuildDrawsCS`) was built and A/B'd on the RTX 3090 Ti with the camera turning: colour 1.03
against 1.02 ms, shadow views 1.98 against 1.94 ms, Z-prepass depth 0.286 against 0.277 ms. The constant buffer was no faster on any
pass, so it was not kept.

### Vertex pulling and identical positions

-   **No input assembly anywhere.** Every DCLF vertex stage pulls its attributes, so no DCLF pipeline has vertex input state, no
    signature has vertex buffer arguments, and every layout is `PF_None`. Why: vertex input is static pipeline state, which every
    pipeline of an execution set must share (`VK_EXT_device_generated_commands`), and the main set's pipelines span every vertex
    layout. The decode is the engine's input layout for the vertex layout (`GpuLayouts.h` and the shader decode): each attribute's
    stream and offset from the layout, the element's format, and the input assembler's (0, 0, 0, 1) for an attribute the layout lacks,
    without a load (`DCLFHasAttribute`, `DCLFPull*` in `Common/DCLFObjects.hlsli`).
-   **Device-generated draws** (`DCLF_PULLED_VERTICES`: Lighting's and the program families' vertex stages, both variants): the
    geometry's two vertex buffer views come in the draw's push data and the vertex layout from its pipeline row
    (`DCLFPushedVertexLayout`); `SV_VertexID` is the geometry's vertex index (the index pool's indices, vertex offset 0). A
    particle effect keeps its own pull (`DCLF_PARTICLE_PULL`). What a stage reads is a mask kept by hand from its defines
    (`ShaderPrograms.cpp`, `VertexAttributesOf`, beside `DCLFPulledInput` in Lighting.hlsl and Effect.hlsl, "must match" on both
    sides); a key whose vertex layout lacks an attribute in it fails its build (`CheckVertexAttributes`) and its objects stay native,
    as the engine's input layout made the build fail before.
-   **Pulled stages** (`DCLF_PULLED`; `PulledLightingSource` rewrites Lighting's source): the Z-prepass and the shadow views' vertex
    stages find their sequence by `SV_InstanceID` and decode the attributes from the pipeline row's vertex layout
    (`PipelineRowHeader::vertexLayout`); the Z-prepass and shadow views draw with plain indirect draws and fetch their own indices,
    vertices and per-draw words. The PerTechnique, PerMaterial and PerGeometry blocks become statics assigned from the rows, and the
    permutation block `Permutation.hlsli`'s statics (`DCLF_PULLED_ROWS`). `CheckPulledBindings` rejects any row binding.
-   **The Z-prepass and the colour pass compute bit-identical positions**, because the colour pass tests EQUAL: both Lighting
    builds decode through one function (`DCLFPulledInput`) and shade through one (`DCLFShade`), and `viewPos` is `precise`
    (`DCLF_PRECISE`); they remain two SPIR-V modules. 8-bit UNORM attributes decode through `DCLFUnorm4` (the product by 1/255,
    corrected by its fused remainder), exact for all 256 values, as the native draws' input assembler converts them; `x / 255.0` is
    an ulp off on 126 inputs and striped foliage. The shadow views' pulled Utility stages use the same decode.
-   `DCLF_DEPTH_ONLY` (the Z-prepass pixel stage) returns right after the alpha test, so it reads only what the discard needs.
    Its alpha terms (`MaterialData.z`, the property's alpha times its fade, and the alpha test's reference) come from its vertex
    stage, flat (`DCLFDepthAlpha`): they are the draw's, and computed per pixel (the object and fade rows, `DCLFAlphaFade`) they were
    most of the stage's instructions (in Dragonsreach the Z-prepass's pixel stages ran 17.5M a frame, 7.2M with them flat, native's
    3.0M). The
    main layout's vertex run starts at t117 for it (`kMainVertexTextureBinding`: the fade seeds, roots and states).

### Shader programs and pipelines

-   **DXC for DCLF's programs** (`SceneRenderer/Gpu/Pipelines/ShaderPrograms.cpp`): SPIR-V, HLSL 2018, `vs_6_6`/`ps_6_6`, binding shifts,
    CS's `ShaderCache::GetCompileDefines` plus `DCLF_ORG`, `DCLF_BINDLESS`, `DCLF_BINDLESS_DRAW` (always), `DCLF_PULLED`,
    `DCLF_PULLED_ROWS`, `DCLF_PULLED_VERTICES`, `DCLF_DEPTH_ONLY` and the families' own. CS's game shaders stay FXC.
-   **Precompile.** CS's initial compilation workers also request DCLF's SPIR-V stages through ORGModuleServices; requests made
    before ORG setup are retained until `SetupResources`, and stage futures are shared by descriptor, stage and source family. An
    on-demand compile or pipeline build later is a warning naming what the precompile missed ("on-demand SPIR-V compile",
    "on-demand pipeline build" with `NearestKey`'s difference). `CS_DCLF_SHADER_DEBUG` (on) embeds debug info and copies the HLSL
    beside the log; it also makes identical code distinct modules, so the default build has more Z buckets.
-   **Shadow pipelines** are the pipeline lane's (`PipelineCatalog::shadowEntries`, `shadowSetVersion`); `ShadowRasterStateId` stays
    on the render thread (the capture uses an id at once) and posts the append-only list. A commit's readiness reads the modes and
    states its lookups resolved, never the render thread's.
-   **Opaque pipelines take their blend state from the engine's state for their write mode** (`DrawPipelines::Impl::ReadEngineState`,
    write modes 1 and 10), never the default blend state. Decal and forward state comes from the engine's own state objects,
    captured inside the deferred pass (`DrawPipelines::CaptureEngineStates`), because Community Shaders swaps the blend table for its
    deferred variants there. An attachment the pixel stage has no output for gets write mask 0 (`SpirvReflection::outputLocations`),
    as DXVK builds the engine's pipeline.
-   **Textures** (`EnginePorts/Textures/GpuTextures`): one import per SRV, made stable in DXVK and imported into BasicRHI without ownership, with
    the layout DXVK reports (`DxvkImageImport`: SHADER_READ_ONLY for a sampled colour image, DEPTH_STENCIL_READ_ONLY for depth,
    simultaneous access only in GENERAL), with a view in ORG's shader-visible heap; a null SRV reads zero through a
    null descriptor. `Request` (any thread) never imports on the caller: the import thread answers, and a draw whose texture is
    pending is deferred (it stays the engine's), because marking an image stable is a synchronous DXVK CS chunk and view creation
    blocks in the driver (up to 20 ms measured while streaming). `ResolveBinding` imports inline only for the frame's textures. A
    failed sampler creation is logged once and returns no index, so the draws that need it are skipped (`GpuTextures::Sampler`).
-   **Buffers**: `dxvkGetInteropResourceInfo` (`src/RenderGraph/DxvkOrgInterop.h`) returns the Vulkan handle and device address and
    marks the resource stable. Buffers the game can map are rejected (`Ineligible::UnstableBuffer`; `Coordinator::NoteUnstable`
    counts them by cause and logs the first 16, `[DCLF] unstable buffer:`). A cleared slot's import leases
    go to the next execution committed and are held until the GPU retires it: DCLF draws game buffers through buffer view refs over
    their device addresses, which DXVK does not see (a released chunk's memory once went to the next streamed buffer while a submitted
    pass still drew it). A lease's ref is a view pair of the VkBuffer's BasicRHI import (`RenderGraph::ImportBufferRef`), shared by the
    chunk's buffers and held by the lease.
-   **RenderDoc**: with `renderdoc.dll` loaded the device has no `VK_EXT_descriptor_heap`, so the render graph cannot start and DCLF
    is off for the session, with the reason logged.

## Fades and LOD cross-fades

### Fades on the GPU

Fades are DCLF's: DCLF draws every pass of a member, a fading member's included, with the alpha taken from its
root's fade (Features/Fades; `SceneRenderer/Scene/Model/Records.h`, `FadeRootStatic`; `FadeStateCS.hlsl`).

-   **The fade roots.** Each fade node a member draws under gets a slot (`FadeRootStatic`, written by Features/Fades' coordinator
    component, `Features/Fades/FadeRoots.*`; every record lists its root, `ListFadeRoot` / `UnlistFadeRoot`). The coordinator's half
    is the mirror's: the radius, `fadeAmount`, near and far, `+0x109`, and the root's plan (`kFadeRootFade`, `kFadeRootLeaf`,
    `kFadeRootTree`, `kFadeRootOther`). The LOD distance scale (`lodScale`) is `powf`/`logf` computed on the CPU with the engine's
    CRT, because the GPU does not round them the same way. Every listing and every refresh of an input takes a new `generation`; a
    tree's LOD switch selecting past child 0 is an input (`kFadeRootTreeLod`), kept current by switch events; a placement snap
    reseeds the root (`ReseedFadeRoot`).
-   **Seeds at the frame start.** The node's own state and values are a seed the render thread samples at `FrameValues::Kick`,
    before the frame's culls update the node (`FadeState::StaticOf`, `FadeSeedItem`; a root sampled later in the frame is a step
    ahead). Each slot has two seed rows (`kFadeRootSeedOdd`, toggled by every listing, reseed and ownership change), so a new seed
    never writes the row the installed generation reads. FadeStateCS merges the seed of its generation (`MergeFadeSeed`) and skips
    a root whose seed has not arrived. The seeds are Features/Fades' registered FrameValues pool.
-   **The pass** (`fades.state`, `cs.dclf.z.fade-state`) runs on the compute queue in the Z-prepass epoch, one thread per root.
    Once a frame, a root the main camera's cull would visit gets its class's `OnVisible`: the tree height test, the leaf LOD step
    (`FUN_14147b110`, `FUN_14147a430`), the fade update and the tree LOD fix-up. Its state rows (`FadeNodeState`, 48 bytes,
    BSFadeNode's own fields) are its own, reseeded when the generation differs. The verdict bits are `kFadeVerdictInView`,
    `AboveLimit`, `Serviced`, `Drawn` and `Animated`. The frame inputs come from `FadeFrame`, a one-row buffer the depth commit
    writes.
-   **A frame ahead.** It publishes every root's state into one of two outputs by scene-frame parity (`FadeScene::fadeStatesOut`);
    the builds read the frame before's (`FadeScene::FadeStatesRead`, through `BuildDrawsLatch::fadeStatesIndex`). A zeroed output
    reads as the root's listed state. Verdicts therefore lag one frame.
-   **The engine's cull test, repeated** (`EngineInView`): Process1's node flags first (always-draw bit 11, preprocessed bit 12,
    bit 20: `kFadeRootAlwaysDraw`, `kFadeRootPreprocessed`, `kFadeRootPreprocessHidden`), then the root's room portal program
    ([Portals](#portals)), or the frustum alone (`kPortalNoProgram`). Without the compound-frustum test the GPU stepped the fade of
    roots behind occlusion planes, which the engine leaves alone: two copies of one state machine stay equal only on equal inputs.
-   **The C++ port** (`Features/Fades/FadeState.cpp`) is the same state machine, instruction for instruction: operation order,
    `MINSS`/`MAXSS`, and the unordered cases of the comparisons. `FUN_14147a430` takes the LOD output as a float in XMM1.
-   **Animated references' fade updates.** `UpdateAnimationJob` runs `FUN_1402cff60` -> `FUN_14147a160` for an animated reference the
    cull did not reach. `Hooks::AnimatedFade` records the nodes and inputs; the batch is stamped into `fadeAnimated`, and FadeStateCS
    applies that many updates before its cull test (`kFadeVerdictAnimated`). The CPU port does the same (`FadeState::AnimatedUpdate`).
    The game half drains the queue into its frame ticket (`TicketPart::AnimatedFades`, an immutable `AnimatedBatch`); a ticket no
    render took folds its batch into the next one. The render side reads the ticket's copy, once per ticket (a repeat steps
    nothing), and neither thread waits for the other.
-   **Who follows it.** FadeStateCS is authoritative for every root DCLF draws under. Phase 1 drops an input by its root's serviced
    verdict; where the published state did not service the root, the fade-out distance test applies (`kObjectFadeTest`). Shadow
    views drop a caster while its root fades (`RootFading`); `ShadowCasterReject` takes the material's alpha alone and reads no
    node.
-   **Every draw's alpha takes its root's fade** (`DCLFAlphaFade`, `DCLFObjects.hlsli`). The member's shading row holds the
    material's alpha; the object record names the root (`recordFlags` bits 9-31 = root slot + 1); the frame record binds the states
    at t120 and the static rows at t119. A generation-0 row means no fade. The Z-prepass reads the same row, so it tests the same
    alpha.
-   **Blended fades** (hint 9). While a member's fade node is fading (the mirror's `currentFade` below 1) and the fade is not a
    screen-door fade of an unblended property, the engine draws its pass in geometry group 7 (`FUN_1414b3390`, right before the
    blended list): blended with the alpha property's mode, else mode 1; depth tested, never written; no shadow bits, no depth pass.
    DCLF follows it with the binding. The synthetic pass gives such a member hint 9 (`BlendFading`, `MakeMembershipPass`),
    and `DeriveForward` makes it a forward key with that state, so the forward epoch draws it while the fade lasts. Each member lists
    its fade node in `propertyDependents`, and the mirror apply marks the node changed when `currentFade` crosses 1 or its door byte
    changes, so the members bind again at the start and end of a fade. The binding lags a publication at each end, while the alpha is
    near 1.
    -   **Two differences from the engine.** A fading part writes depth when its property has `kZBufferWrite`, and a fading root's parts
        sort as one group at the fade node's centre, last child first (`StoreForwardSort`). The engine writes no depth there and relies on
        its group 7 order to hide an actor's back parts. Sorted by each part's own bound with no depth, DCLF's faded NPCs drew their
        head as a dark mask over the hair and under the mouth (the "black face" seen on NPCs fading in after a cell load), and no
        fixed order hides both. Checked with `dclf:npc-alpha` at 0.9 and 0.5 against the engine (`dclf:actors=0`) in the Bannered Mare.
    -   **Not a difference: shadow lights.** A fading pass has no shadow lights (`numShadowLights` 0, measured on the engine's own
        pass), so Light Limit Fix ignores every shadow-casting light for it, the engine's draw and DCLF's alike. An NPC fading in by
        a shadowed hearth is lit by ambient and the unshadowed lights alone, in both.
-   **The alpha test's reference** takes the fade, as the engine's does (`FUN_14150bae0`: `int(threshold * property alpha) / 255`):
    the pixel row scales it by the faded alpha (`DCLFPixelObjectRowOf`), so a fading cut-out keeps its shape.

### DCLF as the single fade writer

Every listed root is `kFadeRootOwned` (its members follow FadeStateCS) and `kFadeRootWritten` (DCLF is its one fade writer;
`Features/Fades/FadeRoots.cpp`).
-   `Features::Fades::FadeWrittenByDclf(node)` is the one predicate, reading the tables published at `Main::Update`'s entry
    (lock-free, immutable, held until the next entry; `Features/Fades/FadeWriters.h`).
-   **The engine's other writers skip written roots.** The animation gate's fade update (`Hooks::AnimatedFade`, the call of
    `FUN_14147a160`) still notes the update for FadeStateCS's animated batch but does not call the engine. `BSFadeNode`,
    `BSLeafAnimNode` and `BSTreeNode::OnVisible` are detoured at their entries (`FadeOnVisible`, `LeafOnVisible`, `TreeOnVisible`)
    and for a written root keep the engine's control flow (children, height test) without any store. Detours, not vtable slots,
    because subclass tables and `FadeState::PlanOf` compare the slot with the engine's addresses.

### The fade write-back

The engine still reads the nodes DCLF writes: the tree LOD's instance hiding (`BGSDistantTreeBlock::UpdateBlockVisibility`), the
animation gate and the next listing. So FadeStateCS's
milestones are written back onto them (`Features/Fades/FadeRecords.h`, `FadeScene.h`, `FadeWriteBack.cpp`).
-   For each root DCLF writes, FadeStateCS appends a `FadeEvent` to `cs.dclf.fade-events` when its milestone changes from the one in
    `cs.dclf.fade-reported`. The event carries root, generation, flags, `currentFade`, `levels` (`+0x152 | +0x153 << 8`) and `blend`
    (`+0x14C`). A milestone is faded out, fading or faded in, combined with the leaf LOD level (`+0x152 & 0xF`) and transition
    (`+0x153 & 0x70`), so a level step and its settling are events; blend steps are not. A root that is not stood in has parts the
    engine draws, which read the node's fade, so while it fades each of 32 fade steps is a milestone too.
-   The `fades.events` copy pass takes the list to the host on a `RunReadback` list (one region per stable run, read then stamp,
    buffer sets kept, growth by `Wanted`); the depth commit writes the list header whether or not anything is appended
    (`FadeCommit.cpp`).
-   `KickFadeWriteBack` (a task on DCLF's executor posted at the frame start when none runs, never joined) judges the batches in
    frame order against the frame's immutable tables, dropping stale generations, roots no longer written, and anything older than
    the last event taken.
-   `WriteFadeStores` makes the stores on the main thread at `Main::Update`'s entry: the fade, the flags' fade bits
    (`kFadeFlagMask`, atomically), and for leaf and tree roots the blend and levels (`+0x14C`, `+0x152`, `+0x153`). It pushes a
    mirror update, not a fade event. With DCLF off the stores are dropped.
-   **A fade stored on the CPU** and reported (`SWF_EVENT_WRITTEN` with `SWF_FIELD_FADE`) seeds the root's GPU state again, in a new
    generation. Milestones of the older generation may still be on their way, so the stores drop them (`FadeStoredSince`).
-   **The LOD metric** (`+0x144`) changes with every step of the camera, so it is no event. Its one reader left in the engine,
    `BSPSysLODModifier::Update`, scales a particle system's emission and sizes by it: the modifier's hook (`Features/Fades/FadeWriters.cpp`)
    stores the metric for the last frame start's main camera on the node first (`FadeState::MetricNow`). Left stale, a system whose node
    was last written from afar would never emit.

### LOD cross-fades

While a root crosses LOD levels (`+0x153 & 0x70` is not `0x20`), the main views also draw the engine's hint-10 copy, DCLF's way
(`BuildDrawsCS.hlsl`).
-   FadeStateCS steps the level and the blend; BuildDraws adds what level L+1 draws and level L does not
    to a main view's draws, marked `kObjectCrossfadeCopy` (object word bit 30), with the cross-fade factor (`+0x14C`) as alpha.
-   The engine's stencil test (mode 0xB, ref `int(blend * 31)` GREATER than the stencil) is taken as the exterior's (stencil 0),
    so the copy draws while `int(blend * 31) > 0`. DCLF draws it in both the Z-prepass and colour; the engine draws it in the
    G-buffer only.
-   SE's settings never start a crossing; the path exists for load orders that do.

### Skins as one mesh

The engine draws a skin partition by partition, because its palettes held few bones. A skin's partitions index one vertex buffer and
the whole skin's bones, so DCLF draws them together (`SceneRenderer/EngineAccess/SkinMesh.h`): one geometry slot, one draw.

-   **Capture.** `SkinMesh::Capture` reads a partition set once, in a capture: the shared vertex buffer, each partition's CPU indices
    and its LOD byte. Every geometry on the set shares the mesh. A set whose buffers can't be used is refused with a reason, which
    the log gives ("skin shape not drawn").
-   **Lists.** `SkinMesh::ListOf` gives the index list for a set of shown partitions (a `BSDismemberSkinInstance`'s flags; a missing
    flag counts as shown). It is made once and kept with the mesh. A single drawn partition is the engine's own index buffer. The
    bytes are staged when it is made, and the next graph submission copies them before its own work, so new armour is drawn whole
    in its first frame. When the flags change, the object takes another list's slot in the same walk.
-   **LOD.** The engine picks partitions by the table at `0x14202a030` from the pass's LOD row and the partition's LOD byte. It is
    cumulative, so the list is sorted by LOD byte and each level draws a prefix (`SkinIndices::LevelEnds`,
    `GeometryDraw::lodEnds`). The engine's order stands within a level. A kMeshLOD skin under a fade node carries `kRangeLod`, and
    each drawing dispatch takes the level from its root's FadeStateCS state (`LodLevel` in BuildDrawsCS, `LodMask` on the CPU).
    A dispatch without the fade buffers draws level 3, as every other skin does.
-   **Nothing shown** is a chain of no slots (`kRangeChain` with a count of 0): still a member, with no draw.
-   **Skinned decals** (blood) share their target's skin but draw their own renderer data, so they have no such mesh.

`SkinIndices.h` holds the rules without the engine; `DclfSkinIndicesTests` compares them with the engine's rule per partition.

## Object classes

Each class is a feature (`Features/<Name>/`) on Core's contracts ([dclf-layout.md](./dclf-layout.md), "The extension points").
A class is DCLF's once its feature registers it.

### Opaque Lighting objects

The base class: `BSLightingShaderProperty` geometry under a tracked category node, eligible by `Eligibility.h`, drawn opaque or
alpha-tested in the Z-prepass and the colour pass, and cast into every shadow view the caster rule admits. Static and dynamic
references, multibound content, harvestables and switch-node leaves are all this class; skins, trees, actors, faces and LOD are
the same path with what their classes add.

-   **IsBeastRace** is per object (Integrations/SubsurfaceScattering: `kObjectBeastRace`, `kRecordBeastRace`), modelled as
    Subsurface Scattering sets it today, for faces only.
-   **Hair with ProjectedUV** is drawn without the projection (`HairProjection`, `DrawnPassDescriptor`): `SetupGeometry` writes the
    projected-UV constants for every technique but Hair, so natively they are stale for Hair.
-   **Terrain's vertex stride** is the vertex description's stride nibble times four (CommonLib's `GetSize` leaves landscape data
    out).
-   **Multi-index shapes** (`BSMultiIndexTriShape`, type 7) are classified as tri-shapes; their second pass is a pass layer
    ([Decals and pass layers](#decals-and-pass-layers)).

### Ordered nodes

A `BSOrderedNode` orders only its leaves' blended passes. The engine registers its opaque leaves in its normal opaque path
(`OnVisible` `0x141503970` opens a culling group; `ProcessJob` `0x140e28af0` gives the group to hint 1 passes alone), so DCLF draws
them in the main phase like any leaf. A blended leaf under one (the alpha property blends or material alpha < 1; `OrderedLeaf`) is
DCLF's; waterfalls' `OrderedRenderingNode` and hay are the
common cases.

**The ordered-node interleave.** The sort key is `BindlessPlacement::forwardSort` (placement row 9): `FrameValues::SampleRow`
(`StoreForwardSort`, `SceneRenderer/Gpu/FrameValues.cpp`) walks a blended leaf's parents to the nearest
`BSOrderedNode` (exact type) and stores its live world bound centre, with w the leaf's ordinal (1 + its index among the node's
geometries, depth first in child order); 0 otherwise. BuildDrawsCS sorts such a draw at its node's centre and stages a group hash
of the centre's bits and the ordinal in the unexecuted `instanceCount` and `vertexOffset` words. A billboard under an ordered node
is a billboard. The centre moves when the node's other children do (a fire's or waterfall's particle systems update every frame)
with the leaf still, so a blended leaf under an ordered node is a mover (`PerFrameTraitsOf`'s `kTraitMoves`), keyed by its ordered
node too (`KeysOf`): Features/Particles' snapshot names the system's nearest ordered node to FrameValues alone (`MoveReach::Placements`).

### The forward epoch

Blended Lighting objects are drawn by DCLF's forward epoch (Features/Forward: feature, hooks, passes, epoch).
Core keeps the ranges, the `kRasterForward` bits, `ForwardSortCS`, the shared epoch's submission, refraction's pipeline and
`DeriveForward`.

-   **The epoch** (`forward`, `Segment::Forward`, trigger `blended.draw`) shares the colour epoch's shape and counts for the frame's
    claims while the class is on. The trigger is the blended draw point (`Features/Forward/ForwardPoint.cpp`, `NativeBlendedDraw`): the
    post-resolve calls it before the water under water, and after it otherwise. `SubmitForwardEpoch`
    submits through `IndirectDraws::SubmitSharedEpoch`, only after this frame's colour epoch.
-   **Classification** (`SceneRenderer/Shading/LightingDescriptors.cpp`): a translucent Lighting property (blending, or material alpha below
    one) that is not a decal, a layer or Terrain Blending's gets `forward`, its blend mode (`AlphaBlendModeOf`), depth flags from
    `kZBufferTest`/`kZBufferWrite`, and the forward pixel descriptor (no Deferred). Object flag `kObjectForward` (bit 31); raster
    flags `kRasterForward`, `kRasterForwardDepthTest`, `kRasterForwardDepthWrite` with write mode 11; `AdditiveLighting` in the
    permutation for a destination-one pair. The synthetic membership pass is hint 1. View mask `kViewForward` alone: never a
    depth segment input (the engine's blended draws write no depth before the opaque ones).
-   **Pipelines.** A forward key is a main `PipelineKey` executed through the colour signature: the engine's blend on the first
    attachment, the others masked off; depth LESS_EQUAL when tested, written with `kZBufferWrite`.
-   **The range** has two halves (`MainLayout::forwardCapacity` each, every draw the forward slots can produce, a power of two):
    staging and sorted. BuildDrawsCS culls each forward input once in the colour segment (frustum, then the rebuilt HZB) and appends
    each visible draw to the staging half via count word 32.
-   **The sort** (`ForwardSortCS.hlsl`, `core.forward-sort`, in the colour epoch after the pipeline sort): one thread per staged draw
    computes its rank - farther first; at one depth a plain draw before an ordered group's; then group, ordinal under the node,
    object index, first index (stable whatever the atomic append gave) - and writes the sorted half with `instanceCount` 1 restored.
    O(n^2) in the visible forward draws, keys read through groupshared memory a tile of 64 at a time.
-   **FrameParams.z.** The forward draws read the colour epoch's blocks, but the engine raises `FrameParams.z` (PerFrame c42) between
    that commit and the blended draw, and Lighting's forward stage needs it to apply its fog and fade. So the colour commit's pixel b12
    carries the value from the last blended draw (`NoteBlendedFrameParams`). Measured at the blended draw: `.z` was the only one of
    the block's 180 floats that differed. The colour epoch's own Lighting is all Deferred and does not read it.
-   **The draw**: the CPU pipeline's forward site (`core.forward-direct`) culls, sorts and draws the forward family, in either
    pipeline (below). The GPU range, sort and draw described above were deleted in simplification 4.4: the colour dispatch gets
    `forwardCapacity` 0, so the build stages no forward draw.
-   **The ordering contract.** DCLF's blended objects draw after the water, effect groups 10/11/12/7 and everything opaque, sorted
    back to front among themselves, and before every blended pass the engine still draws. Exact against additive engine passes in
    front; wrong by an engine pass's contribution where it lies behind a DCLF surface. Not after the engine's, because an alpha-over
    DCLF surface would then cover an effect in front of it. DCLF owns blended Lighting, the Effect port's meshes, particles, particle
    shader geometry and billboards. Particle shader lanes draw after the others ("Particle shader geometry").
-   **The forward family on the CPU (always).** There is one forward
    pipeline: the CPU pipeline's. CPU mode routes every view through it, and the GPU-driven graph routes only the forward family: blended
    draws, refraction and first person's forward part. Why: a GPU sort can only sort within a pipeline, because a draw's pipeline is fixed
    by the range it is in, and those lists then draw in creation order whatever their depth. Smoke drew over the log in front of it, and
    no fixed order of the lists is right: flames in front of logs and smoke behind them interleave. The GPU forward passes were deleted
    (simplification 4.4). Both forward epochs must record at execution (`RenderGraphRuntime::RecordsAtExecution`: guest's in-stream
    epochs, native's inline recording); otherwise `UpdateGraphConditions` stops the game.
    -   **What is shared.** `Direct::ColourCommitted` makes the views, pool jobs run `CullBatch`, `ForwardReached` is the trigger,
        `RecordForwardSite` sorts and records on DXVK's CS thread, and `core.forward-direct` is the late pass, in both modes.
    -   **What differs, by `FrameSlot::ownsEpochs`.** False in a GPU-driven frame: the slot is one of `State::forwardSlots`, never waited for, and
        retires by a `SubmittedRetirementPoint` taken at `EndFrame`, not by a frame signal. It takes no host frame slot, and no site opens
        but the forward family's. The graph runs the epoch itself, so `ForwardReached` hands the run to the late pass in DXVK's stream, ahead of
        the execution (`HandOffRun`); in native mode directly, as the epoch records the pass inline during its submission. ORG records a
        pass per frame only at execution, so this needs the epoch in the stream (guest) or inline recording (native). Without
        this frame's cull frame nothing is handed off and the frame draws no forward objects (`FORWARD SKIPPED` on the `[CPU]` line),
        because the recording would otherwise wait on a later frame, which a frame's start may wait on this frame's GPU work for.
    -   **Root state: a read-only observer (`KickCpuFrameState`'s `a_observer`, `Features/Fades/FadeCpuStage.cpp`).** `FadeStateCS` stays the fades'
        authority. The stage steps only the roots the set's lanes name, in states of its own (`observerStates`), and sends and reports nothing:
        no pool upload, no write-back events, no binding switch (`CpuRootStatesFor` stays false), no visibility diff
        (`CullFrame::reportsVisibility`, no portal tests). It takes the animated batch `SampleFadeInputs` took the frame before
        (`KeepAnimatedBatchForObserver`), since only one can take it. It feeds `LodMask` and refraction's verdict.
    -   **The set.** Each snapshot has a forward-only `ViewBatchSet` (`ViewBatchInputs::forwardOnly`: a full build of the family's lanes, all
        movers). It makes the same `ListBuilder` decisions as the incremental lists, with fresher spheres.
    -   **What the GPU still does.** `core.forward-sort` stays for **the decal buckets**: it sorts their pairs into the half the
        plain draws read, so without it plain decals draw nothing. The colour dispatch gets `forwardCapacity` and `refractionCapacity` 0, so the
        build stages no forward draw. The shape keeps both, for the epoch's `empty`, `PrepareRefraction` and the layout. First person's forward
        slots map to no bucket in the GPU-driven graph (`ViewForwardSlotsOf`, its colour epoch in the stream).
    -   **First person**. `DepthCommitted` in a GPU-driven frame opens no site. It
        only culls the hosted view with that commit. `FirstPersonColourReached` hands off to `view.direct`, which records the forward part alone.
    -   **Accepted differences against the GPU path.** No HZB test: the depth test still hides the pixels, at the cost of their overdraw. Frustum
        by sphere (the CPU cull's). LOD selection reads the observer's this-frame state while the shaders read `t120`, the GPU's state a frame
        behind, so the two can briefly disagree around a level change, and animated updates reach the observer a frame late.
    -   **Checked:** a campfire and a decal spot match DCLF off. The LOD skin path and the refraction lane are not yet compared
        against DCLF off. In Whiterun the path draws a few hundred draws a frame, with tens of microseconds of culling on the pool
        and a few hundred of recording.
-   **Views.** Main camera and first person's forward part. Shadow views draw no blended Lighting: the caster rule rejects
    alpha-blended properties.

### Refraction

Lighting geometry with `kRefraction` or `kTempRefraction` (heat haze, streams, invisibility).
-   **What the engine does.** Refraction has no colour pass: `GetRenderPasses` builds one Utility `RenderNormal` pass (hint 4, group
    5) after the refraction LOD fade (`fRefractionLODFadeStart`/`End`, result in the property's `+0x104`). `FUN_1414b4860` draws group 5
    after the world into `kREFRACTION_NORMALS` (RT 13), cleared to (0.5, 0.5, 0, 0), depth tested not written, no blending (write
    mode 2). The warp is the image-space `ISRefraction.hlsl`, which samples the image after the world is drawn.
-   **DCLF draws it in the forward epoch, after the blended draws** (the forward site's refraction view, `core.forward-direct`):
    clears the imported normals to (0.5, 0.5, 0, 0) and draws the refraction lanes, testing the main depth. The epoch then sets the engine's begun and drawn flags (`0x1435ef130`,
    `0x1435ef131`), which ISRefraction's `IsActive` reads.
-   **Classification.** A refraction property (not a decal, layer or Terrain Blending's terrain; material alpha above 0) gets
    `refraction` and `forward` (blend 0, depth tested, not written), `kRasterRefraction` and its falloff and clamp bits; membership
    pass hint 4; view mask `kViewRefraction`. A refraction object is also dropped under a fade root FadeStateCS found stopped.
-   **Record and range.** `DCLFRecordFlags` bits 2-7 (`kRecordRefraction` and its falloff, clamp, no-normals, vertex-colour and
    two-sided variants, `RefractionRecordFlagsOf`; other records use some of these bits for flags of their own); the shading row
    holds the property's `+0x104` in `MaterialData.x` and `refractionPower` in `MaterialData.w`. The range follows the forward
    range's halves (`MainLayout::refractionCapacity`).
-   **Pipeline** (`DrawPipelines::RequestRefraction`, `BuildRefraction`): one pipeline from the Utility technique `0x20A` (`TEXTURE
    NORMALS RENDER_NORMAL`, pulled), the shadow layout and plain draw signature; one attachment in the normals' format with the
    engine's write mask for write mode 2; depth LESS_EQUAL without writes; no culling. A refraction object joins the main phase only
    once the catalog its lookups resolved against has it (`MainReady`).
-   **Stages** (`package/Shaders/Utility.hlsl`, `DCLF_REFRACTION`): the vertex stage reads the pipeline row's vertex layout, the
    material row's `TexcoordOffset` and t0 (the refraction normal map), skins with the record's palette, computes the refraction LOD
    fade from the frame's `LodFadeFrame` and emits nothing past its end; `RefractionPower` is folded into `TexCoord0.w`. The pixel
    stage is the engine's; it discards a one-sided object's back faces.
-   **Under a billboard node** (heat haze cards over fires and forges: `L2_warp`, `Plane05`) a refraction leaf reads its placement row as
    any other: the row is turned already ("Billboards and aligned particles").

### The Effect shader in the forward epoch

Features/Effects ports `BSEffectShaderProperty` on Core's contracts: the material port
(`EffectMaterial.cpp`, `EffectProperty.cpp`, `kMaterialKindEffect`), descriptors and variants (`EffectDescriptors.cpp`,
`DeriveEffectDescriptors`, `EffectVariantsOf`), the program family (`EffectPrograms.cpp`: `Effect.hlsl` on Core's Effect key slot),
the frame rows (`EffectFrame.cpp`) and the controllers' write hooks (`EffectWrites.cpp`). Core keeps the verdicts (`EffectOpaque`,
`EffectVariant`), the key bit (`kRasterEffect`), the particle item class and the billboard capture.

-   **What DCLF draws**: blended static meshes (hint 1) in the forward sort; decals (hints 2/3) in the decal groups (`DEFERRED` pixel
    stage); skinned effects through the palettes; opaque effects (below); the Lighting variant (`kEffectLighting`); weapon blood.
-   **Still variants** (`EffectVariantBit`, `Ineligible::EffectVariant`), the engine's: a shape that is not a `BSTriShape` or
    particle system, a skin mismatch (the Skinned bit without a skin instance), a decal that registers no pass, sky objects (bit 45, drawn by the sky family, `engine/sky.md`), wireframe (bit 48), Lighting
    without Light Limit Fix, projected UV, an unrecognised blend pair, and the
    particle causes.
-   **Membership.** The membership pass is derived from the property every time (`MakeMembershipPass`).
-   **Mirror.** An effect property's record holds its `emittanceColor` and whether its material's two texture paths are set
    (`kEffectHasSourcePath`, `kEffectHasGreyscalePath`), and whether the source texture has a particle light config
    (`kEffectParticleLight`, `kEffectParticleLightCull`).
-   **Material port.** SetupMaterial's non-membrane half and SetupTechnique's filter modes as a pure function of the material snapshot,
    in the effect shader's variable space (`Features/Effects/EffectConstants.h`). `LightingInfluence.y` holds `softFalloffDepth`. The
    port declares `FalloffData` and `BaseColor` as frame variables, so the controllers' per-frame writes to them move no record
    ([Texture transforms and frame variables](#texture-transforms-and-frame-variables)).
-   **Bindless reads** (`package/Shaders/Effect.hlsl` under `DCLF_BINDLESS`): World/PreviousWorld from placement rows; fog from
    `DCLFFrameFog`; PropertyColor from the shading row (alpha = material alpha times the object's fade, `DCLFAlphaFade`);
    `CameraDataEffect` from the frame lighting block; `DLightColor` (`SampleEffectLight`, the sun light read as SetupGeometry does, on
    the render thread at each main commit); the blood globals (`SampleEffectBlood`); the soft depth from t118; `EffectRadius` = the
    placement bound radius; External Emittance's suppress bit per object (`kRecordEffectSuppressEmittance`).
-   **Pipelines.** An effect key has no Z-prepass pipeline (no Z bucket); its constant tables are the effect variables'. A forward
    key's pair is not held to its depth variant at all, and a decal key's depth variant is drawn only by the decal depth pass with
    the colour frame record.
-   **The Lighting variant** is ported unless Light Limit Fix is not loaded (point lights would be the pass's own). Point lights are
    Light Limit Fix's clusters; a register the capture lacks leaves the pair not drawable, never drawn wrong.
    Light 0 is the sun (`ShadowSceneNode` `+0x200`, frame row c18), or for a `kCloudLOD` property the cloud light (`+0x208`,
    `FUN_1414fcf80`; frame row c20, `SampleEffectCloudLight`). The shading row's `MaterialData.w` is 1 for a `kCloudLOD` property
    and `Effect.hlsl` picks the row by it.
-   **Effect decals**: decal group 1 (hint 2) or 2 (hint 3), blend mode from the pair, write mode 11 (10 for group 1 with
    MotionVectorsNormals), `kObjectDecal`. The member decal's chain key (`decalKey`) is ordered by the pass enum, so a group's
    effect decals precede its Lighting ones, as the engine draws them.
-   **Skinned effects** read `DCLFPalettes` at the record's bone offsets (`GetBoneTransformMatrixBindless`). A skinned blended effect
    is a forward object; a skinned decal a decal. The descriptor's Skinned and MotionVectorsNormals bits come from the shape's own
    vertex description (`GeometryRecord::shapeVertexDesc`, BSGeometry `+0x148`, as `FUN_1414bde90` reads it), not the renderer
    data's: a skinned shape's renderer data is another TriShape.
-   **Rigid skins** (dog eyes): a skin instance under a descriptor without the Skinned bit. The
    engine's skin path still draws each partition, with the unskinned vertex shader and World from the geometry's world
    (SetupGeometry writes World only when the descriptor's bit 3 is clear); DCLF draws the skin's one mesh with its placement row.
-   **Weapon blood**: the descriptor's Blood bit; the record's alpha test reference = threshold / 255 (`AlphaTestRefOf`); the two
    globals `BSTempEffectWeaponBlood` writes each update are a frame value.

#### Particle lights

Light Limit Fix makes a light of a soft, depth tested, additive effect right under an `NiBillboardNode` whose source texture has a
config in `Data\ParticleLights`. In the native modes no engine pass draws such a sprite, so
`Integrations/LightLimitFix/ParticleLightSprites.*` follows them:
-   A coordinator component lists the resident sprites. A hidden, switched off or detached sprite is no resident, so it gives no light.
-   A sprite's vertex colours are averaged where its geometry record is captured (`GeometryRecord::copy`, the tri-shape's contribution).
-   At each sampling job's cut (`ScenePublish::FollowCuts`) the lane that makes the scene table copies every sprite's placement, turn,
    emittance and base colour out of it into one block. The base colour and its scale are the shading inputs' `portColour`, which the
    effect controllers' hooks publish for these effects only.
-   `LightLimitFix::UpdateLights` reads the newest block (`LLFSprites::Source`, `Features/LightLimitFix/SpriteLights.h`, which the
    integration sets at install), blends the positions as it does the scene's lights', turns the
    sprite to the drawn camera and skips lights outside the drawn view.
-   A config with `Cull=true` hides the sprite. It stays a resident and carries `kVetoHold`, so no view draws it. The setting is a
    classify input.

#### Opaque effects

A hint 0 effect (no blending alpha property, no Falloff, depth tested and written, not a particle system) draws through decal group
1 with `opaqueEffect`: Deferred, blend mode 0, write mode 1, no depth bias, membership hint 0 (`DeriveEffectDescriptors`;
needs decals). It is an occludee culled once in the colour segment, and the decal depth pass writes its
depth before the colour pass. A property alpha below one would make the engine's pass blended; DCLF keeps it opaque.

#### Falloff without blending

An effect mesh with `kFalloff` and no blending alpha property is hint 1 in `GetRenderPasses` (the descriptor's Falloff alone), and
the alpha setup (`FUN_14150bc80`, no blending alpha property) leaves blending off while the property alpha is one; below one it
blends alpha over. DCLF draws it in the forward sort with blend mode 0 and the property's depth flags (`EffectDrawOf`). While it fades (property alpha below one) the
engine blends it and DCLF does not, as with the opaque effects.

### Particles

Effect-shaded `NiParticleSystem`s are drawn in the forward sort (Features/Particles: `ParticleSnapshots.*`, `ParticleRows.cpp`).
-   **Taken** (`ParticleRejectionOf`): exactly an `NiParticleSystem` or a `BSStripParticleSystem` with particle data, a blending alpha property, no decal flags and
    none of the unported effect variants; aligned systems only with `NiPSysData` velocities; local and world space alike.
    Rejections are census causes (`particle: not ported | class | no data | aligned | unblended | decal`).
-   **Writer side.** Thunks after the update slots `0x2C`/`0x2D` copy what the quads need (positions, size, colour, rotation,
    subtexture rect, velocity and aspect parameters; system world, world bound, model bound centre, fade distances) into the system's
    triple-buffered record, exchanged into `latest`. Only followed records are written (one lookup in an immutable table the producer
    republishes). Writers count themselves in; replaced tables and pruned records are freed only once that count was seen at zero.
    No lock, no wait, no engine reference held. A capture copies nothing when the system's `lastUpdate` and world are those of its
    last capture (the engine's two update passes a frame). A new snapshot pushes the system's move key.
-   **Reader side.** FrameValues' producer expands the newest snapshot faced to the frame's main camera exactly as `FUN_140e51320`
    (plain, rotated and aligned paths, the engine's quicksort, distance fade, colour packing) into the member's block of the frame's
    palettes: five rows a particle (four corners, subtexture rect). The placement row takes the snapshot's world and world bound.
-   **Geometry slot**: the renderer's static quad list and texture-coordinate stream, one slot per capacity bucket
    (`kSlotVertexDesc`: the texcoord stream alone; NiParticles' own puts position on stream 1, which DCLF reserves for face streams).
-   **Draw**: `Effect.hlsl` `PARTICLES` under `DCLF_PARTICLE_PULL`: no vertex input but `SV_VertexID`, corners pulled
    (`DCLFParticleInput`). A forward object culled with the snapshot's bound and sorted by its centre.
-   First-person particle members are expanded faced to the first-person eye.
-   **Strip particle systems** (`BSStripParticleSystem`, `StripRows.cpp`): a second store (`ParticleSnapshots::Strips`) with the same
    writer, and a palette rows class of its own. The writer turns each strip's ring of points into five rows a point: the point's
    four vertices with the packed colour, the texture's u and two packed normals beside them, then v and the strip's place in the
    block. The strips do not face the camera, so every render draws the rows as they are. The index list is a quad pattern with two
    quads a point (`SceneRenderer/Extensions/QuadPattern.h`, shared with the particle shader's class); `Effect.hlsl` joins point to point in
    the engine's order, the first ribbon's quads before the second's, and folds what is left over to a point. A block holds at most
    0x2000 points, what 16-bit indices name. Capacity is the system's particles times the points a strip keeps.
-   **Master particle systems** (`Features/Particles/MasterParticles.cpp`):
    the particle manager's `BSMasterParticleSystem`s are parentless children of its array. They are unheld roots
    (`Api::UnheldRootsContribution`): category nodes filed under themselves, held by key alone, because the engine removes an
    idle master once its count is below 3. Their exits are events: the manager's child edits and remove-all through
    SceneWriterFramework, and a hook on the manager's update that pushes the detach before it clears an idle master's slot. The
    category capture runs inside the contribution's gate, so no removal falls between a master's listing and its capture. Blood
    impact sprays are masters fed by the impact effect's emitters.

### Particle shader geometry

A shader effect's glow on an actor (Detect Life's particles, a fire hit's flames) is its `TESEffectShader`'s particle shader
geometry: `BSParticleShaderGeometry` (type 11) with a `BSParticleShaderProperty`. These are main-scene members drawn by the forward
epoch (Features/ParticleShader: feature, port, programs, rows, snapshots, census).
-   **Class.** `ObjectClass::ParticleShader` with a category root: the node every effect geometry hangs under (AE 400800, SE 514640),
    which the shared particles job updates (AE 17341). Type 11 is a ported geometry type whose palette block holds the geometry
    (`GeometryTypeContribution::paletteUnits`: the allocated quads plus a header unit, at least one quad).
-   **Port** (material port kind 3, rule `propertySnapshot`): the property is the material. Its snapshot is the technique (greyscale
    colour and alpha bits), the source texture and the greyscale palette, with `SetupGeometry`'s samplers. A property with an emitter
    (`+0x190`, rain and snow) is not taken.
-   **Writer side.** A thunk after `UpdateDownwardPass` (vtable slot 0x2C, AE 107058), which writes the quads, copies a followed
    geometry's quads, the property bytes `+0x30..+0x190` and its world into a triple-buffered record, as Particles' writer does.
    It also keeps Core's capture current. Core captures the property at attach, before `TESEffectShader`'s first update sets its
    textures, technique and blend flags, so the writer pushes a property and alpha recapture the first time it sees them and when
    they change. A geometry attached before its property is set has no property in Core's capture and is never followed, so the
    writer pushes a leaf update for it, and the record's changed property has it classified again.
-   **Rows.** The palette rows class writes a 12-row header (`SetupGeometry`'s fVars0-4, Color1-3, Velocity, Acceleration, Wind, then
    ScaleAdjust and the quad count) and the quads, three rows a vertex. ScaleAdjust and VParams are frame globals (`particle-shader`).
-   **Draw.** `ProgramFamily::ParticleShader` (raster bit 19) builds Particle.hlsl's `DCLF_BINDLESS` build: techniques 0-3, no vertex
    stream, vertices pulled from the block, one 16-bit quad-pattern index buffer per capacity bucket (so at most 16384 quads a
    geometry). Keys are forward, two-sided, with the alpha property's blend mode and depth flags.
-   **Decoded alpha.** An Effect or particle shader draw that blends by a source alpha that is not premultiplied has its alpha decoded
    with Linear Lighting on (`LinearLighting::DecodesSourceAlpha`, the engine path's hook asks the same). The key says so in raster bit
    20 (`kRasterSourceAlphaBlend`), because one blend mode covers several blend functions, and the pipeline's permutation row
    gets `SourceAlphaBlend`.
-   **Order.** Particle shader lanes draw last in the forward epoch (`kLaneForwardLast`), as the engine draws them last among its
    grouped alphas.
-   **Rain and snow** stay with the precipitation family (Features/Precipitation): `DrawTriShape`'s ENVCUBE draws latched and drawn
    at the EngineDraws anchor with Particle.hlsl's ORG build, which builds only the ENVCUBE techniques.

### Billboards and aligned particles

What hangs under an `NiBillboardNode` is turned by DCLF, on the CPU, to the camera the render draws with
(`SceneRenderer/Gpu/PlacementRows/BillboardRow.h`; Features/Billboards has the toggle). Every pass then reads a finished placement row and knows
nothing of billboards. Particle systems under billboard nodes take the particle path.
-   **Classification**: any leaf that is not a particle system, skinned or not, with any shader and under any number of billboard nodes,
    first-person entries included. The face mode is read at AE's `+0x128` (`PlacementRows::BillboardFaceMode`), not CommonLib's
    `NiBillboardNode::userFlags` (the wrong offset in this build).
-   **Sample** (`PlacementRows::SampleTurn`, with every transform half): the outermost node's world before its turn (parent world x
    local), the transform from each billboard to the next and to the leaf, the face modes and the model bound (`TurnRows`). A skin adds
    one matrix a bone, from the innermost billboard to the bone's skin space: a draugr's eye trails are skinned to bones under the
    billboard. A bone that a `BSLagBoneController` makes trail behind is put at rest in the matrix, and its lag goes beside it as an
    offset in the world, where it doesn't depend on the turn. The skin's sphere encloses the bones' own at rest, grown by each lag's
    length, because such a skin's model bound is empty in the file. Apart from the rotation the lag was written through, the sample
    reads nothing a cull writes, so a still object is sampled once, however the camera moves. The row's own transform half holds the unturned
    values until the upload.
-   **The turn** (`FrameValues::Impl::TurnDrawn`): each upload's last step on the rows, after the presentation blend, with the render's
    drawn camera. For each billboard from the outermost: the port of `0x140d3e650` (`TurnedRotation`, all six modes), then the transform
    to the one below. A skin's palette block gets the last billboard's turned world times its bones, each moved by its lag. The blend interpolates the turn's
    matrices, not the turned world. PreviousWorld is the world the last upload sent.
    A row is turned again only when its sample, its blend or the camera changed. The live sphere follows the turned bound.
-   **Shadows** read the same row: no light's cull has camera-related updates, so the engine's shadows have the main camera's turn too.
-   **A particle system under a billboard** needs no turn: the engine draws the world and particles of its last update, which the
    snapshot copies. A billboard DCLF draws whole is no longer turned by any cull, so such a system keeps the turn its last update
    left.

### Deferred ranges

Objects the colour segment culls once and a later epoch draws (`Api/DeferredRanges.h`, `SceneRenderer/Extensions/DeferredRanges.cpp`,
`SceneRenderer/Render/Passes/DeferredRanges.cpp`). Water is the only user: range 0 is
its mask, range 1 its surface.
-   **Which objects.** A key of a program family built as `ProgramBuild::DeferredRanges` (`ProgramFamily::Water`: key bit 18,
    `kRasterWater`). `MainMaskOf` gives its object `kViewWater` alone: never a depth segment input, so never in the HZB. The family
    rule `deferredRanges` keeps its keys out of the Z-prepass buckets, the state classes and the main and terrain plain buckets.
-   **The ranges.** Two Core slots (`DeferredRangeSlot::Range0`, `Range1`). A registration names the family, a pure `draws(key,
    stencilRef)` and the pass's colour targets. Each range has one bucket per set index that draws in it, ordered by stencil
    reference, then set index (`PlanDeferredRanges`, beside `PlanSetClasses`). Its map section follows the decals' in the class map
    (header words 5 and 6), its count words follow the decal buckets' in `classCounts`, and its sequences follow the refraction
    range (`MainLayout::deferredCapacity`). The shape holds the buckets (`PassFrame::deferred`) and compares them.
-   **The cull.** BuildDrawsCS's colour dispatch: frustum, then the HZB, once per object, then one pooled plain sequence per range
    in its set index's bucket (`AppendDeferred`). Depth phase 1 stamps the frustum only (`kStampOnlyViews`). Counters: words 44-47,
    the `deferred ranges (sampled frame)` line.
-   **The draws.** Pass keys `core.deferred-range0` and `core.deferred-range1`, made only in an epoch sharing `main.colour`'s shape.
    One plain indexed indirect draw per bucket in the Z-prepass layout, `SetStencilRef` per run of equal references, into the
    registration's targets and the main depth. Not device-generated commands: the stencil reference cannot change per sequence.
-   **Targets by frame.** A registration may name up to `kDeferredRangeVariants` target sets with a `variant` read at the
    submission (water: the normals mask or its swap, kMAIN or kRAW_WATER). Each set is a pass of its own, recorded at execution and
    keyed by its skip answer (`kRecordKeyedBySkip`), so the late batch's list is kept per answer and nothing records per frame. The
    epoch's commit (`SharedEpochSubmit::commit`) stores the frame's choice for its run; the other sets' passes skip. A run whose
    choice is not found draws nothing (`<- DEFERRED TARGETS`). The pipelines are built for set 0, and a set with other formats
    keeps the range's keys native.
-   **Programs by frame.** A registration may name an `alternateKey`, the key of a second program for the same draws, and an
    `alternate` read at the submission (water's surface: the underwater technique while the camera is under water). Both pipelines
    are built before the key counts as built, so a switch waits for nothing. Each program has its own pass per target set, and the
    frame's choice names both.
    The pipelines are `Built::pulledDeferred` and `pulledDeferredAlternate` (`IndirectState::deferred`, `deferredAlternate`); the build point in `DrawPipelines::Impl::Build` refuses
    such keys until a family provides it, so they stay native.
-   **The epochs.** `water.mask` (`Segment::WaterMask`, trigger `water.mask-batch`) and `water.surface` (`Segment::WaterSurface`,
    trigger `water.surface-batch`), both sharing `main.colour`'s shape and both claims epochs. The triggers are the driver's water points
    (`Features/Water/WaterBatches.cpp`), before the water family's own draws.
    `Draws::SubmitDeferredEpoch(epoch)` is `SubmitSharedEpoch` without the forward site's hand-off, skipped while no range has
    a bucket. In the CPU-driven graph it submits the CPU pipeline's water site where the stage is not recorded inline.
-   **Dormant.** With nobody registering the ranges, their pass keys report themselves absent (`Api::PassDef::present`), so both
    epochs are dormant (`EpochTraits::dormant`): no recording, no submission, coverage `EngineState::Dormant`, and no part in the
    frame's claims. Their graphs are built empty.
-   **The recipe around them.** CS's deferred+water stage keeps all its steps. DCLF's mask epoch ends it (`commitBefore`) and the
    water stage opens with the steps after the mask; the surface epoch ends that and post-water opens. Group 10's water is the
    latch path's in the water stage, before DCLF's surface. Under water the blended draw (which taps deferred+water, water and
    post-water) comes before the surface batch, so the surface epoch ends the sun stage only if it holds work
    (`commitBeforeIfStaged`), and sun water takes the rest. In frames with no water epoch nothing splits.
-   **With no members** nothing is planned, no sequence is written and no pass records, and the colour commit zeroes four more count
    words.
-   **In the CPU-driven pipeline** claimed water draws in the water family's anchor pass (`Draws::TakeCpuRange`), or in the CPU
    pipeline's water site (`Direct::WaterSitesOpen`) where the stage is not recorded inline.

### Decals and pass layers

Decals (accumulation hints 2 and 3) and multi-index shapes' layers (hint 12) are drawn in DCLF's decal groups after the opaque draws,
each group in the engine's order (Features/Decals).
-   **Occludees only.** A decal never occludes anything its host does not: never in the Z-prepass or the two-phase replay, culled once
    in the colour segment against the rebuilt HZB (`kViewDecal` alone).
-   **Groups** (`kDecalGroups` = 3: opaque, blended, layers). A decal's sequence goes to a fixed slot by its ordinal
    (`SceneTables::rangeOrdinal`), so overlapping decals keep the engine's order without flicker; a culled or unbuildable decal
    writes a zero-count draw into its slot. Each group's draw reads its own count word. Capacities grow (`decalCapacity`). A
    decal takes a slot per range it draws (`RangeSlots`): one, but for an object LOD chain.
-   **Decal order** (`Features/Decals/DecalOrder.cpp`, `OrderDecals`, a coordinator component). The engine draws a decal chain in
    reverse registration order; DCLF reconstructs that order from the mirror's parent chains: an ordered (`BSOrderedNode`) group, then
    the position from the scene's top, then the child path, with a `BGSDecalNode`'s decals by reverse index. It re-sorts only when the
    member decals change. Not the engine's per-frame order, because that order is unstable: `BuildSceneLists` deals roots round robin
    and skips hidden ones, so showing an earlier root reorders the decal roots after it (14-24% of frames while turning).
-   **The colour passes** (`Features/MainView/MainViewPasses.cpp`): the decal depth pass (opaque decals' depth with bias, LESS_EQUAL,
    written, alpha test in the depth variant); then the main draws and draw families' colour; then the second pass: opaque decals and
    layers, Terrain Blending's held terrain and no-blend meshes, then blended decals (the `Api/MainRanges.h` order). Why the decal
    depth pass: every host fragment under an opaque decal texel then fails the colour pass's EQUAL test before shading.
-   **State** comes from the engine's own state objects (`CaptureEngineStates`). Additive blended decals take AdditiveLighting from
    the alpha property, by CS's rule.
-   **Depth bias and offset.** A decal's key has `kRasterDecalNudge` (not an opaque effect in decal group 1; a first-person forward
    decal too) and keeps the engine's bias mode (`DecalDepthBiasMode`, interiors' modes 7 and 11 hold none). Its pipelines draw with that
    mode's bias, in the depth variant as in the colour one. An execution set's pipelines must share fixed-function state, so a bias
    makes its own state class (`StateClassKey`). The slope term covers grazing views, where the gap between a decal and its host
    grows along the view ray. Its record has `kRecordDecalNudge`, and the Lighting and Effect vertex stages also move its clip position
    toward the eye by 2^-20 of the depth range, or by 4 float steps of its translation in world units where that is more
    (`DCLFDecalNudged`, `DCLFObjects.hlsli`). The offset covers head-on views far from the origin. It also settles a bias-free decal's exact
    depth tie with its host (an interior's `AlphaMoss` sub-shapes of a floor's NIF), which the engine keeps by running both through
    the same vertex math: DCLF's host depth is its Z-prepass module's and the decal's its colour module's, the same pulled math
    (`DCLFPulledInput`) but two modules.
-   **Pass layers.** A `BSMultiIndexTriShape` with an additional property has two main passes, and the main camera's claims are by
    geometry, so DCLF takes both or neither. The second pass is a pass layer: an object of its own held by the base's entry
    (`Tracked::layerSlot`, `Tables::layerBase` / `layerOf`), classified by `LayerPropertyOf`, written by `WriteLayer` with its own
    geometry slot for the second index list (`ResolveLayerGeometrySlot`) and no shadow (`ShadowReject::Layer`). A base and its layer
    are members together. A shape whose layer DCLF cannot draw stays `Ineligible::MultiIndex`: shadow-only, both main passes the
    engine's. The layer draws in the layers group, LESS_EQUAL, writing depth from its colour draw.

### Skinned objects

Any `NiSkinInstance`'s geometry - creatures, effects, LOD trees, the first-person arms - is DCLF's under Features/Skins;
Core keeps the path.
-   **DCLF runs no skeleton.** The engine's `NiSkinInstance::boneMatrices` palette (three float4 rows a bone, world space, refreshed
    once a frame by `FUN_140e4ff90`, the previous palette beside it) is sampled by FrameValues into the frame's palettes (t122,
    `SceneRenderer/EngineAccess/SkinPalettes.h`), as it is: absolute. The record carries `boneOffset` / `previousBoneOffset` / `boneRows`
    (`kObjectPaletteBlock`).
-   A skinned draw is one mesh made of the skin's partitions, not `geometry->rendererData`: [Skins as one mesh](#skins-as-one-mesh).
-   A palette holds up to 256 bones (`SkinPalettes::kMaxRows`), as many as a vertex's bone index can name. The engine's own hold 80.

### Trees and actors

Trees and actors are the skinned path with their classes' rules. Every tree hangs under an `NiSwitchNode` (`BSTreeNode` > `BSMultiBoundNode` >
`NiSwitchNode` > shapes; [Switch nodes](#switch-nodes)), and most trees are skins of two or three partitions, one per LOD level.

#### Tree wind on the GPU

Technique 12 (TreeAnim) is ported by `Features/TreeWind/TreeWindObjects.cpp` (`kObjectTreeAnim`). The engine's tree manager
(`FUN_1404381e0`) advances each `BSTreeNode`'s clock and takes its gust from it; `SetupGeometry` case 0xc turns the node into
TreeParams and WindTimers. DCLF's members draw with what one pass makes of the same inputs, so nothing reads the tree nodes per
frame.
-   **Rows.** Each tree node a member draws under has a `TreeStatic` row (48 bytes: position, leaf frequency, model amplitude, its
    clock at listing, generation, animated, seedOdd), written by the feature's coordinator component as members join and leave
    (`TreeWindTables`) and seeded from the node at the frame start (`TreeWindSeeds`, a FrameValues pool).
-   **The pass** (`TreeWindCS.hlsl`, `tree-wind.next-frame`, `cs.dclf.z.tree-wind`) runs on the compute queue in the Z-prepass epoch,
    one thread per entry: entry 0 the nodeless trees', entry s + 1 tree slot s. It keeps a GPU-only `TreeClock` per slot, reseeded on
    a new generation and otherwise advanced once a frame, and writes three rows an entry (TreeParams, WindTimers, the listing's
    generation) into one of two wind buffers by frame parity. Every draw reads the other buffer, the frame before's, at t124
    (`DCLFTreeWind`), so the Z-prepass and the colour pass read the same values, as their EQUAL test needs, and nothing waits for the
    pass. The frame's values come from `TreeWindFrameRow`, a buffer, because the pass is prepared ahead of the commit that knows them.
-   **A record carries its tree slot and that listing's generation** (the object row's feature block, `WindTimers.zw`) and draws the
    entry only when the generation matches; otherwise it uses what it joined with (the shading row's feature block). Records take no
    GPU writes.
-   **Per-object TreeParams and WindTimers are required**: under the per-pipeline PerGeometry block a template tree's wind would be
    handed to every tree on its pipeline.
-   **Which trees are gusted.** A tree is animated (its clock advances and its gust is scaled by its form's `+0xB0`) only when its
    reference's base form is a tree form (`TESObjectTREE`). A `BSTreeNode` also needs bones (form `+0xB8`) and the engine's near-list
    check (`FUN_14147d640`, evaluated when the tree is listed); a `BSLeafAnimNode` needs nothing more. Never read `+0xB0` of another
    form. Statics and activators can use tree models, but the engine puts only tree forms' references on the tree manager's lists, and
    the other forms are smaller than `0xB0` bytes, so the read returns another allocation's bytes. A garbage scale stretches the leaves
    across the map: they shade large areas, or cover the view.
-   **The distance** uses the engine's `0x5f3759df` fast inverse square root with one Newton step and its arithmetic shift, bit for
    bit (`FastSqrt` in `TreeWindCS.hlsl`, `LightingDescriptors.cpp`); with `std::sqrt`, 0.7% of trees disagree. Never call the
    engine's `SetupGeometry` per tree: case 0xc mutates the node (`+0x168 = +0x164`).
-   The engine's tree manager is stood down for owned trees (below).

#### Owned trees off the tree manager's animation list

`Features/TreeWind/TreeAnimation.{h,cpp}`:
-   Roots DCLF owns are taken off `BSTreeManager`'s animation list (`+0x50`) while owned
    (`TreeAnimation::UpdateOwned`, from joined/left deltas), under the manager's lock (`+0x18`). The engine's add (`FUN_1404376f0`), remove
    (`FUN_140437840`) and clear (`FUN_140437ae0`) are detoured, so the list's membership stays exact.
-   **The tree list loop** (`Features/TreeWind/TreeList.*`, `TreeAnimation::BeforeListLoop` / `AfterListLoop`): owned `BSTreeNode`s
    stay on the tree list (`+0x20`). Around `FUN_140437e50`'s call (`0x140437df1`, always detoured), under the tree list's lock, each
    one's multibound shape's `+0x10` is written as 1 or 2 from `IndirectDraws::AccumulatedVerdict`; the engine's values are
    remembered and the trees held by reference, and after the call the values are put back. Why put them back:
    `BSMultiBoundNode::OnVisible` reuses the cached result for cull modes 0 and 2 while `lastAccumTime` matches.
-   Not taking the trees off the tree list, nor porting the loop, because DCLF follows the loop's stores for these trees: the LOD
    switch (`+0x180`) and the near list's bones (`FUN_140438ed0`), which DCLF's skinned draws read. `CS_DCLF_TREE_LIST_ALL` (off)
    extends the verdict to every `BSTreeNode` DCLF lists.
-   Measured at Riverwood: the manager's update from 0.13-0.24 to 0.05-0.07 ms (2,173 of 2,562 roots taken off).

#### Actors

Bodies, armour, heads and the actor techniques (FacegenRGBTint, Facegen, Hair, Eye) are DCLF's
(`Features/Actors/Actors.h`). The feature also owns:
-   the actor-owned entry class (`Api::EntryClass::ActorOwned`, resolved once per tracked geometry: `Tracked::owner`,
    `Extensions::OwnerClassOf`), per frame, its own motion;
-   the actors' engine events: `Actor::SetAlpha`'s fadeAmount writes, and the move writers (`Actor::UpdateActor3DPosition`, the sky
    cell's skin job, the ragdoll job) on reserved move-writer slots;
-   the actors' animation stamp from DCLF's shadow views ([Room visibility, the tree list, the actor stamp](#room-visibility-the-tree-list-the-actor-stamp)).

Advanced Skin's `SkinPerGeometry` (b7) is the owning actor's wetness, captured on the render thread and fanned into the shading rows
(`Integrations/AdvancedSkin`).

#### NPC faces: positions published by the engine's own writer

Dynamic shapes are DCLF's in every view under any node: NPC face shapes (a `BSDynamicTriShape` under a `BSFaceGenNiNode`: head,
mouth, hair, brows) and others, such as RaceMenu's face overlays, which hang on the skeleton's root. No draw reads their positions
from the shape (Features/Faces).
-   **Snapshots.** A detour around each head's morph job (`0x1404334e0`) copies the head's face shapes on the job's thread, after any
    other plugin's hook in it; each head has a lock-free triple buffer, so every shape of a head is read from one job run. The first snapshot is the walk's, when it
    adds the head: it reads each shape's `dynamicData` under the shape's own lock as the engine's renderer does, since the morph stage
    does not run while a load's hold pauses the game, and afterwards only for some heads a frame. One writer fills a head's buffer at
    a time, and takes the snapshots another writer asks for meanwhile.
-   **Under another node** no morph job runs and nothing says when a shape's positions change: a face overlay uses the covered
    head's own data, which the head's morph writes. A thunk after the stage's `JobList::Finish` (`0x1406d36fd`) compares such a record with its last snapshot and takes
    a new one when they differ, in the frame the head takes its own. The log's "face snapshots" line gives the comparison's time. An
    overlay's `vertexCount` is 0, so its count comes from the size of its data.
-   **An entry class, not a verdict** (`Api::EntryClass::DynamicShape`): classified like any shape, every frame, its record given the
    positions stream row (`SceneTables::streamRows`). Face shapes follow their heads' publications (`ApplyFacePublications`).
-   **One buffer.** One face positions buffer (`SceneBuffers::facePositions`, `cs.dclf.face-positions`) serves every epoch, through
    every `DrawSequence`'s second vertex-buffer view (slot 1).
-   **A face shape is never drawn without its positions.** Without a snapshot or region it gets no record and waits; an
    input whose layout reads its position from stream 1 is drawn only with a stream row (otherwise UVs and weights are drawn as
    positions).
-   **Their membranes** (enchantment glows, hit shaders) latch the positions of the same row. Every membrane on a scene object takes its transform
    and palettes from the rows its object is drawn with in that render (`PlaceOf`), so the glow lies on the drawn shape. One whose object
    the scene does not draw is left out.
-   **NPC face parts in the main pass** take hints 0, 3, 7 and 11; the claims cover the direct group insertions those make.

### Terrain and ProjectedUV

-   **Landscape** (Features/Landscape): the terrain's MTLand and MTLandLODBlend techniques (8, 19). Core keeps the
    MTLand material handling, the landscape lights (`kObjectLandscapeLights`) and the land-blend extras (`kObjectLandBlend`). TruePBR
    landscape layers' displacement (t80-t85) and RMAOS (t86-t91) are material feature textures. So are Terrain Helper's height maps
    (t92-t97), which belong to a vanilla landscape material but are kept beside it, by its hash: the material's capture reads them
    (`Api::MaterialContributor::textures`) and holds their owner, and the material row carries a flag per layer
    (`MaterialRowHeader::featureFlags`). The terrain virtual texture's bakes draw from the same rows.
-   **Terrain Variation on meshes** (Integrations/TerrainVariation): the join gives a mesh that shares a texture with the landscape a
    feature object bit, whose record flag (`DCLFRecordFlags` bit 3) Lighting.hlsl reads beside the feature's setting.
-   **Under Terrain Blending** (`Integrations/TerrainBlending`), DCLF draws the terrain
    as that feature does. Terrain Blending draws near terrain blocks twice into depth (its terrain depth, and the main depth with
    Utility's `OFFSET_DEPTH`), then `BlendPrepassDepths`; in colour it holds the main pass's terrain and replays it after the opaque
    groups and before the blended decals (`LESS_EQUAL` with writes, its terrain depth as t55), then the
    `kNoTransparencyMultiSample` meshes (`EQUAL`).
    -   DCLF classifies terrain group 1 (`kMultiTextureLandscape`) or 2 (`kNoTransparencyMultiSample`) in object flag bits 20-21 and
        raster key bits 24-25. A group 1 Z bucket has a twin (`kBucketTerrainPair`): the near test is per draw on the GPU against
        the latch's eye and distance (`terrainNear`), the twin drawn into the main depth with `kZDrawPushOffsetDepth` (a push word the
        pulled vertex stage adds to clip z) and again into Terrain Blending's terrain depth (`Resources::terrainDepth`), which
        `BlendPrepassDepths` reads after the epoch.
    -   In colour each group appends to its own range (`MainLayout::terrainCapacity`), drawn after the opaque decals and layers,
        before the blended decals. t55 is named in the frame record.
    -   Terrain Blending itself is unchanged. DCLF derives write mode 11 for the blended decals.
-   **ProjectedUV**: TextureProj and ProjectedUVParams are extras rows, completed in the shader from the
    placement row.
    -   **A PBR material object on a mesh that is not PBR** (`Integrations/TruePBR/MaterialObjects.cpp`): TruePBR marks the geometry
        with an integer extra data as it clones the model, before the 3D is attached, and the capture keeps it (`DeclareGeometryExtra`).
        A marked object's pass descriptor carries `PassPbrMato`, which becomes the shader's `PbrMato` bit, so only marked objects use
        the larger shader. Its values are a row of the table at t28, whose index is in the otherwise unused w of ProjectedUVParams2
        (`RegisterProjectedValue`).
    -   **Multilayer parallax under a projected material** (`Integrations/ExtendedMaterials/ProjectedMultilayer.cpp`): the engine
        binds the inner layer and the projected normal at t8. The material contributor moves the layer to t7 and takes the
        material's texture out of t8, so the row holds the projected normal there.

### LOD

Object and terrain LOD are Features/Lod (`Api::ObjectClass::LodObjects`, `LodTerrain`);
tree LOD is Features/TreeLod (`Api::ObjectClass::TreeLod`, draw family `Api::DrawFamily::TreeInstances`). The
terrain manager's LOD blocks hang under `TES::lodLandRoot`, a category root. Classification keys on the Lighting property's LOD flags (`IsLodObject`, `IsLodLand`),
never on names: LOD generators vary (3D tree LOD is object LOD with a tree atlas, grass LOD alpha-tested object LOD).

-   **PreviousWorld** for every LOD technique (9, 13, 15, 18) is the current transform with the previous camera, as the engine draws it
    (`DrawnPreviousWorld`).
-   **Culling.** Object and terrain LOD are records of the DCLF set, tested by BuildDrawsCS in both phases with their record's bound.
    An object LOD shape is tested whole (its block's bound), not per visible range.

#### The census

What each LOD class registers, which the design rests on:
-   **No LOD class registers into any shadow mode**: object and terrain LOD never cast (`ShadowReject::Lod`, `CastsNoShadow`).
-   **The water reflection's faces draw** tree LOD, object LOD (the LOD object techniques), HD object LOD, terrain LOD (LODLandNoise)
    and the sky: the technique set `LodLightingTechnique` (9, 13, 15, 18) names for the reflection's membership.
-   Terrain LOD is no occluder of the occlusion maps: as in the engine, whose scene lists hold no LOD root.

#### Object LOD

A `BSSubIndexTriShape` with the LOD object flags, drawn with LODObjects (21) and LODObjectHD (23) and CS's `LODOBJECTS` /
`LODOBJECTSHD` permutations, write mode 1, alpha-tested or not, as the engine (write mode 10 wrote the shape's alpha into the G-buffer
alphas).

#### Object LOD: segments

Segment writes are events (`Features/Lod/LodSegments.h`, `LodSegmentEvents.h`, `LodSegmentHooks.cpp`, `LodSegmentChannel.cpp`): the
nine call sites of the three segment writers (show, hide, show all) are patched (`InstallWriteHooks`); each makes the write and
pushes the shape onto the feature's engine channel (`Api::EngineChannel`), drained after the switch events. The component takes the
shape's drawn ranges again (`DrawnRanges`: the runs when clean, the enabled segments when dirty, the whole shape when not segmented)
into `SetEntryRanges`, and a change re-queues the shape in the same frame's walk.

A ranged geometry type (`Api::GeometryTypeContribution::ranges`) keeps its drawn ranges in the coordinator (`entryRanges`): whole is
the TriShape's own slot; none is a chain of no slots (a member that draws nothing); otherwise a chain of range slots
(`kRangeChain | count`, linked by `nextRange`, each with its own `firstIndex`), resolved again at each ranges event
(`Coordinator::EvaluateRecordInputs`). BuildDrawsCS and `ForEachDrawnGeometry` walk the chain with no cap.

#### Terrain LOD

A land block is a `chunk` node with one `Land` `BSTriShape` under `TES::lodLandRoot` (`IsLodLand`: `kLODLandscape`), drawn with
LODLand and LODLandNoise (18), write mode 1; it never casts.
-   The engine registers its main pass by hint 6 straight into geometry group 0 (`FUN_1414f5090`, not `RegisterPass`) and draws group 0
    last through the group draw. DCLF draws it with the other members.
-   **`HighDetailRange`** (VS PerTechnique): the loaded grid's centre, absolute (DCLF's vertex shader takes the draw's eye off it), and
    half extents less 15 (`ConstantEvaluator.h`, `LodHighDetailRange`). It moves vertices, so the Z-prepass and colour pass draw one
    frame's value: sampled once at the frame's start (`FrameGlobals::technique`), written into the LOD land's technique rows when it
    moves (`RefreshTechniqueRows`), read by both passes from one publication (each pass reading the globals failed EQUAL on about
    600,000 pixels in one frame).
-   **The noise texture** (LODLandNoise's t15) is a write no material setter sees: `BGSTerrainChunk::Prepare` gives the land mesh a
    material of its own (`SetMaterial`), then stores the noise texture in it. `Features/Lod` hooks the function and captures the
    material after it. Without that the record keeps the default normal map, and the land draws too bright and without detail.
-   BasicRHI has `B8G8R8X8` formats (Vulkan: B8G8R8A8 with alpha swizzled to one) for BGRX terrain diffuse maps.

#### Tree LOD: what the engine does

Each `BGSDistantTreeBlock`'s tree groups attach one `BSMultiStreamInstanceTriShape` per group. The refill packs at most 75 instances
into 32-byte records (position, scale - or 0 when hidden and `allVisible` is clear - cos and sin of rotZ, alpha, 1.0, zeros).
`AddGroup` and `RemoveGroup` are vfuncs `0x1E0` and `0x1E8`, run on the terrain manager's threads; `OnVisible` tests each group's
AABB. The engine's draws use the worldspace's atlas, sampler address mode 0 and filter 2, and alpha reference 128/255.

In the graph modes a group, of trees or grass, has no GPU buffer: `GrassShared`'s hook of the resource manager's vertex buffer
(vfunc `0x1E`) keeps only the engine's CPU copy of the records. DCLF's copy of them is the only one drawn. An engine draw of a group
is a gap: the engine's context drops it and reports a tap error.

#### Tree instance hiding

An instance's hidden byte's bit 0 is hidden (bits 1 and 2 are the reference cache; Engine Fixes' `bTreeLodReferenceCaching` writes it
as a bool); the block's `allVisible` ignores it. `UpdateBlockVisibility` sets the instance alpha to `1 - currentFade` of the full
tree's fade node under `bEnableStippleFade`, so LOD cross-fades with the full tree by the main cull's fade, which the fade write-back
keeps on the node. One hidden without a visible full tree leaves a hole.

#### Tree LOD: the draws

-   **The mirror** (`Features/TreeLod/TreeLodMirror.{h,cpp}`, `TreeLodHooks.cpp`; changes nothing the engine does): the refill's two
    calls (in the block attach `FUN_140503630` and its visibility update `FUN_140503f70`) name the block and group per thread;
    `AddGroup` inside a refill pushes the exact 32-byte records, and `RemoveGroup` on a `BSDistantTreeShaderProperty` shape pushes a
    removal; the block update's call in the node update (`FUN_140510730`) repacks every group by the rule with the block's current
    `allVisible` (`PackGroup`) and pushes it as an intended event, applied only where it changes the records. Events go through a
    lock-free queue; `Drain` applies them in push order on the render thread.
-   **Tables** (`TreeLodTables.h`, layout `TreeInstancesLayout.h`): versioned shape rows (translation, mesh slot, record count, type
    extent), 75 instance records per shape slot, mesh rows (vertex and index buffer view refs leased through `GpuResources`, stride,
    index count, UV offset), a draw row, and the visible list. They grow by requirements posted with the revision's inputs; the depth
    commit uploads only changed slots and meshes (`UploadTreeLod`).
-   **Cull** (`TreeLodCullCS.hlsl`): phase 1 one thread per record (skipped past the count or at scale 0; frustum by the sphere holding
    the instance's padded box; then the last frame's HZB); occluded records go on the retest list; phase 2 retests them against the
    rebuilt HZB. `TreeLod::VisibleHeader` holds three draws' arguments (phase 1 depth, phase 2 depth, colour counting both).
-   **Draws**: one non-indexed instanced draw per main pass, pulled under the Z-prepass's layout (push data: the draw row's address
    and the phase word); `package/Shaders/DistantTree.hlsl` under `DCLF_PULLED` keeps the engine's instance math `precise`. Z-prepass:
    the depth technique (a 4x4 stipple of the instance alpha, then the alpha test), LESS with writes; colour: the deferred technique,
    EQUAL, write mode 1; both two-sided. Atlas, sampler and alpha reference come from the draw row (`TreeLodTextureBinding`).
    Programs: `ShaderPrograms::FindDrawFamily` (descriptors `0x10100` deferred and `0x10001` depth), built by
    `DrawPipelines::RequestFamily` from `Api::DrawFamilyProgram`.
-   **Ownership**: the `TreeInstances` family's decision (`IndirectDraws::DecideDrawFamilies`) at the frame's start:
    programs, pipelines, tables and atlas (`TreeLodAtlasReady`). Without it the draw row names no slot and both passes draw nothing.
-   **A family's pipelines come from the revision** (every draw family: tree LOD, grass). The revision make reads them from its
    catalog (`RequireRevisionSet`: `RevisionMake::familyPipelines`), the main shapes carry them (`PassFrame::families`) and the main
    shapes key mixes them, so a catalog that gains or rebuilds a family's pipelines makes new shapes and new recordings. The main
    view's depth and colour passes key and prepare their family draws from the shape alone. A frame owns a family only while the
    adopted revision's depth shape carries the pipelines the frame's catalog has (`IndirectDraws::AdoptedFamilyPipelines`, in
    `DrawFamilyFrame::Pipelines`), so a frame never counts a family as drawn with no recording to draw it.
    DCLF draws every instance the mirror holds this frame.
-   Measured: mirror parity 0 missing, stale or differing with up to 597 shapes and 10,139 instances; 6-25% of instances in view
    occluded.

#### Grass: a visibility buffer

Dense grass is bound by its vertices, so the main view runs them once (`Features/Grass/`, `package/Shaders/RunGrass.hlsl`).

-   **The Z-prepass writes IDs.** Grass's depth draws write `cs.dclf.grass-ids` (R32G32_UINT, one texel in interiors) with their depth,
    in a raster pass of their own after the bucket draws, which stay depth-only: x is the instance slot + 1, 0 where no grass is, and y
    the triangle's lead. Phase one clears the target, phase two loads it.
-   **The lead names the triangle.** A flat value comes from a triangle's first vertex, so `GrassIndicesCS` gives each triangle of a
    mesh a first index that no other triangle of the mesh starts with: it rotates the triangle to a vertex that is still free, or else
    starts it with a copy of its first vertex, an index past the mesh's vertices. The words behind the mesh's indices in the arena give
    a lead's triangle and a copy's vertex. `SV_PrimitiveID` would name the triangle too, but it stops the hardware from sharing vertices
    between triangles, which more than doubles the prepass. Vertices plus triangles must fit in 65536; a mesh past that is not drawn, and
    the log says so.
-   **The resolve shades each pixel once** (`GrassResolvePass`, `cs.dclf.grass-resolve`, before the main colour draws), with a
    fullscreen draw per colour program. It runs the vertex stage's code for the triangle's three vertices, and takes the weights and the
    screen derivatives of the texture coordinate and the position from their clip positions, since a pixel's neighbours can be other
    triangles. So the shading has no `ddx` or `SampleBias`: it samples with `SampleGrad`, the mip bias scaled into the gradients.
-   **A stale ID is caught by depth.** Draws after grass's own (phase two, terrain, first person) leave the IDs under them. The resolve
    computes the triangle's depth at the pixel and leaves the pixel when it is not the depth buffer's, within the rasterizer's vertex
    snapping. What is closer than that belongs to an object whose EQUAL colour draw comes after the resolve and covers it.
-   A draw family takes this path with `DrawFamilyBuild::VisibilityThenResolve`, `main.target` (the ID texture) and a resolve pass of its
    own. The CPU-driven pipeline draws the IDs after its depth pass and runs the same resolve.

#### LOD gates: the scene side

The engine's object and terrain LOD swaps (Upgrade, Downgrade, InitialLoad `Func2`s) are held until DCLF's claims cover the incoming
level (`Features/Lod/LodGates.h`, `LodGateComponent.{h,cpp}`, `LodGateAdoption.cpp`). Otherwise a swap shows
the incoming blocks for the frames before DCLF claims them, undrawn meanwhile.
-   **The engine side** hides a swap's incoming blocks (app-cull) before their attach and keeps them hidden by vetoing the engine's
    show stores (the hidden-store stubs' `Api::ShowVeto`); outgoing blocks are stolen from their quadtree nodes inside
    `FUN_140510a10`, so they stay attached and shown. `LodGates::CaptureGate` is a stacked event on the gates' `SceneStack` channel,
    ordered after the incoming attaches, pinning the incoming roots.
-   **The scene side.** The mirror marks each incoming root gated (`SceneMirror::SetGated`), and `HiddenForWalk` ignores a gated node's
    own hidden bit, so the incoming are classified, bound and joined while hidden. An incoming geometry carries `kVetoObserve` (its
    phases recorded, none applied); the outgoing get `kVetoHold` after the flip. A gate flips when no incoming geometry is pending,
    none is unmirrored, and it has an incoming root. The flip (`GateFlip`) is a component delta on the publication log, and its
    publication claims every incoming geometry the commit found ready.
-   **Adoption.** The frame start hands the installed publications' flips to the component (`Extensions::ComponentsAdopt`), which calls
    `LodGates::Flip` (incoming shown, outgoing hidden) in the frame whose claims are post-swap; outcomes (`LodGates::DrainOutcomes`)
    retire gates, and the next LOD drain releases the outgoing through the engine's own functions. A reattached held block posts a
    `kept` notice (`ApplyGateKept`). Initial loads outside a load screen are gated like swaps.
-   **A block that stayed attached.** A quadtree node keeps a second handle to the block of its map level, and a released block that this
    handle still holds stays attached, hidden by its flip. When the engine later swaps it back in, it joins that swap's gate like a new
    block (`OnAttach`), so the finer blocks wait for it.
-   Lock-free: one atomic per gate, compare-exchange between the swapping thread and `Flip`. Forced releases keep the claims.

#### LOD covers: loaded cells over LOD

A cover is what stands in for a cell's LOD: the attached cell's references, its large references, or its land. LOD goes when its cover is
drawn and comes back before the cover detaches (`Features/Lod/LodCovers.{h,cpp}`, `LodCoverComponent.{h,cpp}`).
-   **What the engine does.** `BGSTerrainNode::UpdateObjectSegments` hides a cell's object LOD 1.2 s after the cell's last reference
    loaded (`TESObjectCELL::IsLODHideTimeReached`, `BGSLargeRefData::IsCellLoaded`), at the manager's next round-robin visit. The full
    objects fade in over the LOD, both drawn. It lowers terrain LOD under the whole loaded grid, also under cells whose land is not there.
-   **Drawn.** The attach hands the cover's geometry to the scene lane (`Extensions::PushStacked`). When every part is claimed, the commit
    settles the cover and its delta carries the token. The frame that adopts the publication notes the token (`NoteDrawn`), one atomic per
    cover. A cover waits for all of its cell's references, trees too. Its geometries are listed after the batch that attaches them,
    when they have entries. A reference with a missing record, or not yet under a node the scene draws from, keeps the cover waiting
    until it is there, its root detaches or the cover closes. A geometry held out of the set on purpose (`kVetoHold`, such as a glow sprite
    that Light Limit Fix draws as a light) counts as drawn.
-   **Held.** Outside a load screen, and where the LOD block has objects for the cell, the cover's references are held at fade amount
    0 (`+0x100`) from their attach: loaded and made ready, but not drawn, so a reference that waits for its textures never shows beside
    its LOD. A held reference in the player's own cell is let go at once.
-   **Removed large references.** The engine takes a reference out of its cell's list when the last plugin that changes it has no master
    flag (AE `0x14028d890`, from `TESObjectREFR::InitItemImpl`), and does not load it outside the loaded cells. The removal has a bug: it
    moves the last entry into the gap and zeroes the last slot, but does not lower the count. `BGSLargeRefData::LoadCell` then queues
    form 0, which never loads, so the cell never counts as loaded and its LOD stays, drawn over the large references that did load. The
    cover does the same (`HasUnresolvedLarge`), because the LOD can be the only thing that shows the removed object, such as a building.
    LOD that keeps such objects out of its large reference shapes would not need this. The cover does not hold the cell's references. This concerns only the LOD
    shapes made for large references (DynDOLOD's `obj...-LargeRef`), and only outside the loaded cells: the other shapes, trees among
    them, and every shape over an attached cell go by the cell's own cover.
-   **The swap** is made in the next terrain manager update. The references' fade-in ends there (`EndFadeIn`) and the cell's segments and
    tree billboards hide in the same update, so one publication carries both.
-   **The land.** The rectangle in which terrain LOD is lowered (`HighDetailRect`) holds only cells whose land is drawn.
-   **Detach.** `TESObjectCELL::Detach`'s hook closes the cell's covers and shows its LOD before the engine takes the cell apart.
-   **Visibility from a cell.** The engine drops LOD blocks that its precomputed data says cannot be seen from the player's cell
    (`BGSTerrainNode::IsVisibleFromCell`), and loads them again later. That data is for a camera near the ground, so from the air the ground
    had holes for seconds. The hook answers yes, so every block in range stays loaded and culling decides what is drawn.
-   `CS_LOD_COVERAGE=1` records what covers each cell on every terrain update (`src/Testing/LodCoverage.cpp`), in every mode.
    `tools/cs-test/lodcoverage.py` counts the cells drawn twice and the ones drawn by nothing.

## Views

Core's bucketed view machinery and the feature contracts it is taken through are [dclf-layout.md](./dclf-layout.md), "The view
contract" and "The shadow-view contract".

### Shadows

#### The shadow views

Shadow views and lights are DCLF's: nothing reads a cull or the renderer's state at a view's draw, and the engine's values feed only
the parities.
-   **Sun views** (`Features/Shadows/Sun/SunViews`): from the cameras CS's port of the engine's update has just fitted
    (`Features/Shadows/Native/SunCamera`), each cascade's camera
    and caster volume and the full-frustum camera. DCLF derives view, projection, eye, viewport and each culling process's planes
    (`SunViews::CullPlanes`: the cascade process's `customCullPlanes` when `doCustomCullPlanes`), which feed the shadow epoch
    and the entry rule.
-   **Reused sun cascades** (`Features/Shadows/Native/SunReuse`, `CS_DCLF_SUN_REUSE`): the second and third cascades' maps are kept for
    up to 8 and 16 render frames, as D3D11's `ShadowCascadeCacheFix` keeps them, which bounds how far a moving caster's shadow lags.
    The render side decides when it adopts the light set. A redraw places the cascade in a texel-snapped square around its slice's
    bounding sphere, 15% wider (5% along the sun, as the depth bias grows with the range), with every caster of that box (`ShadowCameras::Camera::wholeBox`: no full-frustum entry test). A frame
    that keeps the map puts the camera and light transform of its draw into the frame's set, so every reader samples it with the
    matrices it was drawn with. The slice of the frame's own camera is tested against the box each frame, and one that is not wholly
    inside redraws the cascade in the same frame, so a turn or a step never samples past a map. A reused view is neither captured nor
    cleared (`IndirectDraws::HoldShadowView`), and the revisions record the recent view sets with and without the held views. Interiors
    reuse nothing, because Interior Sun's window entry maps belong to the frame that drew the cascade.
-   **Local light views** (`Features/Shadows/Local/LightViews`): the same arithmetic per descriptor. A point light's
    `BSParabolicCullingProcess` culls without planes: by the light's sphere and descriptor 0's equatorial plane, which
    `FUN_141519d20` takes from that camera (its position and forward, the NiLight's `radius.x`). Each view carries them
    (`ShadowCameras::Camera::parabolic*`).
-   **Light selection** (`Features/LocalLights/LightSelection`) ports `CalculateActiveShadowCasterLights` (`0x1414cc570`): it walks
    `activeShadowLights` in order and keeps up to 4 lights (the sun counts when it draws), with DCLF's visibility verdict in the
    engine's operation order and DCLF's room test ([PortalViews::WalkLight](#portalviewswalklight)). It assigns slots and mask
    indices from the 64-bit counter at `0x14338c904`.
-   **Focus shadows** (`Features/Shadows/Local/FocusViews`): from the cameras CS's caster selection (`FocusHost`) has just aimed at the
    focus targets, for whichever light hosts them. The casters are the members whose fade root is the target's
    (`BuildDrawsLatch::focusRoot`). A view is drawn over the whole slice with the sub-rectangle's viewport transform folded into the
    matrices (`FocusToSlice`).
    -   **Hidden actor parts are focus-only casters.** The focus accumulation registers the target's subtree whole, hidden parts
        too: in first person the player's hidden third-person body casts only into the focus shadow. Such a part (`Ineligible::Hidden`
        under a referenced actor node, while Features/Actors admits actors, and a caster: `Coordinator::HiddenFocusCaster`) gets a
        shadow-only record marked focus-only (`kObjectFocusOnly`: `kObjectShadowOnly` with `kObjectDecal`, which no other shadow-only
        record carries). The shadow input keeps the marker (`ShadowEntry`); the CPU path's lane flag (`kLaneFocusOnly`) and
        BuildDrawsCS drop it in every view without a focus root, so cascades and local lights do not draw it, as the engine's culls
        skip a hidden node. The set claims it in the caster phases. A camera
        switch stores `kHidden` on both roots, and the hidden events reclassify the parts.
-   **When the list is decided**: in the game half, as CS selects the casters (`Features/Shadows/Native/NativeCasters.cpp`, through
    `Features/Shadows/Engine/ShadowCasterPoints.cpp`): `ShadowCastersSelected` begins the views, decides coverage
    (`IndirectDraws::DecideShadowCoverage`) and lists the kept lights' views (`ShadowViews::Rebuild`).
-   **Targets and slices** are predicted at Rebuild (`ShadowViews::PredictTargets`). `RenderShadowmap` binds the target only for a
    descriptor that clears, so a point light's hemisphere 1 draws into hemisphere 0's slice; focus views go to their own slices.
-   **Capture.** A shadow light's `Render` never runs for the world's shadow maps. `PrepareLightMaps` does its bookkeeping and
    `DrawLightMaps` captures each of its views (`Features/Shadows/Engine/ShadowMapsNative.cpp`; the frame's two halves
    call them): target and slice, viewport (views can be sub-rectangles of a slice), camera and PerTechnique,
    from DCLF's own light cameras (`SceneRenderer/Render/Shadow/ShadowCapture.cpp`). The shadow epoch then draws every captured view. A view
    that cannot be captured is a tap error naming the light and the reason, and the light has no shadow that frame.
-   **Slots.** Skylighting's map draws through view slot 0 and the frame's shadow views through the slots after it. A slot is a
    sequence buffer, a count buffer and a row of the view blocks (`ShadowResources::viewBlocks`). More slots are more buffers the
    passes declare, so the render thread makes them (`ShadowSlotsRequest`) and builds the graph with them. Either growth is a new
    shadow latch layout. A view is never left native for want of a slot.
-   **Rasterizer state** is the view's placement's. A device without `depthClamp` fails DCLF's setup.

#### Local shadow masks

DCLF's colour draws read `kSHADOW_MASK` as the engine's do: the engine draws every shadow light's channel whole. `Main::RenderShadowmasks`
(AE `0x1414cd600`, its body `0x1414cd6a0`; Community Shaders' `Shadowmasks` range) walks the frame's shadow caster lights and draws one
full-screen Utility pass per light into the mask (render target `0x12`) from the main depth: the directional light's technique
`0x200002 + 0x2b`, a local light's `0x400000` (spot), `0x800000` (paraboloid) or `0x1000000` (dual paraboloid) `| 0x2002 + 0x2b`. It
reads the shadow maps DCLF's shadow views drew and the depth DCLF's Z-prepass wrote, so it covers DCLF's pixels, with no receiver
registration. The full-screen path is taken while the byte at `0x142032fd0` is set (default; no code writes it); the per-receiver mask
passes (render modes `0x10`/`0x11`, `GetRenderPasses_ShadowMapOrMask`) are not what fills the mask then.
-   **Checked** (with a target dump): in Dragonsreach (a paraboloid light) the engine's mask at opaque-end on a DCLF frame
    and a native frame of the same frozen view agree (channel 0's mean 0.427788 and 0.427787; 471 of 8.3M texels apart by more than
    64/255), and the presented image with DCLF's own evaluation and with the engine's mask differ no more than two frames of the
    engine's mask do. The exterior (Tamriel: the directional light and a local one) was checked by eye.
-   **What DCLF dropped.** Earlier, on the premise that the engine draws a local light's mask per registered receiver only, DCLF
    resolved those channels itself: a compute pass over the mask (`core.local-shadow-masks`, 0.084 ms in Dragonsreach), then each
    pixel stage's own eight-tap PCF from per-light records in the frame constants. The engine's pass ran in both cases, so the work was
    done twice: the pixel stages' evaluation cost the colour range 0.065 ms and the frame about 0.07 ms.
-   **Receivers' bits.** A draw applies a shadow light only where its object word carries the light's bit (`BuildDrawsCS`'s
    `LocalShadowMask`, Light Limit Fix's `ShadowBitMask`). In a plain draw (`DCLF_PULLED`) the object word is loaded by the stage's main,
    so anything derived from it is read where used, never initialised as a static (`LightLimitFix.hlsli`: `ShadowBitMaskOf`,
    `RoomIndexOf`; `skinPerGeometry`): a static's initialiser runs before main and sees object 0.

#### The caster rule

`ShadowCasterReject` / `ShadowReject` (`SceneRenderer/Handoff/ShadowViews.h`): `None`, `NotLighting`, `DeclZero`, `Faded`, `Refraction`,
`AlphaBlended`, `DecalNoZWrite`, `NoCastShadows`, `VolumetricOnly`, `DecalPointLight`, `Layer` and `Lod`.
-   `DecalNoZWrite` rejects every decal outside the registration's one exception (`kZBufferWrite`, bit 18 and blended). The sun's and
    spot lights' accumulators have `drawDecals` = 0. A paraboloid light keeps it 1, so by the code it would cast a decal without bit
    18, but it never does (every insertion watched): such a decal is `DecalPointLight`, no caster of any mode, and the point lights'
    observer reports one if a scene ever registers it.
-   **The volumetric lighting copy is DCLF's.** `kCastShadows` clear while the shadow global is 2 makes a volumetric-only caster
    (`kObjectVolumetricOnly`), drawn only into the sun's volumetric copy, never a cascade. One input list holds both classes: a copy
    view sets `kCullVolumetricOnly`, every other shadow view `kCullCastersOnly`, and `BuildDrawsCS` drops the other class first. A
    point light registers a volumetric-only caster like any other, so in the paraboloid mode it is an ordinary caster.
-   Properties no shadow view takes let their entry go (`CastsNoShadow`, `SunEntryAllows`, shared by sun and point lights): decals the
    rule rejects, refraction, alpha blending outside the decal exception, a Utility declaration of 0. A fade does not count, because
    it changes with no event; DCLF writes the masks such geometry needs.

#### Shadow draws

-   **One epoch draws every view** ([One epoch for every shadow view](#one-epoch-for-every-shadow-view)), with plain indirect draws
    (`ShadowViewPass`): one `DrawIndexedIndirectCount` per bucket. The buckets are the distinct pipelines a rasterizer state's map row
    names, depth-only class first (`BucketsOfRow`), sized from `ShadowPayload::keySlotDraws` (`SizeShadowBuckets`; sticky, grown to a
    power of two). BuildDrawsCS takes a slot from `ShadowResources::bucketCounts` and writes the sequence there
    (`StoreShadowSequence`). Utility's pulled vertex stage reads the sequence at the call's first sequence plus the instance. Not
    device-generated commands: they cost about 1 ms of the views' 2.25 ms; plain draws with the index pool brought the views to
    1.97 ms against native's 1.98 ms.
-   **Depth-only and discarding classes.** `FragmentDefersDepth` scans the pixel SPIR-V for `OpKill`, `OpTerminateInvocation`,
    `OpDemoteToHelperInvocation`, depth or sample-mask export, image writes and atomics (`kShadowDiscards` against
    `kShadowDepthOnly`). Utility compiles DCLF's depth-only techniques without an alpha test and with an empty pixel `main`. Never mix
    the two classes in one indirect execution set: the driver put the whole set on late Z (0 early-Z samples against the engine's
    51 M). Paraboloid techniques (`RENDER_SHADOWMAP_PB`) discard by design and stay late Z.
-   **The view's rasterizer state.** Each view draws with its own: depth bias, slope, clamp and cull, as the engine binds it. A view's
    state is its rasterizer table entry at cull mode 1, not the renderer's current one (the Utility shader sets the cull mode per pass,
    so the renderer's is whatever drew last); a view with no entry at 1 (the volumetric copy) takes its entry at 0. A two-sided caster
    draws without culling (`kRasterTwoSided`). In a sunlit interior Interior Sun's Force Double-Sided Rendering draws every shadow view's
    casters without culling, except skinned ones and those with `kAssumeShadowmask` (`kShadowKeepsCulling` in the key slot's technique).
    Each placement then draws with its state's unculled twin (`ShadowEngine::CasterStateTwins`), an id whose map row names the culled
    state's two-sided pipelines. The twins are in the catalog only in such a cell (`Extensions::CasterCulling`), beside the culled
    states, so the setting changes at once and other cells build nothing for it.
    A state with `DepthClipEnable` off draws with depth clamped to the viewport's range
    (`ShadowRasterState::depthClip` to BasicRHI's `RasterState::depthClip`, Vulkan `depthClamp`, as DXVK draws it), where
    `FixedFunctionFeatureInfo::depthClipDisable` says the device can. The engine's own states all clip,
    so the path is not reached in normal play. CS's `ShadowmapCascadeRasterizerFix` swaps per-cascade states in around the cascade
    loop only. States are registered by `DrawPipelines::ShadowRasterStateId` from `EngineRasterStates()`; the id is
    `ShadowPipelineKey::viewState`, a mode's states are sorted lists (`ModeRasterStates`: casters and volumetric-only), and a shadow
    input names a key slot resolved through the view's state row (`BuildDrawsLatch::pipelineMapOffset`). Not a union of every raster
    state's buckets per view: it cost 0.2 ms of GPU a frame to save a 0.35 ms wait every several seconds.
-   **The view's depth range is a value.** The engine alternates a shadow viewport's max depth (1 against 0.99997); the view block
    carries it (`DCLFDepthRange`, PerTechnique c3) and the vertex stage applies `z' = min*w + z*(max-min)`, so the shape does not change
    with it.
-   **Cull volumes.** A sun cascade view culls against the engine's caster volume (the latch holds `customCullPlanes`). Clamped views
    (mode 0xE) cull with no near plane (`kCullNoNearPlane`), and `Utility.hlsl` pancakes such casters to z = 0
    (`RENDER_SHADOWMAP_CLAMPED`). A point light's hemisphere culls as its process does (`kCullParabolic`, the sphere and plane in
    the latch's first two plane slots): `FUN_14151a1e0`'s codes through `ParabolicSphereMask`, the front hemisphere every caster
    meeting the sphere, the back one (`kCullParabolicBack`, while the light has both maps) those not wholly in front of the plane. Its
    camera's view-projection bounds nothing the paraboloid draws, so it is not tested.
-   **Arena blocks** sit at fixed offsets from resources (`ShadowArenaBlocksOf`: zero block, SharedData, FeatureData), so the first
    revision's shapes match the first commit's.
-   **The sun's full-frustum processes** (the engine culls the scene once per `fullFrustumCullingProcessArray` entry before the
    cascades, and a cascade walks only entries some process kept) are written once per frame slot into a region of the shadow latch
    block (`ShadowLatchLayout::SunEntryOffset`, 112-byte `SunEntryProcess` records), named by every sun view's latch
    (`BuildDrawsLatch::sunEntryOffset`), any number of them. `BuildDrawsLatch` is 432 bytes, its payload block included.

#### The sun's casters

No engine cull and no shadow registration runs for the sun: the cascades' casters are the set's, culled per view on the GPU.
-   **An entry's sun entry** is its reference root for a static reference and its nearest `BSMultiBoundNode` for terrain; for an actor
    it is the cell's container, which the engine never tests (`Coordinator::ResolveSunEntry`, `Tracked::entryRoot`, once per tracked
    geometry).
-   **The engine's entry rule on the GPU** (`kCullSunEntry`, `OutsideSunEntry`): a sun input carries its entry
    sphere (`SetSunEntryRow`), and a sun view drops an input whose sphere lies outside every full-frustum process. Spot lights share
    mode 0xE's inputs, so only the sun's views apply it.
-   **The entry candidates** (`Coordinator::UpdateEntryCandidates`): the entries whose shown geometries DCLF draws or that cast nothing,
    judged again only for entries a change touched. They carry the ownership plans ([above](#the-entries-dclf-has-whole)).
-   **A caster not yet a member** casts no sun shadow until it joins. **A refused caster** casts none at all: the coordinator's refusal
    line says so with the object's name ([The DCLF set](#the-dclf-set)).
-   **A view DCLF has not made yet** has no shadow until it exists. During a load's hold ([Load screens](#load-screens)) the frame with
    such a view is not settled, so the loading menu stays open over it.

#### The colour pass's sun test

ShadowDir and DefShadow (pass descriptor bits 13, 14) are decided on the GPU, so one pipeline serves both cases (pipelines fell from
88-90 to 72-74 at Riverwood). The membership pass (`MembershipPass::sunTest`) gives the bits an object takes when its bound meets a cascade and
`kObjectSunTest` marks it; the colour dispatch tests the bound against the cascades the latch carries (`InSunCascades`) and on a
miss sets `kObjectSunMiss` in the draw's object word, which `Lighting.hlsl`'s `PixelDescriptor()` reads (`DCLFSunMiss`) to drop the
two bits with the light count. The cascades come from DCLF's own views (`Extensions::SampleSunCascades`), captured on every frame the
sun accumulates and written into a region after the main latch (`MainLatchLayout`, 208-byte `Draws::GpuCascade` records). The
engine has no bound on the cascade count (`iNumSplits`, the shadow map array's slices): the views keep them in a vector and
the layout grows (`ReserveMainLatch`). A frame where the sun did not accumulate draws sun-lit passes unshadowed.

#### The local lights' casters

A point or spot light's casters are the set's members, culled on the GPU by the view's volume ("Cull volumes" above); no engine cull
runs for the light. CS's caster selection does the bookkeeping of the engine's `Accumulate` for each kept light
(`Features/Shadows/Native/NativeCasters.cpp`, `KeepLocal`): the light index (`+0x160`), the bit (`+0x164`) and the count, since the masks and
Light Limit Fix read them. A member's light bits are found on the GPU (`LocalShadowLights`: the object word's bits 26-29).

### The occlusion maps, drawn by DCLF

The precipitation accumulator's two views (render mode 0x1C) are drawn by DCLF's shadow epoch
(`Features/OcclusionMaps/OcclusionMaps.h`): Skylighting's sky occlusion map while Skylighting is loaded, and the
engine's precipitation occlusion mask with or without it.
-   **The mask without Skylighting.** Skylighting drives both maps when loaded (its hook of Main::Draw's precipitation occlusion call,
    and its own pass rule). Without it the shell does the mask's part: `DrawcallLimitFix::RenderPrecipitationAtShadowMaps` (Deferred's
    `Main_RenderShadowMaps` hook, after Skylighting's) sets it up, and `Hooks::Main_Precipitation_RenderOcclusion` (the same call,
    Main::Draw +0x3A1 SE, +0x3BF AE) replaces the engine's render. Both act only on a frame the engine would render the mask
    (the capture's `Block::engineMask`, `Main::Precipitation::RenderOcclusion`'s condition, AE `FUN_1404076c0`: the occlusion map
    flag of `TogglePrecipitationOcclusionMap` on, either weather's precipitation rain or snow, and a precipitation object). The mask's
    occluders are then the engine's rule (`EnginePrecipitationTechnique`: `BSShaderProperty`'s `GetPrecipitationOcclusionMapRenderPasses`,
    vfunc `0x2D`, AE `0x1414afd50`), with no size test, and no tree-animated or anisotropic-lit occluder.
-   Each map has its set phase and view bit (`kSetOccluderSky` / `kViewSkyOccluder`, `kSetOccluderPrecipitation` /
    `kViewPrecipOccluder`), its occluder rule (`OccluderRules.cpp`), and its target: Skylighting's texture for the sky map, depth
    target 10 for the mask.
-   **No ownership exception is needed**: only Skylighting's `Prepass` compute reads the sky map, so DCLF draws the whole map, with no
    residue.
-   **One pass rule.** Skylighting's rule is the static `Skylighting::OcclusionTechnique(property, geometry, skylighting)`
    (`src/Features/Skylighting.cpp`); its hook and DCLF's walk call the same function. The precipitation mask takes no skinned object,
    no multi-texture landscape, and none of the sky map's BSX filter. The sky view rejects a bound radius of 32 or less on the GPU
    (`kCullMinRadius`). An occluder whose bound lies wholly below Skylighting's probe grid's bottom less the margin draws nothing (a
    cull plane latched each frame, `OcclusionMapContribution::floorHeight`). The shadow epoch latches it before the frame's grid
    update (`UpdateSharedData` at `EarlyPrepasses`), so the floor is the lower of the last update's bottom and the one this frame's
    main camera takes, less the margin (`SkyFloorHeight`): never fewer occluders than the grid the probes read; a few more on a frame
    whose camera moved a grid cell up. After a reset it is none, as Skylighting's own test.
-   **In the shadow epoch** (`Schedule/Frame.cpp`: no epoch of its own). The maps' views are the shadow shape's after the placements
    (their slots, `OcclusionSlot`; layouts as placed at setup, so a map's first frame, as when rain starts, needs no new shape), culled in the same
    dispatch and drawn by the same passes; a frame's set of drawn views (placements and maps) is a variant of the recordings
    (`ShadowFrame::activeViews`), so a frame without a map (interiors, Skylighting not drawing) records no map work, and
    a map not drawn gets a zero latch. Why: the maps' own epoch cost its external entry and exit barriers, its latched copies and its
    culling dispatch (about 7-12 us and 15 us) every frame they drew.
-   **The shell's calls** (`src/Features/DrawcallLimitFix.h`). At the shadow maps (Deferred's
    `Main_RenderShadowMaps` hook, Skylighting's `RenderOcclusionAtShadowMaps`): `OcclusionReady`, whether DCLF draws the map in the
    frame's shadow epoch; if so DCLF's view is set up (`OcclusionView`); `AfterShadowMaps`
    draws the maps taken with the shadow views. A map it cannot draw is held during a load's hold, and else is a tap error that names
    what is missing. At the engine's occlusion point (`Skylighting::RenderOcclusion`) a map the shadow epoch did not draw
    (`OcclusionDrawn`) holds no occluders. No engine call and no engine state is involved in guest or native: the capture
    (`Snapshot::PrecipitationOcclusion`) holds the inputs, and the mask's camera (`DrawnMask`) and Skylighting's sky map camera are
    computed from them for the drawn camera. The mask's pass clears its target; the graph clears the sky map after the probe
    update read it (`ORGSkylighting`). The engine's `SetupMask` and `RenderMask` run only on D3D11. The sky direction and the
    reset are chosen once a frame, wherever the frame's first map is set up (`BeginOcclusionFrame`).
-   **Why the shadow maps' point is safe.** Main::Draw runs `RenderShadowMaps` (+0x2EC), `RenderDepth` (+0x395), the precipitation
    occlusion (+0x3A1), then `RenderWorld` (+0x831). The occluders and their views are the shadow epoch's payload, index pool and latch
    block, and the camera is the frame's (the main cull is done; nothing between moves the precipitation camera or the sky direction).
    No reader of either map runs before the `Prepass` (Skylighting's probe update, Wetness Effects' t70, the precipitation's blended
    draw); `OcclusionTransform`, which the probe update reads with its map, is set where the map is.
-   **The view** (`OcclusionView(map)`, once the map's camera is set up): DCLF computes the matrices, eye and viewport, with depth range
    0-1, slice 0, back-face culling at the renderer's fill, no bias and no scissor; a two-sided occluder draws without culling.
    Skylighting narrows the camera to one quarter a frame (`QuarterFrustum`), and the projection is that quarter's, so
    DCLF culls the same quarter with no planes of its own.
-   **Joining occluders** are left out of the map until they join (`FrameView::SetLacking` counts them), never handed to the engine's
    cull.
-   **The fade rule.** `SetupMask`'s cull runs without `cameraRelatedUpdates`, so `BSFadeNode::OnVisible` recurses into a not-settled
    node only while `currentFade > 0` and `fadeAmount != 0`; DCLF's maps apply the same rule from FadeStateCS's state
    (`kCullFadeOnVisible`, `FadedOutOfOcclusion`). An occluder under a root DCLF does not service is not ready for the occluder phases.
-   **The depth pass's alpha reference.** Under `RENDER_DEPTH` with `ALPHA_TEST`, `Utility.hlsl` also discards below `PerGeometry
    AlphaTestRef.x`: the engine writes `0x3F7EFEFF` while the object blends, else `threshold/255` plus just under one step
    (`BSUtilityShader::SetupGeometry`); DCLF computes it from the object record (`DCLFDepthAlphaTestRef`).
-   Measured at Riverwood: `SetupMask` 0.43 ms and `RenderMask` 0.34 ms down to 0.022 ms, plus a 0.03 ms epoch (the maps' own, before
    they were drawn in the shadow epoch).

### Water reflections

DCLF draws the water reflection cube map's plain faces as a view of the one scene (Features/Reflection),
with set phase `kSetReflection` and view bit `kViewReflection`.
-   **Members**: objects with a LOD technique (`LodLightingTechnique`: 9, 13, 15, 18), joined once their pipeline slot's forward
    pipeline is built (`PhaseReady`), and the faces' tree LOD. A face is plain (mode 0) or has no sky (mode `0x19`,
    bReflectSky off). Without a sky, or where the sky shows nothing, it is cleared to the engine's clear colour and holds its LOD.
    One with silhouettes (`0x1B`) is not drawn, a tap error that names it.
-   **In the depth epoch, at the depth commit** (`Features/Reflection/ReflectionEpoch.cpp`; the `reflection` epoch is hosted by `main.depth`:
    "The schedule"). `TESWaterReflections::Update` renders one face per call, twice a frame, before the depth pass, and nothing between a
    face render and the water's read of the cube touches it, so drawing in the depth epoch is still before the water reads it; the depth
    epoch's exit makes the faces visible to the engine's work after it, as the reflection epoch's own exit did. An epoch's draws must never
    read two publications: the faces must follow the depth commit's index pool copies, which bring the index pool and the scene's buffers to
    the publication whose scene list they draw (against the frame before's pool, a reassigned slot drew old indices against new vertices: a
    device fault). In the depth epoch: the latched copies take the faces' lists; the faces' cull (BuildDraws, tree LOD's per face) runs once
    phase 1's depth is drawn, beside the depth pyramid, so neither holds the depth draw back; the faces' draws after the rescues' depth.
    The faces' commit (`Execute`, `ViewPoint::DepthCommitted`) runs inside the depth commit, before its recording is submitted: the
    recording with the faces' work when it committed faces, else the same without it (no water in view: the faces'
    passes record nothing; their barriers stay). Measured before the merge: the reflection epoch's entry and exit barriers about 3-4 us
    each, its latched copies about 4 us; its build 21-23 us, tree LOD's face cull 13-14 us, the faces 86 us.
    The view work that depends on tree LOD's decision runs at `ViewPoint::FrameStartAfterTreeLod` (`Reflection::Prepare`: the targets,
    the LOD slots' forward pipelines).
-   **The shape always has six faces**, so recordings hold across frames; a face the frame does not render culls and draws nothing.
-   **The LOD roots.** The water update notes which LOD roots its `bReflectLOD*` settings ask for (`ReflectionFaces::UpdateLodRoots`:
    `kLodRoots`, LOD land and objects; `kTreeRoot`, LOD trees), from the add-root calls (`0x14052080d` land, `0x140520826` objects,
    `0x14052083f` trees; the sky's is `0x140520854`). These are the cube camera's only roots: no cell root is ever added. A face is drawn
    once DCLF can draw both kinds (`IndirectDraws::ViewLodRootsOwned`), which the load hold waits for. A tree LOD family with nothing to
    draw counts as drawn (`DrawFamilyFrame::empty`): some LOD setups have no tree LOD. DCLF draws the faces' sky itself
    (`Features/Sky`), with its sky-object effects.
-   **Programs and pipelines**: `ShaderPrograms::FindForward(vertex, pixel)` (a main pipeline's pulled vertex stage and the colour pixel
    stage without `Deferred`); `FindDrawFamilyForward` (DistantTree with `AlphaTest`). Pipelines resolve from a catalog passed
    explicitly (`ForwardPipelineOf(catalog, key, targets)`), so a revision resolves from its publication's catalog. The Z-prepass
    layout, the face's colour (`R16G16B16A16_FLOAT`) and DCLF's own `D24_UNORM_S8_UINT` depth, LESS_EQUAL with writes, the engine's
    winding, no blending.
-   **Culling**: BuildDraws over the scene list with `kViewReflection`, frustum only, one latched dispatch per face; the latch's slot
    map sends each LOD slot to its forward pipeline's bucket. Tree LOD: TreeLodCullCS phase 1 per face (no occlusion) into the face's
    list.
-   **Drawing**: per face, a pass on its slice of the engine's cube target (loaded: the engine's sky is in it, and it writes no depth)
    and DCLF's depth (cleared); bucketed plain indirect draws, then the face's tree LOD.
-   **Constants**: the main material and pipeline rows; the frame push is the view's own frame constants
    (`ViewResources::frameConstants`) with VS/PS b12 the face's block, written by the view's commit (`CommitView`) through Core's one
    frame-record writer (`SceneRenderer/Render/Resources/FrameRecords.h`, shared with the main and shadow commits), and the view's own copies
    of the engine's frame buffers (`ViewResources::frameBuffers`, `LatchFrameBuffer`). The faces' frame textures
    (`kFaceFrameTextures`) each take a source from this frame: the character light, a registered frame texture from each CS
    integration, null where CS may have bound another texture there. Light Limit Fix's t35-t37 read null on purpose (they are the
    main camera's clusters). The face draws' only constant difference from the main rows is `DirLightDirection` in about the fifth
    digit (the faces render with another moment's sun).
-   **The camera**: the face's, from the capture's water work (`RenderGraph/Native/WaterEffects`).
-   Measured at Riverwood: about 0.06 ms of render thread an epoch and 0.09 ms GPU a frame, where the engine's own face work had been
    about 0.5 ms of render thread and 1.66 ms median including its cull.

#### The state

Every face draw culls front faces (`D3D11_CULL_FRONT` with CCW fronts): a cube face's projection mirrors the image. So DCLF's face
pipelines cull front faces unless two-sided (the view contract's `cullBackFaces` off). The LOD draws test and write depth with the
alpha test on; the sky tests without writing.

### First person as a view bit

The player's first-person skeleton is a category root of the one scene, drawn by two view epochs, the depth one hosted by the depth
epoch (Features/FirstPerson; Core's view
engine, `SceneRenderer/Render/Epochs/ViewEpoch*.cpp`, `SceneRenderer/Render/Views/ViewSlots.h`, shared with the reflection faces;
decals on its entries draw in its forward part).
-   **Coverage** (`Covered`): the latch, both epochs covered, the depth copy imported, no rebuild pending, and a way to draw its
    forward part. That part has no plain buckets, so a GPU-driven graph without device-generated commands (AMD, Intel) draws it only
    through the direct forward family (`GraphConditions::firstPersonForwardDirect`). Without either, the engine keeps the whole view.
    It was off by default until 2026-11 because the engine's few dozen draws cost less than the two epochs (0.15 ms in the
    hand-back sweep); it is on because coverage that depends on a switch is engine work left on the render thread.
-   **Membership**: the first-person root (`CaptureRoot`), its geometry tracked like an actor's. Set phase `kSetFirstPerson`, view bit
    `kViewFirstPerson`, never `kViewMain`, a caster or an occluder bit. The classification stops at the root before the hidden test
    (its `kHidden` is the view's). A first-person slot takes part for opaque, alpha-tested and forward keys; never for refraction or
    shadow-only objects; decals only through `Coordinator::ViewDecalForward`.
-   **The latch** (`FirstPersonLatch`): `Main::Draw`'s condition recomputed: the root's `kHidden` clear, the main menu closed, and the
    camera not the free camera.
-   **Camera**: the engine's first-person camera as `FUN_1414cb020` sets it up (the world camera's rotation at
    `GetFirstPersonNodePosition`, `firstPersonFOV` plus the animated offset, near `fNear1stPersonDistance`, the world's far), in world
    space. The first-person epochs' `CameraPosAdjust` is the world eye, not the first-person camera's translate: the rows are world
    space (`Features/FirstPerson/FirstPersonEpochs.cpp`, `CaptureCamera`). DCLF never reads the skeleton while the engine has it
    shifted: FrameValues takes the members' rows and palettes at the frame start, and the producer never samples a first-person item.
-   **Depth epoch** (`fp.depth`, hosted by the depth epoch: "The schedule"; committed at the depth commit, `ExecuteDepth` at
    `ViewPoint::DepthCommitted`): draws every member untested (`ViewShape::frustumCull` false: a handful of objects, always before the
    camera; the frustum test against the members' bounds dropped the weapon in some places and orientations) and draws the
    buckets' Z-prepass depth pipelines into the main depth, after the HZB build (the HZB leaves the arms out) and both phases' depth,
    and before `kPOST_ZPREPASS_COPY` is taken; the forward range is the CPU pipeline's (`view.direct`). Its inputs are this
    frame's at the depth commit: the first-person camera is set up in `Main::Draw` before `RenderDepth`, the depth range is the
    shape's (a revision input, taken at RenderDepth's first-person draw by `RenderDepth`'s second argument: `TakeDepthRange`), and
    nothing of the world draws depth between the world-drawn point and RenderDepth's first-person draw, where the engine draws only
    its residue. Its cull runs after phase 2 (the visibility verdicts the
    frame's own epoch at that draw read). A frame not in first person submits the depth epoch's recording without its work.
-   **Colour epoch** (`fp.colour`, `Main::RenderFirstPersonView`'s accumulator render; an epoch of its own, sharing `fp.depth`'s shape): the same sequences with each bucket's
    first-person forward pipeline into kMAIN and the motion vectors, tested against `kPOST_ZPREPASS_COPY`, then the membranes on
    them, then its forward range. The CPU pipeline draws the buckets in `view.direct-colour` and the forward range in `view.direct`:
    one run of its site, recorded by two late passes (`SitePart`).
    Both epochs use the viewport depth range [0, `f1stPersonFarDepthRange`]. First-person forward keys carry
    `kForwardKeyFirstPerson`: two attachments, every channel written.
-   **Membranes** (hit shaders, enchantment glows; `first-person.membranes`, Features/MenuViews): the ones on parts under the
    first-person skeleton, computed as the world's are, from this frame's first-person block, eyes and depth range
    (`SampleFirstPersonInputs`), and reading each part's placement and palettes by slot. Computed before the epoch is submitted
    (`ViewPoint::EpochBefore`) and latched in its commit (`EpochCommit`). A part the view's set does not draw gets none.
-   **Sun shadows on the arms**: no first-person caster (the casters run with both roots hidden); the colour pass samples the
    screen-space shadow mask made from the main depth, which holds the arms' depth.
-   **First-person decals**: a decal in group 1 or 2 on a first-person entry becomes a forward object of the first-person forward part
    (no Deferred, the blended group's blend mode, depth tested); `forwardDecalGroup` carries the group's bias mode in the key.
-   **The frame's culled bits**: `FrameGlobals::cullHidden` holds the first-person subtree's live bits, taken at RenderDepth's
    first-person draw after both first-person culls (`FrameGlobals::NoteFirstPersonCulled`), used by the next frame's capture.
-   First-person refraction (`HeatRefraction`, the Flames hand) is not drawn: the first-person colour epoch has no refraction pass.

### Portals

The compact instruction encoding and fade-root GPU batching are described in
[Portal query batches](./dclf-portal-query-batches.md), including validation status and the point-light consumers still requiring migration.

The main camera's portals and occluders are DCLF's own (`Features/Portals/PortalViews`).
-   **The walk** ports the engine's (`FUN_1401a43c0` -> Traverse `FUN_1414a41e0`) and the `BSCompoundFrustum` builders. It runs on the
    render thread right after `Main::Update`'s own walk (the feature's `PortalWalk` thunk) and writes nothing to an engine object.
-   **The programs** (`kPortal*` in `Records.h`, `PortalPrograms.hlsli`) go to the GPU whole each frame: view planes, a directory
    and the records, in an immutable pooled backing sized to the encoding that the depth commit publishes and every execution
    retains until GPU retirement. The depth latch names it (`BuildDrawsLatch::portalProgramsIndex`; 0 only when allocation failed,
    the frustum alone). Each fade root's program is its nearest room ancestor's (`PortalViews::ProgramOf`). The fade-root query passes
    batch roots by program before `FadeStateCS` consumes their verdicts. Main members use a separate object-indexed batch; BuildDraws' phase 1 consumes its tagged verdicts
    and rejects a member whose root's program culls its bound.
-   `PortalViews::VisibleSet` answers `Main::IsRoomVisible` ([Room visibility](#room-visibility-the-tree-list-the-actor-stamp)).

#### PortalViews::WalkLight

A shadow light's rooms (`PortalViews::WalkLight`, `CommitLightWalk`, `LightSelection::lightRooms`): a port of `FUN_1414a2530` ->
`FUN_1414a6400`, kept per light, with three cases:
-   **Not walked** (the entry stays as constructed: unbound space, no rooms) when there is no graph or no rooms, the NiLight is hidden
    or its fade is under 0.05, or the light is on an object node (`BSLight +0x130`).
-   **Not portal-strict** (`+0x47`): unbound space plus every room whose bound meets the light's sphere.
-   **Portal-strict**: Traverse from every room holding the light camera's near point, else from unbound space. The light's room
    process (`+0x128`) has its own orthographic camera; the portal test is `BSParabolicCullingProcess::TestBaseVisibility2`, and with
    `+0x30200` set either side of the light's plane.

Occluder states and boxes are the main walk's. A light's edge flags persist only once the light is kept (`CommitLightWalk`). An
unwalked light keeps its entry.

## The CPU-driven pipeline (experiment)

A second pipeline, switched live against the GPU one (`dclf:pipeline=auto|gpu|cpu`; Auto draws exteriors GPU-driven and interiors
CPU-driven, and every cell CPU-driven on a GPU with the legacy binding model; `CpuPipelineForCell`, resolved at the Begin that adopts
the toggles or the cell kind by `UpdateGraphConditions`), to measure how much of DCLF's GPU overhead goes
when the CPU culls and records instead: the GPU cull (BuildDrawsCS, the HZB, the sorts), the epochs' entry and exit barriers and
DXVK's list splits at each epoch. The GPU path does not depend on it, but for its forward family, which goes through this pipeline
([The forward epoch](#the-forward-epoch), "The forward family on the CPU"). The contract is `SceneRenderer/Render/Direct/Direct.h`.

**Suspended policies, in this mode only.** "DCLF owns all culling, on the GPU" (the CPU culls) and "No per-view lists" (the
snapshot builder makes a list per view type). Why: they are what the experiment measures. The claims, the set and the
engine boundary are the GPU path's: the same objects are DCLF's; only how they are drawn changes.

**The frame.**
-   **View batches.** The snapshot builder makes, with each snapshot made for a CPU graph, one immutable `ViewBatchSet`
    (`SceneRenderer/Render/Snapshot/ViewBatches.cpp`, `MakeViewBatches`): a list per view type (main, decal, forward, refraction, sun, spot,
    point, the two occluder maps, reflection, first person) of fixed-size SoA batches (4096 lanes by default: `CS_DCLF_CPU_BATCH`, the menu, `dclf:cpu-batch`), ordered
    by pipeline bucket then object, with resident sequences (one resolved `DrawSequence` per drawn object, partition and view
    class) in a pooled version of their own. FrameValues' producer writes the movers' spheres into the batches' live column of
    its parity.
-   **Scene lists, kept between sets** (`SceneRenderer/Render/Snapshot/SceneLists.cpp`). A set is
    not built whole per snapshot. It is assembled from three segments per view:
    -   a **base**, sorted, shared by every set until the next compaction, with a dead bitmap per set (`ViewBatch::dead`, which the
        cull ANDs into its pass);
    -   a **delta**, the lanes appended since the base;
    -   a **volatile** segment, rebuilt per set: the tails' inputs, inputs with a stream row, and the decals, whose order matters.

    The resident region's journal (`ChangeJournal::Snapshot::ForEachRun`, keyed by object slot, since region indices swap on
    removal) gives the changed objects. The geometry slots' journal, the snapshot spheres and the mover flag re-emit the objects
    that depend on them. A changed object's lanes are tombstoned and its new lanes appended. The sequences are an append-only
    persistent store, then the set's volatile ones. Each set's version is built from its predecessor's: a GPU copy, plus a delta
    upload of the appends and the volatile region. Compaction rebuilds the base. It runs synchronously when a global input
    changes (the batch lanes, the Z groups, a shadow slot key, the main-ness, a full journal resync) and asynchronously on the
    pool at thresholds (delta above a quarter of the base, dead lanes above a quarter, dead sequences above a half). The
    asynchronous result is adopted at a later set and caught up from its snapshot's epochs. In the heavy exterior, turning, a set
    costs 1-2 ms on the builder against ~18 ms whole, and uploads ~440 KB against ~20 MB. A forward-only set is still built whole.
-   **Wide cull kernels** (`SceneRenderer/Render/Direct/CullSimd.h`, over OMS's sphere cull, `Cpu/SphereCull.h`). The frustum pass and the portal programs' plane set test (16 bounds a group)
    run in the widest kernels the CPU and OS support: AVX-512 (F and BW) or AVX2, else SSE. Each kernel lives in a file built for its
    instruction set alone (`CullAvx2.cpp`, `CullAvx512.cpp`; `cmake/RenderGraph.cmake` gives them their `/arch` and leaves the game's
    PCH out). The CPU's support is detected in `Cull.cpp`, which is built for the baseline. A group stops testing planes once every lane
    in it is decided, and the frustum pass folds in the tombstones. The kernels keep the SSE pass's and the shader's operation order (no
    FMA), so their verdicts match bit for bit. A paraboloid view (the point lights' faces) gets its whole verdict from the wide pass (the per-lane
    `ParabolicRejected` is skipped). The lane loop then visits only the lanes the pass kept, found 16 pass bytes at a time. In
    the heavy exterior on a Zen 5 CPU, the cull costs about 55-60% of the SSE path's cycles: the frustum about a third, the
    paraboloid half, the portal pass three quarters. The portal batch reads the producer's programs in place, trusting them: no walk
    check or decode a call. It walks the program once a call: each operator over every 16-bound chunk routed
    to it, its planes read once and all of them evaluated (a predictable loop). The heavy exterior's one program has 42-54 operators: a
    group of 16 bounds visited about 36 of them, against about 12 for one bound, and a group of 32 hardly more, so walking per group paid
    the walk's overhead once a group. Tried and dropped: the sun entry drop as a gathered wide pass (the gathers cost more than the loop
    saved); grouping a call's bounds spatially (a group still visited as many operators); culling the views of one list together (the sun's
    cascades and a point light's faces pass nearly disjoint lanes, so a lane's work is rarely shared).
-   **Pushed colour and depth draws.** The colour lists (main colour, the decals'
    second pass, forward) and the main depth list draw with each key's own pipeline, its colour or depth variant, under the main
    layout. The recorder pushes each draw's 24 words, as a device-generated draw's Constant argument: the sequence's CPU copy
    (`ViewBatchSet::Sequence`), its rows placed at the set's bases, an animated material row pointed at its row of the frame's copy
    (`ViewBatchSet::animatedRowOf`), the blocks' addresses derived from the rows, and the draw's object word. The layout maps the
    blocks from those pushed addresses. Why: the pulled colour pipelines' pixel stages load the same blocks through the rows'
    addresses. On NVIDIA (RTX 5080, `DXVK_PIPELINE_STATS`) that cost 25-30 registers: 96 became 123-127, and 128 became 148-151.
    That is one occupancy step: 21 warps an SM became 16, and 16 became 13. The pass launched the same warps but kept fewer
    resident. Its launches were stalled on register allocation 96% of the time, against native's 84%. In Dragonsreach the colour
    draws went from 0.347 to 0.324 ms (native's whole colour pass is 0.29-0.31 ms), and frame time fell by about 0.035 ms. Pulled
    vertices were not the cost: the vertex stages are about 1% of the pass. The depth list's gain is small (42 to 39 us), but both
    passes then compute their positions in the same vertex build, as the GPU path's device-generated classes do. A recording with
    Terrain Blending's depth offset keeps the pulled depth pipelines, which read the offset from their push data. So does a key
    without its own pipeline, which binds its pulled one under the Z-prepass's layout.
-   **Relative rows.** A direct draw's sequence holds its rows as offsets (`kDirectFlagRelativeRows`). The list pushes the set's
    row bases once (`kDirectDrawPushRowBases`: the pipeline and material rows', or the shadow rows'), so resident sequences
    outlive the payload's row versions. The list also pushes the frame's copy of the animated material rows
    (`kDirectDrawPushAnimatedRows`, the latch's `animatedRows`). A row whose header names an animated row is drawn from that copy
    (`DCLFSequenceRows`), as `BuildDrawsCS`'s `MaterialRowAddress` does for the GPU path. Without it, texture transforms
    (scrolling water, waterfalls) froze in CPU mode. The copy is written by the depth site's pre-work from the depth latch, which
    needs the colour commit's own slot (Lifetime, below). A view recorded per snapshot pushes 0 and draws the captured transforms.
-   **The graph.** `GraphConditions::cpuPipeline` leaves every DCLF epoch's passes out (the draws, the HZB and phase 2, the
    visibility and fade-event readbacks, `fades.state`, tree wind's compute pass); their latched copies' targets are still
    published (`Draws::PublishLatchedTargets`). The build posts it with the revision inputs (`RevisionInputs::cpuPipeline`):
    such a revision records nothing (`AssembleRevision`), and an epoch is covered by its shape and the snapshot's view batches
    (`DecideEpochCoverage`). A switch takes effect when a frame revision adopts a scene recorded on the graphs built for it
    ([The frame start](#the-frame-start)).
-   **The sites** (`SceneRenderer/Render/Direct/Sites.cpp`) replace the draw epochs at the same triggers. The commits run on the render
    thread as in the GPU path (`Direct::ExecuteEpoch` runs the epoch's body outside any ORG epoch); at the point the GPU path
    submits its recording the site culls its views on DCLF's pool (`Cull.cpp`, `CullBatch`, a frame-critical job per 2048 lanes of whole batches) and queues one
    callback into DXVK's command stream (`RenderGraphRuntime::EmitExternalCommands`, waiting for the frame values). The site's
    epoch is an external ORG epoch (`RenderGraphRuntime::ExecuteExternalEpoch`): its commit runs as the epoch's body on the
    render thread and stages its uploads with the graph's upload service (`CommitUploads`). On DXVK's CS thread the callback
    adopts DXVK's command buffer and runs that epoch's execution, one segment per call: the staged uploads, the pre-work passes
    (latched copies, index pool, texture transforms, tree wind), then the late pass that records the views' direct draws
    (`Recorder.cpp`) inside one rendering per pass. It leaves the global exit barrier to DXVK. A site whose segment has no CPU
    pipeline passes submits no epoch: its commit runs with the graph's services active, and the next epoch's commit takes
    its uploads (`TakeStagedUploads`). The sites: shadow (`shadow-maps.after`: the sun, spot and point views and the
    two occlusion maps, each into its map's slice, `ShadowSite.cpp`), depth (main depth, the families' depth, and the hosted
    views: the reflection's faces into their cube and first person's depth, `ViewSites.cpp`), colour (decal depth, main colour,
    the families' colour, the second pass), forward (forward and refraction) and first person's colour (`fp.colour-render`).
    Every site records into secondaries of the CS thread's (`SiteFrame.h`, `SiteOut`).
    That is guest mode. **In native mode** (Vulkan and D3D12; `Direct::SitesInline`) the sites' epochs are not
    external: `Direct::ExecuteEpoch` submits each through `RenderGraphRuntime::ExecuteEpoch`, its commit opens the run, and the late pass
    records the draws inline into the epoch's own primary list during the submission, on the render thread, with no secondaries. The
    frame signal is a BasicRHI list of its own (`RenderGraphRuntime::EmitCommands`) in both modes.
-   **One descriptor model.** BasicRHI and DXVK must bind the same model in DXVK's command buffer: with DXVK on descriptor
    buffers and BasicRHI on heaps, NVIDIA fetched garbage descriptors in the callbacks' draws (render-graph.md, "External
    commands in DXVK's command buffer"). The graph runs on descriptor buffers alone, with BasicRHI's shaders lowered to them
    (BasicRHI README, "Two Vulkan binding models"), and DXVK switches to them at device creation (render-graph.md, "Descriptor
    buffers, negotiated").
-   **The draw families** (tree LOD, grass) are drawn in their own rendering after main depth and, but for grass, whose colour is its resolve pass, after main colour, from
    their single-phase GPU cull in the depth site's pre-work; a family takes part through its contribution's `main.direct`
    (its draw row and arguments outside ORG), else it is the engine's in CPU mode.
-   **Portal-strict point lights'** casters and local shadow volumes are gated on the CPU as on the GPU
    (`Direct::FrameStrictGates`: Features/LocalLights' verdicts, atlas and object gate column).
-   **Fades and kAccumulated** come from the CPU: the CPU fade stage (Features/Fades) publishes the frame's `CullFrame`; the
    main camera's lists (main, decal, forward, refraction) are culled every frame and their verdicts diffed into the
    visibility decoder.
-   **Lifetime.** A CPU frame's state (arenas, secondaries, the adopted buffer's wrapper, the executions' owners) is its frame
    slot's, one per two host frame slots. Each frame ends with a signal on DCLF's CPU-frame timeline behind its callbacks; the
    slot's next frame waits for it before it reuses the slot and its latch regions (`GraphHost::BeginExternalFrameSlot`).
    The colour commit writes at the slot's second host slot (`FrameSlot::colourSlot`, switched in `Direct::ExecuteEpoch`): the
    depth and colour commits share the main latch block, and the GPU reads the depth latch when the depth site's work runs, after
    the colour commit. With one region the depth site's GPU readers (the texture transforms' stage word among them) read the colour
    latch; the GPU path's epochs take a slot each.
    DCLF's retirement clock counts those signals with the host's submissions (`RenderGraph/Async/Retirement.h`).

**The record modes.**
-   `dclf:cpu-record=indirect` (the default on every vendor, `DefaultRecordMode` in `Toggles.cpp`; `serial`, with pushed colour, was 0.21 ms of GPU time faster on an RTX 5080 and 0.5 ms on an RX 6600): each cull job writes its batch's draws into its frame slot's draw buffer
    (`Direct/Recorder.h`, `IndirectDraw`), and the CS thread records one indirect draw per run of a pipeline. An indirect draw cannot
    push per draw, so a draw's instance names its record, which holds its sequence's index and its object word
    (`kDirectFlagDrawRecords`, `DCLFDrawSequence`). Colour therefore always uses the pulled pipelines; pushed draws apply only to
    the other modes. Decals, forward and refraction stay direct on the CS thread, as one ordered stream.
    `serial`: the CS thread records each culled batch as it arrives, in list order (a reorder
    window by batch index). Decals, forward and refraction are one ordered stream on the CS thread in both. Every view is
    culled and recorded every frame.

**What is live.** Every site above: CPU mode covers every DCLF epoch whose site is live (`Direct::ShadowSiteLive`,
`ViewSiteLive`; the shadow site with DCLF's shadows on, a view with its feature on).

**Heaps in DXVK's buffer.** Each callback binds the graph's descriptor heaps (descriptor buffers in that model) in DXVK's command buffer before it executes its
secondaries, not only inside them (`SiteOut::BindHeaps`; render-graph.md, "Heaps bound in DXVK's buffer too"). Without it,
draws mid command list fetched DXVK's descriptors and lost the device (exterior, shadow site on: every run under the validation
layer, about one in seven without).

**Geometry the set no longer names.** A set's sequences are resolved against its snapshot's geometry; a frame draws a geometry
slot's sequences only while the index pool's range for it is of the same import of the same index buffer
(`ViewBatchSet::indexContents`, `CurrentFirsts`), else the pool holds another geometry's indices, which the
sequence would pull its own vertex buffer with. The report counts such slots ("geometry slots a frame changed since their set").

**Accepted differences.** The frustum test is a sphere against the view's planes (the GPU projects the sphere's AABB): the CPU
keeps a subset of the GPU's draws. No HZB: more overdraw in colour, which draws exactly the depth pass's set (EQUAL holds).

## What the engine still draws

Nothing of the world in the graph modes: `Main::RenderWorld`, `RenderDepth`, `RenderShadowMaps` and the first-person render are not
entered. DCLF's set holds the cells' category nodes and the class roots features list, such as the particle shader root and the
scene's `Weather` node (the weathers' visual effects, such as camera-attached cloud fluff; `Features/Effects`). CS draws the rest with
families of its own (water, sky with the effects under its root, grass, precipitation, blood splatter, shader effect membranes, the
menus' scenes; `Features/`). Each family registers a geometry claim (`Api::GeometryClaimContribution`) for what it draws
outside the set. What no one draws is a gap:
-   **Classes DCLF refuses**: the effect variants not ported (wireframe, the effect Lighting variant without Light Limit Fix,
    projected UV, unrecognised blend pairs, mesh particle systems), another shader's object that no family claims, and an object
    whose geometry buffer the game can map (`UnstableBuffer`; a RaceMenu body morph). The log names them, each name once and up to
    16 a reason, hidden objects apart (`RefusedNames`). A name may be of an object of which nothing would show, such as an unused
    overlay slot.
-   **Objects still waiting**: not yet a member, a pair a register is missing for, a texture still importing.
-   **By view**: the first-person view's decals and refraction (the Flames spell's heat on the hand); the reflection's mode `0x1B`;
    a shadow view whose rasterizer state no pipeline expresses (wireframe, or no depth clip without depth clamp).
-   **Caps**: a particle system past a snapshot's particle or strip point limit loses the rest.

Every such object goes through `NoteDropped` (`SceneRenderer/Render/Dropped.h`): counted by family and reason, the first names of each logged
as `[DCLF] <family>: '<name>' is not drawn: <reason>`. With `CS_DCLF_COVERAGE_STRICT=1` each one is a tap error, and the world scene
node is walked at every 120th category capture, so that geometry under no category, entry or claim is named too
(`SceneRenderer/Scene/FrameView/CoverageCheck.cpp`). The walk is a test check only: in normal running nothing walks the scene.

In plain D3D11 DCLF is not installed and the engine draws everything.

How this is checked is in [dclf-validation.md](./dclf-validation.md).

## Trusted and parity

DCLF runs in one of two configurations: the normal path (asynchronous, persistent, every check off) and parity (the same path, with
the parity switches observing it). A parity check never changes what is drawn. Observers reach the normal path only through
`Diagnostics::Observe()`, `Diagnostics::Policy::*` (each answers the switch-off value on the normal path) and hook points, registered
before DCLF's threads start, so a hook costs one flag test and no lock.

The invariants each run must keep after its first scene:
1.  **Capability, not occurrence.** The phases DCLF draws are what it has set up; which views the engine asks for in
    a frame never changes the set.
2.  **Every view served.** Every view of a claimed phase is drawn from the persistent payload: the shadow revision's shape covers
    every view slot, a slot without a view doing no work.
3.  **Incremental only.** Every per-frame update is bounded by what changed: the candidate tables keep stable indices and per-entry
    versions, and their consumers follow their change log (`ChangedEntriesByLog`); the set's commit evaluates only the slots an event
    or a readiness source named; the shapes are made again only when what they are made from moves (`RevisionShapesKey`). Each has a
    parity counterpart that evaluates in full.
4.  **No overflow fallbacks.** Event queues and logs grow; there are no caps.
5.  **The normal path trusts its producers.** It does no comparison, re-derivation or rebuild of upstream work and has no fallback
    for a producer's mistake: a mistake shows as a visual error, which parity finds. The only checks it keeps are O(1) memory-safety
    bounds (a CPU write clamped to the region it targets, counted). A GPU hazard on a freed or undersized buffer is impossible by
    construction: versions move only at a revision's selection, and a pooled backing is reused only once the frames that bound it
    have retired on the GPU.

The flags, the switches, the standard validation and the CPU tests (`tests/DrawcallLimitFixCPU`) are
[dclf-validation.md](./dclf-validation.md).
