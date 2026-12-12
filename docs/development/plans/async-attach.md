# Attach work off the main thread: capture while the engine loads

When the engine attaches a subtree to the world, DCLF copies it and indexes it inside the attach hook, mostly on the main thread. Most
of these subtrees were finished long before, on a loader thread. This plan takes the copy there, and leaves at the attach only what
depends on the place the subtree is attached to.

Figures are for 31 s of fast flight on native Vulkan unless another source is named. Savings are estimates until a step is measured.

## 1. Baseline and goal

| Attach hooks, main thread | Total |
|---|---:|
| Capture for the scene mirror | 383 ms |
| Seed of the scene index (`SeedAttached`) | 455 ms |
| Event, light keys and other | 28 ms |
| **All** | **866 ms** |
| **Worst update** | **10.8 ms** |

Where the hook's time goes, by what is attached:

| Source | Share | Finished earlier? |
|---|---:|---|
| References built by a loader thread | 83.7% | Yes: median 382 ms before the attach, p5 16 ms |
| The same root attached again (into a room, multibound or portal graph) | 7.9% | Nothing is built |
| A cell's own 3D, with the references put in it before the cell is attached | 7.1% | Yes, by the same loader threads |
| Decals, parts of a skeleton, the rest | 1.3% | No |

LOD trees, terrain and water attach on job threads and are not in these shares.

**Goal:** 250 to 300 ms in all. The worst updates are grid changes that attach whole cells, which this plan makes cheaper but
doesn't prepare. Section 8 has what comes after.

**Not in scope:** worker jobs that outlive the hook, roots that are attached but not yet tracked, and the time from publication to first
draw.

## 2. What the engine does

AE 1.6.1170, read in the decompiled code unless marked.

1.  **Build.** `QueuedReference::RunLoad3D` (id 13019) runs on a loader thread. It calls `TESObjectREFR::Load3D(true)`, which clones the
    model, swaps textures, sets flags, fades, the local transform, collision and user data, and returns a parentless subtree. The
    task stores it at `+0x2C8`. **Until that store only the loading thread can reach the subtree**, except for what clones of one model
    share: properties, materials and geometry buffers.
2.  **Wait.** The task sits in the finished list: 382 ms at the median, 4.4 s at p95 (measured).
3.  **Finish.** The completion pump stores the 3D on the reference, sends the object-loaded event, which other plugins listen to, and
    attaches the root (`TESObjectCELL::AttachReference3D`, id 19413). In an interior a second attach in the same call moves it into its
    room.
4.  **World update.** About 40 us after the attach the engine updates the root's transforms.

A cancelled task drops its 3D without an attach (id 13022).

**What changes between 1 and 3** (measured, 29 912 roots in a flight and a tour of loads and interiors): in 29 699 roots no record below
the root differed without a hook naming it. The other 213 are actors, each with a child attach that DCLF receives. The root's own
record does change, some of it unseen (fade type, hidden, current fade).

This covers streaming and loads. It doesn't cover combat, equipment changes, first-person swaps, effects or SE, and it compared records,
not material bytes, bounds or shading inputs.

## 3. The prepared capture

### 3.1 Taking it

SceneWriterFramework's 3D loaded event reports the subtree at the store after `Load3D` (AE id 13019 + 0xD5, SE id 12876 + 0xD1), on the
loader thread, before the task holds it. DCLF then:

1.  walks the subtree once for its keys, and copies each key's write counter (3.2): every node, geometry, skin, property and alpha below
    the root, and each material when it is referenced;
2.  reads the records the attach hook reads, with pins and material references, and without ancestors;
3.  puts the entry in the table. So an entry is always complete.

**Counters are copied before anything is read.** Copies of a model share properties and materials, so another thread may write one during
the capture. That write moves a counter that was already copied.

A subtree that is a single geometry isn't captured: the attach itself writes it. A texture that still has no view is watched, as it is at an
attach.

Other sources can use the same call later. Nothing in the table depends on where an entry came from.

### 3.2 Marking a write

