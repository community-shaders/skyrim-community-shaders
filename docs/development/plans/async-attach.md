# async-attach: take the rest of DCLF's attach work off the attaching thread

A design. Nothing here is built. It starts from the scene index, the numbers (tickets) and the leave job as
[dclf-architecture.md](../dclf-architecture.md#the-scene-index) describes them.

Figures are measured unless marked "estimate". They come from 31 s of fast flight over the worst cells, except where a load is
named. The per-part shares were taken with timers in the code, on a machine that was also compiling. The timers raise the hook's
total from 866 to about 1050 ms and the seed's from 455 to 574, so use their parts as shares, not as savings.

## 1. Summary

-   **The cost.** Attaches take 866 ms of the main thread in the flight: 383 ms capturing the subtree for the scene mirror and 455
    ms seeding the scene index (`SeedAttached`). The worst update spends 10.8 ms.
-   **The seed moves to a worker.** The hook captures the few live values the seed needs, hands them over as an **arrival**, and
    returns. Arrivals are posted to the state graph in batches. No thread waits for one.
-   **The scene pass holds back, not the publication.** The mirror takes the attach at once, as today. The pass starts to track
    the attached root, as a whole, only when its arrival is ready. Publications go out without it until then.
-   **Moves stay as they are.** An attach that takes along a detach of the same child is seeded in the hook, as today. That is 5%
    of the seed's cost, at most 28 geometries at a time, and it keeps moved objects on screen with no new rule.
-   **The capture gets cheaper first.** 31% of it records ancestors again, and 32% copies materials of which 84% were already
    held. Both can go without any change of threads.
-   **Expected** (estimate): 866 ms to about 330 ms, and the worst update from 10.8 ms to about 3 ms. A load's attach work halves,
    from 240 ms. An attach is tracked in the same scene pass as today, or in the next one.
-   **Most of the delay is elsewhere.** In the flight an attach is published after 5 ms but first drawn after 150 ms, because the
    revision made from the publication takes that long. This design neither causes nor fixes that (section 7).

## 2. What an attach does today

On the attaching thread, in SceneWriterFramework's hook after the engine's attach:

| Part | Share of the hook | What it is |
|---|---:|---|
| Capture: ancestors | 13% | a full record and a pin for every node above the attached root, five on average |
| Capture: materials | 13% | a reference and a copy of each material's bytes |
| Capture: geometries | 5% | |
| Capture: nodes, properties, pins | 11% | |
| Seed: waiting for the index lock | 10% | against the composer lane and other attaches |
| Seed: linking structures | 12% | under that lock |
| Seed: chains, records, watched nodes, ordinals | 23% | live walks |
| Seed: placements and the "is it placed yet" test | 4% | |
| Seed: the rest | 6% | |
| Everything else | 3% | the event, light keys |

Five facts shape the design:

-   **Attaches are small and many.** An update that has any brings about 25, with 52 geometries (p99 257, largest 1029). Half of
    all roots hold one geometry; 6 of 20 000 hold more than 128.
-   **A writer nearly always comes first.** 84% of attached roots are written by the engine's world update on the same thread, 39
    us after the attach (p95 178 us). A worker rarely starts that soon. So "a publish between the attach and its job" is the
    normal case.
-   **A load attaches on the main thread**, not on loader threads: up to 6200 attaches, 13 400 geometries and 240 ms of hook in
    one load. One root had 5301 geometries. Loader threads do 560 000 attaches outside the world, about 1 us each, which seed
    nothing.
-   **Moves are small**: 2600 of 26 000 attaches take along a detach of the same child, inside the engine's move or held from
    earlier in the update. They have 2600 geometries in all.
-   **Attaches cause most of the release work**: 338 000 pins in the flight, 30% of them ancestors.

## 3. The state graph first

### 3.1 What SARP's static streaming does, and what carries over

SARP streams groups: each is an artifact with dependencies, its transaction is assembled on a worker once the graph reports the
inputs ready, checked against the current state, and published by a coordinator. A retirement is work of its own with its own
generation.

| Carries over | Does not |
|---|---|
| Exact requests that are never coalesced, one per group | SARP reads placement data it prebuilt. An attach reads live engine objects, and only the hook may do that, so a capture stays on the attaching thread. |
| A large group split into packets by measured cost, ready when all are done | SARP decides what to load and when. Here the engine decides; DCLF cannot refuse or delay an attach. |
| The check against current state before anything takes effect (here: the numbers) | SARP's writers go through its own API. Here engine code writes to the object while it is in flight (section 5.2). |
| The old group stays until the new one is ready | SARP knows which group replaces which. DCLF must recognise it (section 6). |

### 3.2 Can the seed be an artifact that the publication depends on?

The seed can. The dependency cannot, for two reasons:

-   `SceneState`, `FrameValues` and `Publication` are kinds in `SceneArtifact` that nothing produces. The scene pump makes
    publications.
-   A `Required` input would hold back the publication, and everything else in it, until the attach is ready. An `Optional` input
    takes what is ready when the build starts. That is the wanted meaning, and it is exactly a test the scene pass can make
    itself: "is this arrival ready?".

So the seed is an artifact, and its completion wakes the scene pass. If publications become artifacts later, the same arrivals
become their `Optional` inputs and the test goes away.

### 3.3 What the graph costs, and the batch

Measured with the graph and executor DCLF uses, 8 workers, on a busy machine:

| | Cost |
|---|---|
| Post one artifact to an idle pool | 20-30 us on the posting thread, most of it waking a worker |
| Post in a run of 64 or more | 1.3-2 us each |
| The graph's own work for one artifact | 10-18 us of one worker, serial |
| Post to start | 0.1-0.25 ms median, a few ms at p99 under load |

Seeding costs about 11 us a geometry without lock waits. One artifact per attach would cost as much graph work as seeding, and the
main thread half a second of posting. Hence:

-   **A batch closes when a worker takes it.** The hook pushes its arrival on a lock-free stack. Only the push that finds the
    stack empty posts an artifact. Its producer takes everything on the stack at that moment. So nothing waits for a batch to
    fill, and a busy moment makes larger batches by itself. Estimate: two or three posts in an update that attaches, 20 ms over
    the flight.
-   **The producer splits by work, not by attach.** Packets of about 64 geometries, under 1 ms. A root larger than that spans
    packets and is ready when its last one is. Other arrivals are ready with their own packet, so a large cell never holds a small
    attach.
-   **At most four packets at once.** They share the index lock to link, so more would only wait for each other.

### 3.4 Do the index maps become revisions?

No. An arrival is already one: written once by the hook, then read by anyone who holds it. The index stays a set of maps:

-   Its readers look up single objects by address, and its writers change single values thousands of times a frame. A new
    immutable map for each would cost far more than the locks.
-   It would not free the main thread of locks either. The engine's writers publish from the main thread and need the newest
    place, not a version.

What leaves the main thread is the link step under its exclusive lock and the wait for that lock, 39% of the seed. What stays is
shared locks in the write hooks, and the jobs hold theirs for at most 64 objects at a time (0.5 to 0.7 ms at worst today).

### 3.5 Should the leave job and the prune join the graph?

No. Numbers already decide every race between the two directions, so a shared graph would order nothing that needs ordering. It
would give one place to see both, for 10 us or more for each artifact and a second owner for the composer lane's slices. Both jobs
are reported on the same statistics line instead.

## 4. The arrival

### 4.1 What the hook captures

Already in the capture: every node's parent, children by slot, class, reference, fade values; every geometry's, property's and
alpha's record. The seed reads the rest live today, so the capture gains:

| Value | For | Extra cost |
|---|---|---|
| The chain above the root: node, kind, reference with its form type and ID | chains, owners, listed roots | small: the hook walks it already |
| Room and multibound nodes: culling mode, whether there is a shape, the always-draw flag | gates | small |
| World bounds of fade, listed and ordered nodes | watched nodes | small |
| Each property's shading inputs | records | 0.6% of the seed |
| Each geometry's placement, palette, and whether it is placed yet | placements | 8% of the seed, as today |
| Ordinals under sort nodes above the root | forward sort | 0.5% of roots have one. Below the root they come from the children lists |

A worker must read none of these live. The engine frees a skeleton's bones and rewrites transforms while a subtree is in use.

### 4.2 Its life

1.  **Taken.** The hook makes the arrival with the attach's number, puts it in the open list, and pushes the scene event with a
    pointer to it. The arrival and the event share the capture and its pins, so no address in it can be reused before both are
    done.
2.  **Seeded.** A packet writes the records and links the structures from the capture, with the rules the seed has today: the
    number is tested and the value written under one lock of that object's shard.
3.  **Closed.** Under the arrival's own lock, 64 geometries at a time, the packet moves the placements and bounds to the index. A
    writer that comes later finds the object in the index.
4.  **Ready.** The last packet marks the arrival ready, takes it off the open list and wakes the scene pass.
5.  **Cancelled**, instead of 2 to 4, when a newer leave mark is on the root or above it.

**An open arrival keeps its number open.** The floor that the leave job uses becomes the lower of `SequenceFloor` and the oldest
open arrival. The hook returns long before the seed, so without this a leave would look a second time too early, and a late seed
would leave a ghost in the index.

If the executor refuses the post, the hook seeds at once, as today.

### 4.3 The capture itself

Two changes, both on the attaching thread and independent of the rest:

-   **An attach names its slot, not its ancestors.** Only one thing above the root changed: one child slot of the parent. The
    event carries the parent, the slot (`NiAVObject::parentIndex`) and the child. The nodes above have records since their own
    attach. A fade node on the chain is still pinned for the properties that name it. This saves about 105 ms and 30% of the pins
    (estimate). Risk: recapturing the ancestors also repairs an edit the hooks missed. The mirror parity check must pass first,
    over loads and cell changes.
-   **A material already held is not copied again.** The engine's material writes that DCLF knows are hooked and capture it, so a
    held copy is current. A write outside those hooks, such as another plugin's, is repaired today by the next attach's copy, and
    would no longer be. A small fixed table says which materials are held. The coordinator keeps its reference while the entry stands, so the
    address cannot be reused. The hook stamps the entry with its number, and the coordinator clears it only when that number is
    below the batch's floor, or a copy could be let go just before the event that names it arrives. This saves about 95 ms
    (estimate). A check mode copies anyway and compares,
    and must run clean over loads, cell changes and combat before the copy goes.

## 5. Order and races

### 5.1 The scene pass

-   **The mirror applies the attach at its place in the batch.** Later events on the same objects find their records, and nothing
    has to be replayed.
-   **Tracking waits.** If the arrival is not ready, the root goes on a list of waiting roots, and `AddSubtree` is not called. The
    pass keeps its pins the way it keeps those of a root under no known category (`KeepUncategorizedPins`).
-   **Every walk stops at a waiting root**: a category that appears, another attach, a switch.
-   **Each pass first tracks the waiting roots that are ready** and have none waiting above them. It walks the mirror as it is by
    then: parts that left meanwhile are not there, and parts that came have their own arrivals.
-   **So a root appears whole**, in one publication, whatever the number of packets.

Setting the whole event aside instead would need every later event on the subtree to follow it, in order, and the batch's
bookkeeping of numbers with them. Only tracking needs the index, so only tracking waits.

### 5.2 Writers

A writer that publishes for an object the index does not hold has no effect today. With arrivals it must not be lost:

-   **Places and bounds** (`PublishPlacementsUnder`, `PublishBounds`). While any arrival is open, the writer looks in the open
    list, which is keyed by each root and by the nodes above it. The written node is a key, or one of its parents is. The writer
    then takes the values of the arrival's geometries under that node, on its own thread as today, into the arrival. It looks
    there before the index, so it cannot miss both.
-   **Single values** (property flags, alpha, a fade). With an arrival open and no record in the shard, the value is left in the
    shard as an **early value** with its number, under the same lock as the look-up. The seed takes an early value newer than its
    capture. Early values older than every open arrival are dropped.
-   With no arrival open, all this is one atomic read.

### 5.3 Both jobs

| Case | What happens | What is drawn |
|---|---|---|
| **Detach before the seed** | The leave mark is newer: the arrival is cancelled. The mirror has dropped the root, so it leaves the waiting list. | It never appeared |
| **Detach during the seed** | What was seeded is older than the mark. The leave runs at once, and again when the arrival has closed. | It never appeared |
| **A part detached before the seed** | The mark on the part is above its geometries' chains: the seed skips them. | The root without the part |
| **A move**: a detach, then an attach of the same child in the same update | Seeded in the hook with a newer number, whether or not the leave has run. The leave finds nothing older, or has nothing left to do. | The object throughout |
| **Re-attach in a later update** | An ordinary attach with a new arrival. | Back when ready; it was gone before too |
| **A moved part inside a waiting root** | Its own attach seeded it with a newer number. The root's packet skips it. | The part stays drawn |
| **Attach under a waiting root** | Its own arrival, its own place on the waiting list. It is tracked with or after the root above. | The root first, or both |
| **Attach under a root that is leaving** | The hook finds the mark, as today, and treats it as out of the world. The seed tests again. | Nothing |
| **The same root attached twice** | The waiting root takes the newer arrival; the older one's values are older in every record. | The newer state |
| **An address reused** | Impossible while the arrival or the event pins it. Afterwards the new object has a newer number. | The new object |
| **The prune** | It takes only what left the world. A seed puts an object back in the world under the same lock. | No change |
| **A list root** (always-render, parentless) | Its attach follows the same path. A cut mark ends its chains as today. | No change |
| **The index check** | The second index is still fed by a live walk in the hook. A comparison first finishes open arrivals and waiting leaves. | No change |

### 5.4 Other threads

2500 attaches in the world came from other threads in the flight, with 46 of their 144 ms waiting for the index lock. They take
the same path; a second one would only add cases. Attaches outside the world do not change.

### 5.5 Pins

The capture's pins are the mirror's and the trackers' source of references, so they stay, without the ancestors (4.3). Holding
them in the arrival as well adds none: the two share one list. They go to the engine lane when both are done, so engine
destructors still run on the game thread. A cancelled arrival hands its share to the lane itself.

## 6. Every consumer accepts a late attach

No thread waits: not the main thread, the seal, the render or a publication.

| Consumer | While an object is attached but not tracked | Change |
|---|---|---|
| Tables, claims, publications | It is in none of them | none |
| The engine's own draws | It registers passes as any object "not bound yet", and graph mode drops them: nobody draws it. True today between attach and publication | none |
| The sampling job | It lists tracked objects only, and tracking implies a full seed. So no `Unknown`, strict runs included | none |
| The seal | It composes what the sampling job keeps | none |
| Primary and shadow culls | It is no input. It casts no shadow until it is drawn | none |
| Portal and gate judgement | Asked only for listed fade roots and table geometries | none |
| Fades | The engine steps the node's fade while nobody draws it, and the first seed is read live: a fade-in starts partway | A root's first listing outside a load takes the fade values of its attach, which the mirror has |
| Motion vectors, history | A new owner's first sample has no motion | none |
| Skinned, animated | Writers publish to the arrival; actor and object records have their own keys and do not depend on the index | none |
| Lights | Light Limit Fix takes a light when the engine lists it. A torch's light can show a frame before its mesh, as today | none |
| Effects, particles | Drawn from tracked geometries | none |
| Features' components (grass, trees, water, LOD) | Those that follow the mirror see the object before it is tracked | Check each in step 3 |
| Writer hooks | 5.2 | 5.2 |
| Tracked-set check (`ValidateSlice`) | It compares tracked objects only | Wait for detaches that wait (below) |
| Crosshair picks | The engine's own, so an object can be picked just before it is seen, as today | none |
| Scene dumps | They list tracked objects | Also list the waiting roots |

### 6.1 No holes

| One thing replaces another | Rule |
|---|---|
| **A move** | Seeded in the hook; no gap |
| **3D rebuilt, equipment changed, first-person weapon swapped**: an old root leaves and a new one comes under the same reference in the same update | The old root's detach waits with the new arrival. Today a plain detach is already held until the end of the update; the attach now takes along the held detaches of its reference. The pass applies them when it tracks the new root, so both change in one publication |
| **An object or terrain LOD block and the full cell** | The LOD gate flips only when every incoming geometry is claimed. A waiting root must count as "not mirrored" for it |
| **Object LOD segments hidden for a full model** | The hide is applied only when no arrival numbered before it waits. Every arrival ends, so every hide is applied |

For a detach that waits:

-   The old object stays drawn at its last values for the extra pass. Its detach keeps its number, so applying it late is safe:
    whatever was captured since is newer and stays.
-   If the new root is cancelled, the waiting detaches are applied at once.
-   The mirror's search for orphans and the tracked-set check must count it as a detach not yet applied.
-   If the engine brings the new 3D in a later update, there is a gap in the engine too, and nothing here closes it.

## 7. The delay

### 7.1 How long, and of what

Attach to first draw today, in the flight:

| Part | p50 | p95 | p99 |
|---|---:|---:|---:|
| Attach to the scene pass that takes it | 0.9 ms | 3.1 ms | 19 ms |
| That pass to its publication | 4.0 ms | 8.9 ms | 34 ms |
| Publication to the frame that draws it | 143 ms | 262 ms | 324 ms |
| **In all** | **150 ms, 22 rendered frames** | **275 ms, 38** | **328 ms, 49** |

In a walk through Whiterun the total is 35 ms, 5 frames.

What the seed job adds (estimates: the time to start plus the seeding measured above):

| Case | Job ready after | Extra delay |
|---|---|---|
| An ordinary update (52 geometries) | 0.7 ms p50 | none mostly: the pass starts 0.9 ms after the attach. Else one scene pass, about 2 ms of a frame |
| A large update (257, p99) | 2 ms | one pass; at times one frame |
| A grid shift (1029, the largest) | 4-6 ms | one frame |
| A load (13 400) | 130 ms of worker time, spread over the load | none: inside the hold |

The pass that fails to find the arrival is not wasted: it publishes everything else, and the completion wakes the next one.

**The large part is the revision after the publication.** Its median is 143 ms when much changes. It should be a piece of work of
its own; nothing in the attach path can win back a tenth of it.

### 7.2 Back-pressure

Nothing refuses or blocks. A burst makes larger batches, more packets and a longer open list. Memory is bounded by what the engine
attached. Composing goes on because packets do not use the composer lane and hold the index lock for one slice at a time.

### 7.3 Order

A batch larger than one packet is sorted: roots under the player's reference, then by the distance of the root's bound from the
camera. Most batches are one packet and are not sorted.

### 7.4 Loads

-   The hook only captures, and the packets seed while the load goes on.
-   **The loading screen may lift** when no waiting root has a number from before the load's end. That becomes one more condition
    of the load hold (`LoadHold`), counted with the objects that wait. The holds measured lasted 0.6 to 2 s, so it should add
    nothing.
-   It is a condition of the screen, not a deadline: the hold's existing limit on a wait that makes no progress stays.

### 7.5 The counter

Always on, cheap (a few clock reads for each batch): for attaches in the world, the time and the rendered frames from the attach
to ready, to tracked, to published and to adopted, as p50, p95 and maximum for each report, with the number of attaches that
missed their first pass and the oldest arrival now open. `ScenePublication::eventNs` already carries the oldest event to its
adoption. The exit report gives it for the run, so the lab can compare two builds.

## 8. Steps

Each lands alone. Savings are main-thread time in the flight, all estimates.

| Step | Change | Saves | Worst update |
|---|---|---:|---:|
| 1 | The attach names its slot; no ancestor records or pins | 105 ms, and 30% of the pins | -1 ms |
| 2 | Held materials are not copied again | 95 ms | -1 ms |
| 3 | Late tracking: waiting roots, waiting detaches, the LOD and load conditions, first fades, the counter. The seed is still made in the hook, and a probe (`dclf.attach_probe=<ms>`) holds arrivals back | 0 | |
| 4 | The arrival and its job; writers publish to it; moves stay in the hook | 335 ms | -6 ms |
| 5 | Large batches split and sorted | none in the flight; a load's attaches are ready sooner | |

After all: about 330 ms, of which 185 ms capture, 60 ms moves and placements, 40 ms handing over, the rest the event and light
keys.

Step 3 comes before 4 on purpose: it makes every consumer accept a late attach while the seed is still on time, and the probe
tests that at any delay. Step 4 then changes only where the seed runs.

Step 3 relies on the scene pass keeping the pins of a root's own capture, which needs that capture's event to name its root.

### Checks

-   **The second index** (`dclf.detach_check`), seeded by the live walk, against the one the job seeds: structures, gates, owners,
    records, placements, the order of ordinals.
-   **Mirror parity** after loads and cell changes, for steps 1 and 2.
-   **Strict runs** (`dclf.mirror_strict=true`): no `Unknown`, with the probe at 0, 50 and 3000 ms.
-   **A hole check**, new: with the probe on, an object of a reference that was claimed must stay claimed until its replacement
    is. The claims change log gives it.
-   **Unit tests** of the index class with random attaches, writes, detaches, moves, address reuse and late jobs in every order.
-   **The lab**: the flight and the tour (loads, cell changes), combat (equipment), native D3D12, guest, and the simulation lane
    in lockstep. Timings as pairs on one card with the checks off.

## 9. Alternatives

| Alternative | Why not |
|---|---|
| Seed inside the scene pass | Simplest order: no waiting at all. But the pass is serial, so a cell of 1000 geometries delays every other change by 11 ms, and a load's 130 ms |
| Set the whole attach event aside until it is ready | Every later event on the subtree must follow it, and the batch's floor, held detaches and kept updates with them |
| Track at once, with "seed" as a reason to wait | The parts of a root become ready one by one, and the tables hold objects whose values cannot be sampled |
| A plain job without the graph | Saves about 10 us of worker time for each batch, and loses the packet dependencies, the exact-request check and the graph's report. It stays easy to switch to: the arrival does not know who runs it |
| One artifact per attach | 3.3 |
| Link at once and read the rest live on the worker | Torn and freed reads |
| A faster seed in the hook | Dropping the lock wait and the second walk might save a third, and a load's seed would stay on the main thread |
| Move the capture too | Only the hook may read the engine's objects |

## 10. Risks

-   **Writers.** 5.2 is the part most likely to be wrong, and 84% of attaches go through it. The second index and the strict runs
    cover it.
-   **Replacements DCLF does not recognise.** The rule "same reference, same update" misses a pair under two references. The
    result is one missing object for a frame or so. The hole check should find them.
-   **The pool is busy.** Shader and pipeline builds use the same workers. An arrival then waits with no bound, by design. The
    counter shows it.
-   **A fade from the attach's value** is wrong for an object the engine meant to show at once. Such a node is faded in at its
    attach. Loads keep the live seed.
-   **Locks.** One new lock per arrival, held for at most 64 geometries, and a lock around the open list. Writers meet them only
    while an arrival is open.
-   **SE** needs no new engine address.

## 11. Decisions for the user

1.  **Build it?** Recommended: yes, steps 1 and 2 first. They give 200 of the 535 ms with no change of threads. Then 3 and 4.
2.  **May an old object stay a moment longer so that its replacement never leaves a gap?** Recommended: yes. It is one scene pass
    in most cases.
3.  **Should a fade-in start when the object first shows?** Recommended: yes. It also gives back the part of a fade that is lost
    today before the first draw.
4.  **Leave job and prune stay on the composer lane?** Recommended: yes.
5.  **A separate piece of work on the time from publication to first draw?** Recommended: yes, and before step 4 if the aim is
    that objects appear sooner. It is about 95% of the delay.
