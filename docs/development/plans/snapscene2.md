# snapscene2: the scene family's follow-up (phase 3, lead C2)

Lead `snapscene2`, branch `fix/snap-structure` (org_integration ff59cd3f2), worktree `org-port-worktrees/snapscene2`. Spec:
[snapsim-design.md](snapsim-design.md) sections 2.4, 6 ("Lead C") and 7; the work is [snapscene.md](snapscene.md)'s "Left" list. Ids are
Address Library ids, SE / AE.

**Direction changed mid-round** (user, 2026-12-02, through main): the publication must not walk the scene on the main thread, and new
writer hooks belong in SceneWriterFramework. This round's seal-time pieces are therefore interim. What landed, what it found, and the
design for the event-driven family are below.

## What was built (all behind `CS_SIM_SNAPSHOT`, off by default)

1. **The fade-in writer found and noted (item 3).** The lane-pass differences lead C saw (fading NPCs' forward sort key, 4-492 a run)
   are not `Actor::SetAlpha`. Observe now names, for a fade field that differs, whether the fade node had an event since the take and
   which thread noted it later. Every case had no event; the next event came about 20 s later (fade done). The node's state at the
   difference (`currentFade` 0.986 with `+0x140` still 1, `fadeAmount` 0.026) is a distance fade step of the fade state machine
   (SE 98849 / AE 105486). SWF detours that function, so the store is not the engine's: it is **DCLF's own fade write-back**
   (`Features/Fades/FadeWriteBack.cpp`, `WriteFadeStores`, at Main::Update's entry), which stores the GPU fade state machine's results
   into the nodes it fades and pushed only a mirror update. It now calls `ScenePublish::NoteFade`, so the next take carries the stores.
   This is a CS writer, so no SWF hook is needed for it.
2. **Kept walks (item 4): tried and dropped.** The seal kept each entry's parent walk (ordered node, fade node on the chain,
   ordinals) until a structural edit at its reference (`ScenePublish::NoteStructure` from `SceneTracker::NoteEdit`). Observe compared
   every kept walk with a fresh one: 0 stale in quick and cadence-drop-cells, but 237-325 in stall-walk and 316 in lane-tour2, where
   they made 315 sort keys wrong (an equipment edit under the fade node is not at the entry's reference). Every walk is made again at
   every seal, as lead C's; the seal is 160-240 us mean in observe runs (observe reads everything twice; no clean timing this round).
   The event-driven design below removes the walk instead.
3. **Lights read (item 2).** Light Limit Fix's capture takes position, radius, fade, diffuse, LOD dimmer and hidden from the newest
   step's record for lights the lane writes; the player's and projectiles' lights and lights with no record are read live
   (`ScenePublish::ReadLight`). An inverse-square light's radius is the one LLF computes (the record holds the engine's).
   `LinearLighting::LightColorToWorking` takes an optional published diffuse.
4. **The census of engine reads in copy group members** (the measure for item 1): `CopyGroup::Touch` counts reads inside members by
   site while the publication is on (the copy group line), and the scene family counts in-world attaches and detaches while an update's
   group ran, by thread.
5. **`free` plumbing (item 5), not run.** `CS_SIM_SNAPSHOT=free` no longer is fatal (it needs every family): native releases the
   engine (S7, S8, the render-unsafe bit, the frame counter, stages 5-9) at the copy group's seal, the capture's end; guest holds no
   stage 5; the update-end join does not wait (counted); no read window opens except U1's: CBPC's entry window while `cbp.dll` is
   loaded, and HDT-SMP's from the temp effects call (AE +0x8E6) to the capture while `hdtSMP64.dll` is loaded (`CS_SIM_PLUGIN_WINDOW=0`
   turns both off). Per main's new order, free waits for the event-driven work; it has not been run.

## Results

Observe (native-vulkan, /O2, families all). "Lane" = lane-pass rows differing from the job's step; lead C's numbers in brackets.

| Config | items lane: checked / no record / differ | roots lane differ | fields (lane) | notes |
|---|---|---|---|---|
| cadence-drop-cells (after the fix) | 5,401,450 / 72,569 / 1 [492] | 1 [1] | fade-bits 2 | before the fix (`s2-ob1`): 434 sort-key, all "no fade event" |
| stall-walk (after the fix) | 3,215,261 / 128,430 / 23 [229] | 3 [3] | sort-key 20, fade-bits 6 | one detached actor: `currentFade` 0, no reference above; see left 3 |
| lane-tour2 (fix, walks not kept) | 2,792,944 / 49,941 / 0 [218] | 0 [0] | 0 | 103 in-world attaches/detaches on other threads while a copy group ran |
| lod-view | 3,167,121 / 57,309 / 3 [4] | 3 [3] | fade-bits 6 | butterflies' LOD type bits |
| menu-scenes | 2,762,937 / 53,835 / 0 [0] | 0 | 0 | |

Main-only differences are the sealed step's lag (snapscene.md result 2), unchanged. Lights: 0-11 differences a run (radius and LOD
dimmer of flickering lights after the seal), lane-tour2 4,445 (main-only lag).

Read (`CS_SIM_SNAPSHOT=read`, all families): quick in native-vulkan, guest and native-d3d12, lane-combat and lane-tour2 in
native-vulkan passed; shots looked at (fight, dialogue). lane-tour2 read 38.4M other halves from records (195k live) and 497k lights
from records (549 with no record live; guest's capture does not use LLF's native path, 0).

