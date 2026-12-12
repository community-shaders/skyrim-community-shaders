# async-detach: take DCLF's detach work off the detaching thread

**Steps 1 to 5 of section 9 are built; what is left of step 6 is not worth building (9.3).** A detach on the main thread
costs about 1 us for the index and one event for the scene pass, whatever the subtree's size.

Claims are marked **[code]** (read in this tree, or in the engine through Ghidra), **[run]** (measured, section 12) or
**[assumed]** (neither).

## 1. Summary

Sections 1 to 3 give the costs before step 1.

- **Before this work** DCLF spent 570 ms of main-thread time in detach handlers over a 31 s flight, and 79 ms in the worst
  update. It was 89% of the engine's "Cell detach" time [run].
- **Two more costs sit outside "Cell detach"** [run]:
  - The prune that finishes a detach holds the index locks on a worker. One prune stalled the main thread's seal for
    12.6 ms.
  - The main thread spends 1007 ms dropping DCLF's references on engine objects. Attaches pin far more of them than
    detaches do, and few of the drops are last references.
- **Attach is only half asynchronous.** The scene pass and the revisions are, and they already take a detach out of
  the picture. `ScenePublish`, which the sampling job reads, does its work on the editing thread for attach and detach
  alike.
- **The design.** A detach becomes a ticket, a mark on the root and one queued entry: about 1 us, whatever the
  subtree's size. A worker job takes the subtree out of the index later. It works from DCLF's own index and never from
  engine nodes. Tickets decide every race, as they already do in the scene mirror.
- **Why it can work.** The job needs no engine read, because the index already holds every answer the live
  walks find. Over 45 000 detaches and 245 000 geometries the stored data and the live walk never disagreed on what
  leaves or how chains are cut (section 8.1) [run].
- **Order of work.** Six steps, each landing alone. The first three need no tickets and keep the detach synchronous.

## 2. Inventory: what a detach costs today

SWF calls DCLF before the engine's detach, while the child still has its parent (`SWF_EVENT_CHILD_DETACHING`). The
handler runs inside the engine's call [code].

### 2.1 On the main thread, at the detach

Run `ad-timers`: 31 s of the flight from 240 s, 2347 updates, 18 of them with a cell detach. "In" and "out" mean in
and out of the world. Times are ms over the whole span [run].

| Part | 18 cell-detach updates, in | same, out | other updates, in | other, out | Total |
|---|---:|---:|---:|---:|---:|
| Detaches (count) | 685 | 6601 | 13259 | 4838 | 25383 |
| List marks, world test, portal note | 0.2 | 0.9 | 2.2 | 1.7 | 5.0 |
| `LeaveWorld`: live walk of the subtree | 45.7 | | 25.9 | | 71.6 |
| `LeaveWorld`: `g_left` entries | 35.2 | | 13.9 | | 49.1 |
| `LeaveWorld`: placements, records, user counts | 31.4 | | 8.9 | | 40.3 |
| `LeaveWorld`: bound nodes and structures | 30.2 | | 42.0 | | 72.2 |
| `Restructure`: live chain walks | 97.1 | 8.5 | 18.3 | 0.4 | 124.3 |
| `Restructure`: ordinals | 33.6 | 3.6 | 6.2 | 1.2 | 44.6 |
| `Restructure`: link | 65.4 | 10.9 | 31.7 | 2.9 | 110.9 |
| Event, with a second live walk for its keys | 10.3 | 4.7 | 15.2 | 4.3 | 34.5 |
| **Handler total** | **353.7** | **32.4** | **171.0** | **13.1** | **570.2** |

- "Cell detach" was 431.9 ms, so 386.1 ms (89%) was DCLF's.
- The worst update was 111.2 ms. Its cell detach was 95.7 ms, of which DCLF's handler took 79.1 ms for 15 detaches and
  71 316 objects.
- 29.6 ms of the total is waiting for an index lock, nearly all outside cell detaches.
- Other threads spent another 427 ms in the handler, mostly 307 000 out-of-world detaches by loaders at about 1 us
  each.

cpuperf's numbers for the whole flight (`cp-diag6`) have the same shape: 940.6 ms of handler in 153 cell-detach
updates against 1167.7 ms of "Cell detach". They were taken on another GPU (RTX 5080; these runs are on an RX 7800
XT). Only the handlers' CPU work is compared here, never frame times.

