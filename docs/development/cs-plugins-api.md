# CS plugins API: what it needs

What a broader Community Shaders plugins API needs, so that other SKSE plugins work in every mode, native included. This is a
needs document, not a plan or a design. It builds on ORG's contributor ABI for passes from other DLLs and on SceneWriterFramework
(SWF) for scene writes.

Related pages, not repeated here:

- [mod-compatibility.md](mod-compatibility.md): each mod's hooks, its category and the runs.
- [org-extension-api-notes.md](org-extension-api-notes.md): the GPU needs collected while porting, one entry per need.
- [external-mod-requirements.md](external-mod-requirements.md): what a mod changes to report its scene writes through SWF.
- [known-mod-issues.md](known-mod-issues.md): mod issues found in depth (Improved Camera in native).
- [render-thread.md](render-thread.md): native's threads and the rules every capability below must keep.

## What exists today

- **ORG's contributor ABI** (`extern/OpenRenderGraph/include/OpenRenderGraph/ContributorAPI.h`, `ContributorHost.h`). A C table,
  `ORG_GetRenderGraphAPI(version)`, with versioned structs (`structSize`, `apiVersion`). A DLL registers a contributor, then on each
  graph build declares resources and passes. Passes are ordered against the host's named anchors and run in a named epoch. They
  read and write host exports by name. Each frame a pass is prepared on the host's preparation thread (`ORGPrepareContext`: the
  frame, the resolved bindings as bindless indices, and a host snapshot named by `typeId`). It is recorded later on a recording
  thread through a borrowed BasicRHI recorder. It also has a pipeline service (`org.pipelines`: `create_pipeline` against the
  host's bindless layouts), `QueueBufferUpload` during prepare, `GetRuntimeInfo` (backend, capability bits), device-lost and
  shutdown callbacks, and per-contributor diagnostics.
- **CS does not host it.** A host that exports nothing a plugin can use is no help: a table of exported game targets has to
  come first. CommunityShaders.dll exports only its SKSE entry points.
- **CS's internal extension points**, which a public API would expose a part of:
  - frame anchors and anchor passes (`src/RenderGraph/FrameAnchors.h`, `AnchorPasses.h`): `Overlay` runs CS's ImGui at order
    key 1000; `Present`, `HDROutput` and `Capture` follow;
  - CS's ImGui backend on the graph (`src/RenderGraph/ImGuiBasicRHI.h`), one static state for CS's own context;
  - the frame camera (`src/Snapshot/FrameCamera.h`) and the UI command stream (`src/Snapshot/UiCommandStream.h`);
  - DCLF's internal API (`src/SceneRenderer/Api/`): object contributors, draw families, late poses.
- **SWF** (`extern/SceneWriterFramework/include/swf/swf.h`, ABI 1.8). Its own provider DLL, found with `SWF_Connect`. Plugins
  report direct stores with `NotifyWritten(object, fields)` or make them with `Write(kind, object, value)`. Renderers subscribe to
  its events. DCLF and the simulation publication are its consumers in CS.
- **`src/Compat`**: the registry of known mods by DLL (`Compat::IsLoaded`), one file per workaround, and the mods whose
  use of the Havok world is not checked (`Compat::UncheckedHavokMods()`).

## Constraints from CS's architecture

Every capability must keep these. The numbers are the rules in [render-thread.md](render-thread.md), section 4.

- **Three modes, one plugin.** Plain D3D11 (`CS_ORG=0`), guest (DXVK hosts the engine's D3D11; CS's passes run beside it) and
  native (`CS_ORG_NATIVE=1`: no D3D11 device; Vulkan or D3D12). A plugin should use one API in all three.
  - Guest keeps D3D11 working. A plugin's D3D11 draws still order with CS's work there, so the API is optional in
    guest.
  - Native has only tripwire handles where the engine's D3D11 objects were. A plugin's creation calls, maps and copies succeed;
    its draws and binds fail ([org-extension-api-notes.md, "Calling D3D11 in the DXVK-free build"](org-extension-api-notes.md#calling-d3d11-in-the-dxvk-free-build)).
    A plugin that hooks the system DXGI vtable through a dummy device gets no Present call at all.
- **No waits between the game and render threads** (rule 1). A plugin callback cannot block the render thread on the game, or the
  game on the GPU. Readbacks and completions arrive by callback.
- **The render side reads no engine memory** (rules 3, 4). A plugin callback that runs on the render thread gets plain data from
  the snapshot, never a live engine object. Engine reads happen in the game half and travel with the snapshot.
- **Frames are recorded off the main thread.** ORG prepares and records packets on its own threads, maybe after the next frame
  was prepared. Callbacks may run on any thread.
- **One update can render zero, one or several times** (rules 7, 8). Data a plugin hands CS per update must replay unchanged on a
  repeat, and be dropped or merged when an update is skipped.
- **Game logic stays on the game thread** (rule 2). Only rendering moves. Plugins keep their game hooks.
- **Backends.** Native runs Vulkan or D3D12; guest runs DXVK's Vulkan. A plugin's shaders must reach both: SPIR-V and DXIL, or
  HLSL compiled by CS. Pipelines use ORG's bindless layouts, not D3D11 register slots.
- **Engine patches check their bytes** (rule 18). The API must not depend on plugins and CS patching the same sites.
- **Failure is per plugin.** A plugin's bad pass or crashing callback should disable that plugin's work and name it in the log,
  not stop the frame ([org-extension-api-notes.md, "Host-wide failure and per-batch clients"](org-extension-api-notes.md#host-wide-failure-and-per-batch-clients-crash-triage-phase-5)).

## The consumers

Categories are mod-compatibility.md's: A works everywhere, B works in guest and not native, C broken in both; 1 CS-side fix, 2
guest-only fix, 3 needs an API integration.

| Mod | Today | Guest | Native | Needs from CS | Evidence |
|---|---|---|---|---|---|
| SmoothCam | arrow arc and 3D crosshair with its own D3D11 shaders in an `IDXGISwapChain::Present` vtable hook, on the bound RTV and DSV; camera node and `NiCamera` transforms written in its camera-state Update hooks | works | B3: draws fail on tripwire handles; run passes | an overlay pass after the world with scene depth and the camera, or world-space lines and a mesh | [mod-compatibility.md, SmoothCam](mod-compatibility.md#rendering-and-hud-batch-compat-render) |
| Detection Meter | ImGui with `imgui_impl_dx11` on the game's device, set up at the engine's D3D init; draws in `HUDMenu::PostDisplay` | may be missing like FLICK's window (not shown in a run) | B3: ImGui set up, draws fail; never shown in a run | an ImGui draw-data hand-off after the UI; texture upload for its font atlas | same |
| dMenu (+ imGui Icons) | ImGui, `imgui_impl_dx11`; draws at AE 77246 +0x9; keys from the device poll | works (not opened in a run) | B3: never opened | ImGui hand-off; input forwarding; icon textures | same |
| FLICK | ImGui, `imgui_impl_dx11`; draws in HUDMenu and CursorMenu PostDisplay or its Present hook | A: works (ForeignDraws) | A: works on the side device, Vulkan and D3D12 (2026-12-07) | nothing; the ImGui hand-off would drop the side device's frame of lag | mod-compatibility.md, "ImGui overlays of other plugins" |
| Precision | debug draws through a Present vtable hook (`bDebug`); trails are engine geometry (`BSTempEffectParticle`); own colliders and a contact listener in the ragdoll post-physics job, under the world lock | works | A for what was checked; debug draws would fail | world-space debug lines; Havok-world rules so it can leave the async block list | same |
| PLANCK (VR, not in the lab) | Havok bodies, contact listeners and ragdoll drives from its own jobs | - | - | Havok-world rules (on the block list today) | `src/Simulation/Lane/Physics.cpp` |
| Immersive Equipment Displays, Open Animation Replacer | ImGui windows on the engine's device (D3D11 creation, `Renderer::End`'s timer call); IED hides nodes with direct stores and writes node transforms from its workers | works | A as tested; windows not opened | ImGui hand-off; SWF `Write(SWF_WRITE_HIDDEN)` and `NotifyWritten(SWF_FIELD_TRANSFORM)` for IED | [mod-compatibility.md, actors](mod-compatibility.md#actors-animation-and-the-scene-graph-lead-compat-actors-2026-12-02); [external-mod-requirements.md, IED](external-mod-requirements.md#immersive-equipment-displays) |
| Simple Dual Sheath | shows the left weapon with a direct hidden store, several updates after the attach | works with CS's workaround | same | SWF `Write(SWF_WRITE_HIDDEN)` | [external-mod-requirements.md, Simple Dual Sheath](external-mod-requirements.md#simple-dual-sheath) |
| RaceMenu (skee64), OBody | replace skin partitions and store override values directly; bake overlays and tint masks with D3D11 | works with DCLF's workarounds | same | SWF reports; render to texture for baking | [external-mod-requirements.md, RaceMenu](external-mod-requirements.md#racemenu-skee64) |
| Improved Camera SE | first-person body: hides parts by a 0.001 local scale from its hook at `RenderShadowMaps`'s call (runs on native's render thread); collision bumpers widen the player's controller shape; its own D3D11 draws on the immediate context | works | body parts flicker | view masks per view (hide in the main view, keep in shadows); a game-side hook point for its per-frame work; Havok shape writes beside an async step (U-H2 lease) | [known-mod-issues.md](known-mod-issues.md); [org-extension-api-notes.md, Improved Camera](org-extension-api-notes.md#improved-camera-se) |
| CBPC, HDT-SMP | write NPC physics bones on the main thread (CBPC at Main::Update's entry, HDT-SMP at AE +0x9DC) | works | works; with `free` publication they keep a plugin read window | a declared bone-writer phase, or a per-actor bone report | `src/Simulation/Lane/Lane.cpp` (`Free()`) |
| TrueHUD, Better Third Person Selection | Scaleform only; project world points with the engine's world-to-camera globals from `AdvanceMovie` | works | A | nothing now. A camera query would keep them working if native stops writing those globals | mod-compatibility.md, render batch |
| SSE Display Tweaks | frame limiter and window state | works | works with CS's external limits (`src/Features/Upscaling/ExternalLimits.cpp`) | present notification and frame pacing state | [org-extension-api-notes.md, "Present notification"](org-extension-api-notes.md#present-notification) |
| Any ImGui or Present-hook plugin not in the lab | `imgui_impl_dx11` or its own D3D11 in a Present hook | works | draws nothing, silently or with a tripwire line | as Detection Meter or SmoothCam | org-extension-api-notes.md, "Calling D3D11 in the DXVK-free build" |

## Capabilities

Each capability: who needs it, what ORG's contributor ABI already gives, what is missing, and the open questions.

### 1. Discovery, versions and the mode

- **Who:** every consumer. A plugin must decide at load whether to use the API or its D3D11 path.
- **ORG has:** `ORG_GetRenderGraphAPI(version)`, versioned structs, `GetRuntimeInfo` (backend, capability bits), `GetHostInfo`.
- **Missing:**
  - an export from CommunityShaders.dll, or a call through SKSE's messaging interface, that hands out CS's table;
  - the mode (plain D3D11, guest, native) and backend, known before the plugin sets up its renderer (the engine's D3D init hook);
  - capability bits per service (overlay, ImGui, debug draw, camera, textures, Havok rules), so a plugin can fall back by feature;
  - a loader header like SWF's `swf_loader.h`: returns null without CS, and the plugin carries on as before.
- **Open:** one CS table that also hands out ORG's and SWF's, or three separate tables? Which SKSE load phase is the earliest
  the mode is known (CS decides native at device creation)?

### 2. An overlay pass after the world or after the UI

- **Who:** SmoothCam (after the world, depth-tested against the scene), Precision's debug draws, any Present-hook plugin.
- **ORG has:** contributor passes ordered against anchors, host exports by name, the pipeline service, `QueueBufferUpload`,
  borrowed recorders. CS has the `Overlay`, `Present` and `HDROutput` anchors internally.
- **Missing:**
  - public anchors at two points at least: after the world (before the UI, so the HUD stays on top) and after the UI (below CS's
    menu, order key under 1000);
  - exports for the target at each point and the scene depth that matches it. HDR's UI texture (`cs.imgui.target`) or the
    framebuffer, per frame ([org-extension-api-notes.md, "An overlay pass after the UI"](org-extension-api-notes.md#an-overlay-pass-after-the-ui));
  - the camera for that depth in the host snapshot (capability 5);
  - plugin data per update that replays on a repeat render: the prepare callback reads what the plugin published on the game
    thread, not live state.
- **Open:** depth at render resolution or output resolution, when an upscaler runs? Does the after-world overlay go before or
  after TAA, the upscaler and tonemapping (an overlay drawn before them smears; after them it needs its own depth upscale)?
  Should guest also route these through the API, or keep the plugin's D3D11 path there?

### 3. An ImGui draw-data hand-off

- **Who:** Detection Meter, dMenu, FLICK, IED, OAR; most HUD and menu plugins.
- **ORG has:** nothing ImGui-specific. CS has `ImGuiBasicRHI` (`Commit`, `MakePass`) for its own context.
- **Missing:**
  - a call that takes a plugin's `ImDrawData` each frame (copied, as CS's own commit does) and draws it in the overlay;
  - one backend state per plugin context: its font atlas and textures, its `ImTextureID` to descriptor resolver;
  - a replacement for draw callbacks (`AddCallback`), which are D3D11 code: per-draw blend or opaque flags;
  - the ImGui version: a plugin links its own ImGui, so `ImDrawData`'s layout can differ from CS's (1.92.6). The hand-off needs
    a stable plain layout (vertices, indices, commands, clip rects, texture ids), not the ImGui structs;
  - when the copy is taken: the menus' PostDisplay hooks run on the game thread in native too, while the UI is recorded
    (`Snapshot::UiCommandStream`), so the copy can travel with the snapshot.
- **Open:** offer a drop-in `imgui_impl_*` backend source file (the lowest cost for a plugin author), a C hand-off call, or both?
  Can CS adopt the draw data of plugins that do not change (hooking their statically linked `ImGui_ImplDX11_RenderDrawData`)? It
  is not exported, so probably not.

### 4. World-space debug lines and meshes

- **Who:** SmoothCam's arc and 3D crosshair, Precision's debug draws, modders' debugging tools.
- **ORG has:** everything to build it as a pass, but each plugin would write shaders for two backends.
- **Missing:** a small CS-drawn primitive service: line lists, triangle meshes and points in world space, colour, depth test on or
  off, a lifetime of one update or N seconds. CS draws them in the after-world overlay with its own pipelines.
- **Open:** is this worth CS owning, or should plugins use capability 2? World space in game units, or relative to the camera?

### 5. Camera and projection per frame

- **Who:** SmoothCam, Precision (debug), TrueHUD and BTPS (projection today through engine globals), any world-space overlay.
- **ORG has:** the host snapshot slot (`ORGHostSnapshot`, a struct named by `typeId`). CS fills nothing there.
- **Missing:** a published, versioned camera struct: view, projection (with and without jitter), view-projection, eye, near and
  far, FOV, viewport, render and output sizes, first or third person. On the render side, the camera that frame actually drew
  (`Snapshot::FrameCamera`), which on a repeat differs from the update's camera only by jitter. On the game thread, the
  update's camera for projection in UI code.
- **Open:** do TrueHUD-style plugins need an API at all, while native keeps writing the engine's world-to-camera globals? Is
  the jittered projection public?

### 6. Present, frame notifications and swap-chain state

- **Who:** SSE Display Tweaks and frame limiters, capture tools, plugins that size overlays to the back buffer.
- **ORG has:** nothing public. CS has the `Present` anchor and native's own swap chain.
- **Missing:** a per-presented-frame callback with the image's size, format and colour space; a change notification for resize
  and colour space; a frame-pacing hook that does not sleep on the render thread
  ([org-extension-api-notes.md, "Present, output and capture"](org-extension-api-notes.md#present-output-and-capture)).
- **Open:** which thread runs the callback in native: the render thread (where present happens) or the game thread (where the
  update rate is set)?

### 7. Textures and uploads

- **Who:** every ImGui plugin (font atlas, icons), RaceMenu's baking, HUD plugins with dynamic textures.
- **ORG has:** `DeclareResource` and `QueueBufferUpload` (buffers only, during prepare).
- **Missing:** an any-thread texture create with initial data that orders before first use, and render to a texture the engine
  later samples ([org-extension-api-notes.md, "Texture creation and upload"](org-extension-api-notes.md#texture-creation-and-upload)
  and ["Render to texture"](org-extension-api-notes.md#render-to-texture)); a release that waits for the GPU without a wait on the caller.
- **Open:** how a baked texture reaches an engine material in native, where DCLF draws the material from its own records.

### 8. Input

- **Who:** dMenu, FLICK, Detection Meter's settings, any ImGui menu.
- **ORG has:** nothing; input is not a render matter.
- **Missing:** window messages forwarded to the plugin's ImGui context (CS forwards to its own from its WndProc hook), and focus
  rules so CS's menu and a plugin's menu do not both take input. dMenu reads keys from the device poll, which works already.
- **Open:** does CS own focus between ImGui contexts, or each plugin?

### 9. Scene write reporting through SWF

- **Who:** Simple Dual Sheath, IED, RaceMenu, OBody, XPMF, Smooth Terrain; any plugin that stores into scene objects without an engine setter.
- **SWF has:** `NotifyWritten` and `Write` for hidden bits, shader and alpha properties, alpha flags, transforms, materials, meshes and
  skin ([external-mod-requirements.md, "Reporting writes through SWF"](external-mod-requirements.md#reporting-writes-through-swf)).
- **Missing:**
  - more `Write` kinds where plugins store fields directly (local scale for view hiding; transforms);
  - a plugin-facing guide on when a report is needed (attached objects only) and on which thread;
  - a way for CS to say which writes it cannot see (the compatibility monitor's offenders) back to the plugin's author.
- **Open:** is SWF the scene part of the CS plugins API, or does it stay a separate framework that CS's API only points to?

### 10. Havok world access under async

- **Who:** PLANCK (not checked: every lane step runs inside its pass while it is loaded), Precision (its compat hooks), Improved
  Camera's bumpers (the lease), SmoothCam and TDM (checked).
- **CS has:** the Havok step in the lane's tail, `Compat::UncheckedHavokMods()`, Improved Camera's lease
  in `src/Simulation/Lane/PhysicsCost.cpp`.
- **Missing:**
  - written rules: which calls are safe beside a step (locked casts wait correctly), which are not (unlocked body and shape
    writes from the main thread), and where the safe points are (the player phase; the ragdoll post-physics job);
  - a call that runs a plugin's world edit at a safe point (after the step's end, before the next), so it needs no lock of its own;
  - a declaration at registration ("I edit the world from these hooks"), so CS knows without a DLL list whether the step may run beside the main passes.
- **Open:** offer safe-point callbacks, or only document the rules and keep a block list for plugins that do not adopt them?

### 11. Physics plugin scheduling

- **Who:** CBPC and HDT-SMP (NPC physics bones), Faster HDT-SMP.
- **CS has:** with `free` publication (the default since 80685d174), a narrow read window at each plugin's write site while its
  DLL is loaded, and their bones re-read at the capture.
- **Missing:** a bone-writer phase: the plugin registers a callback that CS runs at a defined point of the update, or reports
  the bones it owns per actor, so the tail's world pass and the publication know about them without a window.
- **Open:** would CBPC and HDT-SMP's authors adopt a callback that moves their work out of their own hooks? Without them, the
  window stays.

### 12. View masks and late poses

- **Who:** Improved Camera (hide the head, arms, bow and quiver in the first-person main view, keep them in shadows).
- **CS has:** DCLF's late poses (`Api/LatePoses.h`), which detect the 0.001 scale and stand in for a view mask; they flicker in
  native because the plugin's hook runs on the render thread.
- **Missing:** a per-object view mask (main view, shadows, reflections) set from the game thread, carried in the snapshot.
- **Open:** does Improved Camera's author want to adopt it? Its other D3D11 draws (the body with the game's shaders) would also
  need an engine draw family it can add geometry to.

### 13. GPU passes from other DLLs

- **Who:** post-processing, capture and colour plugins; plugins replacing an engine pass.
- **ORG has:** the whole contributor ABI.
- **Missing:**
  - CS hosting it again, with its anchors and named exports (scene colour, depth, normals, motion vectors, the UI target, the
    output image; [org-extension-api-notes.md, "Reading named engine targets"](org-extension-api-notes.md#reading-named-engine-targets));
  - a texture upload that async epochs record (capability 7);
  - shaders for both backends: a CS compile service (HLSL to SPIR-V and DXIL with CS's shared headers), or bytecode per backend;
  - the CS constants a plugin's shader reads (`SharedData`, the frame camera) as a documented export.
- **Open:** which anchors are public and stable across CS releases? Is a plugin's failed pass fatal to that plugin only?

### 14. Projected material sets

- **Who:** XPMF; any mod that gives objects their own projected snow, moss or ash textures.
- **Why:** the engine has one set of projected textures and tilings for all objects. XPMF swaps its own in around each
  `SetupGeometry` call, which native never makes
  ([external-mod-requirements.md, "XPMF"](external-mod-requirements.md#xpmf-extended-projected-materials-framework)).
- **Direction:**
  - The mod registers each set once, at load, and gets an ID: projected diffuse, normal, noise and detail normal, and the material
    and detail tiling in world units. An empty entry means the game's. A set never changes, so any thread reads it without a lock.
  - The mod marks a shape with the ID as a named integer extra data before the shape is attached. The capture keeps it
    (`DeclareGeometryExtra`), as it does for PBR projected materials. The mark is on the object, not in a table keyed by its
    address: an address can be reused by another object.
  - A later change of the mark is reported through SWF, which needs a field for extra data.
- **Missing:** the set ID in the material slot's key, whose row already has room for the projected textures; the tiling per
  material instead of per frame.
- **Not offered:** a per-draw callback (native has no such step, and it would run mod code while rendering), or binding any texture
  to any slot (it would fix CS's shader layout). Ordinary texture swaps need neither: give the shape its own material and report
  `SWF_FIELD_MATERIAL`.
- **Not part of SWF:** SWF reports changes to engine objects to any listener, with or without CS. Only a renderer can draw a set.
- **Open:** can XPMF mark object LOD shapes before they are attached (`ProjectedLod`, on a separate path)? Agree the interface with
  XPMF's author before building it.

## What would let each src/Compat workaround go

| Workaround | Where | Removed by |
|---|---|---|
| Hidden-attach watch reporting `NotifyWritten(SWF_FIELD_HIDDEN)` | `src/Compat/SimpleDualSheath.cpp` | Simple Dual Sheath calling `Write(SWF_WRITE_HIDDEN)` (9) |
| The unchecked Havok mods (PLANCK) | `Compat::UncheckedHavokMods()`, `src/Simulation/Lane/PhysicsHooks.cpp` | the plugins declaring their world edits or using safe points (10) |
| Improved Camera's lease while a step runs | `src/Simulation/Lane/PhysicsCost.cpp` | safe-point world edits for its bumpers (10) |
| Improved Camera's character controllers kept referenced | `src/Compat/ImprovedCamera.cpp` | its bumpers holding the controller they widened ([external-mod-requirements.md](external-mod-requirements.md#improved-camera-se)) |
| Improved Camera's late poses | DCLF `Integrations/ImprovedCamera/`, `Api/LatePoses.h` | view masks (12) |
| CBPC and HDT-SMP read windows | `src/Simulation/Lane/Lane.cpp` (`Plugins()`) | a bone-writer phase or bone reports (11) |
| IED and Simple Dual Sheath epilogue read window | `src/Simulation/Lane/Lane.cpp` (`Tail::LastCall`, `Plugins()`) | an actor-writer phase for their task pools, or a writer span around them (11; external-mod-requirements.md) |
| RaceMenu partition watch and morphed-partition copy | DCLF `SkinPartitionWatch.cpp`, `SceneCapture.cpp` | skee's SWF reports and its buffer change (9; external-mod-requirements.md) |
| SSE Display Tweaks' limits | `src/Features/Upscaling/ExternalLimits.cpp` | frame-pacing state from the present callback (6) |
| EVLaS, tree LOD wind, Splashes of Storms, Moon and Stars, Flat Map Markers checks | their features | not plugin-API matters: each is a feature integration that stays |

## Open questions for the user

1. **Shape.** One CS plugins API (a single C table handing out the render, UI, camera, Havok and scene services), or CS's table
   plus ORG's contributor ABI and SWF as separate tables a plugin finds through it?
2. **Adoption cost.** For ImGui plugins, ship a drop-in backend file (a plugin swaps `imgui_impl_dx11` for it), a C hand-off
   call, or both? Most consumers here are ImGui.
3. **Guest.** Keep plugins' D3D11 paths in guest and use the API only in native, or route guest through the API too? ImGui
   plugins already draw unchanged in guest and native (ForeignDraws' side device), so the API is for what that cannot
   do: no frame of lag, and access to engine textures.
4. **Overlay timing.** Where does the after-world overlay sit relative to TAA, the upscaler and tonemapping, and at which
   resolution does its depth come?
5. **Threads.** Plugin overlay data handed over on the game thread with the snapshot (replayed on repeats), or plugin callbacks
   on the render thread (which must then read no engine state)?
6. **Shaders.** Plugins ship HLSL that CS compiles for both backends, or bytecode for each?
7. **Debug primitives.** Should CS own a line and mesh service, or leave it to plugins on the overlay pass?
8. **Havok.** Safe-point callbacks for world edits, or written rules plus the block list?
9. **Physics plugins.** Ask CBPC and HDT-SMP's authors for a bone-writer callback, or keep the windows?
10. **Stability.** Which anchors and exports are a public promise across CS releases, and how are they versioned (ORG's
    `structSize`/`apiVersion` scheme, SWF's ABI major and minor)?
11. **Scope.** Is VR (PLANCK) in scope? Is the plain D3D11 mode (`CS_ORG=0`) expected to offer the API too?