A write hook adds one to a counter chosen by the address of the object it names: 2^20 counters, 4 MB. The hook takes no lock and looks nothing
up, whether the table is full or empty. Registered keys, the alternative, need a locked look-up at every write: 13 to 43 ns against
8 to 20.

-   The hook marks **after** the engine's store and **before** it takes its sequence number.
-   Two objects can share a counter. That costs a capture, not a wrong one.
-   A write to the root itself doesn't matter. The attach reads the root again.
-   Marks are made with the switch off too, so it can be turned on at any time.
-   A detach marks before the engine's store, since the framework has no event after it. That is enough: during the capture only the loader
    reaches the subtree, and a later detach marks after the counters were copied.

### 3.3 Taking it over at the attach

1.  Take the attach's number, as today.
2.  Take the root's entry from the table and compare its counters.
3.  **A node, geometry or skin moved:** capture as today.
4.  Read the root's own record again. If its list of children differs, capture as today.
5.  **Only properties, alphas or materials moved:** read those records again, and use the rest. Other copies' loads rewrite shared properties and
    materials, mostly with the bytes they had, so without this step some 30% of the captures would be lost.
6.  Give the records, the pins and the attach's number to the event. Push the material captures now, numbered as the attach, so that none is
    let go before the event that names it.

**When a property names another material than at the load**, the hook of that write marked the property. The attach reads the property again, takes
a reference on the material it names now, and captures that one. The load's capture of the old material is pushed only if another property that
didn't move still names it. A material that moved has all its properties read again, since their records copy some of its fields.

**The order of number and test closes the race.** A write numbered below the attach moved its counter before the test. A write numbered above
it is replayed over the capture by the mirror, as today. A record is read again only after the number is taken, so the same holds for it.

Correctness never depends on the table: an entry that is missing or refused costs a capture and nothing else.

### 3.4 Letting it go

-   The entry pins its root, so no address in it can be reused.
-   An entry that isn't attached is released after 30 s, through the engine lane, where engine destructors already run. There is no hook at the
    task's drop.
-   The table holds at most 12,000 entries and 96 MB. Over either, the oldest go first.
-   Loading a save or starting a new game empties it.
-   The table has a mutex that loaders and attaches take for one map operation. No write hook takes it, and releases happen outside it.

## 4. A cheaper capture

These help every attach, prepared or not.

-   **No ancestor records.** An attach changes one thing above the root: a child slot of its parent. The event carries the parent, the slot
    and the child as an ordinary update of the parent's record, with its own number. The mirror's update log orders it: applied in push
    order, and replayed over a full capture of the parent that is numbered before it.
    -   Check the slot against the parent's child array when it is read. Keep the parent the hook was given for parentless roots.
    -   Keep the ancestor keys that invalidate the sun table, and the pin of a fade node that a property names.
    -   A child the edit displaces goes to the orphan handling, as one dropped by a full record does.
    -   A parent the mirror doesn't hold is fatal in strict runs. In play it asks for the frame-start capture of that root.
    -   Recording ancestors again also repairs an edit the hooks missed. Compare full records against the mirror over loads and cell changes
        before they go.
-   **Properties and materials once per capture.** Leaves of one subtree that share them are served by one copy.
-   **Return marks in order.** `SceneIndex::NoteBack` erases an object from `left` whatever its number. An older attach must not clear a newer
    leave.

## 5. The seed from the capture

The seed walked the live subtree a second time and read again what the capture had just read. It is now two parts that run in the hook, one
after the other (`Core/Gpu/AttachSeed.h`):

```cpp
std::optional<PreparedAttach> PrepareAttach(capture.nodes, ...);              // no engine memory
geometries InstallAttach(index, PreparedAttach&&, ticket, engineReads);       // the live reads that are left
```

**A value can come from the capture only if the index hears of every later write to it.** That splits the values in three:

| Values | Later writes | Where they come from |
|---|---|---|
| Chain, owners with form type and form ID, gate nodes, sort nodes, ordinals | A child edit, which has a number | The capture |
| A node's bound and fade values, a property's flags, fade node, material alpha and shading inputs, an alpha's flags, the properties a geometry names | A write hook, which drops the write when the index has no record | Live, once the record exists |
| A gate's culling mode and shape | No hook | Live, at the install. A change after the attach is missed, as before |

