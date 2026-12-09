# render-camera-consumers: drop the late-look margins

Branch `investigate/renderview` (d70aa98b90: org_integration, the shadow-light room fix and the portal capture tool). Goal from the
user: stop widening anything by late look's margin, and have every consumer work from the drawn camera (`FrameCamera::View()`).
This is a plan. The only code on the branch is a probe (`CS_DCLF_PROBE_PORTAL_OMNI`) and two capture configs.

## Summary

Two sites widen by `CameraLatency::LateLook::GuardAngle()` (LateLook.cpp:653). Both run on the game thread before any render of
the snapshot exists:

1. **The main portal walk** (`PortalViews::Build`, PortalViews.cpp:1217). It widens the side planes by the guard and moves every plane
   out by the eye's travel since the last walk (`walkPad`). The programs carry the walk's view planes in their header, so every GPU and
   CPU portal test also culls by the walk's camera.
2. **The actor pre-cull and the animated roots' verdicts** (`SideEffects.cpp` `LookGuard`, `MainPlanes`, lines 311-353 and 865).
   They widen the capture camera's frustum by the recent turn, capped by the guard.

The recommended plan:

- Take the view planes out of the portal programs. The culls test the drawn view, which they already do.
- Then walk the portals on the render thread, from an immutable snapshot of the portal graph, with the drawn eye and view. The game
  walk stays for the engine's own questions, with the game camera and no widening.
- Decide the actor pre-cull from the views that were actually drawn (render-to-game feedback, like `kAccumulated`). This has the
  engine's one-update lag and no margin.

Everything else that reads the game camera for a drawn result moves to `View()` or to unconditional candidates. The measured probe:
a walk with no view test costs the same as today's (0.030-0.032 ms against 0.029-0.035 ms). It reaches every reachable room (4 of 5
in Dragonsreach), and it removes every view-plane cull in the drawn view (2002 root-frames on 25 roots in third person; 12 in first
person). That covered only Dragonsreach: the capture tool records nothing in exteriors, so Whiterun has no cull numbers (see
Measurements).

## Measurements

Lab runs, stage `portalgraph` (this branch plus the probe), native Vulkan, the Dragonsreach capture pan (slow and fast pans, a
flick). Third person uses `dragonsreach-capture-pan-third`. "Omni" is `CS_DCLF_PROBE_PORTAL_OMNI=1`: the main walk with no view test
(`camera.view.mask = 0`), so the programs have no view planes and the drawn frustum in the culls is the only view test. Root-frames
count the capture's roots (1,853) in each render frame where the root's bound met the drawn camera's frustum.

| Run | Walk ms (mean / max) | Rooms reached a walk | Program words | Look past walk (max / mean) | Eye offset (max / mean) | View-plane culls | Not reached |
| --- | --- | --- | --- | --- | --- | --- | --- |
| first person, today (140827) | 0.011-0.035 / 0.044-0.217 | 1-4 (236 walks at 1) | 235 | 23.6 / 2.6 deg | 0 | 12 (1 root) | 53,272 (52,593 of them room 4, never reachable; 568 room 1 and 111 unbound wrongly) |
| first person, omni | 0.032 / 0.069 | 4 every walk | 360 | 22.9 / 2.4 deg | 0 | 0 | 33,086 (all the unreachable room) |
| third person, today | 0.029-0.035 / 0.103-0.217 | 1-4 | 241 | 22.9 / 2.7 deg | 66 / 7.7 units | 2,002 on 25 roots in 127 frames | 23,263 (all but 2 the unreachable room) |
| third person, omni | 0.030-0.031 / 0.098-0.186 | 4 every walk | 360 | 23.1 / 2.8 deg | 67 / 8.0 units | 0 | 24,771 (all the unreachable room) |

- Dragonsreach's graph has 5 rooms, 6 portals and no occluders, and 4 rooms are reachable from the hall. So a whole-graph walk touches
  at most one more room (the cellar below room 1). Program words grow from 235 to 360, about 1.4 KB.
