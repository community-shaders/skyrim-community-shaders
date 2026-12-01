# fp-race: the first-person subtree raced the game and render threads in native

Lead fp-race, branch `fix/fp-race` from org_integration `7677d9500`. Build: /O2 (`build\Opt` through `tools\lab-build.cmd`). The
changed .cpp files were each compiled on their own with the unity objects' flags (objects only). Stage `fprace` (base AIO
`CS AB nfg`, the DXVK and Streamline DLLs and every `features/*/SKSE` folder copied in). Submodules untouched. No strings changed.

## The report

The user played the Release build (MO2 mod `CS AB rel`, `b1b8a0842`, native Vulkan, Improved Camera SE on). Looking down at Improved
Camera's first-person body, the body flickered, then the game crashed. There were two defects:
- **The crash** was this race.
- **The flicker** was a different defect (below).

## Cause of the crash

The dump (WER, minidump with part of the heap, process uptime 3:26) shows the main thread failing with 0xC0000374 (heap
corruption). The stack is:

```
free <- vector<RootSubtreeNode>::operator= <- WalkSubtree <- SyncSubtree <- FrameGlobals::Capture <- FrameView::BeginFrame
     <- FrameDriver::MakeTicket <- Main_Draw_Early <- Native::Scene::PrepareFrame <- Native::RenderThread::GameFrame
```

- The "CS native render thread" was waiting in `PacePresent` when the dump was taken. The heap check catches the damage at a later
  free, not when the overlapping walk happens.
- `DCLF::subtree` held 676 nodes (size 0x2a4, capacity 0x2c7), with its root under ObjectLODRoot. Improved Camera puts its body
  under the first-person skeleton (the log's chain: `skeleton.nif <- '' <- '' <- ObjectLODRoot`).

`Core/Shading/FrameGlobals.cpp` holds one file-static `subtree` (nodes, index, geometry, saved bits) and drains one event queue
(`SceneTracker::SubtreeEvents()`). Two places called `SyncSubtree`:
- `FrameGlobals::Capture`, at DCLF's frame start. In native that is the game half, on the game thread.
- `FrameGlobals::NoteFirstPersonCulled`, from `FirstPerson::DepthDrawPoint`. Native's `RenderDepth` calls that inside the render
  half, on the native render thread.

The two halves overlap, so both threads drained the queue, walked the live scene graph (`LiveSubtree`), replaced `subtree.nodes`
and rebuilt `index`, `geometry`, `saved` and the watched member set (`SceneTracker::WatchSubtreeMembers`, which retires the old
set). Commit `3aa83346b` ("halves share no DCLF frame state") split the other state but missed this one. Its comments still said
"Render thread", which was true only before the render thread existed.

**Proof:** a temporary check in `SyncSubtree` logged any call off the engine's main thread. In the before run
(`native-vulkan+fp-body-ic`) it fired with thread 171728, the render thread: `synced off the game thread (thread 171728, 2 walks,
673 nodes)`. That run did not crash. It walked only twice in 6456 frames, because Improved Camera's body seldom changes membership
while the player stands still. Each walk is a window where both threads reallocate the same vectors.

## What "the bits the first-person culls saw" mean in native

**In D3D11 and guest:**
- The engine culls the first-person root in `RenderDepth`'s first-person block, on the main thread, after the shadow maps.
- DCLF's hook on that block's draw records the hidden bits there.
- The next frame's capture uses them for nodes whose bit an event changed since. In the engine, a member's bit at the frame's start
  can differ from its bit at the cull.

**In native:**
- The engine's first-person cull is never made: `SkipListCulls` jumps over `Main::FirstPersonCulling`, and native `RenderDepth` makes
  no cull.
- The game half (`Native::Scene::PrepareFrame`) stands in for `RenderDepth`'s first-person block where the shift places the
  first-person camera (`ShiftFirstPerson`, `TakeFirstPersonCamera`).
- So the culls' point belongs there, on the game thread, in engine order: after the frame start and the shadow casters, before
  the shift back.
- On the render thread the point had no fixed place in the game's update. Its live reads of hidden bits and the walk of the live
  tree raced the game's edits.

Between the native frame start and that point, the game half changes only:
- the root's own bit (around the queued lights; the root is not a member, since the walk skips depth 0);
- the shadow casters' skipped node, which it restores.

So in native the culls' bits are the frame start's bits plus anything else changed in between. The contract stays the same, with one
thread.

## Changes

| Commit | Component | What |
| --- | --- | --- |
| `9d9943b1e` | DCLF | `FirstPerson::CullPoint` takes the culls' note out of `DepthDrawPoint`. The engine's RenderDepth hook calls both (D3D11 and guest, game thread). `DepthDrawPoint` keeps only the depth range. `SyncSubtree` returns false and logs `[DCLF] first-person subtree: synced off the game thread` on any thread but the engine's main thread, and both callers then leave the subtree alone. Comments now say game thread. |
| `68efee1fa` | ORG ports + native | Native's game half calls `CullPoint` after `TakeFirstPersonCamera`, when the root is a node (the same test as native `RenderDepth`). |
| `11a5fc955` | cs-test | `fp-body-ic`: Improved Camera on, first person, pitched down at the body, still and then turning, three bursts, `no_log` on the off-thread line. |

**Why no lock:** the subtree is game-side state. It walks live engine nodes and is fed by hooks on the game's edits, and the render
half never needs it in native. A lock would only serialize two threads that read the live tree at unrelated moments, and the render
thread's reads would still race the game's edits. Its only consumer is the next frame's capture, so nothing needs to cross to the
render half. The ticket already carries the result (`cullHidden`, `firstPersonGeometry`).

The off-thread check is a guard, not a fallback. In every mode both points are on the main thread, and loading frames never sync.

## The flicker: a separate defect (recorded, not fixed)

The bursts show it in native, the same before and after the fix:
- **Before:** `down-still` spikes at frames 29 and 31 (snapshot 426, both its renders).
- **After:** `down-still` frame 90.
- Improved Camera's hidden parts pop in for one game update: the player's head and hair at the top left, and the bow and quiver
  across the lower right.

The cause:
1. Improved Camera hides those parts by shrinking them (local scale 0.001), from its hook on the call of `RenderShadowMaps` in
   `Main::Draw` (AE 36559 +0x2EC).
2. Native's render half calls that point through its call target (`Native::Scene` `Point(0x2EC)`), so the plugin's detour, and its
   shrink, run on the native render thread.
3. Native confirms DCLF's late poses on the game thread at the end of the game half (`FrameDriver::GameHalfEnd` ->
   `LatePoses::ConfirmFrame`).
