# Continuation plan, 2026-12-01

The work queue while the user is away, run by the director with lead agents as in
[handoff-2026-11-30.md](handoff-2026-11-30.md). The phases run in order. Within a phase, items start as lead slots free up.

## Rules for this queue (user, 2026-12-01)

- **At most 3 leads at once.** Each lead has its own worktree in `org-port-worktrees/`, works on one item group and
  reports to the director.
- **The workflow is unchanged:**
  - The shared brief and `LAB-RULES.md` are in the director's scratchpad (`scratchpad/main`).
  - Leads build only through `tools/lab-build.cmd` and message only the director.
  - The director validates each merge batch, pushes `org_integration`, and logs every merge in
    [render-thread-decisions.md](render-thread-decisions.md).
  - The full non-unity build runs only for a batch that adds `.cpp` files or moves code between files, and otherwise every
    fourth batch (user, 2026-12-01). It found nothing in the first ten batches; leads already compile each changed `.cpp`
    on its own.
- **No Release build or deploy** at the end of the pre-release phase. Keep merging and pushing.
- **The engine RE survey stays out of the CS repository.**
  - Its working copy is the local git repo `D:\Dev\engine-re`: paths as in CS, 143 files, first commit `60d5d25`.
  - The uncommitted original stays in the worktree `org-port-worktrees/re-survey`, untouched.
  - Leads read the maps from `D:\Dev\engine-re`. They commit corrections there on a branch `re/<lead>`, and the director
    merges those branches.
- **Ghidra is open over HTTP** (GhidraMCP on `127.0.0.1:8089`; `open_program?path=/skyrim/ae/SkyrimSE.exe.unpacked.exe`,
  `decompile_function?address=`). For renames, pass `program` in the URL query, not the body.
- **Runs:**
  - Every game run uses `CS_TEST_BACKGROUND=1`.
  - Runs that need focus (DLSS-G) are allowed while the user is away (user, 2026-12-01). Never use a synthetic Alt key.
  - The displays may sleep. Set `CS_TEST_KEEP_DISPLAY_ON=1` only on runs that a sleeping monitor would spoil, such as frame
    generation or window size, and note which runs had it.
  - Improved Camera in native stays a known mod issue ([known-mod-issues.md](../known-mod-issues.md)), not to be fixed.

## Phase 0: in flight (started 2026-12-01)

| Lead | Item | State |
|---|---|---|
| haze | Exponential Height Fog's volumetric fog adds almost no storm haze in guest/native (vis3 item 2) | running |
| tabout | Tan lines while unfocused: the SDK upscaler stopped while the frame still renders at the internal size | cause found, fix building |
| fgcost | DLSS-G halves the rendered rate in native Vulkan (150 → 88, the render thread in Reflex sleep 8.4 ms) | foreground batch approved by the user; then attribution and fix |
| **wdrag** (next) | Native Vulkan loses the device within ~100 ms of a window drag (tabout found it on the Release build, all upscalers) | starts from tabout's report; joins phase 1 lead A if they overlap |

## Phase 1: fix before the next test release