- In third person, late look orbits the eye about the player (`LateLook::Correct`, `block.orbit`), up to 66 units here. The guard
  does not cover that. The side planes culled dust beams and walls with the look well inside 30 degrees.
- Omni third person still has 32 roots that flip between frames, all through program portal tests (`op 3`). Some of these are the
  portal planes, built through the game eye, while the drawn eye has orbited. The capture tool cannot tell those from legitimate
  portal culls yet (see the validation step).
- **Whiterun exterior** (`whiterun-capture-pan`): the graph has 0 rooms, 0 portals and 23 graph occluders (cell 0x3C). There are no
  extra rooms to reach. The walk is only unbound space and its occluders. The walk report and the capture tool both skip graphs
  without rooms, so neither the walk's time nor its view-plane culls were recorded. The unbound program still carries the header's
  view planes, so exterior roots are culled by the walk's view the same way.
- **Actor pre-cull**, per update during the pans: Dragonsreach 13 high actors, 8 at the hidden animation rate; Whiterun 46 actors,
  27 in view, 18 at the hidden rate. Only 0.07-0.23 (Dragonsreach) and 0.12-1.04 (Whiterun) actors an update were in view because
  of the guard alone, at a mean guard of 2.4-3.8 degrees.

## Site 1: the main portal walk

**What it widens.** Thread: game thread, `Main::Update`'s walk thunk (`PortalsFeature.cpp` `PortalWalk`), every routed update. Both
the frustum's side planes are widened by `GuardAngle()`, which is 30 degrees with late look on. All six planes move out by the eye's
travel since the last walk, which is the presentation blend's pad (`walkPad`, at most 256 units). The near plane is not widened.
`camera.view` is used three ways:

- the portal view test that decides which rooms are reached (`WithinFrustumDistFirst`);
- the edge flags that drop clipped portal edges;
- the programs' header (`PortalModel::Encode(camera.view, ...)`). `PortalViewTest` tests the header on the GPU, and
  `PortalModel::Visible` on the CPU, before the program, unless the room has skipView.

**Why it runs before the render frame.** It reads the engine's portal graph live: rooms, portals, occluders, `QPointWithin` (vfunc
0x3F), the shapes' frustum vfuncs (0x29, 0x2A, 0x2C), RTTI, and the camera's `worldToCam` and viewport for box silhouettes. Only the
game thread may read engine memory (rule 4 of render-thread-handoff.md). The walk's products also serve game logic:

- `Main::IsRoomVisible` (`RoomVisibility`, the managed nodes, `Actor::UpdateRefLight`);
- `VisibleUnbound` (which scene lists are kept);
- `SharesRoom` (the light selection);
- the shared nodes of popped rooms.

The render side gets the programs through the ticket part (`TicketPart::Portals`, `FrameContext()`).

**The old constraint, challenged.** "Unreached rooms have no program" comes from walking with a view test. Without one the walk
reaches every room a portal chain from the eye can see in any direction. The probe shows that set is small (4 of 5 rooms) and the
same cost. The programs' portal planes go through the eye and do not depend on the view direction ("a turn about the eye keeps the
portals' planes valid", PortalViews.cpp:1220). Without the view, clipped-edge masking also turns off, so the portal pyramids get
tighter, not looser. That leaves the eye: in third person the drawn eye orbits away from the walk's, and the presentation blend
moves it back by up to one main pass. Only a walk at the drawn eye is exact. The graph is static, so the walk can run on the
render thread from a snapshot.

**Render-camera-direct design.**

- **Step P1, view-free programs.** Encode no view planes in the programs: drop the header set, or keep it with mask 0. Instead,
  `PortalViewTest` takes the drawn view's planes from the cull latch, the same frustum `BuildDraws` uses
  (`Uploads.cpp:320`, `FrameCamera::Main().CameraViewProjUnjittered`). `PortalModel::Visible` and `FadeCpuStage::RootInView` take
  `View()`'s planes. The game half runs a second, omni walk for the render programs (the probe's walk). The existing walk keeps
  answering the engine, with the game camera and no guard or pad, which is the engine's own walk. Two walks cost about 0.06 ms of
  game thread in Dragonsreach. `GuardAngle` leaves the walk. The pad stays until P2.