### 2.2 What "Cell detach" hides

| Cost | Thread | Measured |
|---|---|---|
| Prune of left records, every 8 installs | composer worker, holding `g_structureLock` and then `g_boundLock` for a walk of both whole maps | 107.6 ms in all, 12.3 ms at most |
| The seal waiting for that prune | main | one seal of 12.6 ms, in the update whose prune took 10.8 + 1.5 ms; mean seal 0.09 ms |
| Release drain (`Retire::DrainEngine`) | main | 1007 ms in all, 0.43 ms mean, 2.1 ms at p95 (its budget is 2 ms) |
| The 1-3 updates after a cell detach | main | seal, drain and handlers are all at their usual level: nothing large moves there |

The drain deserves its own line. Its largest entry kind is `Retired` (450 ms in the entries over the report's
threshold): slices of 64 references from applied events. Attaches pin every object they capture, and a held detach
pins its root. The report's lines name about 4600 last references, for under 10 ms [run]. The rest are plain
decrements, which need no main thread [code]. That attaches cause most of them follows from what each event pins, not
from a count. The probe times every release, so without it the drain is somewhat cheaper.

### 2.3 Who needs each result, and by when

| Result | Reader | Needed |
|---|---|---|
| List and portal marks | the primary cull, the portal judge | now; constant already |
| In-world test, ancestor keys | the event | at the hook, since the parent link goes; O(depth), at most 32 |
| The subtree's keys | `SceneMirror::Detach`, `UnmarkDetached`, `ApplyDetaches` | by the scene pass that applies the event |
| First-person subtree keys (`SubtreeEvents`) | `FrameGlobals`, main thread | its next drain |
| `g_left` entries | the sampling job: `OutOfWorld` instead of `Unknown` (a counted miss, fatal in strict runs) | before the object's records go |
| "No longer the world's" | writers that must stop taking placements | at once |
| Records, placements, bound nodes and structures out of the indexes | nobody; memory only | any time |
| Chains cut at the child | `GateFactsOf`, `OnChainOf`, `ChainFactsOf` | at once only for a root that stays drawn (5.1) |
| Ordinals of the geometries left behind | the forward sort | never: only their order is read (`StageForwardKey`, `Recorder.cpp`), and removing some keeps the order of the rest |
| Recomposed rows of the left objects | nobody | never: a left object's row keeps its last values |

## 3. How attach does it today

Two systems take an attach [code].

**The scene pass is asynchronous.**

1. The attaching thread captures the subtree (`SceneCapture::CaptureAttached`). It records every node, geometry,
   property and alpha, pins them, takes a sequence number, and pushes one event on a lock-free stack.
2. The scene pump, one pass at a time on a worker, drains the stack in push order, applies it to `SceneMirror` (DCLF's
   own copy of the graph) and updates the scene tables.
3. It publishes an immutable `ScenePublication` with a sequence number. The snapshot builder makes it a revision.
4. The render takes the newest complete one at its frame start (`HandOverAtFrameStart`). It never waits.

A detach goes through the same path, and `SceneMirror::Detach` already settles races by number: a record captured
after the detach's number stays (`CapturedAfter`). A plain detach is held until the same child is attached again or
the update's capture, so a move never shows as a removal.

**`ScenePublish` is synchronous.** It holds what the sampling job reads instead of the engine: records, structures
(chains, gates, owners, ordinals) and placements. At an attach, `SeedAttached` builds all of it on the attaching
thread with live walks, right after the capture. The reason: the mirror is applied
on the pump, so a seal could come before an edit it needs.

**Attach still costs the main thread more than detach does in total, but in small pieces** [run]:

| Over the same 31 s | Sum | p99 of an update | Worst update |
|---|---:|---:|---:|
| Attach on the main thread (23 204 in the world) | 866 ms | 2.3 ms | 10.8 ms |
| of which the capture | 383 ms | 1.0 ms | 3.4 ms |
| of which `SeedAttached` | 455 ms | 1.4 ms | 8.1 ms |
| Detach on the main thread | 570 ms | 1.8 ms | 79.1 ms |

The worst updates leave out the warp to the segment's start. Section 10 says whether the same design should take
attach.

## 4. The design

### 4.1 On the detaching thread

