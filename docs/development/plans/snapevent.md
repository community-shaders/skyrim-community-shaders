# snapevent: the event-driven scene family and SWF writer hooks (phase 3, item 2b)

Lead `snapevent`, branch `fix/snap-event-driven` (org_integration 6b079cc97), worktree `org-port-worktrees/snapevent`. Spec: the
user's rule of 2026-12-02 (the simulation publication does not walk the scene on the main thread; its scene values come from DCLF's
event-driven scene; new writer hooks are SceneWriterFramework families) and [snapscene2.md](snapscene2.md)'s design and "Left" list.
Ids are Address Library ids, SE / AE.

**Done:** items 1 and 2. **Not started:** item 3 (the structure delta) and item 4 (`free` runs). Everything is behind
`CS_SIM_SNAPSHOT`, off by default.

## What was built

### SceneWriterFramework (`extern/SceneWriterFramework`, branch `snap/event-hooks`, ABI minor 7)

| Commit | Hook | Why |
|---|---|---|
| 70c7958 | `SWF_HOOK_ANIMATED_CELL_OBJECTS` (64): Animated cell object update, SE 38143 / AE 39100 | replaces lead B's direct CS detour; PRE/POST bracket the job |
| 70c7958 | fade-reset table: the cell attaches' `currentFade = 1.0` stored after flag bit 15 (AE `0x2d206c` in 19413 and `0x2d51a0` in its at-position twin, SE `0x2812d0`, AE 1.7.104 `0x2d85bc` / `0x2db6f0`) | snapscene2's left item 3; the store-then-bit-14 scan missed the bit-15-then-store order |
| 82b432f | `SWF_HOOK_PARTICLES_JOB` (65): the Particles job, SE 38132 / AE 39088 | the particle systems' bounds (fires, snow drifts) had no event |
| 67c625c | `SWF_HOOK_UPDATE_CELL_NODE` (66): one animated reference root's world update, SE 36019 / AE 36995, queued by Animated cell object update | the actual writer of particle effects' roots' bounds (found with a hardware write watch, below) |