-   So the capture gains only the form ID and the gate's kind. The other values are not added to it: the install could not use them.
-   Nothing the prepared part holds comes from a property, alpha or material record, so repairs to those can't leave it stale.
-   What is above the root is read once per attach and shared by its geometries.
-   Sibling order follows the engine's slots. The capture lists siblings in reverse, so an ordinal is the number of geometries listed after
    one under the same node.
-   An ordered node is a `BSOrderedNode` by its exact class, in the capture too. No engine class derives from it, and all other readers test
    it that way.
-   If a newer attach has put geometries under the same sort node, the install reads the ordinals there again.
-   The live walk stays as the check index's seed, so the check doesn't depend on the code it checks, and for seeds with no attach event: the
    particle manager's children and `NoteAlwaysRender`.

**For a seed prepared on the loader thread:** the second group can't be part of it while writers drop writes with no record. Either they keep
a write to an object that is not in the index, or these values are read at the attach. Those reads take 22 ms in the flight.

## 6. What the index costs per geometry

With the live reads mostly gone, the seed's cost is the index itself: 131 ms to link structures, 58 ms of waiting for the lock, and 61 ms to make
each geometry's lists. Two changes, each on its own:

-   **Containers.** Most of the sets inside the reverse maps hold a few keys, yet each is a hash set with its own storage. The outer maps move
    all their values when they grow, which takes up to 8 ms in one attach. Use storage that is small for small sets, and that never moves
    everything at once.
-   **Shorter holds by readers.** The composer holds the lock for a whole publication. It can take it per slice: a change marks its keys
    dirty in the same critical section, so an entry composed from an older value is composed again. One publication can then hold some
    siblings' old ordinals and some new ones, as it already can between the drain and the compose.

Both are stopgaps. The index is to be replaced by one that a single lane owns, with no locks and no per-geometry lists, and an attach then only
sends a message. That work also covers what the shared chain above a root and a seed prepared on the loader thread would have saved.

## 7. Steps

Each step lands alone, and can be compared with the one before it.

| Step | Change | Estimate | Gate |
|---|---|---:|---|
| 1 | **Check mode.** The early capture is taken and compared with the attach's, field by field, and not used. With the event in SceneWriterFramework, material bytes, bounds and shading inputs, and figures by source and by update | 0 | Finds an edit made on purpose to every kind of record. No unnamed difference below a root over flight, loads, combat and equipment changes |
| 2 | **Cheaper capture** (section 4) | 105 ms, plus duplicates | Mirror parity over loads and cell changes |
| 3 | **Prepared capture** for loaded references (section 3) | 210 ms; measured 50 to 70 ms after step 2 | Check mode clean in strict runs. The dirty test's cost is known and small. No growth of memory held after a tour |
| 4 | **Seed from the capture** (section 5) | 80 ms; measured 55 ms, of which 40 ms is less waiting for the index's lock | The check index agrees; CPU tests cover it |
| 5a | **Containers** (section 6) | 60 ms, and the stalls of 4 to 9 ms when a map grows; measured about 45 ms, and the stalls are gone | The index's maps take at most 60 ms. No attach of a few geometries over 2 ms in the maps. Memory not higher. The check index agrees |
| 5b | **Shorter holds by readers** (section 6) | about 25 ms of the 58 ms that attaches still wait; measured 13 ms | The check index agrees. Lock wait and the longest single wait, before and after |
| 6 | **Measure.** Attach hooks and the write hooks of the world update that follows, in total and by update | | Decides section 8 |

**Why step 3 gives less than estimated.** Step 2 had already brought the live capture of loaded references from some 300 ms to 180 ms. Of
that, 113 ms are left: 82 ms for 19,000 captures that are used (4 to 6 us each, spread over the look-up, the counters, the root's record, the
shared records read again and the event), and 31 ms for the 1.4% that are refused, mostly actors. The seed still reads the live subtree, so
it now takes the cache misses that the capture used to take.

**Why step 4 gives less than estimated.** Four pairs, RX 7800 XT, main thread: the hook went from 818 to 763 ms, the seed from 577 to
532 ms.