From [dclf-open-defects.md](../dclf-open-defects.md), triaged 2026-12-01 (line numbers are that doc's). Group order is the
priority order.

| Lead | Items | Done means |
|---|---|---|
| **A: display and resize** | Display resolution change is fatal: `LaterSetTarget` and native `Resize` when a bigger screen adds SAO mips or luminance targets (50). The engine re-creates its render targets after a monitor sleep, which graph modes still reach (470). A resolution or upscaler change leaves one colour pass undrawn (184). A target format change draws no DCLF epoch until its catalog installs (192, minimum: no blank frames). wdrag, if it is the same path. | No fatal on resolution, upscaler or HDR changes, monitor sleep or window drag in guest and native; resize configs pass. |
| **B: material capture crash (guest, the default mode)** | Material capture crash at load (516): the render thread jumps to `0x1ffff` under `MaterialPort.cpp:68` / `SceneCapture.cpp:707`. | 516 fixed, or narrowed with evidence. |
| **C: confirm built fixes, and DynDOLOD** | Fade seeds (11) on a forest walk. Stood-in animated roots that never fade (18). DynDOLOD LOD shapes drawn by nobody: admit BSSubIndexTriShape without the LOD flags (275). The tree list (26) only if a load order has BSTreeNode trees. | Confirmation runs with shots; 275 built and checked against DynDOLOD-style LOD made with Oculory (below). |
| **D: frame generation** | FG not separated from graph epochs (480) and the FSR-FG startup hang (477): an inn run in motion, and a dump on a repeat. | Inn FG runs clean. |

| **E: cold first launch, and small items** | Cold loading screen loses its frame schedule (511). Cold shader store boot over 120 s (557): slow is fine, broken is not. The cs-test `test_schema` failure (`CS_SIM_LANE_OVERLAP`, `CS_LAND_QUA...` missing from the schema dump). Check whether guest's "Wait For Shadow Culling" (~5 ms per lane pass) survived guest-pacing. The references of the single-name configs older than `d26d59d75` (e.g. `native-d3d12-quick` from 11-26, which now fails lightness 159 against 124): regenerate them. A crash in `Vram::Debug::TagGameTexture` (src/Vram/Debug.cpp:204): DXVK's `SetPrivateData` from several threads at once (a `LandscapeSeamsFix::Rebuild` TBB lane through the `GetTexture` hook); run `1201-013519-matcap-guest-resize-r4`. Serialize the tagging. | A cold-cache boot in each graph mode with no fatal or stall; test_schema passes. |
| **F: guest load crash (added 12-01, seen 3 times that day)** | Loading a save from the main menu in guest, FG off: the main thread writes to a bad address in `dxvk_d3d11.dll+0x20C71B..0x20C723` while TruePBR logs the landscape PBR sets. About 4 ms later the thread that just took render ownership faults in `LandscapeSeamsFix::Reset` (LandscapeSeamsFix.cpp:673, the `loadedQuads` iterator) from `State::WriteCsEngineState`. Runs `1201-041448-fginn-guest-fginn-dlss-g-dlss2`, `...-g-nofg2` (crash logs only) and `1201-040008-resize-guest-tabout-drag-r8`. Also note there: an AI crash at `SkyrimSE+0x2F77A9` (id 20122) on an EngineJobs host thread in the Sleeping Giant Inn, guest with FG on (2 of 6 runs). | Cause found from a repeat with a dump, fixed or narrowed. |

**LOD for the DynDOLOD checks: Oculory** (user, 2026-12-01).
- Oculory is the user's own LOD generator, in `C:\Users\matth\source\repos\Oculory` (read its `AGENTS.md` and `docs/` first).
- It generates faster than DynDOLOD, and it may be modified and rebuilt as needed. Do that on a branch there, with no
  pushes, and say what changed.
- Install the generated output as its own MO2 mod for the lab runs, and list it in the lead's notes.

**The rare old crashes and hangs are background collection, not a lead** (user, 2026-12-01). They are actor teardown
use-after-free (76), freed child detach (55), null list in render setup (96), ORG synchronous admission stop (101), shadow epoch
hang (87), first-load hang (168) and the NVIDIA shadow-view fault (121).
- When any lead's run crashes or hangs, the lead keeps the dump and log and matches it against these entries.
- The director adds what it learns to the entry in the open-defects doc.
- One becomes work only once it can be reproduced, or once enough has been collected to point at a cause.
- They block nothing in this queue.

The RX 6600 device loss with Physical Lens (521) waits until the user swaps that GPU in (user, 2026-12-01).

The full precompile overhaul, room resolve on the GPU (36), Tree Wind on LOD (284) and native sun glare (581) are redesign-sized.
They stay in the open-defects doc for later.

## Phase 2: engine RE follow-ups for the ORG ports and DCLF

From `D:\Dev\engine-re\docs\development\engine\re\FOLLOWUPS.md` (FOLLOWUPS line numbers). None was handled on
`org_integration` as of `712d160fe`. Order: buffers and writers first (the user's priority), then the rest.

| Lead | Items | Maps to read |
|---|---|---|
| **R-A: ORG engine buffers** | Six engine buffer creators not hooked: 75474/77260, 75482/77269, 75502/77293, land 75475/77261 and 75503/77294, and `Utility::CreateTriShape` 75659/75660 / 77465/77466 (L20, L61, L125-127, L304). Skinned, land and runtime-built vertex buffers stay out of ORG memory. A thread census of buffer creation and release, since releases run on whichever thread drops the last reference (L127, L139). | geometry-assets, terrain, lifetimes-memory, `engine/p4.5-buffers.md` |
| **R-D: DCLF/SWF writer and geometry coverage** | Scene writers DCLF misses: Papyrus `EnableImpl` (SE 56038 / AE 56492); `NiVisController`, alpha test-ref and transform controllers (one slot-0x27 hook set); Effect `SetMaterialAlpha` (SE 100192 / AE 106898); Lighting float type 12 writing `material+0x80`; EFSH effect data (AE 17356, 17330-17332); `SetRefraction`; light controllers (L121, L144-148, L208, L239, L253). Then the geometry types left to the engine: 5/6 (`BSMeshLODTriShape`, `BSLODMultiIndexTriShape`), then 9-13 and procedural lightning, and the world-actor membrane pass (L174, L244-250). Split into two leads if it is too big. | effects-controllers, script-console-writers, scene-node-types, actor-appearance, shaders-materials |
| **R-C: snapshot live-read gaps** | Read live today: ambient specular, shader timers 0/2/3/4, the UV-scroll index, character light, fog `w`, `invFrameBufferRange` (L327-330). Native post holds raw pointers to the DoF INI values that `TESWaterSystem::Update` rewrites (L90). Effects11 and CinematicCamera use `worldFOV` without `fovOffset` (L203). `MenuOpenCloseEvent` sinks write plain bools on the UI job's thread (L236-238). | renderer-state, water-system, camera-view, atmosphere, menu-state, time-pacing |
| **R-B: shading correctness (small)** | Shadow-filter selector 3 rejected by ShaderCache (L79, L218-222). The `iNumFocusShadow` write does nothing (L51, L194). TruePBR grass reads `useEarlyZ` at a wrong AE offset (L99-100, L223). TruePBR land always casts shadows, where vanilla follows `bDrawLandShadows`; decide if intended (L65, L196). The land tangent float encoding in Lighting.hlsl (L160). LLF's attach skip misses the receivers' `kAccumulated` bits (L36, L198). | shaders-materials, renderer-state, settings, terrain, lights |
| **R-E: native side effects and pacing** | `bLockFramerate`'s busy wait and Display Tweaks' limiter sleep on CS's render thread, on top of CS's limiter and Reflex (L167, L205, L224); check against fgcost's findings first. A fall-through detector on `Renderer::SubmitAccumulator` (L257). Deactivation side effects: `Main::SetActive` pausing the timer, dropped occlusion queries and decal flush on the first inactive pass, menu pause flag 0x10, HDR menu adaptation (L324-326, L337-339). Verify the native underwater mask (L210). Later: LOD handover, `AddWater` mirror, reflection cube rate, `CellAttachDetachEvent` (L161, L268, L318, L331). | time-pacing, third-party-patches, renderer-lifecycle, menu-state, render-to-texture |

## Phase 3: the simulation snapshot (CS's reading lock → writer-published snapshots)

The item deferred on 2026-11-30 (memory `cs-read-lock-snapshot-target`, handoff item 1). Today the Stage A copy group and
rw-b5c's read windows make the engine's writers wait while CS copies live engine state. The read windows cost 39 s of
waiting across one crowd run. The goal is that CS never reads live engine state and holds no writer, so the lanes run fully
independently.

1. **Design lead (snapsim-design).**
   - Inputs: B3's `WriterPublish` choke points, B4's back copies, R-C's live-read list, and the snapshot contract
     (`snap0-contract.md`).
   - From R-C ([rc.md](rc.md)): ShadowBuild's UV-scroll index is still read live on DCLF's scene pass and has to move
     together with the shadow materials' texcoords; the loading-screen model's live reads stay (decision 147).
   - Output: a plan doc with the writers, what each publishes and when, how DCLF's and features' reads move to the
     published copies, the switch, and the measure (read-window waits, main and lane rates at 0/40/80 NPCs).
   - The director checks it against the decisions so far and logs it; only a call that is clearly the user's waits for them.
2. **Implementation leads**, at most 3, by writer family, behind a switch. It turns on by default once crowd-anim, combat,
   movement and the four modes' quick pass, with the read-window waits measured near zero.
2b. **Event-driven, hooks in SWF** (user, 2026-12-02): the publication feeds DCLF's event-driven scene from SceneEvents/SWF and
   never walks the scene on the main thread; new writer hooks (fade-in writer, Animated cell object update's end, the material
   controllers) are SceneWriterFramework hook families CS subscribes to, not CS-local detours. Lead C2 (snapscene2) does this first.
3. **Remove the copy group and read windows** once nothing uses them. The user's call (2026-12-02): remove them once `free` (the default since 80685d174) is
   validated, after lead snapevent4's structure delta. The CBPC/HDT-SMP plugin windows stay (U1). **Done** by lead lockremove ([lockremove.md](lockremove.md)): `off` and
   `read` removed, the read windows cut to the plugin windows, the copy group's gate kept only for runtimes without the lane.

## Phase 4: the Havok world split

The user's goal: the physics world runs asynchronously from the game thread. Today the Havok step runs in the lane pass and
holds the world's write lock for its whole length (rw-b5c race 3). At 80 NPCs the main rate still falls about 30%.

1. **Mapping and design lead (havok-design).**
   - Uses Ghidra over HTTP and the existing `engine-threading/physics-movement.md`.
   - Maps every reader and writer of the Havok world and its bodies: the step, character controllers, the keyboard and
     ragdoll drives, raycasts and queries from game code, Papyrus and plugins, and the keyframed-body drive that divides by
     the step time (SE 76268 / AE 78100).
   - Designs the split: the world steps on its own thread from a published input set; game code reads a published result
     or a deferred query.
   - Output: a plan doc with stages, risks, plugin impact (HDT-SMP, CBPC, Improved Camera's bumpers) and the measure. The
     director logs it and starts implementation unless a call is clearly the user's.
2. **Implementation in stages behind a switch, off by default** (user decision 2026-12-01). It stays off until crowd-anim,
   combat, movement, the river footing configs and the four modes' quick pass are clean with it on. The default changes only
   with the user.

## Phase 5: mod compatibility (user, 2026-12-02)

Starts when the leads running on 2026-12-02 (menuflash, havokasync, snapevent) finish; B2 still follows snapevent. The mods and
their dependencies are archives in `C:\Users\matth\Downloads\mods` (AE builds where the archive names one; PLANCK is VR only
and left out). Testing is on AE in `C:\Modding\MO2`; SE only for mods that ship an SE build.

1. **Setup (first lead, compat-setup).**
   - Extracts each archive into its own MO2 mod folder, left disabled, so the Default profile's run list does not change.
   - Extends cs-test's `game.mods_on` to take mods with plugins: the plugins go into the lab slot's plugins.txt for that run
     only. Adds a config per batch.
   - Checks each mod loads (SKSE log, the mod's own log) with CS off before any CS verdict.
2. **Batches (up to 3 leads at once), each run in d3d11, guest and native (Vulkan, with D3D12 spot checks):**
   - Rendering and HUD: SmoothCam, Precision, TrueHUD, Detection Meter, Compass Navigation Overhaul + Infinity UI, moreHUD,
     dMenu + imGui Icons, Better Third Person Selection, FLICK, Simple Wearable Lanterns, DynDOLOD DLL.
   - Actors, animation and the scene graph: Immersive Equipment Displays, Simple Dual Sheath, Animated Armoury, Open Animation
     Replacer, Animation Motion Revolution, Animation Queue Fix, True Directional Movement, Expressive Facegen Morphs,
     High Poly Head, NPC AI Process Position Fix, Actor Limit Fix.
   - Menus, scripts and threading: Skyrim Souls RE, Papyrus Tweaks, powerofthree's Tweaks, Scrambled Bugs, JContainers,
     MCM Helper, SkyUI, KID, SPID, SkyPatcher, MergeMapper. Also run with the lane, the publication and the Havok split
     switches on.
3. **Categories.** Each mod is placed in one of:
   - works everywhere with no change (must work in native);
   - works in guest, broken in native;
   - broken in guest and native.

   Each broken mod also gets one of:
   - fixable on CS's side with reasonable work (for example a small lock while the mod is loaded), plus what the mod would
     need to add (such as SceneWriterFramework integration) so the workaround can go;
   - fixable that way in guest only, because native's async work would degrade too much (mods doing their own D3D11 work,
     such as SmoothCam's arrow line and Precision's trails);
   - not fixable in either mode without degrading CS's render path substantially or an API integration with the mod.
4. **Fixes.** Leads fix the incompatibilities whose fixes are clear and keep CS's architecture, guest-only fixes included where
   they fit. All mod compatibility code lives in one place, `src/Compat/` (one file per mod, detected by its DLL), so it is
   easy to find. Everything else is categorised with its likely best approach. Leads may pull open-source mods' code and use
   Ghidra (the MCP or headless) on the DLLs.
5. **Output:** `docs/development/mod-compatibility.md` (mods, categories, findings, approaches) and decision log entries for
   the fixes.

## Not on this queue

Read [handoff-2026-11-30.md](handoff-2026-11-30.md) section 6 for the rest:
- the jump costs (whole-grid preload, cell detach);
- fewer queue submissions;
- the claims-aware water capture;
- plain D3D11's `WaitForJobTask`.

These are performance work for after phase 4, unless a phase's lead finds them on its path.