The changed `.cpp` files compile on their own (ScenePublish, FrameValues, SceneTracker and FadeWriteBack with a unity unit's flags;
LightLimitFix, LinearLighting, Lane, Publication, CopyGroup, SwitchRegistry with their own commands). SE quick was not run (SE lab
not asked for); `free` was not run.

## Left

1. The event-driven scene family and the SWF moves (below): not started; main's new order.
2. The structure delta proper: written items and settling items have no record (1-3% of rows read live); the structure readers
   (frame-start captures, cut plans, light cull filter, ValidateSlice's `FindCategoryNodeLive`, LOD segments, scene captures) still
   read live in copy group members. The census line (copy group line, every few thousand updates) counts them by site; the runs
   here were too short to print it. lane-tour2 had 103 in-world attaches or detaches on other threads while a group ran: the race
   those reads have without the group's hold.
3. Remaining lane-pass differences: a detached actor whose 3D is reset to `currentFade` 0 (stall-walk's teleport; likely the
   cell attach's inline store, cell-lifecycle.md "+0x130 = 0", AE 19413 +0xCAC..+0xE5D, not in SWF's fade-reset table) and butterflies'
   LOD type bits (lod-view, 6). Each wants an SWF fade-reset table entry or a set-LOD-type caller check.
4. `free`: built, not run (main's order: after 1-3).

## The event-driven scene family (the next lead's design)

The row's other half is sun entry (listed root bound), fade node (its centre, LOD type `+0x153`, held bits from the property's flags
and `kIgnoreFade`) and forward sort (blended from the alpha property and material alpha; fading from `currentFade < 1`; the ordered or
fading node's bound centre and the geometry's ordinal). Split by what changes it:

| Input | Changes when | Event source today | Needed |
|---|---|---|---|
| root, fade and ordered node bounds | the node moves | A's actor job end, B's mover publishes (they publish geometries, not their ancestors) | the actor and object publishes also record the reference root's world bound; ordered and fade nodes inside a reference move with it (their bound from the same publish) |
| `currentFade`, door, LOD level | fade steps | SWF fade calls (OnVisible, fade update, LOD level, fade reset), S8, DCLF's write-back (now noted) | carry the values in the event (`NoteFade(node, values)`), not a re-read at the take |
| LOD type | `FUN_14147aa00`, Enable/Disable tasklets | SWF set-LOD-type | as above |
| property flags, alpha property, material alpha | flag writes, controllers | SWF flags (16), lead B's controller publishes | a per-property record |
| ordered node, fade node on chain, ordinals | structural edits | DCLF attach/detach events (SceneTracker) | computed from DCLF's scene mirror (it has parents and children) at the event, not from the engine |

The seal then merges records; nothing reads engine memory there. The A and B publishes are in WriterPublish's actor and object paths,
which lead snapmerge owns this round; the bound records need its merge first.

SWF moves (main's step 2): Animated cell object update's end (SE 38143 / AE 39100, now `Lane.cpp` `WriterJob` plus lead B's direct
detour) and the four material controllers (SE 101371 / AE 108364, 101405 / 108398, 101422 / 108415, 101439 / 108432) become SWF hook
families with an ABI minor bump and table checks for SE 1.5.97, AE 1.6.1170 and AE 1.7.104. Not started this round. No SWF hook is
needed for the fade-in writer (item 1 above).

## Runs

/O2 `build/Opt`, stage `snapscene2` (deleted at the end), `CS_TEST_BACKGROUND=1`. Other sessions' compiles saturated up to 14 of 16
CPUs in some runs (stall-walk, lane-tour2); no timing run was made.

| Config | Build | Label | Result |
|---|---|---|---|
| quick observe (warm-up) | kept walks | `s2-warm` | passed |
| cadence-drop-cells, stall-walk observe | kept walks | `s2-ob1-*` | passed; the fade-sort cases found with no event |
| the same | + the noting thread, rewalk slice | `s2-ob2-*` | passed; the next event 20 s later: not a hooked writer |
| cadence-drop-cells, stall-walk, lane-tour2 observe | + FadeWriteBack notes | `s2-ob3-*` | passed; lane cases 434 -> 1 and 439 -> 23; lane-tour2 315 sort keys from stale kept walks |
| quick (native-vulkan, guest, native-d3d12), lane-combat read | the same | `s2-rd1-*` | passed |
| lane-tour2, lod-view, menu-scenes observe; quick, lane-tour2 read | walks not kept, org_integration 0f102e992 merged | `s2-ob4-*`, `s2-rd2-*` | passed |

Crashes or hangs: none.

## Proposed decision-log line

(next). **snapscene2: the scene family's unhooked fade writer was DCLF's own write-back** ([snapscene2.md](snapscene2.md)). The
lane-pass fade-sort differences were `WriteFadeStores` (DCLF's GPU fade results stored at Main::Update's entry) with no fade event;
it now notes the scene family. LLF reads lane-written lights from the step's records; `free` exists behind the switch (seal-time
release, no read window but U1's plugin windows, no update-end join, no guest stage-5 hold), not yet run. Per the user's
2026-12-02 order the scene family becomes event-driven (no seal walk) and lead B's detours move into SWF; design in the notes.
Default stays `off`.
