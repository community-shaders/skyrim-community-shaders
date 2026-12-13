# A scene index without locks

DCLF keeps an index of the engine's scene graph (`SceneIndex`, `SceneRecords`, `ScenePublish`): which geometry is under which node, the
newest value of each bound, fade, placement and property, and a composed table with the rows' other half. Engine hooks write it on
many threads, and workers, the main thread and other hooks read it. Today five kinds of locks guard it. An attach that brings in many
geometries holds them for long, and the main thread waits for other threads' index work, sometimes for milliseconds.

This plan replaces the index by one that a single lane owns. The lane is the only code that changes it. Everybody else sends it a
message, or reads a version that it published and no longer changes.

**What it gives:** the main thread does no index work at the seal and the takes, the attach hook sends one message in place of linking
each geometry, and no hook waits for another thread's index work. Expect little from the average frame rate. The gain is in updates that
attach a lot, and in waits that can fall on any update.

**Not in scope:** the writers' own tables (`WriterPublish`), which the same hooks go through. They are the same problem and come last.

## 1. Rules

-   **Ownership, messages and immutable versions.** No concurrent hash map, no spinning, no try-lock and no retry loop in place of a lock.
-   **A correct result never depends on timing.** What is late is detected and made good, never lost.
-   **Wrong use doesn't compile** where a type can say it (section 7).
-   Each hand-over between threads has a test that forces its orders, written before the code. Each barrier names its partner in a comment.

## 2. What must stay true

The locks give these today. Section 3 says what gives them afterwards.

1.  An object that the scene's publication names is in the index.
2.  No write is lost. Today a hook whose object has no record drops its write, and the attach reads the value live after it made the record.
3.  When two hooks write one value, the newer one stays.
4.  An older attach that arrives late doesn't undo a newer detach.
5.  An engine object that is being read is alive.
6.  A step's table is whole, not half of one update and half of the next.

## 3. The design

```text
hooks --structure messages-->+                       +--> structure version --> hooks, portal judge
hooks --value logs---------->+--> index lane (owner) +
main  --cuts---------------->+                       +--> step version -------> frame-value jobs, parity
```

### 3.1 The lane

A `SerializedTaskPump`: one worker runs it at a time, and waking it takes no lock. It grows out of today's composer lane.

In a pass the lane applies **structure messages before the value logs**, and values up to a cut before it makes that cut's version.

### 3.2 One entry per object

Today each geometry keeps its own copy of its chain, gates, owner and ordinals, and is listed under every node and key above it. The new index
has one entry per object:

-   the object with a reference, its parent link with a number, its slot in the parent, kind, culling mode and shape, the reference that
    owns it, and its children;
