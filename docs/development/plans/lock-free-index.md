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
can then be applied in any order with the same result, under the two conditions of step L2 (the child list's number, and the repeated end).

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

Nobody waits for the table. The frame values' sampling job sits on a chain already, with one condition: its copy group has started. The table is a
second one. A cut also sends a frame-critical job that runs the lane at once if nobody does, because the lane's own wake has only a
preparation job's priority.

**The price:** the sampling job starts later by what the lane has left to do at the cut. The lane works during the update, so this is usually
little. At a cell change it can be milliseconds.

### 3.7 A publication never names what the index lacks

A structure message gets a **position** as it is pushed. The scene's event is pushed after it and carries that position, and a scene publication
keeps the highest one it was built from. Whichever comes second releases the publication: the scene lane that finishes it, or the index lane that
passes the position. Both count down one counter from two.

## 4. Steps

Each step lands alone, has a switch until the next one has landed, and leaves the tree working.

| Step | What | Gate |
|---|---|---|
| **L1** | Seal and takes send a cut, the composer's lane makes the table, the sampling job waits for it on its chain. The old index and its locks stay | Nothing on the main thread waits for or reads the table. The main thread's time at the seal and takes, the start of the frame values, and p50, p99 and worst, before and after. Index check and parity clean |
| **L2** | Messages, owner and versions beside the old index, as a check. Off by default | Both answer the same at each cut over flight, tour, combat and interiors |
| **L3** | Frame-value jobs, fade bounds and portal judge read versions. Publications carry positions | As L2, the worst cut at a cell change, and the portal judge's memory with a late lane |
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

It can only be a check if the messages are complete. These belong to it:

-   **A child that a new capture doesn't list keeps its old link** (hole 4). A child was taken out of a subtree while that was out of the world,
    and nothing said so. The subtree comes back without it, but the child's own link still says it is there. *Fix:* each entry keeps the number
    of its newest child list. A link to a parent counts only if its number is at least that list's, or if the list names the child. The test
    is made whenever either of them changes, so the order doesn't matter. **Every** detach is sent, in the world or not.
-   **Nodes above a subtree that no attach named** (hole 8). The world root and what was under it before its first capture have no entry, so every
    chain would end short. *Fix:* the world root's capture goes to the index too, before the attach that caused it. A parent that the lane
    doesn't know is reported as an error, not taken for "out of the world".
-   **An attach above and a detach below it, on two threads** (hole 9). The detach takes its number before the engine's change, the attach takes a higher
    one and still finds the child. *Fix:* after the engine's change the detach hook sends the end once more with a new number.
-   **Roots without a capture** (hole 10): particle masters, whose manager sets no parent, and parentless roots on an always-render list. *Fix:* both
    send an attach with a capture made for them and a link to a named root. Being unlisted ends the link only if it still names the list.
-   **The capture's references are moved out by the scene lane** (hole 11), so the index lane could take a reference on a freed object. *Fix:* the scene's
    batch gives its pins back only when the index lane has passed its position, and the records are kept by the same rule.
-   **First values.** Counters are copied before a capture taken on a loader thread is checked against its own, or a write between the two is lost.
    "No value yet" and "a value from before the first world update" are states of their own in the entry, and neither counts as a value.

Also to settle here, because it shapes the pages: whether the hook's side prepares page contents, so that the owner only links them. One update can bring
more than a thousand geometries, and putting them in is the owner's work alone.

**To measure:** how many `PublishBounds` calls find nothing, how many values are owed an update, the longest member list, the versions' real size, and
whether engine code moves children to other slots without a hook.

### L3: jobs read versions

-   **A new object is in the index but not in the step that the jobs read** (hole 1). The main thread can attach between two lane steps. *Fix:* a step
    records the position of its cut, and a job needs a step at or past its publication's position; strict runs assert it. A take makes
    a small step version for new entries, so a publication never waits for a lane step.
-   **A changed placement or shading isn't among a step's changes** (hole 2). Today a key or an event makes its row due. A job that reads a step could use the
    key up on the old value, and the object would stop there. *Fix:* placements and shading go into the step's list of changes, and the job
    marks its rows from that list. Keys and events for rows whose values come from the step are then ignored.
-   **"Settled" is worked out by the reader** (hole 3): the second read of a placement with no write between answers "not moving". A version can't
    remember reads. *Fix:* the lane owns this state. A placement written for step N changes again in step N+1 unless a newer value came, and is listed
    both times. A job that samples a row twice from one step settles the row itself.
-   **Ended entries go while plans still name them** (hole 5). *Fix:* an entry goes when no older attach can still come, no publication or kept set
    that can still be adopted names it, and it has been out for 60 seconds, as now. It keeps its former owner, which walking up no longer finds,
    and holds no engine reference meanwhile.
-   **The portal judge remembers its answers** by a number that a hook moves. With an index a moment behind it would file an old answer under the new
    number. The number must come from the version that was read. `LocalLightCull::NoteStructure` needs the same, and so does the note to
    the primary cull that gates changed, which moves to the lane.
-   **An object that isn't there yet** is a state of its own for the judge: it tests nothing and the object is drawn.
-   **`SeedKept`** both asks which records exist and stamps them, so it becomes a message and a question.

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