4. Whether that confirmation finds the shrink depends on where the render thread is. When it misses, that update's ticket carries
   no late-pose plan and both its renders draw the parts.

Guest is clean: the bursts' largest spike is 37, at the crosshair, and the hook and the check share one thread.

The handoff marks Improved Camera in native as "recorded only, not to be fixed now (user)", so this is recorded, not fixed. A fix needs
one of these:
- run the plugin's +0x2EC detour on the game side in native;
- have the late poses read the plugin's intent rather than the live scale;
- the view-mask API that `Api/LatePoses.h` says it stands in for.

The plugin also writes the player's node scales from the render thread while the game thread animates them. That is more
cross-thread engine state, outside DCLF.

## Runs

All runs: stage `fprace`, `CS_TEST_BACKGROUND=1`.

| Run | Result |
| --- | --- |
| `native-vulkan+fp-body-ic` [before], detector build | failed on the off-thread line (the render thread); bursts: Improved Camera parts pop in at frames 29-31 |
| `native-vulkan+fp-body-ic` [after] | passed, no off-thread line; the culls are now seen (`at the last first-person culls ...` in the T7e line, where before only `no first-person cull seen` was logged); the same Improved Camera pop-in (separate defect) |
| `guest+fp-body-ic` [fix] | passed; largest burst spike 37 (the crosshair), no pop-in |
| `d3d11+quick`, `guest+quick`, `native-vulkan+quick`, `native-d3d12-quick` [fix] | passed |
| `native-vulkan+first-person`, `guest+first-person` [fix] | passed (references) |
| `native-vulkan+first-person-switch`, `guest+first-person-switch` [fix] | failed on `first-shadow` lightness (and native's `interior-shadow` tiles): the lab's shared overwrite `SettingsUser.json` has `Menu.ShowPerformanceOverlay = true` (written 21:53, before these runs), so the overlay covers the left half of every shot. The scene under it matches the 20:03 `gp-br` pass. |
| the same two with `--set 'saved_settings.Menu={ShowPerformanceOverlay=false}'` [fix-nooverlay] | both passed, references included; bursts clean (0 flickering tiles) |

The user's crash itself was not reproduced in these short runs: they walk the subtree only twice. The detector shows the two threads
in the code that crashed, and after the fix no call comes from the render thread.

## Left

- The Improved Camera flicker in native (above), with the plugin's other native gaps (known-mod-issues.md).
- The lab overwrite's performance overlay: main has since set it off. The `fp-body-ic` runs above ran with it on. Their bursts still
  show the pop-in in the body region (the overlay covers the left half).

## Proposed decision-log line

- **fp-race:** the first-person subtree (FrameGlobals) is game-thread state. Native's game half takes the first-person culls' point
  (`FirstPerson::CullPoint`, after `TakeFirstPersonCamera`) instead of the render half's `RenderDepth`, and `SyncSubtree` refuses
  other threads with a logged error. This fixed the heap corruption crash in `WalkSubtree` with Improved Camera's body (both
  threads walked and reallocated it). There is no lock: the render half never needs the subtree. The first-person body flicker
  with Improved Camera in native is a separate, recorded defect: its +0x2EC shrink runs on the render thread, and the late poses are
  confirmed on the game thread.