1. The list and portal marks, as now.
2. The in-world test and the ancestor keys, as now.
3. `ticket = NextSequence()`. The scene event takes a number of its own.
4. For an in-world detach, a **left mark**: `root -> ticket` in a small map under `g_leftLock`, plus an atomic count.
5. One entry `{root, ticket, kind}` on the composer lane's queue, and a wake.
6. The scene event, with the root, the ancestors and a number but no key lists. It is held and pinned as now.

Steps 3 to 5 cost 0.7 us on average, 0.6 ms at most [run]. No step depends on the subtree's size. What stays does so
because only the hook can see the parent link.

### 4.2 The leave job

It runs on the composer lane: one job at a time, on a worker, on the lane that already installs and prunes the same
maps. It runs outside the composer's drain-to-apply window, since the seal spins on that window (`g_inFlight`).

For each entry, oldest first, in slices of 64 objects, each under its own short lock:

1. **List the subtree from the index**: the structures under the root, then the bound nodes under it.
2. **Take out each object that no newer attach seeded.** Note that it left, drop the placement, let its records go and
   unlink it. A structure or bound node that a kept set still reads is cut at the root and goes on the **departed** list.
3. **Hand the references to the engine lane** (`EngineReleases::Push`), as before. They live exactly as long as they did.
4. **Clear the left mark** if it still carries this ticket.

**Older attaches do not hold a leave back.** An attach that started before the detach may still be publishing
(`SequenceFloor() <= ticket`). The leave runs at once all the same, and goes on a second queue to be done again when
those attaches have ended. So one stuck attach delays only that second look, never another leave.

The job writes no ordinals and no dirty keys: nobody reads either (2.3). **The prune** walks only the departed lists, in
the same slices.

### 4.3 The scene pass

At the event's place in the batch, the pass lists the subtree from its mirror (`SceneMirror::Below`) and erases it. No
engine read. Below a record that a newer capture took, or whose own record names another parent, nothing is listed.

A detach outside the world sends no event: a node above it left first, and that detach takes its records too. One case
needs more. A part can be taken out of a subtree outside the world, and the subtree come back without it before the
first detach is applied. Then no detach names the part. The mirror notes every child that a newer capture no longer
lists, and takes it out if it is still there once all older detaches have been applied.

### 4.4 Tickets

Every record, structure, bound node and placement stores the number of the attach that last seeded it. One rule
settles every race: **a leave removes only what was seeded before its ticket.**

The test and the change must share one critical section in that object's shard. Otherwise a re-attach could land
between them and the job would take a live object out. So:

- The seed tests for a newer leave mark on the object or above it, and does nothing if there is one.
- `Leave(key, ticket)` tests and leaves under one shard lock.
- `Seed(key, ticket, values)` returns what the record held if it was still the world's. The attach then moves the
  property and alpha user counts from the old values to the new ones.
- `DropUnkept` tests the user count again under its lock.

## 5. Lifetime

- **The job holds keys and works from DCLF's maps.** It must not walk the engine's graph: after
  `TESObjectCELL::Detach` (AE 19130) takes the cell's node off the object root, it goes on to detach the cell's
  references in the same call [code].
- **Holding the root is not enough for a live walk.** A reference keeps memory alive, not its children list.
- **No new holds.** `g_structures` already holds its geometries and `g_boundNodes` its nodes. They keep them until the
  job runs, so those addresses cannot be reused before that. A geometry holds its current properties.
- **Release.** The handler pushes these references to the main thread's engine lane, whose drain gives them to a worker.
  The job does the same, so engine destructors still run on the game thread with its budget.
- **Deferred cell frees** are not touched: they concern the cell's own block, which DCLF does not read.
- **Cell 3D usually outlives the job anyway.** A detached cell keeps its node in `loadedData` until the cell buffer
  purges it [code].

### 5.1 Roots that stay drawn after a detach

A portal graph's always-render list keeps a child in the world without a parent. `LeaveWorld` is skipped for it, but
its chain must lose the old room's gates at once or the portal judge may cull it. It gets a left mark of kind **cut**:
readers of gates stop a chain at a cut mark newer than the structure, and the job then cuts the stored chain. Edits of
that list cost 0.1 ms in the runs [run].

## 6. Ordering and races

"Revision" below is the publication the render adopted. It decides what is drawn. The index only supplies values.