- **Step P2, the render-thread walk.**
  - **Graph snapshot.** The game thread publishes an immutable `Portals::GraphSnapshot` when the graph, its room list, portals or
    occluders change. The change detection already exists: `IndexGraph`, `graphVersion`, `NoteTimeline`. The snapshot holds:
    - per room, its multibound shapes (the room's and the joined ones: AABB, OBB, sphere) and its cull mode;
    - per portal, its corners, its two rooms, its shared node index and whether it is a `BSPortal`;
    - per occlusion plane, its corners, links and two-sided flag;
    - per box occluder, its OBB;
    - the always-render list, and the existing `RoomIndex` and shared-node index.

    The ticket carries it next to the game walk's context.
  - **Render walk.** Each render, before `PortalPrograms::Publish`, the render thread walks the snapshot with `View()`: the drawn eye,
    rotation, frustum and viewport, with the view test. It keeps its own persistent edge flags, encodes, and publishes. When neither
    the drawn camera nor the snapshot changed, the last encoding is reused.
  - **Consumers.** These read the render walk's words, where they read `FramePrograms()` today: the member and fade query batches,
    `FadeCpuStage` (`Kick` is already per render), the CPU pipeline's `ProgramWords`, and the capture tool.
  - **Ports.** The engine calls the walk makes become pure functions on snapshot data. They are `QPointWithin`, the box shapes'
    `WithinFrustum`, `CompletelyWithinFrustum` and contains-point, `BoxInView`, `BoxSilhouette` (with the drawn camera's matrices)
    and `PlaneJudged`.
  - The game walk keeps the engine's semantics, and the light walks (`WalkLight`) stay game-side as they are.
  - **Removed.** `walkGuard`, `walkPad`, the `GuardAngle` call and the static last-eye.

**As built.** Step 2 wrote the drawn planes over the program header on the render side instead of latching them, so
`PortalViewTest` and `PortalModel::Visible` were unchanged. Step 4 replaced that and the omni program walk:

- `Portals::GraphCopy` (`PortalGraph.h`) copies the bytes of every graph object the walk reads (graph, room array, rooms,
  multibounds and their shapes, portals, planes, boxes) with each list's items, keyed by the engine's addresses. The walk reads
  through `PortalViews::Obj`/`Each`, so the same code walks the engine's objects or the copy. The copy also holds the edge flags as
  the game walk found them, so a copy walk depends only on the copy and the camera. Build takes it every update (native or parity);
  it costs a few microseconds, so no change detection.
- The engine calls are ported in `PortalShapePorts.h` (AABB, OBB, sphere: contains, within, completely within) and
  `GraphCopy::RoomHolds` (`QPointWithin`). Classes come from vtables at copy time.
- `Portals::DrawnPrograms` (`DrawnView.cpp`) walks the ticket's copy at `View()` once per context and camera; `PortalPrograms`,
  `FadeCpuStage` and set parity take its words. Guest keeps the game walk's words.
- The game walk is the engine's again, and its words are the context's: guest's programs and the parity reference.
  `CS_DCLF_PORTAL_PARITY=1` walks the copy at the game camera on the game thread and logs where its words differ.
- `FrameCamera::UpdateWorldToCam` rebuilds a placed or turned camera's `worldToCam`; `View()` carried the game camera's before,
  which the box silhouettes and the DOF focus projection read.
- The capture's roots.txt replays every root against the game walk's words and lists where they and the drawn walk disagree.

**Changes to other systems.** `PortalPrograms.hlsli` (`PortalViewTest` reads latched planes), `PortalProgramModel.h` (`Visible`
takes the planes), `FadeCpuStage`, `PortalPrograms.cpp` (`Publish` takes the render walk's words), the ticket part, and the capture
tool. The tool's `look_past_walk_deg` becomes 0 by construction. Instead it should compare the render walk with the game walk, and
replay a root with planes rebuilt at the drawn eye.

**Costs and risks.**

- **Render thread:** one walk and encode a render while the camera moves. Dragonsreach measured 0.030 ms mean and 0.2 ms max on the
  game thread with the encode. That is about 0.5% of a 6.9 ms frame at 144 Hz. Exteriors with box occluders are unmeasured: the
  silhouettes cost more. Measure them in P2. The skip-when-still rule bounds the idle cost to a compare. The upload is about 1.5 KB
  a render (bit_ceil backings, `BackingPool`).
- **Game thread:** P1 adds one walk (0.03 ms). P2 removes it again and adds the snapshot build, only when the graph changes.
  Memory: a few KB a graph.
- **Engine-thread rules:** P2 reads only the published snapshot (rule 4). The game walk stays the only engine reader. No
  render-side state flows back.
- **Risk, porting the engine's shape tests.** The ports could differ from the engine's at an edge. Parity check: run the render walk
  at the game camera on the game thread, under `CS_DCLF_PARITY`-style observation, and compare its words with the game walk's. They
  must be equal.
- **Risk, program churn.** Programs change every render while moving, so the upload no longer short-circuits. Most frames already
  change them today while walking.
- **Risk, `kAccumulated`.** The verdict events already come from the drawn culls, so the render walk changes nothing for the game.

## Site 2: the actor pre-cull and the animated roots

**What it widens.** Thread: game thread, `SideEffects::AfterCapture`, right after the snapshot capture. `LookGuard` takes the
capture's turn since the last capture, times three, plus half a degree, capped at `GuardAngle()`. `MainPlanes` widens the snapshot's
main frustum by it for:

- `DecideActorPreCull` (`HighActorCuller::Operate`'s port: `kNotVisible` and the actor's visibility bits);
- `DecideAnimatedVisibility` (S7's `kAccumulated` for the animated roots DCLF does not list).

**Why it runs before the render frame.** These are engine writes that the next update's animation jobs read
(`Actor::ModifyAnimationUpdateData`, `FUN_1402cff60`). They must be written on the game thread, before the next update, for
renders that do not exist yet. The engine has the same shape: its pre-cull at `Main::Draw` N, with camera N, decides update N+1's
animation, which is drawn with camera N+1. So it has a one-frame lag and no margin.

**Render-camera-direct design.** Decide from the cameras that were drawn. The render thread posts each render's drawn frustum, as six
planes, into a render-to-game message. Use an `EventQueue`, or a `LatestSlot` holding the union since the last take, as the
visibility readback already does for `kAccumulated`. At the capture, an actor or root is in view when its sphere meets the snapshot's
camera or any frustum drawn since the last capture. That matches the engine's lag: the views that were shown decide the next
update. `LookGuard`, `g_captureGuard`, `g_lastForward` and the guarded and unguarded double cull are removed. Keep the
`actorsGuardKept` counter as "in a drawn view only", to watch it.

Alternative, if a one-update hidden-rate step shows on a fast flick: no direction test for high actors (portal and distance only). The
cost is the hidden-rate actors going to full rate: 8 an update in Dragonsreach, 18 in Whiterun.

**Costs and risks.** Two to four renders an update, so the game thread tests 46 spheres against at most a few more plane sets
(microseconds). No engine reads off the game thread. The message is one immutable value per render. Rule 5 forbids reading
render-side state. A posted message, like the visibility readback, is allowed. Name it in the handoff doc's rule 5 note. The risk:
actors turned into view during the update before the capture animate one update at the hidden rate. That is the engine's own lag,
and the measured guard covered at most one actor an update.

## The other game-camera consumers (no widening, same problem)

From a sweep of the native game half and render side. The light selection is already fixed on `fix/lightsel` (9e54ac9f36: eight
candidates game-side, four picked against `View()` each render).

| Site | Game-camera use | Direct design | Cost |
| --- | --- | --- | --- |
| `Fades/FadeState.cpp:373-431`, `FadeCpuStage.cpp:302-329` | the ticket's game frustum for the root in-view test of roots with no program or preprocessed; feeds visibility events and fade stepping | `MainCameraFrustum` returns `View()`'s planes in native (`Kick` is per render) | trivial |
| `RenderScene.cpp:114-137` (`SetListProcessCameras`, queued lights) | Light Limit Fix's light lists from the game camera's planes | check whether the queued-light walk drops plain lights by the view; if so, gather unconditionally and cull in LLF's render-side clustering, which already uses the drawn camera | small |
| `LocalCameras.cpp:443-482` (`ProjectLightRect`) | the scissor rect from the game rotation | project render-side with `View()`, or drop it if the native mask build does not read it | small |
| `WaterEffects.cpp:116-139, 600-609` | which water objects update this step | test without the view direction (eye distance), since the faces are direction-free | small |
| `PrecipitationOcclusion.cpp:125-218` | the mask box centred ahead along the game forward | centre on the eye or place the box render-side from `View()` | small |
| `ParticleSnapshots.cpp:341-368`, `ParticleRows.cpp:51-65` | quads expanded to face the game camera | expand on the GPU with the drawn camera, as billboards already turn there | medium |
| `BloodSplatterNative.cpp:152-169` | flare position from the game camera | compute at record time from `View()` | trivial |
| `CinematicCamera.cpp:117-135` | reads the live engine camera on the render thread (a rule 4 break) | `View()` | trivial |
| `PrimaryCull.cpp:346-371` (`kCutTurnCosine`) | cuts from game camera turns only | also note a cut from the drawn camera at the render side | small |
| `ActorRate.cpp:51-104` | the game-fitted sun cascades | test against the render refit's views, through the same feedback as Site 2 | small |

### Step 7 status (branch `feat/rc-consumers`)

`fix/lightsel` is merged. The game half keeps the candidates, and each render picks against `View()` and reports to the capture's
`shadow-picks.csv` as "render pick". Lab runs below use camfix unless noted. Every run passed: wsu-edge (Vulkan, D3D12, and
without camfix), camfix-pan, dclf-family (native and guest), rain and whiterun-capture-pan.

| Row | Status |
| --- | --- |
| Light Limit Fix's queued lights | Done. `ProcessAllQueuedLights` drops no plain light, but its `BSLight::CullAndFade` (AE 0x141508eb0) writes the LOD dimmer only for lights in the game frustum and keeps a stale one outside it. Native's render half takes the dimmer from the drawn eye's distance with no view test. Whiterun pan: 7 stale dimmers in the drawn view in 3600 renders, now fixed; 0 in the interiors. |
| `ProjectLightRect` | Not changed: not a drawn-view dependency. Native's mask build (`ShadowMaskNative`, `ShadowMaskDraws`) sets no scissor rectangle and never reads `projectedBoundingBox` or `firstPersonShadowMask`. The writes are engine bookkeeping with no reader in native. |
| Water objects | Done. Visible means within the camera's far distance of the eye, with no direction test. |
| Precipitation mask box | Done. The engine's particle setup reads the box's projection, so it stays game-side and is centred on the eye. Skylighting's box, placed render-side, now goes ahead along `View()`'s forward. |
| Particle quads | Not done. The quads are expanded and sorted on the frame-values worker once a game update (`ParticleRows` `SampleChunk`). Facing the drawn camera needs a per-render expansion or GPU expansion in the particle shaders, which is larger than this step. |
| Blood flare | Done. The game side keeps the world point the flare setup aims at (AE 0x1414a51a0). The render side projects it with `View()` and takes the flare scale from the drawn forward. |
| `CinematicCamera` | Done on `feat/rc-portal` (10cbe39164): focus targets record only their point at capture; distance and screen position come from `View()`. |
| Camera cuts | Done. Each native render also compares its drawn camera with the last one and notes a cut at its scene step. |
| `ActorRate` | Done. Each render's sun refit posts its full-frustum and cascade planes back (`PostDrawnSun`), and the next update also stamps actors in them. Whiterun pan: 0.24 to 0.34 actors an update were in a drawn refit only. |

## Ordering and estimate

| Step | What | Threads touched | Estimate | Status |
| --- | --- | --- | --- | --- |
| 1 | Fade CPU stage and DOF on `View()` | render | 0.5 day | done |
| 2 | P1: view-free programs. The drawn planes in `PortalViewTest` and `PortalModel::Visible`, an omni program walk on the game side, the engine walk unwidened, `GuardAngle` out of the walk | game, render, GPU | 1.5 days | done |
| 3 | Capture tool: record exteriors (unbound program, occluders), the walk's time without rooms, and a drawn-eye replay of portal culls | render | 1 day | done |
| 4 | P2: graph snapshot, render-thread walk at the drawn eye, shape ports, parity of the render walk against the game walk at the game camera, the pad removed | game, render | 3-4 days | done |
| 5 | Site 2: drawn-view feedback for the pre-cull and S7, `LookGuard` removed | render to game | 1 day | done |
| 6 | Cleanup: delete `GuardAngle`, `ShadowCameras::WidenFrustum`'s callers, the Max Correction tooltip's "the game prepares culling" text; docs | all | 0.5 day | done |
| 7 | The remaining table rows | game, render | 2 days | done except particle quads |

**Step 5 status: done** (`feat/rc-actors`). `FrameCamera`'s `TakeDrawn` posts each render's drawn main camera
(`SideEffects::PostDrawnView`) into an `EventQueue`. The capture drains it, and an actor or animated root is in view when it meets
the capture's camera or any camera drawn since the last capture. A capture with a cut, teleport or load counts only its own camera,
and views of snapshots before that break are dropped. With no renders between captures only the capture's camera counts. The drawn
views were kept, not the no-direction fallback. Lab runs, native Vulkan with Camera Latency Fix (600-update windows during the pans):

| Run | Kept only by a drawn camera, an update | Hidden-rate actors drawn by a render of their update | Of those, nearer than `fAnimInterpFarDist` (800) |
| --- | --- | --- | --- |
| Dragonsreach pans (`camfix-pan-interior`) | 0.04-0.05 | 0 | 0 |
| Whiterun pans and flick (`whiterun-capture-pan`) | 0.08-0.11 | 0.15-0.19 | 0 |
| Whiterun, the old guard (a probe build) | - | 0.012 | - |

The drawn views keep fewer actors than the guard did (0.07-0.23 and 0.12-1.04). More hidden-rate actors reach the screen for one
update than with the guard, but every one was beyond the animation's far distance. There the behavior graph already updates at its
longest interval whether the actor is visible or not, so no rate step shows. The stats line keeps both counts to watch. Camera
Latency Fix off and guest mode pass (`camfix-pan-interior`, `guest-interior`).

Steps 1 to 3 remove every late-look margin cull measured here. Step 4 removes the remaining eye margin, and with it the orbit's
culls in third person. Validate each with the two capture pans (first and third person) and a Whiterun exterior pan. Pass: no
view-plane culls, and "not reached" only on rooms no portal chain reaches. With step 3: no portal cull that the drawn-eye replay
accepts.

## Probe on the branch

Step 2 removed the probe: the program walk now runs with no view test on every build.

- `CS_DCLF_PROBE_PORTAL_OMNI=1` (`PortalViews::Build`): `camera.view` and `camera.relative` masks 0, guard and pad 0. Game logic
  that reads the walk (room visibility, `SharesRoom`) sees every reachable room while it is on, and fade roots with programs lose
  their frustum test. It is a measurement only.
- `tools/cs-test/configs/dragonsreach-capture-pan-third.toml` and `whiterun-capture-pan.toml`.
- Runs: `1209-142605-...-rv-omni`, `1209-142445-...-third-rv-base3`, `...-third-rv-omni3`, `1209-142723-...-whiterun-...-rv-wbase`,
  `1209-142603-...-rv-womni`; first-person baseline `1209-140827-...-noplace`.