-   the chain, gates and owner are found by walking up, what is under a node by walking down;
-   ordinals come from the order of the children's slots;
-   a key of a reference (an actor's, say) keeps a list of its watched members, because walking a whole skeleton per call is too slow.

**A parent link keeps the highest-numbered change.** An attach gives its nodes a parent at number n, a detach gives "no parent" at n. Messages
can then be applied in any order with the same result, because a child list has a number too and a detach sends a second end after the engine's change.

### 3.3 Messages

**Structure messages** go on a push-only stack, which the lane empties in one exchange.

| Message | Holds |
|---|---|
| Attach | Number; the captured records, which the scene's event carries too; the first values, with the write counters copied before they were read |
| Detach | Number, object |
| Cut from a list | Number, object, which list or none |
| Property or alpha swapped, reference keyed again | Number, object, the new pointer with a reference, its counters and values |

**Values** go to a log per thread: slot, generation, kind, number and value. Only its thread appends, and only the lane reads. A log outlives its
thread until the lane has read it.

**All numbers come from one counter**, so that a value can be compared with a detach. A hook takes its number after the engine's write and
before it reads the value. Of two hooks that race, the one with the higher number has read both writes, so the lane keeps the higher number.

### 3.4 No write is lost

An attach may have read a value that is then written before the lane has put the object in. The write finds nothing to write to. Counters
by address (`WriteStamps`) close this gap:

1.  **Hook:** after the engine's write, move the key's counters. Then look the key up in the structure version. If it is there, read the value and
    log it.
2.  **Attach:** copy the counters of the keys in the subtree and above it, then read the values, then send.
3.  **Lane:** put the object in, publish the version, then compare the counters. Where one moved, the value is **owed**.

The hook moves a counter and then looks for the version. The lane publishes the version and then looks at the counter. With a full barrier between
the two halves on both sides, one of them sees the other.

An owed value is read by the next hook that names it, or at the next sync point on the main thread. A geometry without a place isn't drawn until
then. A newly attached object can so appear one update later than it does now.

### 3.5 Versions

| | Structure version | Step version |
|---|---|---|
| Holds | Entries, links, gates, member lists, keys, references | Composed values and records of one step |
| Made | After each batch of structure messages | At each cut: seal and take |
| Read by | Hooks, portal judge | Frame-value jobs, fade bounds, parity |
| How | Pages of entries. A change copies the pages it touches and swaps one pointer | Two or three pooled copies, brought up to date in turn |

A hook **pins** a version by writing its number into its thread's slot, and clears it when done. Pins nest. The lane reuses old pages when no slot
holds an older number, so a paused reader delays memory and no thread. Frame jobs hold theirs with an ordinary lease.

**Engine references belong to the entries.** When an entry goes, its reference waits until no reader can have it, and is then let go on the main
thread as today.

### 3.6 The cut

The seal runs on the main thread when the step's writers are done. It and the takes do three things:

1.  Take the lights, which stay the main thread's own and are read by it at once.
2.  Mark the cut and send it to the lane.
3.  Return a step whose table is promised and not yet made.

The job's cut comes after the adoption of its plans (3.7). Nobody waits for the table. The frame values' sampling job sits on a chain already, with one condition: its copy group has started. The table is a
second one. A cut also sends a frame-critical job that runs the lane at once if nobody does, because the lane's own wake has only a
preparation job's priority.

**The price:** the sampling job starts later by what the lane has left to do at the cut. The lane works during the update, so this is usually
little. At a cell change it can be milliseconds.

### 3.7 A publication never names what the index lacks

An object's structure message is sent before its scene event, and the main thread sends a frame job's cut after it has adopted the publication that
the job's plans come from. The lane applies every message sent so far before it makes the cut's version. So the order of these calls is
enough: messages need no positions, and no publication waits for the index.

## 4. Steps

Each step lands alone and leaves the tree working. The path it replaces goes with it: no switch brings it back, and a question that the new index
can't answer is an error to fix, not a reason to read the old index or the engine. The side-by-side check of L2 is only a check, and goes at L5.

| Step | What | Gate |
|---|---|---|
| **L1** | Seal and takes send a cut, the composer's lane makes the table, the sampling job waits for it on its chain. The old index and its locks stay | Nothing on the main thread waits for or reads the table. The main thread's time at the seal and takes, the start of the frame values, and p50, p99 and worst, before and after. Index check and parity clean |
| **L2** | Messages, owner and versions beside the old index, as a check. Off by default | Both answer the same at each cut over flight, tour, combat and interiors |
| **L3** | Frame-value jobs, fade bounds and portal judge read versions | As L2, the worst cut at a cell change, and the portal judge's memory with a late lane |
| *Look* | Are the answers the same? What do the lane and the second index cost? | |
| **L4** | Write hooks ask the new version and log their values. Counters and owed values | Set after the look |
| **L5** | Attach and detach only send. The old index, seeding, marks, leave slices and prune go | Set after the look |
| **L6** | The small locks: lights, particles, sky colours, the atomic shared pointers, the number slots' overflow | Set after the look |
| **L7** | The same for `WriterPublish` | Needs a design of its own |

### L1: cuts

The composed table gets one owner. Its state, the kept set's installation, the composition at the seal and the takes' overlay all move to the
composer's lane, and the lock and the spin that shared them go. The cut has no logs to mark yet: the records hold the newest values,
so a cut's table holds every write before the cut and may hold a few that came right after it.

### L2: the new index as a check

`SceneTree` runs beside the old index, and `dclf.tree_index` compares the two. How it works, its rules for messages in any order and the check are in
[dclf-architecture.md](../dclf-architecture.md), "The scene tree". What the later steps have to know:

-   **The capture's records are shared** between the scene's event and the index lane, and the last of them gives the references back. So this step has no
    positions, and 3.7 needs none.
-   **A message holds no values and no counters.** They come with L4. "No value yet" and "a value from before the first world update" have to be
    states of their own in the entry then, and the counters have to be copied before a loader thread's capture is checked.
-   **A detach that gives a parent** (the root stays in the world by a list) must be sent under a `SequenceHold`, as every attach. The
    hook opens one for every detach.
-   **A parentless root's reference** counts for its writers' keys and for watched nodes in the old index, but not in a geometry's structure. The tree
    has one meaning: it counts everywhere. A geometry under such a root has an owner, and that owner's writers move it, so the second
    meaning was a gap and not a rule. `Entry::loose` stays until L5, for the check alone, which has to allow for the difference.
-   **The hook's side prepares no pages.** The lane turns records into entries in a fraction of the time it takes to link them, and linking is the
    owner's alone.

### L3: jobs read versions

How it works is in [dclf-architecture.md](../dclf-architecture.md), "The scene index" and "The scene tree". Where it differs from section 3, and what the
later steps have to know:

-   **The values come from the records**, which list their writes, until L4 brings the logs. The lane copies them, so a job reads nothing that
    a hook writes.
-   **"Settled" is the job's, not the lane's.** The lane can't know whether a job sampled a placement: jobs skip tables, and two rows can read one
    write. A lane that listed each placement a second time would settle a row that never moved, or miss one that was sampled late.
-   **Kept ended entries** (geometries) go when nobody but the tree holds the engine object, and 60 seconds later. No list of publications and kept sets
    is needed: whatever still names an object holds a reference to it.
-   **`Pending` exists in one place**, the portal judge's question. Everybody else asks in a job that comes after its cut.
-   **A node can come back with nothing under it** while a list still names it as a fade root. It is in the world, so its bound has to be known. The
    attach therefore watches again what was watched in the last 60 seconds. Once the tree holds the values (L5), they live as long as the entry does.
-   **Nothing stamps the old index's structures for kept rows any more.** Its `kept` fields are dead and go with it at L5.

### L4: write hooks log

-   **Three kinds of change bring in objects without values or counters** (hole 6): a swapped property or alpha, a new fade node on a property, and
    a changed reference on a node. *Fix:* any message that can bring in an object or a key carries its counters and values, taken in the order
    of 3.4. For a changed reference, the members whose place must be read again are owed.
-   **The update-cell-node hook asks the index before the engine's write** (hole 7) and then does nothing afterwards if it found nothing. No counter moves, so
    the write is lost. *Fix:* the hook's first half only keeps addresses. The second half moves the counters and then asks. The question takes a token that
    only moving a counter returns, so no hook can ask first.
-   **Values written while the object was away** (hole 12) have a higher number than the detach and would win when the object comes back. *Fix:* an entry
    keeps the interval it was away, and the lane refuses values numbered inside it. An end above the object counts too.
-   **The attaching thread samples its own attaches** in its update hook, which follows within microseconds. Otherwise nearly every attached
    geometry is owed, and the main thread would read them all at the sync point.

### L5 and L6

L5 deletes more than it adds. What was read live at the attach and that nobody sends is its risk.

**Slots can move without an attach.** When the engine hangs a worn model (a weapon, armour) on an actor, it closes the gaps in the model's child
array: AE 15748 (`0x14021a330`), called by 15702, 15712 and 15746, and written out in 20257. It moves the children to lower slots and writes their
index (`NiAVObject` +0x38). It edits no link, so no hook reports it. A weapon whose scabbard was taken off is the usual case. The order of the
children stays, so the tree's order is right until something is attached under such a node afterwards: its slot can then be the same as
an older sibling's old one, until the next capture of the node. Only the ordinals read the order. They come from the old index until L5, so L5
needs an event for this function (SceneWriterFramework) before it takes them from the tree.

L6 also has two locks on the hooks' path that are easy to miss: `AlwaysRender`'s, which every detach takes, and the lights' lock, which every
attach takes to key the lights below it again.

## 5. What becomes visible later

| What | Today | New |
|---|---|---|
| A written value | In the step it was written in | The same |
| A new object | When its publication is adopted | The same, or one update later if its place was owed |
| A detach | In the same publication | The same |
| A portal answer after a structure change | The frame after the hook | The same, or a frame later if the lane was behind. Something hidden is then drawn for a frame |
| The frame's values | The table is made before the seal returns | Before the sampling job: about 0.1 ms later, and up to some 4 ms at a cell change (estimate) |

## 6. Shared pieces

These know nothing of the engine and belong in ORGModuleServices with their own tests: pinned versions, the paged table, logs per thread with a cut,
the inbox with positions, and `WriteStamps`.

## 7. Checks

-   **Tests without the engine.** Every order of small sets of messages (attach, detach, move, cut, value, late older attach, children missing from a capture)
    gives the same as applying them in number order.
-   **Forced orders.** Each hand-over is stopped between each two of its steps while the other side runs: main thread and lane at a cut, lane and chain at
    a table, hook and lane (3.4), reader and retirement (3.5), scene lane and index lane (3.7).
-   **The old index is the check** of the new one from L2. After L5 the check is a second, simple owner that is fed the same messages.
-   **Types.** Functions that change the index exist only on what the lane's pass hands out. A step's table is reached only through the call that waits for it, a version's data only
    through a pin or a lease. A pin can't be copied or stored. A value is logged with a number that has to be made before the read.
-   **In strict runs:** no lock is taken inside a write hook, and every event in a released publication has a position that the index has passed.

## 8. Risks

1.  **A lost or old value that nobody notices.** The counters, the forced orders and the check are for this.
2.  **The lane falls behind at a cell change**, and the frame's values wait for the cut. L3 measures the worst cut.
3.  **Two indexes at once from L2 to L4** cost time and memory, so those steps shouldn't be left half-way.