| Case | What happens | What a render sees |
|---|---|---|
| **Re-attach before the job runs** | The attach seeds with a newer ticket and clears the mark. The job finds nothing older and does nothing. The scene events are joined as a move. | The object throughout, with the attach's values |
| **Re-attach without some of its parts** | The parts removed outside the world keep their old ticket, and the job takes only them. | The parts go with the publication that applies the move |
| **Address reuse** | Objects the index holds cannot be reused before the job. The mirror's keys are not held: there a new object's capture has a newer number and stays, as today. | The new object, from its own capture |
| **Edits inside a left subtree** | Ignored by the index: a left object stays as it left until an in-world attach seeds it again. The mirror drops the parts that moved as 4.3 describes. | Nothing: the subtree is no longer published |
| **Detach during an attach** | The attach's writers see the newer mark and skip. What it had published before is taken out when the leave is done again after it (4.2). Before, such an attach could link a structure after the detach, and it stayed the world's for good. | The detach wins, by number |
| **Attach under a root that has just left** | The attaching thread finds the mark above its parent and treats the child as outside the world. | Nothing |
| **Whole cell or worldspace** | One mark and one entry per root. About 100 000 objects at 1-2 us is 0.1-0.2 s of one worker, in slices. | The next publication without the cell |
| **Loads** | The composer lane does not depend on the load state [assumed]. Detaches are not held then, as today. The old world's references go some ms later than today. | The loading screen |
| **Menus** | The lane does not depend on the update running. | The paused frame |
| **Simulation lane beside the pass** | Detaches come from either thread. Tickets are global and atomic, and the queue is lock-free. | No change |
| **A frame sealed between the detach and the job** | The sealed table still has the object's row with its last values. Today it has the same row, recomposed from the cut chain. | The last revision, until the publication that applied the detach |
| **Writers after the detach** | An update of the detached subtree could move a row that is still drawn. `PublishPlacementsUnder` and `PublishBounds` skip a structure under a left mark. With no marks set this is one atomic read. | The last in-world place |

`OutOfWorld` must never become `Unknown`: an unknown object is fatal under `CS_DCLF_MIRROR_STRICT=1`. The switch's
description says cs-test sets it, but no lab config does, so the test runs must pass it (8.3). Before the job an
object is `Known` with its last values. Its `g_left` entry is written before its records go, so there is no gap.
`Known` gives the same row as `OutOfWorld`, which keeps the last values [code].

### 6.1 What broke earlier versions of this design

- **Job on the scene pass.** Its index work would delay the publication that stops the object being drawn. Moved to
  the composer lane.
- **One ticket test per object.** The records, the structure and the placement live under different locks, so a
  re-attach could land between two of them. Hence 4.4.
- **`WatchNode` returns early** for a node that is already the world's. With a late job a re-attached node would keep
  its old keys and values. The seed must compare tickets, not the `world` flag.
- **`GateFactsOf` on a node** takes the first geometry listed under it. A left geometry beside re-seeded ones would
  give the old room. It must prefer the newest ticket.
- **Dense renumbering of ordinals.** 6.5% of the ordinals differed from a dense count (15 190 of 233 440), because the
  engine counts geometries DCLF does not track. The order never differed [run]. So leave them, and compare only their
  order.

## 7. Visibility and back-pressure

**Visibility does not change.** A detached object stops being drawn by this chain: held detach, the update's capture,
the scene pass, publication, adoption. None of it waits for the index job. The pass should take no longer, since it
already looks up every one of these keys in the mirror [assumed].

**Back-pressure.**

- On average the job has little to do: 420 to 470 ms of one worker over a whole run with the flight (about 32 000
  detaches).
- The queue held 634 entries at most.
- The main thread never waits for the queue, and correctness does not depend on its length.
- A late job costs memory and a longer mark list. Both are bounded by what has left the world, and the engine's cell
  buffer holds most of that anyway.
- The job gives the lane back after about 1 ms, so composing continues. Above a set queue length it runs without that
  pause.
- The "leaves" line of the statistics gives the queue's length, the oldest entry's age and the longest lock. The longest
  a slice held an index lock was 0.5 to 0.7 ms. The longest prune slice of the version before was 1.7 ms in the same
  series, so the main thread has no longer wait than it had.

## 8. Checks

### 8.1 What was already checked

The temporary build compared, at every detach, the live walk with DCLF's own data. Runs: `ad-parity` (flight) and
`ad-parity-tour` (save and load, journal, Dragonsreach and back to Whiterun, AI on) [run].