`swf_table_check` verifies all 17 families on SE 1.5.97, AE 1.6.1170 and AE 1.7.104 at each commit; ctest 18/18. (The MO2
Address Library `versionlib-1-6-1170-0-1.bin` fails 10 families on the base too; use BethesdaGhidraScripts' `versionlib-1-6-1170-0.bin`.)

**The four material controllers were already SWF hook families**: `SWF_HOOK_FLOAT_CONTROLLER_UPDATE` (30),
`SWF_HOOK_COLOR_CONTROLLER_UPDATE` (31), `SWF_HOOK_EFFECT_FLOAT_CONTROLLER_UPDATE` (51), `SWF_HOOK_EFFECT_COLOR_CONTROLLER_UPDATE`
(52), and the alpha test controller (61): slot 0x27 swaps. Ghidra shows only vtable (data) references to 108364/108398/108415/
108432/108448, so the slot swap sees every call the function detour saw. No new family was needed.

### CS: the object family on SWF events (`c799822cf`)

`WriterPublish::SubscribeObjectWriters` (from `InstallSceneEvents`) subscribes the controllers' POST and the animated cell object
update's PRE/POST. The five controller detours and the job detour are gone. SWF's detour of 38143/39100 is installed after the
lane's (`Lane.cpp` `WriterJob<1>`, PostLoad vs SKSE load), so its POST still runs outside the lane's writer span, as lead B's did.

### CS: the event-driven scene family (`55557bda0` and the fixes after it)

`Core/Gpu/ScenePublish.{h,cpp}`. The seal and the takes compose the rows' other half from records and read no engine memory:

| Input | Record written by (on the writer's thread) |
|---|---|
| listed root, fade node and ordered node bounds | the actor and object publishes (`PublishBounds(key)` with the publish's key; the watched nodes are keyed like FrameValues' `KeysOf`); the Particles job's end (keys of the systems ParticleSnapshots captured); each animated root update's POST |
| `currentFade`, LOD type (`+0x153`), `kIgnoreFade` | every `SceneTracker::PushUpdate` node record (OnVisible, fade update, LOD level/type, fade resets, cell placement, hidden stores), and `NoteFade` (S8, DCLF's write-back), which reads the node at the call |
| property flags, fade node, material alpha; alpha flags; a geometry's properties | `PushUpdate`'s property, alpha and geometry/leaf records; the controller publishes' material alpha |
| ordered node, fade nodes on the chain, ordinals | `NoteStructure` at every attach (after) and detach (before, the child left out and the chain ended at it), in or out of the world, on the editing thread |

- Records exist only for watched keys; the sampling job seeds the geometries new to a kept set (`SeedKept`, inside its copy group
  member) and events on unwatched keys cost one lookup.
- A bound is read under its record's lock (`Refresh`), so of two concurrent publishers of one root (an actor's body and its root
  update) the later reader wins. With the order taken before the read, guards' bounds went stale.
- The seal composes the entries whose records changed (dirty keys → entries through an index kept across kept sets); a new kept set
  keeps the carried entries' values and composes only the new and dirty ones. Takes compose the player's and projectiles' entries and
  the fade-dirty ones into the overlay, as before.
- Observe adds, at the seal (observe only), every watched node's bound against the live one, by the record's last writer.

## How the missing writers were found

| Run | Lane-pass differences (quick, items) | Finding |
|---|---|---|
| e1 | 29,246 | fires, snow drifts, windmill, moth: bounds with no event |
| e3 (+particles job) | 21,486 | still stale after the Particles job |
| e6 (hardware write watch on a stale bound) | | writer `NiNode::UpdateTransformAndBounds` from `UpdateCellNode` (AE 36995), the jobs Animated cell object update queues (`FUN_140659980`, AE 36998) |
| e7 (+root update hook) | 29 | left: guards' roots, arrows |
| e9-e15 | 22 | order of concurrent publishers fixed (read under the lock); detached geometries' chains end at the detached node; out-of-world edits; a watched node re-keyed when attached elsewhere (arrows stuck in actors) |

| e14 (watch on a guard's root) | | last writer: `BSTaskPool_HandleTask` (AE 36991) in Job_Post_process on the main thread, through `NiAVObject::Update` (70251) on a node under the actor. WriterPublish's existing detour there published only actor roots; it now publishes the reference's bounds |

## Results (merged build 240740d47, /O2)

Observe, native-vulkan. Lane passes: rows differing from the job's step (snapscene2's numbers in brackets). "Stale bounds" is the
seal-time check of every watched bound (observe only).

| Config | items: checked / no record / differ | roots differ | stale bounds at the seal | what differs |
|---|---|---|---|---|
| quick | 152,356 / 20,812 / 7 [0] | 7 | 0 of 96,528 | arrows (left 1) |
| lane-combat | 2,768,498 / 38,084 / 48 [0] | 48 | 0 of 1.8M | arrows |
| lane-tour2 | 2,801,245 / 45,032 / 0 [0] | 0 | 0 of 2.6M | |
| stall-walk | 3,281,502 / 110,007 / 7 [23] | 3 | 0 of 3.6M | |
| lod-view | 3,160,846 / 57,307 / 3 [3] | 3 | 0 of 2.9M | butterflies' LOD type bits, as before |
| cadence-drop-cells | 4,835,895 / 72,373 / 5 [1] | 2 | 0 of 4.8M | butterflies' LOD type bits, a cooking pot's sort centre |
| menu-scenes | 2,499,667 / 48,261 / 7 [0] | 7 | 0 of 1.8M | arrows |

Main-only passes differ as before (the sealed step's lag). Guest and native-d3d12 quick observe (v2 build): 23 and 26 lane-pass
rows, the guard the e14 fix removed.

Read: quick (native-vulkan, guest, native-d3d12), lane-combat and lane-tour2 passed on the merged build; stall-walk, lod-view,
cadence-drop-cells and menu-scenes on the v2/v3 builds (cadence-drop-cells failed once on a load-whiterun burst and passed on the
rerun; menu-scenes' exit-journal burst fails with the switch off too, snapscene.md). lane-tour2 read 38.6M other halves from
records and 192k live (no record); quick 313k and 2.7k. Shots looked at (fight, dialogue).

Off: quick in d3d11, native-vulkan, guest and native-d3d12 passed. SE 1.5.97 quick (merged build): native-vulkan read and off,
guest read and d3d11 off passed.

### The seal's main-thread cost

| Run (read, one sample each) | Before (6b079cc97: every entry walked at each seal) | After |
|---|---|---|
| crowd-anim | 191 us mean (133 us of it reading) | 248 us mean: 3 us the lights, 10 us the dirty keys, the rest composing about 1,000 dirty entries a seal; kept set installs 600 us, 27 a run |
| quick | (observe 270 us) | 200-207 us in the three modes |
| lane-tour2 | | 128 us |

The seal no longer walks the scene (the lights are still read, left 4), but it is not cheaper yet: in crowd-anim every moving
actor's bounds make its entries dirty each step. Both crowd-anim samples ran beside other sessions' compiles.

The changed `.cpp` files compile on their own with a unity unit's flags (ScenePublish, FrameValues, WriterPublish, SceneTracker,
SceneEvents, LightingDescriptors, ParticleSnapshots).

## What is left

1. **Arrows stuck in actors**: fade centre and fade bits differ (lane-combat 48). The arrow's property takes the actor's fade node
   when it sticks; that change either has no update or comes before the arrow's re-key. Not traced.
2. **Butterflies' LOD type bits** (lod-view 3, cadence-drop-cells 4): snapscene2's left item 3, unchanged.
3. **The seal's cost**: compose only the fields a record changes (a bound touches 4 floats of a row), or compose on the writers'
   threads into per-entry slots and copy at the seal. Kept set installs could move to the sampling job.
4. **Lights**: the seal still reads the shadow scene node's light lists on the main thread (`SealLights`). Their event sources
   (light attach and detach, the light controllers) are not wired.
5. **The structure delta (item 3), not started**: written and settling items still have no record (1-3% of rows read live); the
   structure readers (SceneCapture, FrameRequests, PrimaryCull, Classification, LodSegments, LocalLightCull) still read live in copy
   group members. The structure index here (per-geometry chains and ordinals kept by child-edit events) is a piece they can share.
   lane-tour2 counted 82 in-world attaches and detaches on other threads while a copy group ran.
6. **`free` (item 4)**: not run; it waits for 5.
7. The sampling job reads the engine when it seeds a new kept set (inside its copy group member). Under `free` that read races.

## Decisions (to confirm)

- **The structure is computed on the editing thread at the edit, from the engine**, not from DCLF's mirror: the mirror is applied on
  the scene pump, so a seal can come before it applies an edit pushed earlier, while the editing thread reads right after (or, for
  a detach, right before) its own edit. Still event-driven: no seal-time walk.
- **The material controllers stay on SWF's existing slot-0x27 families**; no new family.
- **Bounds and node fields are newest by read** (`Refresh`, under the record's lock), not by an order taken before the read:
  concurrent publishers of one root otherwise left stale values.
- **The scene family requires the actor and object families** (fatal otherwise): their publishes carry the bounds.
- The existing WriterPublish detour of `NiAVObject::Update` now also publishes the scene family's bounds for non-root nodes under a
  reference (the task pool's 3D tasks); no new hook was needed there.

## What needs pushing

- SceneWriterFramework `snap/event-hooks` (70c7958, 82b432f, 67c625c) to the main checkout's submodule; the CS pin is 67c625c.
- CS `fix/snap-event-driven`: c799822cf, 55557bda0, 19383e27d, the merge of org_integration a91b17782 (240740d47) and this note.

## Runs

/O2 `build/Opt`; stages `snapevent`, `snapevent-base` (6b079cc97, the before numbers) and `snapevent-se`, all deleted;
`CS_TEST_BACKGROUND=1`, one game at a time. Labels: `e1`-`e15` (single runs while finding writers), `v1` and `v2` (full observe and
read sets; v2 also off and cost), `v3`/`v4` (lane-combat, the cadence rerun, cost), `v5` (merged build), `b1`/`b2` (base), `sev-*`
(SE). One crash, mine (e2: a thread_local buffer shared by the parallel compose, fixed before e3); none outside this item.

## Proposed decision-log line

(next). **snapevent: the scene family is event-driven** ([snapevent.md](snapevent.md)). The seal composes the rows' other half from
records the writers keep (bounds from the actor and object publishes, the particles job and each animated root update; fade,
property and alpha values from DCLF's scene updates; the structure at each child edit, on the editing thread) and walks no scene.
SWF ABI minor 7 adds the animated cell object update, the particles job, the animated root update and the cell attaches' fade
resets; the object family's detours moved onto SWF events (the controllers were SWF families already). Observe: lane-pass
differences at or under snapscene2's except stuck arrows (7-48); read passes in three modes and on SE. The seal costs 248 us vs 191
in crowd-anim (not cheaper yet). The structure delta and `free` are not started. Default stays `off`.
