# snapevent4: the structure delta (phase 3)

Lead `snapevent4`, branch `fix/snap-structure2` (org_integration 536d14140, merged up to 80685d174 where `free` and async Havok became the
defaults). Continues [snapevent3.md](snapevent3.md) section 2 ("the full structure delta"). No SceneWriterFramework change: the hooks used
are DCLF's attach and detach events and the families SWF already has (pin stays 6b9859f).

## 1. First samples: records seeded at the attach

Under `free` (and `observe`, which checks them) every in-world attach seeds the scene family's records on the attaching thread, right after
the engine's attach (`ScenePublish::NoteStructure` -> `SeedAttached`):

- each geometry under the attached subtree: its geometry record (shader, alpha and layer property), the property and alpha records, the
  property's fade node, its listed root (`ListedRootOf`, which mirrors `Coordinator::MirrorSunEntry`: a non-actor reference's topmost node,
  or the nearest BSMultiBoundNode), and its structure (chain, ordered node, fade nodes and ordinals);
- the records are marked as the world's, so a prune keeps them while nothing kept reads them; from then on the writers' events keep them
  exactly as they keep a kept set's records;
- an in-world detach (`LeaveWorld`, before the engine's detach) clears the mark; records no kept set ever watched go at once with their
  engine references (structures and bound nodes hold one), the rest at a later prune;
- `g_under` (node -> geometries on its chain) is now a set per node: a cell's nodes are on thousands of chains once the world is seeded.

Readers:

- **The kept set.** Under `free` the sampling job no longer leaves a new set to the seal: `AdoptSeeded` checks that every new entry has its
  records and stamps them with the set, with no engine read. Only a set with an entry they miss is seeded at the seal as before.
- **Rows the step has no entry for yet** (a mover's first samples, before its set's first table) are composed from the records at the
  sample (`ScenePublish::ComposeNow`, the newest values, not the step's). FrameValues' item and root-dependent paths both use it.
- **Lights queued after the seal** (Light Limit Fix, main thread) take the tracked light's record instead of the engine.

Observe checks the seeded records against live reads for every row the step has no entry for: quick native-vulkan 39,975 checked, 13
differ (a cooking spit's sun entry, 0.01 units: its listed root's bound one world update behind), 0 missing.

## 2. Structure walks at the sync point

`CopyGroup::SubmitStructure`: under `free` a job that walks the scene structure waits for the lane's next sync point and runs there on the
main thread (`RunAtSyncPoint`, from `Lane::SyncPoint` before the seal), where no lane writer runs. A job that waits 100 ms with no sync
point (a paused game, a loading screen) runs as a copy group member, as before. Without `free` it is `Submit`.

Users: the frame-start job (category pins, fade node answers), the cut plans, the material requests (item 3) and the mirror capture
requests (item 4). Under `free` the update-rate frames outnumber lane steps about 9 to 1 in crowd-anim (decoupled at 60 Hz); a first
version that fell back after one update without a sync point sent 16,918 jobs to members, the 100 ms rule 14-18 (all in the load).

## 3. Material requests and attach captures

- **Requests** (`FrameView::ServeMaterialRequests`): under `free` the drain (`DrainMaterialRequests`) runs at the sync point, where the
  lane's controllers do not write materials. The property's reference goes to the engine lane (a fallback drain runs on a worker).
- **Attach captures** (`SceneCapture::CaptureLeaf`'s `TakeMaterial` + `PushHeldCapture`): already on the editing thread at the edit for
  DCLF's attach events (`SceneTracker::PushAttached`). Its two other callers, the mirror requests and the category roots, are the game
  half's (item 4).

## 4. The game half's walks: what is left

- Mirror requests (`CaptureMirrorRequests`): moved to the sync point under `free`.
- Category capture (`CaptureCategories`: the signature reads every frame, `GatherCategoryNodes`, `PushCategoryRoots`' attach captures) and
  `Coordinator::FindCategoryNodeLive` still read on the main thread at the frame start, beside tail threads' structural edits. The capture
  owns the frame-start job it plans, so moving it means splitting the signature check (cheap, could stay) from the gather and the root
  captures (sync point). Not done: it is a reshaping of FrameRequests' job ownership, and the race is the same one `off` has.
- The ~30-250 live other halves left in crowd-anim are geometries with no seeded record (captured by the mirror requests or the category
  roots, not by an attach event, or attached before their parent entered the world); they are read live and counted.

## Results (native-vulkan, /O2 `build\Opt`, `CS_TEST_BACKGROUND=1`)

### Live reads by kind (crowd-anim, `free`)

| | snapevent3 (`ca-free-w`) | now (`t-free`) |
|---|---|---|
| other halves live | 3,944 (movers 3,346, written 598) | 32 (movers 32) of 57.3M |
| composed at the sample from seeded records | - | 3,752 |
| kept sets from seeded records / seeded at the seal | 0 / 27 | 55 / 0 |
| lights with no record read live | 490 | 0 (490 from the tracked records) |

quick `free`: 30 live of 313k (read: 621).

### Copy group members' engine reads (`free`, crowd-anim)

In the world: none in any window (`FrameRequests::FrameStartJob`, `PrimaryCull::CutPlans` were 60-100 and 3 per window). The whole run's
census, all in the loading window's first line: FrameStartJob 5, CutPlans 5, MaterialPort::Capture 76-79 (the 14-18 jobs that fell back
during the load). Under `read` (members hold the writers) FrameStartJob 3,414 and CutPlans 61, as before.

### Main-thread cost (crowd-anim `free`)

| | |
|---|---|
| seal | 23.4 us mean (snapevent2's `free`: 17-20 us), 511 us max; it no longer seeds sets (0 vs 27 a run at 283 us) |
| sync point jobs | 7,217 jobs at 4,528 sync points: 2.7 us a sync point mean, 1.7-2.3 us in world windows; max 3.9 ms (the load's first window) |
| attach seeding | 10,194 attaches, 28,572 geometries, 9.9 us mean (1.2 ms max) on the attaching threads |
| kept set handover (sampling job, worker) | 398 us mean (snapevent3: 289 us) |

### Rates (crowd-anim n0/n40/n80, one sample each, back to back under the lab hold)

The machine was not quiet: other processes used up to 7-8 CPUs in most of these runs (`cpu_load.others_max_cpus`), so the differences are
within noise. `t-off2` and `t-free2` were a second pair right after.

| Run | n0 | n40 | n80 | others' CPUs |
|---|---|---|---|---|
| off (`t-off`) | 676 | 503 | 402 | 4.3 |
| read (`t-read`) | 539 | 403 | 317 | 7.8 |
| free (`t-free`) | 551 | 414 | 383 | 8.2 |
| free + `cs.havok_split=async` (`t-freeasync`) | 604 | 512 | 425 | 7.4 |
| free (`t-free2`) | 632 | 467 | 350 | 7.4 |
| off (`t-off2`) | 592 | 454 | 347 | 7.1 |
| free, before the 100 ms rule (`ca-free2`) | 644 | 496 | 421 | 3.8 |

## Checks

All passed (stage `snapevent4`, after the merge of 80685d174): observe quick in native-vulkan, guest and native-d3d12 (seed checks
39,975/0 missing/13 differ, 30,136/0/0, 77,185/0/0); read quick in the three graph modes; read lane-combat, lane-tour2, stall-walk and lod-view
(the last four beside other sessions' builds); free quick in native-vulkan, guest, native-d3d12 and d3d11; free lane-combat with and without
the plugin windows (`lc-fr`, `lc-fr-np`); free crowd-anim with them (`t-free`, `t-free2`, `t-freeasync`) and without (`ca-fr-np`: 547/419/366,
160 live, CPUs saturated by builds). lane-combat `free` reads 638 other halves live of 6.0M, 599 of them written items with no seeded record
(not chased: projectiles or dropped items whose listed root `ListedRootOf` does not find). Shots looked at: lane-combat fight, quick start.
The changed `.cpp` files compile in the unity build (`build\Opt`); there is no non-unity tree in this worktree, so they were not compiled
alone. No crash or hang.

## Decisions (to confirm)

- **Under `free` the scene family watches the whole world**: records and structures for every in-world geometry, seeded at the attach and
  let go at the detach, so a kept set and a first sample need no engine read. Cost: about 10 us an attach on the attaching thread and the
  records' memory (about 30k geometries in crowd-anim).
- **Structure walks run at the lane's sync point under `free`**, falling back to copy group members after 100 ms with no sync point.
- **A row the step has no entry for is composed from the newest records** (not a step's values) at its sample.

## Proposed decision-log line

(next). **snapevent4: the structure delta** ([snapevent4.md](snapevent4.md)). Under `free` every in-world attach seeds the scene family's
records and structure on the attaching thread (about 10 us an attach) and the detach lets them go; new kept sets take them with no engine
read, and a row the step has no entry for yet is composed from them at its sample. crowd-anim's live other halves 3,944 -> 32; lights after
the seal come from the tracked records. The frame-start job, cut plans, material requests and mirror requests run at the lane's sync point
(`CopyGroup::SubmitStructure`, 2-3 us a sync point; members after 100 ms without one): no engine read inside a copy group member in the world.
Left: the category capture and `FindCategoryNodeLive` on the main thread at the frame start.