| Check | Compared | Result |
|---|---:|---|
| The mirror lists every object the live walk names | 663 513 objects, 44 974 detaches | 0 missing, 3777 more |
| `g_under[root]` lists every geometry with a structure | 245 452 geometries | 0 missing, 0 more |
| The stored chain cut at the root equals the new walk: nodes, gates, fade nodes, owners | 196 220 structures | 0 different |
| Ordinals keep their order | 233 440 ordinals | 0 out of order |

Two observations needed an explanation. Both were traced object by object [run]:

- **40 582 geometries in the live walk (17%) had no structure.** Every one had left the world in an earlier detach: the
  same child is reported again when its subtree is taken apart outside the world. About two thirds of all detaches are
  such repeats. The job has nothing to clean for them.
- **The mirror's extra objects have two causes.** In one flight segment there were 3509.
  - 237 were lights and cameras. The live walk names only geometries and nodes, so their mirror records leak. Listing
    from the mirror ends the leak.
  - 3272 were shapes, all out of the world. 3245 had a detach of their own, numbered before the root's but applied
    after it, because a held detach can be overtaken. The other 27 were not traced.

So the mirror can still list a child whose own detach is on its way. Step 5 must accept both orders (section 9.2).

### 8.2 The index check

`dclf.detach_check` keeps a second index in the process (`SceneIndex.h`). Both get the same edits, one at a time. The
first is fed by the handlers in use, the second by handlers that walk the live graph at every detach. A number asks for
a comparison after that many in-world detaches, and the test command `dclf:index-check` asks for one at once. The
comparison covers:

- structures (chain, gates, owners, fade nodes, world and kept marks);
- the maps from nodes and keys to objects, and the bound nodes;
- records with their world marks and user counts, and the placements' and left objects' keys;
- ordinals, by order only.

Each index is also compared with one rebuilt from its structures alone. That confirmed that `RelinkStructure`, which
changes only the links that differ, gives the same result as unlinking and linking again.

**One difference is expected.** The engine can clear a node's reference after its subtree left the world. A live walk
at a later, repeated detach then finds no owner, while the index keeps the one the object left with. The check counts
such structures (fewer than 80 at once in the flight) and does not call them different. Writers publish only for objects
in the world, so nothing reads the difference.

The second index still takes each subtree out at once, from a live walk. Before each comparison the first finishes its
waiting leaves. Two differences are expected and only counted: the one above, and an object whose reference the engine
cleared while it was still in the world.

### 8.3 Tests

- Unit tests of that class (`tests/DrawcallLimitFixCPU`): random attach, detach, move, reuse and late-job orders,
  compared with a plain model.
- Lab: `native-vulkan+cpuperf-fly-plain` with `--set fly.from_s=240 --set fly.for_s=31` (the worst cells) and
  `+lane-tour`, with the check on and `dclf.mirror_strict=true`; then the flight with both off, for timing.
- Once per step that changes threading: `native-d3d12`, `guest`, `lane-combat`, and `CS_SIM_LANE=lockstep`.
- `dclf.leave_probe=<ms>` delays the leaves and slows attaches on other threads, to widen every window in section 6.

## 9. Migration

Savings are main-thread time over the 31 s span. "Expected" is the estimate from the table in 2.1.

| Step | Change | Expected | Measured |
|---|---|---:|---:|
| 1 | Index class and check switch | none | none |
| 2 | Cut stored chains instead of walking, leave ordinals alone, no dirty keys for left objects | 170 ms; worst update -28 ms | about 175 ms; worst detach time in an update -28 to -43 ms |
| 3 | Prune from a departed list in slices; release on a worker unless last | the seal stalls; most of the drain | the drain from 1081 to 487 ms (p95 from 2.2 to 0.6 ms); the longest seal 2.0 ms |
| 4 | Tickets in every record; left marks; the leave job | about 345 ms; worst update -48 ms | "Cell detach" from 223 and 278 ms to 91 and 75 ms; its worst from 49 and 71 to 21 and 16 ms |
| 5 | Scene events carry the root only; the pass lists from the mirror | about 35 ms; worst update -2.7 ms | "Cell detach" to 72, 59 and 66 ms; its worst 13 ms |
| 6 | First-person subtree by root; skip `Restructure` for an in-world attach, which `SeedAttached` repeats | about 10 ms | the second half came with step 4; the first is left out (9.3) |