| Part of the seed | Before | After |
|---|---:|---:|
| Walk, chains and ordinals | 117 ms | 103 ms: 61 for `PrepareAttach`, 18 for the nodes above the root, 23 for adding them to each geometry |
| Records and watched nodes | 142 ms | 153 ms |
| Links under the lock | 131 ms | 131 ms |
| Wait for the lock | 99 ms | 58 ms |
| The rest | 88 ms | 86 ms |

- Only the ordinals are saved: 17 ms, now 1. The nodes above the root cost 38 ms before and 41 ms now. They are read once per attach, but
  half of the attaches have a single geometry, and each geometry still gets its own copy.
- Below the root nothing is saved either: 61 ms before and after. `PrepareAttach` makes the same vectors for each geometry as the live walk
  did. The 80 ms assumed that the reads were the cost.
- The wait for the lock was lower in all four pairs. Why is not known, so don't count on it.
- The worst update did not change (11 ms): it is a grid change's cells, or one of the index's maps moving its values to grow. `placementKeys` takes
  5 to 8 ms for that at 41,000 keys, `under` 3 ms at 18,000 nodes, `structures` 2 ms at 27,000.

Steps 1 and 2 don't depend on each other. Step 3 needs 1, step 4 builds on 2, and steps 5a and 5b build on 4.

**What steps 5a and 5b gave.** Pairs on an RX 7800 XT, main thread, a flight segment each:

| | Before | After |
|---|---:|---:|
| 5a: time in the index's maps | 86 to 99 ms | 46 to 49 ms |
| 5a: attaches of a few geometries over 1 ms | 5 to 9 | 0 to 1, mostly waiting for the lock |
| 5a: the index's memory | 25.6 MB | 17.0 MB |
| 5b: attaches waiting for the index's lock | 44 ms | 31 ms |
| 5b: the composer's longest hold | 1,000 us | 137 to 178 us |

- The stalls were the outer maps moving their values to grow. The sets in them cost only about 2 ms.
- 5b does not show in the hook's total. What still waits, waits for other edits, so shorter holds by readers have nothing more to give.

A switch turns the prepared capture off at run time. Entries in the table then go by age, and every attach captures as today.

**What step 6 measured.** Four flights of one segment (41 s, 130 fps), RX 7800 XT, native Vulkan, alone on the machine, checks off, main thread.
Means; the whole hook was 493 to 566 ms. The scene index is to be replaced (section 6), so its part of the hook is listed apart.

| Source | Attaches | Hook | Goes with the index: seed, links, lock wait | Stays: capture, tracker, event | Write hooks up to the end of the world update |
|---|---:|---:|---:|---:|---:|
| Loaded references | 18,970 | 366 ms | 279 ms | 86 ms | 31 ms |
| Cells' own 3D | 138 | 50 ms | 27 ms | 22 ms | 3 ms |
| Actors | 310 | 46 ms | 21 ms | 26 ms | 2 ms |
| The same root again | 2,490 | 43 ms | 20 ms | 22 ms | 4 ms |
| Other references, land, the rest | 1,290 | 13 ms | 9 ms | 4 ms | 8 ms |
| **All** | **23,210** | **517 ms** | **357 ms** | **160 ms** | **49 ms** |
| Baseline (section 1) | | 866 ms | 455 ms | 411 ms | |

| By update with an attach (about 710) | p50 | p95 | p99 | Worst | Worst ten of one flight |
|---|---:|---:|---:|---:|---|
| Hook | 0.8 ms | 1.4 ms | 2.4 ms | 3.8 to 4.6 ms | 4.6 3.7 3.5 3.2 3.1 3.1 2.8 2.7 2.2 2.2 |
| What stays of it | 0.2 ms | 0.6 ms | 1.0 ms | 1.6 to 2.0 ms | 2.0 1.7 1.5 1.5 1.3 1.2 1.1 1.1 1.0 1.0 |
| Write hooks in the world update alone | 0.02 ms | 0.05 ms | 0.07 ms | 0.1 to 0.2 ms | |