What is left of "Cell detach", 13 ms at worst and 59 to 72 ms in all, is about what the engine's own part was in 2.1
(46 ms). The worst *update* of a flight did not fall with it. It was 63 and 90 ms before, 56 and 44 ms after step 4, and
67 and 66 ms after step 5. Those last two were waits for terrain jobs, in updates with no cell detach.

### 9.1 Steps 2 and 3 as built

**The cut.** A detach finds the structures under the child in the index and ends their chains at it. Two rules came out
of the tests:

- A geometry detached by itself keeps its own reference.
- A bound node stays while any structure still sorts under it. Otherwise a prune takes a node that a cut structure needs.

**The prune.** Each map keeps the keys of its entries that are out of the world. Every eighth installed kept set asks
for a prune. A composer pass does it after it has left the window the seal waits for (`g_inFlight`), 64 keys at a
time, and gives the lane back after about 1 ms. A slice held an index lock for 0.06 ms on average and 0.28 ms at most.
That is the most the main thread can wait for one.

Before, 2 of 7 flights had a seal of 14 to 16 ms, when a seal met a prune. The 3 flights after it had none above
2.0 ms. The stall was too rare for three runs to prove it gone; the short lock holds are the stronger evidence.

The prune needs no frame and no later kept set to make progress. If DCLF stops handing over kept sets, a detach erases
at once everything no set has watched, so what can stay is limited to what the last sets named. The lane itself stops
only with the process.

**The release.** A worker must not decrement as soon as a batch retires: a reader that checked `Alive` may still be
reading, and only the point where the main thread drains the lane is known to come after the update's copy group. So:

1. The main thread's drain stays where it was, after the update's frame jobs and once the GPU is done. It moves
   `releasedThrough` there, in order, before anything of the batch is let go.
2. The drain hands plain references to one worker task. Applied events hold no reference by then, and their memory goes
   the same way.
3. The worker drops a reference with a compare-and-swap that fails when the count is 1. The test and the decrement are
   one operation, so the last reference is never dropped there, even when the engine drops another at that moment. If
   the engine's drop comes second, the engine frees the object on its own thread, as it always could.
4. A last reference goes back to the lane, and a later drain on the main thread runs the destructor.

In a tour with a load and two cell changes the worker dropped 1.18 million references and handed back 8988. If the
executor refuses the task, the main thread does the work itself.

**What is left of the drain** is mostly not references. In a diagnostic flight (390 ms in all), frame snapshots and
installed frames took 142 ms, and last references with the engine's destructors 79 ms. Handing over to the worker took
36 ms. The rest is the queue walk and the probe's own timing.

### 9.2 Steps 4 and 5 as built

- **Repeats.** A subtree that left is later taken apart outside the world. Those detaches are 92% of all calls (363 000
  of 395 000 in a run, loaders' included). The in-world test tells them, one look-up confirms that the index does not
  hold the child in the world, and nothing is queued.
- **Owners are not read again.** A left object keeps the reference it had in the world.
- **Writers** skip an object whose leave is waiting: 70 to 110 writes in a flight, 74 163 in a tour with the leaves
  delayed by 3 s.
- **An attach no longer walks the chains twice.** The index keeps what left as it left, and the attach seeds it again
  whole, so the separate `Restructure` is gone.
- **Two wakes, not one.** The seal clears the lane's "something waits" flag. Leaves and the prune have flags of their
  own, or a leave queued during a seal would wait for the next edit.
- **A detach's event is numbered last in the hook.** Another thread can still capture the subtree until the hook returns,
  and such a capture must not count as newer.
- **Lights and cameras** now leave the mirror with their subtree, since it lists every record and not only geometries
  and nodes.

### 9.3 What was left out

Naming the first-person subtree's keys by its root would need the parent links in `FrameGlobals`' copy of that subtree.
The walk runs only for detaches under the first-person root, so the gain would be small [assumed].

## 10. Should attach follow?

**Partly, as a second project.**

- **The capture has to stay** on the attaching thread: it is the engine read.
- **`SeedAttached` could move** (455 ms, 8 ms at worst). It needs more than this design:
  - The capture must also record shading inputs, gate modes and multibound shapes.
  - The placement must still be taken in the hook. A writer's publish between the attach and its job must not be lost.
  - The seed job must finish before the publication that first names the geometry, or a row's first sample is
    `Unknown`. This applies to attach only: a late leave never leaves a
    reader without a record.
- The tickets, the index class and the check from this design are what it would build on.

## 11. Alternatives and risks

| Alternative | Why not |
|---|---|
| Only mark the root as left | Keeps `LeaveWorld`'s 233 ms and the prune. It is this design without the job. |
| Pin the subtree and walk it live on a worker | The engine edits the same subtree in the same call (AE 19130). |
| Build the leave from the scene pass's lists | Ties the index to the mirror and delays the publication. The index can list itself. |
| A generation per attached root, so a leave flips one word | Detaches also hit nodes inside an attached subtree, which would have to split it. |
| Spread the engine's own cell detaches over updates | Engine order changes; out of scope. |

Risks:

- **A missed edit.** If SWF ever misses a child edit, the index and the live graph differ. Before step 2 a live walk hid
  that at the next detach; the job would not. No case appeared in 45 000 detaches. The check stays available as a
  switch.
- **Lock time on the main thread.** The job takes the index locks more often, for less time (section 7).
- **The composer lane.** Leaves need it. It stops only with the process: a refused task is fatal. In a tour with
  every leave held back 3 s, 9111 waited at once, and the run passed with no lookup missing.
- **Ticket memory**: 8 bytes in each record.
- **SE was not run.** The design needs no new engine address.

## 12. Evidence

The builds had temporary timers and checks that are not in the repository. RX 7800 XT, 1080p, native Vulkan. Other
runs shared the machine, so the sums matter more than single maxima.

| Run | What |
|---|---|
| `1211-185632-asyncdetach-native-vulkan-cpuperf-fly-plain-ad-timers` | the timings in sections 2 and 3 |
| `1211-190026-asyncdetach-native-vulkan-cpuperf-fly-plain-ad-parity` | the checks in 8.1, flight |
| `1211-190756-asyncdetach-native-vulkan-lane-tour-ad-parity-tour` | the checks in 8.1, loads and cell changes |
| `1211-165711-cpuperf-fix-native-vulkan-cpuperf-fly-plain-cp-diag6` | cpuperf's whole flight (RTX 5080) |
| `1211-205216-…-db-s1-hist` | the two observations in 8.1 |
| `1211-204056-…-db-s1-check`, `1211-204330-…-db-s1-tour` | the index check after step 1, flight and tour |
| `1211-212127-…-db-s2-check`, `1211-212246-…-db-s2-tour` | the index check after step 2, flight and tour |
| `1211-214733-…-db-s3-check`, `1211-214849-…-db-s3-tour` | the index check after step 3, flight and tour |
| `1211-215040-…-db-s3-d3d12`, `1211-215214-…-db-s3-guest` | the same tour on native D3D12 and as a guest |
| `1211-215350-…-db-s3-combat`, `1211-215449-…-db-s3-lockstep`, `1211-215620-…-db-s3-toggles` | the same check in combat, with the lane in lockstep, and over cull and pipeline switches |
| `1211-213341-…-db-t2-s2a`, `1211-213710-…-db-t2-s2b` against `1211-213555-…-db-t2-b1`, `1211-213822-…-db-t2-b2` | timings of step 2 |
| `1211-220757-…-db-t3-s3a`, `1211-221037-…-db-t3-s3b` against `1211-220643-…-db-t3-b1`, `1211-220921-…-db-t3-b2` | timings of step 3 |
| `1211-221358-…-db-t3-d` | lock holds of the slices, and what is left of the drain |
| `1211-…-dj4-*` | the index check after step 4: flight, tour, native D3D12, guest, combat, lockstep, and with the leaves delayed |
| `1211-…-f5-*` | the same after step 5 |
| `1211-…-dj5-par2`, `1211-…-dj5-fly-par2` against `1211-…-base-par2`, `1211-…-base-fly-par2` | the mirror against the live scene: the tour ends with 28 023 records against 28 024 |
| `1211-…-t-4a`, `-t-4b`, `-t-5a`, `-t-5b`, `-f5-time` against `1211-…-t-b1`, `-t-b2` | timings of steps 4 and 5 |

Engine: `TESObjectCELL::Detach` (AE 19130) calls AE 18978 for the cell's node, detaches it from the object root, then
runs `TESObjectCELL::DetachReference` for each reference; AE 19056 releases the cell's 3D at the purge. SE was not
read.