- The baseline was taken on a busy machine. A build beside one of these flights raised the hook to 722 ms, so not all of the difference is the
  plan's.
- Of what stays, 152 ms is the capture. The tracker and the event are 8 ms.
- Waiting for the index's lock is 17 to 22 ms of the index's part (three flights with more timers).
- The new index still reads first placements and live values in the hook. Those reads take some 45 ms today. Its design expects 60 to 90 ms for all
  it does in the hook, so some 220 to 250 ms should be left in all.
- LOD trees, terrain and water take another 76 to 86 ms on job threads.

**Cells are easily taken for object LOD blocks.** Their parent is named `ObjectLODRoot`, but the attach is made by `TESObjectCELL::BeginAttach` (AE
0x1402b7280), which hangs a cell's own node under it. No attach came from `BGSDistantObjectBlock::Attach` in these flights. A grid change
attaches 5 or 9 cells, in one update or a few, and with each cell the references that were put into it while it was out of the world.

### Checks

-   **Check mode** compares at the attach, against a capture taken there. Fatal in strict runs for an unnamed difference below the root.
-   **Forced orders**, in unit tests: every order of writes against copying the counters, reading, the attach's number and the test; a
    property that names another material, with a write of either material; a property shared by several entries; an address reused after release; a root attached twice; a child
    attached below a waiting root; release by age against an attach at the same moment.
-   **Runs:** the flight, the tour, combat and equipment, native D3D12, guest, the simulation lane in lockstep, and SE for the hook.
-   **Timing:** pairs on one card, checks off. Main-thread time of the hook and of the write hooks, p50, p95, p99 and the worst update; loader
    thread time; entries, bytes and pins held.

### How it fails

| Failure | Result |
|---|---|
| A hooked write before the attach | Seen by its counter. Shared records are read again: 26% of the captures in the flight, 36% in the tour of loads. A node, geometry or skin: captured as today, 1.4% and 1% |
| An engine write below the root that no hook sees | Drawn from a stale record. None found so far; the check mode looks for it. The same write after an attach is missed today too |
| Another plugin writes directly in its object-loaded handler | The same. Accepted without a comparison at each attach, which would cost some 20 to 40 ms in the flight. Document it for plugin authors |
| A plugin hooks `Load3D` | It runs before the capture, so it is covered |

## 8. Follow-ups

None of them is designed. Each counts only by what stays in the hook after the index is replaced (step 6).

| What is left | Stays | What could come off (estimates) |
|---|---:|---|
| Cells' own 3D | 22 ms, and 1.6 to 2.0 ms in the worst update | Some 13 ms, and the worst update to about 1 ms. 1,768 of the 1,792 references in 140 cells still had their early capture in the table, with 92% of the cells' geometries. The attach looks only for its own root. It could look for each reference it meets below the root: the same table, test and fallback, with no new source and no new lock. **Not built: what stays is below the limit of 2 ms. To be decided again once the new index has landed** |
| Actors | 26 ms | Not known. Half of them (160) take 23 ms, 144 us each, because their early capture is refused: the engine attaches something below the root after the load (section 2). Capturing only what was added would need a finer test than one for the whole subtree |
| The same root attached again | 22 ms | Some 14 ms, if the second attach reuses the records of the first. Only the parent differs |
| Loaded references, capture used | 86 ms | Little: 4.3 to 5 us each, spread over the look-up, the counters, the root's record and the shared records read again |
| First placements, and links to the scene above the root | 0 | They go with the index. Its design says what the hook still reads |

Also:

-   **The write hooks after an attach.** 18 ms in the engine's world update, and 31 ms between the attach and that update. The baseline doesn't
    include them.
-   **Materials across attaches.** A held material is not a current one: holding it only prevents reuse of its address. Reuse needs a
    content version and proof that every write is hooked. Prepared captures take most of its value.
-   **A detach and an attach in one batch that the hook didn't pair** (detaches aren't held during a load) keep the geometry tracked. That is safe while
    the seed runs in the hook, and is the first case to solve if it ever moves to a worker.
-   **Publication to first draw.** 143 ms of the 150 ms between attach and first draw in the flight. A project of its own.
