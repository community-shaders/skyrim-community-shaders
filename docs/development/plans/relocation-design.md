# Relocation and re-recording: design (version 5, 2026-12-11)

Version 5 records the user's decisions on version 4 (section 13), which is approved for implementation:
- The relocation submission was to go just before post-processing. After the steer on history writes and the independent
  review (3.9), phase 1 keeps it at the frame boundary, drained first, and the placement is revisited with post overlap
  (3.8).
- `ContentLifetime` is mandatory in BasicRHI and ORG (5.2).
- The guest look-up cost is attributed, with no limit (8.2).
- The review's findings are folded in (3.9), and the steer "every resource versioned" is assessed (section 14).

Implementation is on `feat/buffer-relocation` (worktree `wt-b`, base 053caa4f1d), in the order of section 12. Streamed
texture windows move as re-versions, and the relocation batch is one submission: `window-relocation.md`.

Version 4 introduced graph-scheduled copies. The user accepted the third pass up to its copy step. The change in this pass: relocating resources are in use by the
render graph, and the graph manages their layouts, states, queue ownership and hazards. So their copies are scheduled
through the graph's own admission and ledgers, not on a copy queue with a timeline of its own.

The split:
- **The async worker** plans the moves and prepares the new locations: allocations, resources, views and descriptor
  slots, all ready to switch to. It records and submits nothing.
- **The copies** go into the render graph's submission stream as a relocation submission (section 3).

## 0. Summary

**One rule, unchanged: a move never invalidates anything in place.**
- A move makes the new location next to the old one.
- The old range stays held, and stays correct, until every user has let go.
- Users switch at their own frame points, and no record naming a freed range or stale contents is ever submitted.

**Where the copies go: the relocation submission.** A copy of an arbitrary set of buffers and textures goes into the
graph as one **external-client submission at the frame boundary, after a drain of the submission thread** (3.8). ORG already has this path
(`Service::SubmitCopies`, `Relocation.cpp:444-511`). It is admitted at submission against the runtime's shared ledgers:
- the state ledger, which holds each backing's current state and layout;
- the access ledger, which holds each backing's writers and readers on every queue;
- the alias ledger.

From them the submission gets, for each resource:
- its current layout and state, at the moment it is inserted;
- the waits on every earlier access on every queue;
- its exit state, committed for the passes that follow.

**Nothing compiled is recompiled or re-recorded:**
- Later graphs' entry handoffs are re-prepared from the ledger, which is a lookup.
- Graph bodies and kept recordings are unchanged.
- A kept recording that bakes the old backing keeps running against it until it is replaced. It is ordered after the copy
  by the same ledger.

Section 3.2 compares the four candidate entry points.

**No overlap with other queues, by construction (section 4):**
1. The copy declares each old backing **exclusive**: it is recorded as a writer, even though it only reads. So the
   relocation submission waits for every earlier reader and writer on every queue, and every later access on any queue
   waits for it.
2. A **queue fence** surrounds each relocation submission in native mode: it waits for the latest submitted work of every
   registered queue (the uploader's included), and the graph queues wait for it before their next work. This also covers
   undeclared readers, such as immutable engine resources read through bindless slots or addresses. Guest has no
   fence-before (3.9, finding 2); the fence-after (graph queues wait for the batch before the moves are adopted) and the
   batch's closing full memory barrier are on in every mode (window-relocation.md, "Ordering against undeclared readers").
3. **Resources whose users are outside the ledgers are never candidates:** imports, the ForeignDraws side device's ring,
   destinations of uploads still in flight, mapped memory, and DXVK's own storage outside F1.

A development check, `org.relocation_overlap_check`, verifies every relocation submission against per-queue vector clocks
kept at admission. It fails loudly, naming the resource, pass and queue.

**What carries over from the third pass, re-checked against graph-scheduled copies:**

| Part | Status |
|---|---|
| The async worker | Kept, for planning and preparation only. Its BasicRHI changes stand (`FinishMove`, per-block open-move counts, a cursor that tolerates removed blocks, a bounded planning lock). |
| The adoption point (`Service::Commit` at the frame boundary) | Kept. It now submits the copies and switches in the same commit. |
| Old ranges freed through the publication and lease path | Kept |
| `ContentLifetime` and history copies | Kept and simpler: every copy, history included, is in the relocation submission, so the content serial is dropped (section 5). |
| F1 | Kept and firm. The accept goes through the same exclusive-access submission (section 8.3). |
| The sealed-write check | Kept: the ledger check and the writable-view check; the serial-based part is dropped (section 10). |
| The copy-queue throttle | Replaced by a graph-side copy budget per commit (section 6). |

## 1. Evidence (unchanged)

### 1.1 Defrag runs

Native Vulkan, `vram-defrag` (flight, then `coc WhiterunDragonsreach`), `org.defrag` on, 1080p.

| Run | What changed | Dragonsreach campaign | Blocks | After |
|---|---|---|---|---|
| `bm-base-nvk` | buffers not moving (as shipped) | 265 moves, 67.3 MB, 24.6 ms of passes | 46 -> 46 | 200 old ranges held |
| `bm-buf-nvk` | `moveBuffers=true`, `org.mismatch_fatal=0` | 486 moves, 162.5 MB, 34.3 ms; 253 buffers with device addresses moved | 46 -> 46 | DCLF "addresses current false" 3.3 s later; **device lost (invalid read at 0x63f2000)** 2.5 s after that |

- **What pins blocks:** Pinned allocations hold the blocks open: engine geometry (about 2,200, Pinned by `WrapBuffer`),
  the mapped staged uploads and frame arena (67 MB), and the engine targets.
- **The device loss:** a buffer was moved in place and its old range freed while DCLF tables still named it.
- **Per-move CPU of today's passes:** 49-113 µs, including planning, resource creation, the copy target and the switch.

### 1.2 Copy cost (measured in the third pass)

Standalone Vulkan benchmark on the RTX 5080, GPU timestamps, median of 25, measured while another lab session's Skyrim
ran. Source: `C:\Users\matth\source\repos\SARP\external_refs\org-port-worktrees\_notes\relocation-copybench.cpp`.

| Copy | Graphics queue | Copy queue |
|---|---|---|
| buffer 16 MB | 0.035 ms (448 GB/s) | 0.130 ms |
| defrag mix, 15.4 MB in 30 regions (4 KB-4 MB) | 0.062 ms (248 GB/s) | 0.152 ms |
| defrag mix, 162.6 MB in 219 regions (Dragonsreach-sized) | 0.619 ms (256 GB/s) | 1.596 ms |
| image 1920x1080 RGBA16F | 0.021 ms | 0.137 ms |
| image 1920x1080 RGBA8 | 0.017 ms | 0.071 ms |

Copies on the graphics queue, which is where the relocation submission runs, are 2.5-6x faster than on the copy queue.
A whole Dragonsreach-sized compaction is about 0.6 ms of graphics-queue time.

## 2. What bakes a resource today: survey (unchanged)

Kinds: (R) ORG command recordings, (D) GPU data CS writes, (C) CPU caches of native identity. File references are under
`wt-b`.

### 2.1 ORG (R)

| Object | Bakes | Kept in step today |
|---|---|---|
| Persistent recording (`RenderGraphPersistentState.h:212-261`) | Root-constant bindless indices (`RecordingContext.cpp:60-105`); raw handles; barriers | Holds publication bindings, which own allocation leases. `PersistentRecordingBackingsCurrent` checks them against `MovedFrom` once the journal head moves (`RenderGraphPersistentTickets.cpp:272-300`), with 16 generations kept. |
| Kept lists: Recordings / InlineLists / Handoffs | Lists by key; handoff barriers on handles | Recordings and inline lists go with their recording. The handoff cache is keyed by `frame.backings.Id()` (`PersistentGraph.cpp:1877-1924`). |
| Revision candidates (DCLF epochs) | As above | Admitted without a backings check (`RenderGraphPersistentTickets.cpp:191-214`; `GraphHost.cpp:3570-3576`) |
| External client `PublicationCache` | Barriers only; body recorded every submit | Key includes generation and handle |
| Publication / bindless-view caches | Per generation | Forgotten at Adopt. The lingering list holds the old range while a token lives. |
| Versioned slots and twins (`VersionedBuffer.h:55`, `VersionedTexture.h:26`), frame revisions | A version is a backing | A new version is prepared ahead and adopted at a revision. The old version retires behind its frames. |
| Async epoch tickets (`persistent-epochs.md`, "Async epochs") | Recorded about one frame ahead against the backings current then | Body reuse holds while "every binding's backing handle" is unchanged |

### 2.2 DCLF (D, R, C)

| Item | Names | Kept in step today | Under this design |
|---|---|---|---|
| Geometry slots `vertexAddress/indexAddress/vertexRef/indexRef` (`Walk.cpp:927-932`); `DrawSequence` refs and DGC `indexBufferAddress` | Engine VB/IB | ORG-owned: Pinned. DXVK: Hold -> `NoteRelocatedGeometry` (`Walk.cpp:2109`) | Static, switched in place, lazy follow |
| Scene-set versions (frame values, row sets, face positions, shadow draw args) | `GrowableBufferSet` versions | Slot read by shaders; addresses also baked (`Recorder.cpp:222`, `ShadowRevision.cpp:162`, `FrameValues.cpp:3308`). Reseal on `NoteBuffersMoved`. | Persistent, re-version (`RequireNewer`, same size) |
| Payload parts, latches, frame records, view batches, `FrameDeviceBuffer` | PerFrame pools | Pinned in PerFrame blocks | stays in its own blocks |
| Epoch recordings (`Assemble.cpp:144-340`) | ORG recordings | Re-recorded when the versions fragment changes | follow their versions |
| Readback count wrap | ORG buffer -> D3D11 | Pinned | re-version, or a native record follow |

### 2.3 CS outside DCLF (C, R)

| Item | Bakes | Kept in step today | Under this design |
|---|---|---|---|
| `WrapBuffer` | Native handle and address | Pin | Native: the record observes and follows. Guest geometry: not wrapped (EngineBuffers off). Guest exported buffers: F2. |
| `WrapGraphTexture`, engine textures | Image and context import | `FollowGraphTextures`/`FollowRelocations` | notified instead of scanned |
| Native-owned engine targets (`GraphResources.cpp:437-454`) | Wrap and image | Pin (VUID 09592) | re-version through the twin's revision |
| `BufferRefOf`/`DeclaredRefOf` | `{viewSlot, byteOffset}` | FollowAtIdle | Static: new slot at the switch, old slot held. Written: new version. |
| Feature passes | Bindless index at record | Segment re-record | Re-record with the old backing held |
| `IndexCache`, `ShaderResourceIndex`, `ImageRegistry`, `ImportBufferRef`, ImGui twins | Index, VkImage, VkBuffer | Journal / native rekey / Pin | Observers |

### 2.4 Guest (DXVK)

- `dxvkTrackInteropResources` (`d3d11_org_interop.cpp:560-667`) pins GPU-written resources (`DXVK_ORG_TRACKED_PINNED`).
  F1 replaces this pin.
- DXVK moves `canRelocate()` buffers through its own defrag and reports them through `pollInteropRelocations2`.
- `DxvkSource` Hold holds the old storage until the registration drops. Follow handles textures only.

## 3. Copies in the graph

### 3.1 How ORG compiles and caches today (what an insertion must respect)

- **Compiled graphs (`GraphCompiler.cpp`).**
  - A compiled graph is a `Schedule` of batches per queue.
  - Its body barriers use only states the compiler knows, so a recorded body can be reused.
  - Per batch it keeps boundary accesses: the first access to each subresource cell, and whether that access writes
    (`incomingBoundaryAccessesByBatch`, `GraphCompiler.cpp:1011-1056`).
- **Admission at submission** (`job-graphs.md`, "Admission at submission"; `ResourceSequencer`). Under one sequencer lock,
  each execution:
  1. reads each import cell's state and the points of its last writer and readers;
  2. records per-batch entry and release handoff lists;
  3. submits with waits on those points;
  4. commits its exit states and signals.
- **The three ledgers** (`ExecutionState.h`):
  - `BackingStateAdmissionLedger`: state and layout per cell, last committed on which queue, with predictions so a
    repeated frame skips re-preparing its entry plan;
  - `BackingAccessAdmissionLedger`: writers and readers per cell on every queue. A read waits for writers. A write waits
    for writers and readers. A layout-changing read is a "transitioner", recorded as a writer (`job-graphs.md`
    item 4).
  - `AliasAccessAdmissionLedger`: occupants of placed alias-heap ranges, which conflict even read-read.
- **Ledger keys.** Ledgers are keyed by concrete backing identity. A backing switch therefore changes which cells a graph
  imports without changing the graph.
- **Kept recordings and async tickets** bind backings at record time:
  - Persistent recordings keep running against their bound (old) backing until the replacement is ready, and their
    publication holds that backing.
  - Tickets are recorded about one frame ahead.
- **Alias plans and frame placement:**
  - Placed (aliased) backings have no relocation record of their own (`Relocation.cpp:306`), and frame placement owns
    their placement.
  - The alias heaps are allocations that ORG does not track (NoRecord) in the defragmenter.
- **External clients (`ExternalClient.h`):**
  - A submission lists its accesses. The client builds the barriers and queue waits from the ledgers, records the
    submission's states, and is admitted in submission order with the graphs.
  - `Record`/`SubmitRecorded` split recording from admission.
  - `entryFullBarrier` covers a queue shared with DXVK.
- **The relocation batch today** (`Service::Commit`, `SubmitCopies`):
  - one external-client submission on the graphics slot, before the frame's first graph submission;
  - each backing is declared in `Common` (the old one exclusive), and barriers inside the batch take each pair to
    `CopySource` and `CopyDest` for the copies and back (`window-relocation.md`), so the next user starts from `Common` and
    waits for the batch. Until then a second, barrier-only submission took each new backing to `Common`.

### 3.2 Entry points compared

| Entry point | Gets current state right? | Leaves the expected state? | Forces a recompile of | Cost | Verdict |
|---|---|---|---|---|---|
| **A. A reserved relocation pass in every compiled graph** | Only if the pass's accesses are known at compile time. They are an arbitrary set that changes every batch. | yes | every graph whose reserved pass's resource set changes, every batch. A pass with accesses opaque to the compiler would break body barrier planning instead. | a recompile per graph per batch, or an unsound opaque pass | Rejected |
| **B. A submission at the frame or epoch boundary, between graphs** (an external client) | Yes: admission reads the state ledger | Yes: the client commits each backing's exit state, and later graphs' entry handoffs start from it | Nothing. Later graphs re-prepare their entry plan for the cells that changed (the state ledger's predictions fail for those cells only): a lookup and a few barriers, no compile, no body re-record. | one submission per adopting frame, plus entry re-preparation for graphs that touch moved resources | **Chosen** |
| **C. Piggybacking on existing transition points** (put the copies into a graph batch's entry handoff list) | yes | yes | nothing | saves one submission, but puts relocation into every graph's admission and needs both backings bound in a graph that never declared them | Rejected for now; B already pays only one submission per adopting frame |
| **D. A pass recorded at submission time, with barriers from the tracked state** | yes | yes | nothing | This is how the external client works: the body is recorded first and the barriers are built at admission. So B is D placed at the frame boundary. | Same as B |

**Chosen: B/D, the existing relocation submission, extended.** The extensions are below.

**Where it sits: see 3.8.** In version 4 it was the frame boundary. Version 5 moves in-place moves to just before
post-processing, and keeps re-version copies at the version's adoption.

### 3.3 The relocation submission: one per adopting commit

The commit takes one prepared batch from the worker's ready list (section 3.6) and builds one external-client submission
on the graphics slot. Its accesses:

| Backing | Declared state | Hazard class | Why |
|---|---|---|---|
| each old backing | `CopySource` (layout: the resource's current read layout if a copy can read it without a transition, else `CopySource`) | **exclusive**: recorded as a writer in the access ledger | It waits for every earlier reader and writer on every queue, and every later access on any queue waits for it (section 4) |
| each new backing (`CopyTarget`) | `CopyDest`, discard, entering from Undefined or Common (`CopyTarget` seeds it) | write | a fresh backing: its cells have no history |
| each history and persistent copy (section 5) | as above | as above | the same mechanism |

The body records the copies; `SubmitCopies` already has these loops. A second, barrier-only submission moves each new
backing to its **resting state**. That is `Common` today. The design changes it to the state the resource's next users
expect, taken from the old backing's state-ledger entry before the copy: the read layout a Static texture rests in, or
`Common` for buffers. Then the first graph after the switch usually needs no transition at all.

**The external client needs one addition:** `ExternalClient::Access::exclusive`. It treats the access as a write for the
access ledger: waits on readers and writers, and commits as a writer. The state stays `CopySource`. This is a few lines in
the client's admission, in the same place transitioners are recorded as writers.

**As implemented:** the batch goes through `ExternalClient::SubmitExclusive`. It reads the barriers and waits from the
ledgers' cells of the batch's backings and commits them back, so nothing is compiled. Both backings of a pair are taken
exclusively, enter in `CopySource` and `CopyDest`, and rest in `Common` after the batch's own closing barriers. There is no
second submission (`window-relocation.md`, "Pickup cost at the frame boundary").

**After the submission, in the same commit:**
1. the worker's moves finish (`FinishMove(CopyRetain)`);
2. the backings switch (`Adopt`): the descriptors rotate to the slots the worker already wrote, and the old slots are held
   by descriptor leases;
3. the journal is written and observers are notified (section 7);
4. old ranges go to the lingering list.

None of this waits on the GPU. Later work that uses a moved resource waits on the submission's signal through the ledger
(new backing: a reader waits for the copy as a writer; old backing: every access waits for the copy, which is recorded as
a writer). The queue fence adds the same wait on every queue (section 4).

### 3.4 Current layout at insertion, and the state the next passes expect

- **Old backing:**
  - Admission reads its current cells from the state ledger, whatever layout and queue the last user left them in,
    including a release on another queue's family (Vulkan) or a D3D12 compute or copy queue's `COMMON` exit.
  - It records the handoff into `CopySource`, as the graph's own entry lists do.
  - For textures resting in a layout the copy can read without a transition (D3D12 `GENERIC_READ` common layout,
    Vulkan `GENERAL`), no transition is recorded.
  - Static textures rest in such a layout once sealed (section 4.2).
- **New backing:**
  - It enters from Undefined (a texture) or Common (a buffer), with discard, and is written as `CopyDest`.
  - It leaves in its resting state, which the barrier-only submission commits to the state ledger.
  - The first graph after the switch imports the new backing key and finds that state in the ledger: an entry handoff
    if it needs another state, nothing if it does not.
- **Bindless descriptors:**
  - The worker wrote the new slots' descriptors for the resting layout.
  - On Vulkan, a slot that a pass uses through the ledger's declared layout is unchanged.
  - Undeclared bindless reads exist only for Static resources, which never leave their resting layout.

### 3.5 Alias plans, placed resources and kept recordings

- **Placed (aliased) backings and alias heaps are not relocation candidates.**
  - They have no record (`NoRecord`) and are filtered out at planning, as today.
  - Frame placement moves them itself, by placing a new version of the slot. The alias ledger orders that against the
    other occupants of the bytes.
  - So the relocation submission never touches the alias ledger, and an aliased resource's bytes are never copied
    underneath another occupant.
- **The new range's previous occupants:**
  - A destination range comes from the allocator. Its earlier occupant was freed only after its own retirement (deferred
    free behind the GPU frontier, `TrackedAllocation`), so no submitted work still uses those bytes.
  - The overlap check (4.3) and the poison mode (9.2) verify this assumption, since a violation would be silent.
- **Kept recordings and tickets that bake the old backing:**
  - **Static resources:**
    - A recording or ticket made before the switch keeps the old backing (its publication holds it) and keeps reading
      it. Contents are identical.
    - Its accesses are keyed by the old backing in the ledgers, so they are ordered after the copy, which is recorded as
      a writer of the old key.
    - The replacement recording is made asynchronously after the notice (section 7). The old range goes when the last
      recording drops its publication.
  - **Written resources:**
    - These are never switched in place, because a kept recording that writes the old backing after the switch would lose
      its writes.
    - They move by re-version (section 5.2): frames adopt the new version only at a revision whose recordings already
      name it. Async tickets follow the revision as they do today.
    - The re-version's contents copy goes into the relocation submission of the commit that adopts the version.
  - **Handoff caches** keyed by `frame.backings.Id()` miss on the new backing set and are rebuilt. Their key already
    includes the backings.

### 3.6 The worker: planning and preparation only (revised)

Kept from the third pass, without the copy and submission steps:

1. **Plan:** `BeginPass` with a cap (64 moves or 32 MB, matching the budget in section 6). The BasicRHI changes stand:
   - `FinishMove(index, operation)`, so moves finish one at a time and adoption is O(completed moves);
   - per-block open-move counts, so empty-block release no longer waits on an open campaign;
   - a block-set generation, so the Full cursor survives removed blocks;
   - a bounded planning lock, measured, with a snapshot planner only if the lock holds exceed about 100 µs.
2. **Filter**, with atomics and short `try_lock` windows:
   - class, owner, current record and generation;
   - the source publication, captured to hold the source lease;
   - the exclusions of section 4.2.
3. **Prepare on the worker:**
   - the placed resource at the destination;
   - its views;
   - its **descriptor slots**, allocated and written. `DescriptorHeap` allocation is already locked, and a slot nobody
     references yet can be written from any thread;
   - the copy target and its copy regions;
   - nothing recorded and nothing submitted.
4. **Publish** the prepared batch to the SPSC ready list. One batch is in flight per allocator.

**Re-checked:** the worker now creates no command lists and touches no queue, ledger or timeline. Its outputs are CPU
objects plus allocator state, and they are validated again at adoption (3.4 of the third pass, below as 3.7).

### 3.7 Freed, written or re-versioned before adoption

| Event between preparation and adoption | At adoption |
|---|---|
| Resource freed | Owner gone: `FinishMove(Ignore)`. The new resource, views and slots are released, and the publication drops. |
| Re-versioned or resized | The record is no longer current, or the generation changed: discard |
| Written (Static) | Fatal in development builds (the sealed-write check, section 10) |
| Written (Persistent, Written) | Nothing to check. The copy happens at the switch, ordered after every earlier write by the ledger. That is why the third pass's content serial is gone. |
| Class changed to Pinned, or an upload started (4.2) | discard |

A discard costs only the preparation. Nothing was submitted.

### 3.8 Placement: the frame boundary (version 5, after the review)

**What was decided, and what changed.** The user's decision was "just before post-processing", so that post-processing
can later overlap the next frame. The steer added that post-processing writes history after that point. The independent
review (`_notes/relocation-review-1211.md`, 3.9) then showed that most of the requirements of a mid-frame commit are
new work. So phase 1 keeps the commit **at the frame boundary**, where `SealSubmitted` already runs it (the steer's
fallback), and the placement is revisited when post overlap is built.

**Why not before post-processing now.** A commit at `TapPoint(SegmentId::Post)` would need, before any move:
- a drain of the submission thread and `FrameAnchors::BeforeGpuWork` mid-frame (finding 1);
- the followers (`FollowBufferMoves`, `Native::FollowRelocations`) and DCLF's index caches run right after the commit,
  not at `SealPresented`, or post, UI and menu commands use a freed image (finding 5);
- the commit preconditions of `Relocation.h` broken: tickets prepared before the switch fail at submission or bind the old
  backing (finding 9);
- the steer's problem: only Static resources could switch there, because post writes history after the point.
At the frame boundary, findings 5 and 9 do not apply (3.9), the drain is one call, and nothing is prepared yet.

**The commit at the frame boundary, as implemented in phase 1:**
- `SealPresented` calls `BeforeGpuWork`, then `SealSubmitted`, which queues the seal and then calls
  `CommitRelocationsNow`.
- `Service::Commit` polls the sources. When it has relocations, it calls `CommitContext::beforeSubmit`, which is
  `GraphHost::DrainSubmissions("relocation commit")`. Every epoch of the frame is then admitted and on the device's queues,
  so the relocation batch is admitted after them, in GPU order. A frame with nothing to move does not drain.
- The fence (`CommitContext::fencePoints`, `GraphHost::Desc::relocationFence`) is read after the drain: every registered
  queue's latest submitted value from `Runtime::Frontier()`, the ORG upload queue included, but not the graphics queue
  itself. The copy submission waits for them. Afterwards each graph queue waits for the batch's last signal before its
  next work (step 2 of `Commit`).
- Native only: CS sets `relocationFence = state->native`. In guest the compute queue's and the uploader's work may wait for
  stream points DXVK has not submitted, so a batch in the stream that waited for them could wait on itself (finding 2).
  In guest the ledgers' exclusive waits order the batch alone.
- The old backings are taken exclusively (`ExternalClient::Access::exclusive`, finding 7).

**The stream-order closure is dropped.** Version 5 first proposed recording on the owner thread and queuing the admission
on the submission thread under an `AssignmentScope`. With the drain it is not needed: the drain makes the direct submission
on the owner thread stream-ordered, and it also removes the lock-order inversion of finding 11. It costs a render-thread
wait for the submission thread on frames that move. `TakeSubmitThreadStats` attributes it ("relocation commit"), and
phase 4 measures it.

**When post overlap is built.** The fence-before then also waits for post N's work on other queues at the N+1 boundary,
which serializes the overlap on frames that move. The options then:
- (a) drop the fence for queues that carry post work, relying on the exclusive waits;
- (b) commit at the pre-post point with the findings 1, 5 and 9 work done;
- (c) commit only every few frames.
The choice depends on how much overlap there is, and phase 4's measurement of the fence's cost.

**History and other written resources.** Unchanged from the steer: a written resource moves by re-version or at an idle
point, never by an in-place copy that a later write could miss. At the drained frame boundary every write of frame N is
admitted, so the exclusive copy is ordered after it. The remaining hazard is a ticket prepared ahead that binds the old
backing and writes it after the copy (finding 9 still applies to async epochs prepared one frame ahead). Section 14
covers how versioning handles it.

### 3.9 The independent review: each finding and how it is handled

The review (`_notes/relocation-review-1211.md`) checked version 4's no-overlap argument against the code. "Phase 1"
means the change is in the phase 1 commits.

| # | Finding | Handling |
|---|---|---|
| 1 | The commit does not drain the submission thread, so in guest ledger order differs from GPU order | **Fixed in phase 1:** `Commit` calls `beforeSubmit` (`DrainSubmissions`) before it records anything. `SealPresented` already calls `BeforeGpuWork` before the seal. The overlap check logs a commit with submissions still held (`submissionsAhead`). |
| 2 | A full device fence can deadlock in guest | **Fixed in phase 1:** the fence is native only (`Desc::relocationFence`, CS sets it from `state->native`). Guest relies on the exclusive waits, which only name submitted work. Decision 1 ("fence always on") therefore holds in native only; reported to the user. |
| 3 | The fence's queue list leaves out the ORG upload queue and DXVK's queues | **Fixed in phase 1 for ORG's queues:** the fence takes every registered queue's progress from `Runtime::Frontier()` (source "queue"), the upload queue included. Host timelines and external points are left out: their values may not be submitted yet. DXVK's internal queues are outside ORG; they touch only DXVK storage (4.2), and guest has no fence. The upload queue gets no fence-after: only its submitter thread may submit there. The uploader rule below covers it. |
| 4 | The copy-queue uploader works outside the ledgers; a "skip in-flight uploads" check races | **Detected in phase 1, fixed in phase 4.** The overlap check notes each resource the uploader records a copy of (`NoteUploadRecorded`) and checks again before the submission (`NoteUploadSubmitted`). It logs a copy of a resource whose move is not done on the GPU, and a copy recorded before a move and submitted after it. The fix is a lock-out held from the candidate check through the switch: a per-resource atomic upload count, raised when an upload is queued and lowered at its ticket's completion, plus a "relocating" bit the uploader checks under the same atomic. A resource with either set is not taken; an upload to a relocating resource waits for the move. Today's candidates (sealed resources) receive no uploads after `Seal`. |
| 5 | Followers run only at `SealPresented`; native records and DCLF index caches would use a freed old image | **Does not apply at the frame boundary:** in `SealPresented` the followers run right after `SealSubmitted`, before anything records. It applies to any mid-frame commit (3.8). Section 14: with versions, a follower that is late reads a pinned old version, not freed memory. |
| 6 | Raw bindless indices written into GPU data are not covered by leases | **Holds at the frame boundary only for data consumed within the frame it was written.** The frame's consumers are submitted before the commit (drain), so the retirement frontier covers them. Data written for the next frame before the commit, or kept across frames (DCLF's scene set), must follow the journal. DCLF does so (`GraphAnswers::Refresh`). Phase 4 audits every CS writer of raw indices before moving any resource they name. Section 14 adds a version pin per frame for writers that cannot follow. |
| 7 | `ExternalClient::Access` has no exclusive flag; CopySource counts as a read | **Fixed in phase 1:** `Access::exclusive`, lowered as a write (cache key and lowering), and set on every old backing in `SubmitCopies`. The overlap check verifies at admission that the batch's waits cover every earlier access the ledger holds on another queue (`ExternalClient::SetExclusiveCheck`, `BackingAccessAdmissionLedger::CollectAccesses`). |
| 8 | The defragmenter's backing locks, `ReleaseHold` and the `EndPass` window are tied to one thread | **Design change for phase 4.** The worker never takes backing locks and never opens an allocator pass. It plans from the allocator's statistics and prepares plain new allocations, resources, views and slots. `Prepare`, the hold and `EndPass` stay in one owner-thread commit, as today. Copies are recorded in the commit, not ahead, so the backings they name are the ones the commit checked (`fromGeneration`). Section 14 makes the prepared location an immutable version. |
| 9 | Commit preconditions break mid-frame | **Does not apply at the frame boundary.** It still applies to written resources and tickets prepared one frame ahead (3.8): phase 5 moves written resources only once no prepared ticket names the old backing (section 14). |
| 10 | A CPU wait in `SubmitRecorded` when the client is full | **Mitigated in phase 1, fixed in phase 4.** The commit is drained, the batch is two submissions, and the graph client keeps 64 in flight, so the wait needs 63 earlier external-client submissions in flight. Phase 4 gives relocation its own client with capacity 256, as CS's external work does, or checks capacity before polling. |
| 11 | Lock-order inversion between the backing lock and the client mutex | **Does not apply after the drain:** the submission thread holds no work, and only the owner thread uses the graph client during the commit. Phase 4's worker takes no backing lock (8). |
| 12 | Adopt swaps in place for every class; written resources are not versioned | **Confirmed.** Re-versioning written resources is new work (phase 5). The user's steer, versioning every resource, is assessed in section 14. |
| 13 | Pinned native exports are protected by convention only | **Kept as a filter rule** (4.2). Phase 4 adds a check: a candidate with a D3D11 twin or a native record is an overlap-check failure. |

**Also found in the code (not in the review):** the step-2 wait-only submissions (`queue.Submit({}, waits)`) order later
work on D3D12, but not by the Vulkan specification: a semaphore wait covers only its own batch. The fence-after relies on
that step, so on Vulkan it is best effort until phase 4 carries the waits into each queue's next real submission. Sync
validation (9.1) reports any hazard it leaves.

## 4. No overlap with other queues

### 4.1 The guarantee, by construction

Two mechanisms, both at admission under the sequencer lock, so no convention is involved:

1. **Exclusive accesses in the ledger (declared users).**
   - The copy declares each old backing exclusive and each new backing written.
   - At admission, the access ledger adds waits for every earlier writer and reader of those cells on every queue: the
     write rule.
   - At commit it records the copy as a writer of both keys. Every later access on any queue (a graph batch, an async
     compute pass, a ticket recorded earlier against the old backing, an external client) then waits for the copy's
     signal: the read rule and the write rule.
   - This holds for both locations, old and new, and for any queue the runtime knows.
2. **The queue fence (undeclared users).**
   - Static resources are read undeclared: engine geometry through device addresses, immutable engine textures through
     bindless slots. `UndeclaredAccess` exempts immutable resources, so the ledger does not see those reads.
   - So the relocation submission also waits for the latest submitted value of every other graph queue (compute, and
     ORG's copy slot if graphs use it). This uses the client's `waits` parameter.
   - Each of those queues then waits for the submission's signal before its next work. That is `Commit`'s existing
     step 2 (`Relocation.cpp:576-588`), now keyed to the submission.
   - So no work on another graph queue runs concurrently with the copy, declared or not.
   - **Cost:** on an adopting frame, the previous frame's async compute tail may not overlap the copy (at most about
     0.1 ms at the section 6 budget). Phase 4 measures the effect on frame time.

### 4.2 Users outside the ledgers: never candidates

| User | Rule | Enforced at |
|---|---|---|
| **CopyQueueUploads** (the copy-queue uploader) | Writes only `WorkerOwnedDestination`s: pooled leases, fresh textures and pending versions the graph has not used yet (`StreamingUploadTypes.h:134`). A destination gets an atomic in-flight upload count, raised when an upload is queued and lowered when its ticket completes. A resource with a nonzero count is not a candidate. | Worker filter and adoption check. In development builds, queueing an upload to a resource with a relocation in flight is fatal. |
| The uploader is outside the fence | On purpose: fencing on it would tie the frame start to streaming progress | the rule above |
| **Async compute and graph copy-slot passes** | In the ledgers (4.1, part 1) and the fence (4.1, part 2) | admission |
| **External clients** (uploads, readbacks, swapchain, DCLF's own) | Admitted through the same sequencer and ledgers | admission |
| **DXVK's own submissions (guest)** | DXVK storage that ORG imports moves only by DXVK, under F1, at a stream point ORG accepts (section 8.3). ORG-owned resources that DXVK wraps (engine targets, exported buffers) move only by re-version with F2 at the version's adoption, in the frame's first stream entry. DXVK uses them only on the graphics queue in stream order, and the relocation submission sets `entryFullBarrier` on that shared queue. DXVK's own async queues touch only DXVK storage. | F1 and F2 entry points; `DxvkSource` asserts `OffStreamQueuesIdle` for the import at accept time |
| **ForeignDraws side device** | Its ring textures are imports of side-device memory, and the plugins' resources live on the side device. Neither is an ORG allocation, so neither can be a candidate. | The filter rejects every import and `ExternalImmutableShaderResource`, as `Prepare` does today |
| **Mapped memory** (frame arena, staged uploads, dynamic ring, readback) | Its own memory group; never moves | the filter |
| **Attached API representations** (D3D11 wraps over ORG resources) | Moved only by re-version, at the representation's own follow (native: `FollowMovedImage`; guest: F2) | the filter excludes them from in-place switches, as today |

### 4.3 The check: `org.relocation_overlap_check` (development builds)

**Phase 1 implements** (`ORG_RELOCATION_OVERLAP_CHECK`, `Service::SetOverlapCheck`). Each miss is logged as an error, the
first 32, and counted (`Service::OverlapMisses`, `ORG.Relocation.OverlapMisses`):
- **Admission order:** a commit with submissions still held on the submission thread after its drain (3.9, finding 1).
- **Cross-queue access before the copy:** at the relocation batch's admission, holding the sequencer, every earlier
  access the access ledger holds of each exclusive backing on another queue is reached or covered by a wait
  (`ExternalClient::SetExclusiveCheck`; findings 7, and check 1 below for declared users).
- **The uploader:** a copy recorded for a resource in the relocating set R whose batch the GPU has not finished, and a
  copy recorded against a backing that moved before it was submitted (finding 4). R lives under the service's existing
  `m_movedMutex`, so no lock is added. It is only touched while the check is on.

The rest of this section, the vector clocks and checks 2 to 4, is the full design for phase 4, when moves of more than
sealed resources start. The check should stay fatal-free in phase 1, logging only, so a run reports every miss.

The sequencer already sees every submission's queue, waits and signals under its lock. The check adds:

- **Per-queue vector clocks.** For each queue, the highest value of every other timeline it is known to have waited for,
  directly or through its own earlier waits. Each admission merges its waits into its queue's clock. That is O(queues²)
  per submission, a handful of integers.
- **The relocating set R.** For each move, from its relocation submission until its old range is released: the old and
  new backing keys, the submission's signal C, and the submission's clock at admission.
- **Check 1, before:**
  - At the relocation submission's admission, every access the ledger holds for an old or new key, on any queue, has a
    point the submission's clock covers.
  - Every other graph queue's latest submitted value is covered too (the fence).
- **Check 2, after:** at every later admission of a batch on a queue other than graphics that declares an old or new key
  in R, that queue's clock must cover C once its waits are merged. On the graphics queue, queue order covers it.
- **Check 3, undeclared:**
  - The fence must have been submitted on every other graph queue before that queue's next submission after the
    relocation submission. The sequencer checks that each such queue's first later submission carries a wait that covers C.
  - In CS, `UndeclaredAccess` taps of a resource in R from a non-graphics queue between the relocation submission and C
    are fatal.
- **Check 4, outside the ledgers:**
  - an upload queued to a resource in R;
  - a resource in R that is an import, mapped, or carries an attached representation;
  - an F1 accept or F2 retarget whose import has unretired off-stream work.
- **On failure:** fatal, naming the resource, the backing keys, the pass or client, the queue and the points.
- **Cost:** a hash-set lookup per declared access while R is not empty. R is empty outside campaigns.

## 5. `ContentLifetime` and history copies (simplified)

### 5.1 Survey of where it is stated today (from the third pass)

- **CS `GraphResources::Lifetime { Transient, History, Persistent }`** (`GraphResources.h:54`): 50 History sites, with
  Transient as the default.
- **The hand list `kPreviousFrame`** (`RecipeTable.h:437`, 32 names, "checked by hand").
- **Engine-target hand lists** (`EngineTargetDeclare.cpp:61-96`, `FramePlacedColour`): everything not listed is
  Persistent, which merges the history targets (the `_SWAP` parity pairs, `_PREVIOUS` targets,
  `kTEMPORAL_AA_UI_ACCUMULATION_1/2`, `kWATER_1/2`, `kMAIN_ONLY_ALPHA`) with targets that are only kept.
- **ORG `SetContentAcrossRuns`.**
- **ORG's inferred `PlacementUse::firstUseWrites`.**
- **DCLF's implicit persistence:** growable sets copy on growth, PerFrame pools are rewritten each frame.

### 5.2 Recommendation (unchanged) and its defrag meaning (simplified)

**Decision (version 5): mandatory in the main resource description.**
- **BasicRHI** (`rhi.h`): `enum class ContentLifetime : uint8_t { Unspecified, Transient, History, Persistent, Static }`
  and `ResourceDesc::contentLifetime`.
  - Resource creation (committed, placed and allocator-made) refuses `Unspecified` with `Result::InvalidArgument` and
    logs the resource's debug name. That makes the field mandatory for every raw BasicRHI creation, in every build.
  - BasicRHI only carries the value. ORG gives it meaning.
- **ORG:**
  - `TextureDescription::contentLifetime` is forwarded into the `ResourceDesc`, so a texture without one fails at
    creation.
  - The buffer factories take a required `rhi::ContentLifetime` as their first parameter: `Buffer::CreateShared`,
    `CreateSharedUnmaterialized`, `CreateUnmaterializedStructuredBuffer`, and the versioned buffers through their first
    version. A missing lifetime is then a compile error.
  - Every resource keeps its lifetime (`Resource::GetContentLifetime`).
  - `Seal` (`SetRelocationClass(ReadOnly)`) requires and sets Static.
- **CS:**
  - `GraphResources::Options::lifetime` loses its default and is forwarded. Its `Lifetime` values map one to one, plus
    Static for sealed resources.
  - One engine-target table replaces `FramePlacedColour`, and `kPreviousFrame` goes.
- **`org.lifetime_check`** (development builds) checks the declarations against `firstUseWrites`.

**Phase 2 as implemented:**
- **BasicRHI:** as above. The D3D12 and Vulkan committed and placed creation paths refuse `Unspecified`; the
  allocator places through them. The helpers (`Buffer`, `Texture`, `Tex2D`, `Tex3D`, `TexCube`) take the lifetime as
  their first parameter, so a raw helper call without one does not compile.
- **ORG:**
  - `TextureDescription::contentLifetime` is its first field. `PixelBuffer` refuses `Unspecified` at construction with
    `std::invalid_argument` naming the size and format, so a texture is refused before any creation is attempted.
    `PixelBuffer::TryGetRHIResourceDesc` carries the lifetime, so interop and shared-alias placements made from that
    description keep it.
  - `GpuBufferBacking::CreateUnique` takes the lifetime first. `BufferBase` keeps it and every backing it makes
    (growth, resize, async resize) is created with it; a buffer without one throws naming the buffer.
  - The resource keeps the lifetime in an atomic (`Resource::GetContentLifetime`, `SetContentLifetime`) because
    `Seal` changes it on the render thread while the relocation service reads it.
  - ORG's own internal resources are Transient (upload and readback rings, staged uploads, frame arenas, poison
    buffers, statistics readbacks, alias size queries) or Persistent (latch blocks). Contributor resources map
    `ORG_RG_RESOURCE_TRANSIENT` to Transient and `ORG_RG_RESOURCE_PERSISTENT` to Persistent. The HZB is History.
- **CS:**
  - `GraphResources` maps its `Lifetime` one to one (`ContentLifetimeOf`) into textures, twin export images and
    buffers. `DescribeTexture` and `ImageDescOf` take the lifetime first.
  - Engine targets and native-device images are Persistent for now: the engine-target table that would split History
    from kept targets is deferred (below). Persistent is the conservative value, since it always copies.
  - Imports of images CS does not own (Scaleform reads, FrameAnchors imports) are Persistent.
  - `Seal` (`Relocation/Holders.cpp`) sets Static, and refuses to seal a resource declared Transient or History,
    with a warning. Static is metadata on the resource; the device description keeps the creation value.
- **Deferred to phase 3, where the copies use it:** removing the `Options::lifetime` default, the engine-target table
  replacing `FramePlacedColour`, removing `kPreviousFrame`, and `org.lifetime_check`. None of them changes what phase 2
  checks (that every creation states a lifetime); they change which value some resources state.

**Phase 3 as implemented (the deferred items):**
- **`Options::lifetime` has no default.** Its type (`GraphResources::RequiredLifetime`) has no default constructor, so
  `Options{}`, a default argument and an initializer without `.lifetime` do not compile. The seven sites that relied on
  the default now state Transient, which they were.
- **The engine-target table** (`EngineTargetDeclare.cpp`, `ColourLifetime` and `DepthLifetime`) replaces the
  `FramePlacedColour`/`FramePlacedDepth` hand lists. Transient: the frame-placed copies, the G-buffer, `kSHADOW_MASK`,
  `kSNOW_SWAP` and the post-Z-prepass depth copy. History: the targets a later frame reads (`kMAIN_COPY`, TAA
  accumulations, the water and SAO pairs, refraction normals, underwater mask, the previous volumetric lighting). The rest
  stay Persistent. Transient applies in native mode only; guest keeps Persistent.
- **`kPreviousFrame` is gone.** The schedule trace carries each resource's `acrossFrames` (its content lifetime is
  History, Persistent or Static, `ScheduleTrace::Resource`), and ORG's read-order check exempts such a read from
  `LaterWriter`. A Transient read before its writer is a finding, fatal in development builds, as an undeclared name was.
  Imports (`ExternalTextureResource`, `ExternalBufferResource`, `ExternalBackingResource`) are Persistent unless the
  importer's description states a lifetime.
- **`org.lifetime_check`** (`ORG_LIFETIME_CHECK`) runs inside the same read-order check. It cannot use `firstUseWrites`
  as planned, because that comes from the frame placement, which is off in every lab config. It logs each resource kept
  across frames whose first use in the frame writes it without reading it, so a Transient lifetime would do. A Transient
  resource read first is already a `LaterWriter` finding.
- **The sealed-write check** is section 10, as implemented there.

A creation site the conversion missed fails loudly the first time it runs, never silently.

Because every copy now runs in the relocation submission, ordered after all earlier access by the ledger, the lifetime
answers only two questions:

| Lifetime | Copy? | Switch |
|---|---|---|
| Static | yes | in place (lazy follow), at the commit |
| Persistent, History, Unspecified | yes | re-version: the copy is in the relocation submission of the commit that adopts the version |
| Transient | no | re-version with no copy. Frame-placed transients are not defragmented. |

**History copies are graph-scheduled already:**
- The third pass put them in the relocation batch of the adopting commit, which is the same external-client submission.
  They are now one mechanism with the Static copies, and share the budget.
- Ordering after the last write comes from the ledger: the copy reads the old version exclusively, so it waits for frame
  N's writers on any queue.
- Ordering before the next read comes from the ledger too: frame N+1's first reader of the new version waits for the copy
  as its writer.
- The cost is about 0.02 ms per 1080p target (1.2).
- The content serial and the Persistent "last-write wait" of the third pass are dropped.

**Clear Transient candidates (for later; not acted on in phase 4).** The lifetime check lists about 420 resources written
before they are read in a frame. Most need a look at each site. These are clearly Transient: they are rebuilt from scratch
every frame, so a move never needs to copy them:
- the local-exposure chain (`PostProcessing::LocalExposure::*`);
- DCLF's count and argument buffers (`cs.dclf.shadow.draw-count*`, `bucket-counts*`, `draw-args*`);
- `CloudShadows::Layer[*]`;
- the `DynamicCubemaps::BC6H scratch` mips;
- the HDR textures and `Screenshot::CleanScene`.

## 6. Throttling: a graph-side copy budget

The copy-queue lane and duty cycle are gone. The copies now cost graphics-queue time on the adopting frame, so the
throttle is a **copy budget per commit**:

| Limit | Value | Basis |
|---|---|---|
| Bytes copied per relocation submission | 32 MB | The measured graphics-queue mix runs at about 250 GB/s, so 32 MB is about 0.13 ms (0.07 ms for large buffers, under 0.05 ms for textures) |
| Moves per submission | 64 | Owner-thread adoption at an estimated 10-30 µs per move is 0.6-1.9 ms. Measured in phase 4; lower the cap if it is too much. |
| Relocation submissions per frame | 1 | One worker batch per commit |
| History copies | count against the same budget | |
| Worker CPU | below-normal priority; one batch prepared at a time; a 250 ms period while a campaign runs | off the owner and render threads |

**A Dragonsreach-sized compaction:**
- 162 MB and 486 moves, so 8 submissions at the move cap.
- About 0.62 ms of graphics time in total.
- It finishes in under a second once the period is shortened under pressure.

Streaming uploads are not affected: the relocation submission is on the graphics queue, and the copy-queue uploader is
outside the fence.

## 7. Notices and lifetime (unchanged)

- **Tokens:**
  - `Note(resource, dependent)` returns a token that holds the publication of the generation the dependent baked.
  - The lingering list frees an old range only when every publication of it is gone (`Defragmenter.cpp:238-245`).
  - Dropping a token is bound to the retirement of the frames that used it.
- **Dispatch:**
  - The commit notifies a moved resource's observers after the switch.
  - `DxvkSource::Collect` notifies import observers for Hold, Follow and F1 accepts.
  - Owners drain their stale queues at their own frame points.
- **The lock-free observer list:**
  - On `org::BackedResource` there is a Treiber-push list with exchange-all dispatch and no single pop, so no ABA.
  - The atomic backing generation is re-read after the push, which closes the miss race.
  - The node goes in ORG; tokens, queues and `Note` go in OMS.
  - About 200 lines. No mutex, so no `dclf-architecture-defects.md` entry. The fallback mutex entry text is kept below.

> Relocation notice registry holds a mutex. What: OMS `RelocationNotices` guards its resource-to-dependents map with one
> mutex, taken when a dependency is noted (lease/bind creation) and when a commit's notices go out. Why: the lock-free
> observer list on ORG resources was not built. Cost: contention only when the scene owner, builder and render thread note
> at once during a cell load; no per-frame or per-draw path takes it. Removal: the per-resource observer list (Treiber push,
> exchange-all dispatch), with an atomic backing generation for the note's miss check.

## 8. Guest

### 8.1 EngineBuffers off in guest for static geometry (unchanged)

- DXVK owns static VB/IB and already defragments them.
- DCLF follows those moves (Hold, `TakeMoved`, `NoteRelocatedGeometry`).
- The change is a mode gate in `EngineBuffers.cpp:203-244`. The dynamic ring stays ORG-owned.

### 8.2 Look-up and preload cost per cell load (version 5: attributed, no limit)

The user set no regression limit. The cost is attributed so it can be inspected later. Per cell load, `GpuResources`
logs the look-up time, the preload wait, the number of describes and of prefetch batches, and the first-draw delay. Each
figure is split by source: describe at creation, Hold notice, or first draw. The A/B below records these figures and
does not gate on them.

- **How to measure:** an A/B of EngineBuffers on and off, guest Vulkan, on `vram-defrag`, 3 runs each, reading
  `resolveMsTotal`, `prefetchWaitMs`, describes and batches per cell load, first-draw delay and p99.
- **How to avoid most of the cost:**
  - describe at creation, on the loader threads;
  - batch the look-ups;
  - key DCLF's cache by DXVK's cookie, so moves update it in place from Hold;
  - skip the Hold registration for buffers DXVK never relocates.

### 8.3 F1: client-accepted relocation (firm, now graph-scheduled)

1. DXVK proposes a move of a tracked GPU-written resource and reserves `next` without copying. It holds off further moves
   or renames of that resource until the proposal is answered.
2. ORG prepares a version over `next` through the revision lane.
3. **The accept is an external-client submission like the relocation submission:**
   - It declares the import's old storage exclusive and `next` written, with the queue fence. So ORG's off-stream queues
     have finished with the import, and nothing later overlaps.
   - Its body calls `dxvkAcceptInteropRelocation(device, proposalId)`. Placed in the frame's first stream entry, after
     every earlier ORG submission into the stream, it makes DXVK copy and swap at that stream point.
   - The submission's exit states are committed for both keys, so later ORG passes enter from them.
4. Frames after the accept use the new version. The old storage retires with the old version and goes back through
   `dxvkReleaseInteropStorage`.
5. `dxvkDeclineInteropRelocation(proposalId)` exists for imports that ended or failed.

**DXVK fork changes:**
- the proposal state (new storage reserved, rename suppressed);
- the two exports;
- copy and swap at the accepted stream point;
- counters for proposals pending, accepted and declined.

`DXVK_ORG_TRACKED_PINNED` is removed in the same series.

### 8.4 F2: wrap retarget (unchanged)

`dxvkRetargetWrappedResource(device, resource, newVkHandle)`, at the version's adoption, in the frame's first stream entry.
The old handle retires with the old version behind the D3D11 stream.

## 9. Verification

Bugs here show up as one-frame flicker, garbage or device loss, often far from the cause. Each tool below targets one
failure class.

### 9.1 Validation layers

- **Vulkan synchronization validation** (`VK_LAYER_KHRONOS_validation` with synchronization validation enabled).
  - It reports cross-queue and in-queue hazards between declared accesses: a copy overlapping a compute read, or a missing
    wait or barrier.
  - The lab has run sync validation before (`C:\Modding\CS-AB\vk-sync-general*.txt`). This pass adds a `reloc-sync`
    config: `native-vulkan`, sync validation on, the stress mode (9.3), on `quick` and `vram-defrag`.
- **Vulkan GPU-assisted validation with descriptor indexing.** It catches bindless reads of descriptors whose image or
  buffer is destroyed, which is a freed old range reached through a stale slot.
- **D3D12 debug layer with GPU-based validation.** It catches resource state and layout mismatches at execution, which
  covers the D3D12 side of 3.4.
- **Who runs it:** each phase that changes the submission path runs these, short, 2 slots, 1080p.

### 9.2 Poison and quarantine (`org.relocation_poison`, development builds)

**Phase 1 implements** (`ORG_RELOCATION_POISON`, `Service::SetPoison`):
- At the switch, `Commit` marks the record of the backing a move leaves (`RelocationRecord::MarkMovedAway`). A
  defragmenter move is not marked: its record moves with the allocation at `EndPass`, and its retained range has no record.
- When the retirement frees that allocation, `ReleaseAllocation` parks it under the release gate's existing `parkedMutex`
  instead of freeing it.
- At the next commit, the owner thread places a buffer over the allocation's memory (`CreatePlacedResource` at its heap
  and offset), and fills it from a 4 MB upload buffer of `0x7FC00000` in one external-client submission on the graphics
  queue. No ledger access is declared: the memory has no user left, since its retirement frontier was reached.
- The allocation is kept for 8 commits after the fill is done, then freed through the holds (`ReleasePoisoned`). Memory
  with no heap (a committed allocation), or where the placed buffer fails, is freed unfilled and counted
  (`ORG.Relocation.PoisonUnfilled`). The host frees what is kept at shutdown.
- `0xDEADBEEF` for index buffers is left out: one pattern, a NaN, also gives out-of-range indices as an integer.

- **When an old range is finally released** (its last publication and token gone), the defragmenter fills it with a
  pattern before the allocator gets it back:
  - NaN for floats (`0x7FC00000`), so geometry collapses and shading turns black or magenta;
  - `0xDEADBEEF` in index buffers, so indices go out of range.
  The fill is an external-client submission with an exclusive access, so it is ordered after every declared user, and the
  free waits for its signal.
- **Quarantine:** released ranges stay out of reuse for K frames (default 8) while poisoned. A late reader of a freed range
  then reads the poison, not a new occupant's plausible data, and the failure is deterministic.
- **Optional, poison at the switch** for resources that may not be followed lazily (a "strict follow" mode). Static lazy
  followers legitimately read the old range after the switch, so this applies only to re-versioned resources, whose old
  version no frame may name after the adoption.

### 9.3 Stress (`org.relocation_stress=N`)

`ORG_RELOCATION_STRESS` exists (`Relocation.cpp:356`) and moves N ReadOnly backings per commit. It is extended to:
- go through the worker and the relocation submission like real moves;
- choose among every class each frame (Static in place; Persistent, History and Written by re-version);
- include engine targets and DCLF scene sets;
- pick candidates randomly, with a seed logged so a failure can be replayed. Phase 1 does the seed:
  `ORG_RELOCATION_STRESS_SEED` sets where the turn through the candidates starts, and each run logs it.

Run it with 9.1 and 9.2 on `quick`, `vram-defrag`, the water and flicker scenes, in native Vulkan, native D3D12 and guest.

### 9.4 Captures and flicker detection

- **FlickerScope** (in development on another branch, worktree `wt-a`, `src/FlickerScope/`,
  `docs/development/plans/flickerscope.md`):
  - It runs a reprojected A-B-A return-to-baseline test on the GPU, per pixel, with a learned noise floor.
  - It reads back almost nothing until something flickers, so it can stay on through a long stress run while the camera
    moves. The burst modes cannot.
  - Its events carry keys that let two runs be lined up. A stress run and a run without stress, diffed by event, isolate
    flicker that relocation causes.
  - Once it lands, it is the main detector for 9.3. Each event should also log the relocation journal's moves for its
    frame.
- **Flicker bursts** (`expect.flicker`, the `flicker-scenes` scenario, `flicker-watch`), until FlickerScope lands:
  - Each frame of a burst is scored for one-frame changes.
  - Run with stress on, a stale or poisoned read shows up as a burst spike at a known frame index.
  - The relocation journal logs moves with their frame index, so a spike can be matched to the moves adopted that frame.
- **The DCLF capture** (`dclf:capture`, `CS_DCLF_CAPTURE`, D3D12; `ReplayCapture.h`):
  - It dumps what a pass read, walking every descriptor slot the recording can reach.
  - Armed on the frame after a stress spike, it shows whether a slot named an old or poisoned range. Recording the
    capture's backing keys against the relocation journal tells which.
  - The `menu-capture` work added native tracing that is useful in the same way.
- **RenderDoc and GPU captures:** every relocation object is named (`" (relocation target)"`, the poison fill and the
  submission), so a capture shows the copy and its barriers.

### 9.5 What comes first

Order of building, in the plan as phase 1, before any move runs in play:
1. `org.relocation_overlap_check` (4.3) and the client's exclusive access. The guarantee and its check land together.
2. Extend the stress mode (9.3) to drive today's relocation path, the commit path with the existing `SubmitCopies`, through
   the new exclusive accesses and fence. Then the guarantee is tested before the worker exists.
3. Poison and quarantine (9.2).
4. A `reloc-sync` lab config with sync validation and GPU-assisted validation (9.1), and a D3D12 GBV config.
5. Flicker detection with stress, and the journal frame index, wired into the harness's checks (9.4): FlickerScope once it
   lands, flicker bursts until then.

## 10. The sealed-write check (simplified)

Development builds only:
1. **The ledger:** in `ResourceStateTracker::Apply`, resolving a write access (UAV, RTV, DSV, CopyDest, a resolve) on a
   Static resource is fatal and names the pass. The relocation copy writes only the new backing, which is not Static until
   the switch.
2. **Writable views:** `Seal` refuses a resource with UAV, RTV or DSV views, and creating one later is fatal.

The third pass's serial-based adoption check is dropped. That makes it about 25 lines in ORG.
**Not covered:** writes through a buffer's device address.

**As implemented (phase 3):**
- Persistent graphs do not resolve states through `ResourceStateTracker::Apply` per frame; their states are lowered at the
  build. So the ledger check runs at each graph's plan (`RenderGraph::CheckSealedWrites`): a pass whose access writes a
  Static resource is reported, naming the pass. A graph built before the seal is checked at its next plan.
- A writable view made on a Static resource is reported from `GloballyIndexedResource`'s view setters. CS's `Seal`
  refuses a resource with a UAV, RTV or DSV view, with a warning.
- Reports go to `relocation::ReportSealedWrite`, once per resource. CS's handler logs the error and, where a mismatch is
  fatal (development builds), stops the game.
- Also not covered: a copy recorded outside the graphs (the uploader, which no longer writes a sealed resource).

## 11. Bindless, what stays pinned, re-record verdict (unchanged)

- **Bindless:** slots rotate and the old slots are held, so Static resources need no re-record. No indirection table is
  needed.
- **Never move:**
  - mapped memory, in its own group;
  - PerFrame pools;
  - placed and aliased backings and alias heaps (frame placement owns them);
  - imports;
  - sparse resources and DXVK-mapped resources.
- **Re-recording every frame:** not recommended (third pass, section 13).

## 12. Implementation plan

1. **Verification first (section 9.5):**
   - `ExternalClient::Access::exclusive`;
   - the drain before the relocation batch (3.8);
   - the queue fence in `Commit`, native only (`Desc::relocationFence`);
   - `org.relocation_overlap_check`: admission order, exclusive waits, uploader accesses (4.3);
   - stress on today's commit path;
   - poison and quarantine;
   - the `reloc-sync` and D3D12 GBV configs.
   - Measure: `quick` and `vram-defrag` pass with stress, the check and the validators on, before any new mover.
2. **`ContentLifetime` (BasicRHI, ORG and CS):**
   - the field, mandatory in BasicRHI and ORG (5.2);
   - CS default removed;
   - the engine-target table;
   - `kPreviousFrame` removed;
   - `org.lifetime_check`;
   - `Seal` -> Static;
   - the sealed-write check.
3. **BasicRHI and memory groups:**
   - `FinishMove`;
   - per-block open-move counts;
   - the block-set generation cursor;
   - the mapped memory group;
   - accounting.
   - Measure: the planning lock hold time.

   **As implemented:**
   - `DefragmentationContext::FinishMove` settles one move of an open pass; `DefragmentPassEnd` finishes only the rest.
     ORG's defragmenter ignores unprepared moves when the pass opens and finishes each polled move at adoption.
   - Blocks count their open moves; `Free` and `ReleaseEmptyBlocks` skip them, so `ReleaseEmptyBlocks` no longer refuses
     during a campaign.
   - Each block vector has a block-set generation, and the planner a per-vector cursor (the generation and the immovable
     count). It also fixes the allocator's single immovable count, which was shared across vectors. A lone block that
     held an ignored move is not planned again.
   - `MemoryGroup::Mapped`: host-visible buffers without a group get pools of their own (upload, readback, GPU upload).
     Mapped and PerFrame buffers never move.
   - Accounting: the planning lock, poisoned ranges kept and the two groups' statistics in the VRAM ledger.
   - **Measured** (`native-vulkan+vram-defrag`, three runs, the last `1211-042319-bufmove-native-vulkan-vram-defrag-p3-defrag3`):
     the 21-block campaign at the first load held the planning lock 177-294 us at most per pass. The 42-50-block
     campaign at the door load held it 6.3-7.3 ms at most and 1.8-2.5 ms on average per pass. That is far above the
     ~100 us a during-play planner can take, since the lock blocks every allocation from that block vector, so phase 4's
     worker plans from a snapshot, off the lock. With the lone-block fix both campaigns end "nothing left to move"; before
     it, 70-76 untracked native engine buffers were proposed again every pass.
4. **The worker and the relocation submission for Static resources** (with the review's fixes: the uploader lock-out,
   finding 4; no backing locks on the worker, finding 8; a relocation client of its own, finding 10; the Vulkan
   fence-after carried into each queue's next submission; checks 2 to 4 of 4.3):
   - the worker, preparing allocations, resources, views, descriptor slots and copy targets;
   - the ready list;
   - adoption with resting-state exits;
   - the observer list and tokens;
   - engine static geometry sealed after upload, and the Pins removed for observing dependents;
   - the loading-screen defrag retired.
   - Measure: adoption time per adopting frame, frame-time p99 with and without defrag, the fence's cost on async compute
     overlap. Native Vulkan and D3D12, validators on.

   **As implemented:**
   - **The mover** (`relocation::Mover`, ORG `Resources/Mover.h`), started by `org.defrag` (native only, off by default).
     It replaces the loading-screen defragmentation, which CS no longer calls (`GraphHost::DefragmentAtIdle` stays in ORG).
     - A worker thread at below-normal priority looks every 250 ms. It snapshots the device-local blocks with
       `rhi::ma::Allocator::VisitBlocks`, which holds a block vector's read lock for one block at a time and copies only
       allocation pointers and sizes. Records are read after the lock, under a `ReleaseHold`, so no allocation or record is
       freed meanwhile. It takes only weak owners, so no resource is destroyed on the worker.
     - It picks the sparsest blocks whose live allocations are all `ReadOnly`, while the other blocks' free space takes them
       with a quarter to spare. A vector is compacted while its free space is over 64 MB and 10 %. Ranges a move left count
       as free.
     - It prepares each move off the owner thread (`MakeGraphRelocation`, now any-thread): the new backing the allocator
       places, and the copy target. A move whose new backing lands in a source block, or in a block the snapshot did not
       have, is dropped. No allocator pass, no backing lock across steps, nothing recorded.
     - One batch (32 MB, 64 moves) at a time goes to the commit through a single-slot handoff; the worker plans no new one
       until the commit adopted it. Every strong reference it took is dropped on the owner thread.
     - After 8 batches in a row with no block fewer, it rests 30 s.
     - Textures only (`moveBuffers` off), for the DCLF address reason the defragmenter already had.
   - **The relocation client** (`RenderGraph::GetRelocationClient`, capacity 256): the commit never waits for room taken by
     other external work while it holds the uploader lock-out (finding 10).
   - **The uploader lock-out** (finding 4): one atomic per `Resource`, the queued uploads plus a relocating bit.
     - `CopyQueueUploadService` takes an `UploadHold` when an entry is queued (texture fills before they take the native
       resource) and drops it when the batch finishes.
     - `Commit` sets the bit after the drain, only when no upload holds the resource (else `IgnoreReason::Uploading`), and
       clears it when the commit ends.
     - The uploader waits out a set bit before it takes a native resource, and its batch waits on the GPU for a move whose
       copy is still running (`Service::MoveInFlight`, the relocating set, now kept whether or not the check is on).
     - The owner thread never waits for the uploader. The mover pre-filters on the count.
   - **The Vulkan fence-after** (BasicRHI): a wait-only submission's waits are carried into the queue's next submission with
     work or signals. A carried wait whose timeline was destroyed since is dropped. The commit names the graphics queue's
     progress, not the client's timeline, which goes with its graph (a run failed on a carried wait on a destroyed client
     timeline after a load: `1211-051111-...-p4-trav-move`).
   - **Check 4** of 4.3 in the overlap check: a commit that moves an import, a mapped or per-frame buffer, or a resource with
     an attached API representation is a miss. Checks 2 and 3 (vector clocks at admission) are not implemented.
   - **Timings** (`Service::TakeCommitTimings`), logged by the mover every 10 s: the pickup on the owner thread, split into
     the sources' polls, the drain, the batch submission with the queues' waits, and the switch; and the batch's copies on
     the GPU, from timestamps around them. Their query pool and readback go at host shutdown with the poisoned memory
     (`Service::ReleasePoisoned`), while the device is alive.
   - **Not done in phase 4**, since nothing they cover moves yet: the observer list and tokens; engine static geometry
     sealed after upload (it stays pinned for DCLF's device addresses); the audit of CS writers of raw bindless indices
     (finding 6; a move at the frame boundary rotates the texture's slots); checks 2 and 3.

   **What there is to move today.** Almost nothing. In native mode about 1 resource is `ReadOnly` (5.8 MB): CS seals only
   the terrain heightmap and the volumetric noise. Engine geometry is pinned (DCLF device addresses); graph textures and the
   engine textures ORG makes are `Written`; engine render targets are pinned (kept recordings). The mover found and moved
   that one resource, and nothing else.

   **Block census at the Dragonsreach door load** (a one-off diagnostic, not committed: every allocation of every
   device-local block, by kind and class; `1211-112209-bufmove-native-vulkan-vram-defrag-census2-nvk` and
   `-native-d3d12-...-census2-d12`). Vulkan, 47 blocks 2,640 MB, 1,454 MB live (D3D12: 47 blocks 2,480 MB, 1,030 MB live):

   | Class | Vulkan | D3D12 | Status today |
   |---|---|---|---|
   | Texture streaming windows (`Game/Textures/*`, `TextureStreaming/ORGWindows.cpp`) | 1,322, 133 MB | 1,323, 185 MB | No record (a host `AllocatedResource`): never a candidate |
   | Engine geometry (`Engine::` buffers) | 7,229, 84 MB | 7,321, 89 MB | Pinned: DCLF device addresses |
   | DCLF buffers (`cs.dclf.*`) | 235, 161 MB | 238, 155 MB | Written (phase 5) |
   | Other graph buffers | 20, 9 MB | 20, 9 MB | Written (phase 5) or pinned |
   | Mapped and per-frame buffers | 225, 133 MB | 235, 145 MB | Never move (own pools) |
   | Engine render targets (`Engine::k*`, `Engine::Depth::*`) | 84, 378 MB | 4, 17 MB | Pinned: kept recordings expect their layout. On D3D12 most are committed |
   | Engine textures ORG makes (`MakeGraphOwned`, not exempt) | 301, 244 MB | 378, 285 MB | Written: move only at idle |
   | Graph textures (CS, ORG) | 122, 312 MB | 92, 135 MB | Written (phase 5); 1 Static (5.6 MB) |
   | Outside the blocks: allocator committed | 7, 562 MB | 120, 1,130 MB | Never in a block |
   | Outside the allocator: exempt engine textures | about 550 MB in 600 | about 500 MB in 520 | BasicRHI committed images (1,109 and 1,637 MB of them in the VRAM report, less the allocator's committed); never in a block |

   The slack is mostly in one place. Block vector 4 is the streaming windows' spillable pool: 14 blocks (816 MB) holding
   133 MB on Vulkan, 18 blocks (1,016 MB) holding 185 MB on D3D12. The default vector holds everything else: 25 blocks, 76 %
   full, on Vulkan; 21 blocks, 58 % full, on D3D12. The mapped pools hold 8 blocks, half full. Packing estimates (movable
   allocations fill the free space of the blocks that stay to 75 %, then new blocks to 90 %):
   - today, and with every `Written` resource versioned (phase 5): 0-1 blocks emptied;
   - compacting the streaming windows alone: about 11 blocks (640 MB) on Vulkan, 14 (790 MB) on D3D12;
   - adding phase 5, engine targets and engine geometry: about 15 (890 MB) and 20 (1,135 MB);
   - everything except the windows: 3 and 7.

   **Engine textures move at idle, but not during play.** Native mode makes an engine texture one of two ways
   (`NativeDeviceResources.cpp`). A shader-only texture with contents (`IsExemptRequest`) is a BasicRHI committed image
   outside ORG's allocator, imported to the graph as an exempt `ExternalTextureResource`. Any other engine texture is
   graph-owned (`MakeGraphOwned`, `cs.native.texture.*`), lives in the blocks, and is `Written`. The idle defragmenter of
   decision 525 committed with the GPU idle, where `MayMove` takes `Written` resources, so those moved; the mover commits
   during play, where only `ReadOnly` moves. Most disk textures in the blocks are texture streaming's windows, which have no
   record at all.

   **Measured** (native Vulkan, `vram-defrag`'s 23-second flight and two loads, 1080p, two runs side by side on the lab, on
   the committed build): `1211-110949-...-p4d-trav-move` with `org.defrag` and `org.relocation_stress=4`, which moves the one
   sealed resource every frame (a commit with a move on every frame, the worst case for the pickup), against
   `1211-110949-...-p4d-trav-base`.
   - Frame-time p99 in 5-second windows over the flight: 23.8-25.1 ms with a move every frame, 24.0-25.8 ms without. The
     loads' windows: 29.5-35.1 ms against 28.6-36.3 ms. No measurable difference.
   - Pickup CPU time per commit with a move (render thread): 0.84-1.12 ms on average, 3.1-5.6 ms at most. Of it: drain
     0.29-0.51 ms (max 4.9), batch submission and the queues' waits 0.35-0.48 ms (max 1.9), the switch 0.07-0.10 ms (max
     0.6), the polls 0.08-0.12 ms (max 3.7: the stress switch prepares its moves on this thread; the mover does not). Under
     validation (`reloc-sync`) the pickup is 1.9-3.6 ms on average, with one drain of 93 ms at a load.
   - The relocation batch on the GPU: 0.017-0.023 ms on average for one 5.6 MB texture, 1.3 ms at most.
   - The mover's planning: the longest read-lock window 36-170 us (one block); a single-vector hold was 2.3 ms before the
     per-block windows. The plan takes 1.3-5.9 ms on the worker, the preparation 0.07-1.0 ms per batch of one move. After 8
     batches with no block fewer it rested, as designed.
   - The lock-out at work: `Uploading` left 8 moves of the stress candidate in the traversal run, 3 in D3D12 `quick`.
   - The fence's cost on async compute overlap is inside the p99 above; it is not measured on its own.
5. **Re-version for written resources** (not built: see the census below):
   - the slot relocation hook;
   - `GrowableBufferSet` re-version, removing `NoteBuffersMoved`;
   - history and persistent copies in the relocation submission;
   - engine targets in their own commits.
   - Measure: VUID 09592 gone, and stress on every class.

   **Block census with window moves on** (the phase 4 diagnostic, not committed; RX 7800 XT;
   `1211-182925-relocwritten-diag-native-vulkan-vram-defrag-d1`, `1211-183119-relocwritten-diag-native-d3d12-vram-defrag-d2`).
   Blocks that could be emptied in each of the run's five samples, start to finish, with the packing estimate of phase 4.
   Each row adds to the row above it:

   | Movable | Vulkan | D3D12 |
   |---|---|---|
   | Device-local blocks in the sample | 37, 43, 42, 39, 44 | 29, 35, 42, 36, 37 |
   | Today: `ReadOnly`, which is the streaming windows | 0, 1, 2, 2, 1 | 0, 1, 0, 6, 0 |
   | + written graph textures (history, persistent) | 0, 2, 2, 2, 1 | 0, 2, 0, 6, 0 |
   | + written buffers (DCLF, graph): `GrowableBufferSet` | 2, 3, 2, 3, 3 | 1, 2, 0, 6, 1 |
   | + engine textures ORG makes | 2, 4, 2, 3, 4 | 0, 2, 0, 6, 2 |
   | + engine render targets | 2, 4, 2, 3, 4 | 0, 2, 0, 6, 2 |
   | + engine geometry (pinned: DCLF device addresses) | 1, 4, 2, 6, 3 | 0, 4, 1, 9, 2 |

   The estimate packs whole blocks, so a row can be one block lower than the row above it.

   - Written graph textures free at most 1 block (about 60 MB) over today.
   - Written buffers free up to 2 more (about 125 MB). They need the ticket pins, the `GrowableBufferSet` re-version and
     buffer moves, whose device addresses DCLF puts into its data.
   - Engine textures ORG makes free up to 1 more.
   - Engine render targets free none. They are also the riskiest class: their kept recordings expect their layout.
   - Engine geometry is the only class that frees more at a door load (3 blocks), and phase 5 does not cover it.

   **Conclusion:** the windows were nearly all of the slack, and they move. Phase 5 would free 0-3 blocks (at most about
   190 MB) of 1.5-2.4 GB, for a new rule on every writer of every queue. It is not worth its risk as a memory feature.
   Steps 3-5 of section 14.5 stay a design until something else needs written resources to move.
6. **Guest:**
   - EngineBuffers off for static geometry, with the 8.2 mitigations and the A/B;
   - DxvkSource notifies;
   - F2, then F1, as a graph-scheduled accept (DXVK fork, branch from 37696e69), with `TRACKED_PINNED` removed.
7. **Default proposal:** defrag on during play after phases 4-5 hold frame time with stress, as a separate commit for
   main.

## 13. Decisions (version 5) and open questions

**Decided:**
1. The queue fence is always on in native mode. It cannot be on in guest without risking a GPU deadlock (3.9, finding 2).
   The submission is at the frame boundary, drained first; the placement before post-processing is revisited when post
   overlap is built (3.8).
2. The copy budget is 32 MB and 64 moves per submission.
3. `ContentLifetime` is mandatory in the main resource description (BasicRHI and ORG).
4. Guest geometry: no limit. The cost is attributed (8.2).

**Open:**
1. **Guest without a fence.** In guest the relocation batch is ordered by the exclusive ledger waits alone. Undeclared
   readers of Static resources on DXVK's exported compute queue are not fenced. Is that acceptable, or should guest moves
   wait for F1/F2 (phase 6)?
2. **Versioning every resource** (section 14): the recommendation is to converge on one immutable backing version inside
   every backed resource, not to make every resource a `VersionedResource`. It changes phases 4 and 5.
3. **Re-version copies** (phase 5) at the frame boundary carry the fence (native), so the version 5 open point on
   re-versions without a fence is closed for now. It returns with post overlap (3.8).

## 14. Every resource versioned: assessment (the user's steer on finding 12)

**The question.** If every relocatable resource needs versioning anyway, make every ORG resource versioned and drop the
separate versioned type, so nobody declares a resource differently to make it relocatable.

### 14.1 What it means in ORG

- The resource handle (`Resource`, its global ID, its graph slot) stays stable for the resource's life.
- The backing becomes a **version**: an immutable object holding the native resource, its allocation, its views and its
  descriptor slots, numbered by the backing generation.
- Publications, recordings, tickets and leases **pin** a version (a `shared_ptr`), instead of the allocation lease and the
  `MovedFrom` generation list they use today.
- **Adoption** switches the resource's current version: one atomic pointer store on the owner thread. The old version
  goes when its last pin goes, and its slots and memory are retired behind the frontier then.

### 14.2 How it maps onto what exists

| Today | Under "every resource versioned" |
|---|---|
| `VersionedResource` (`VersionedBuffer`, `VersionedTexture`): immutable `ResourceVersion`s, an atomic current pointer, one graph slot that no publication binds, each preparation overlays the version it selects (`SelectVersion`, `IResourceVersions`) | Already the model. Its per-preparation overlay is what costs: the slot is bound again in every preparation. Keep the overlay only for resources whose revisions pick a version other than the current one (streaming, growth, reshaped slices, PerFrame swapchain images). |
| `PixelBuffer` / `BufferBase` (`BackedResource`): a mutable backing under the recursive `BackingMutex`, a backing generation, `AdoptRelocatedBacking` swapping the backing and rotating descriptor slots (`RotateDescriptorSlotsForPublication`) | Already a version in all but name: the generation is the version number, the rotated slots are the new version's slots, `CaptureAllocationLease` is a pin. The change makes it an object: the swap stores a pointer instead of mutating fields under the lock. |
| Publications (`PublicationBindingBundle`) capture the backing and hold its allocation; the publication cache is cleared on adoption | They hold the version pointer. A publication made against version 1 stays valid and names version 1. |
| Persistent declarations and replaced versions: a recording is stale when its backing's generation was moved from (`PersistentRecordingBackingsCurrent`, `MovedFrom`) | Stale when its pinned version is not current: one pointer compare per bound resource, the check that exists today. `MovedFrom`'s 16-entry history goes. |
| Twins (D3D11 wraps over ORG resources, native records' `ImportDxvkImage`) | A twin pins the version it wraps. Its follow (`FollowMovedImage`, F2) moves the pin. A late follow reads a live old version, never freed memory. |
| Alias plans and frame placement | Not versioned: an aliased resource never moves (11). Its "version" is fixed for the plan's life, and a new plan makes new resources, as today. |

### 14.3 Cost for a resource that never moves

- **Memory:** one heap object per backing (the `shared_ptr` control block plus the fields that move out of the resource):
  about 64-96 bytes. The resource drops the same fields, so the net is the control block, about 16-32 bytes.
- **`GetAPIResource` and binding paths:** today they take the recursive `BackingMutex` (`PixelBuffer.cpp:112-117`). With
  versions they load an atomic pointer. Done as a plain pointer with a generation re-check (not `std::atomic<shared_ptr>`,
  whose MSVC implementation takes a lock bit), this is cheaper than today.
- **Recording and admission:** none if publications bind the version statically, as they bind the backing today. The
  per-preparation overlay is the only real cost of `VersionedResource`, and it is kept only where a revision picks
  versions.
- **So with one version the cost is close to zero:** a control block per resource, and nothing per frame.

### 14.4 What it simplifies

- **One relocation path for every class:** prepare a version, copy into it, adopt it. Static, written, history and
  engine targets differ only in when the copy may run and when the adoption may happen, which `ContentLifetime` decides.
- **No special type to declare:** a resource is relocatable by default. `ContentLifetime` is the only thing a user states.
  It stays in the resource description (5.2), independent of versioning, so phase 2 does not wait for this.
- **Finding 5 (late followers):** a native record, a twin or a DCLF cache that follows late holds a pin on the old
  version. It reads stale but live memory, never freed memory. For a Static resource stale is identical.
- **Finding 6 (raw indices in GPU data):** the version owns its slots until its last pin. A CS writer that puts raw
  indices into GPU data takes a pin for the frames that data is read. This is a frame-scoped lease, which today's
  allocation leases cannot express for slots.
- **Finding 8 (one-thread locks):** a version is immutable and needs no backing lock. The worker builds versions off the
  owner thread from plain allocations, without an allocator defragmentation pass or a `ReleaseHold`. Only the adoption, a
  pointer store, is on the owner thread.
- **Finding 12 (written resources):** a written resource adopts a new version once no prepared but unsubmitted ticket pins
  the old one. Pins make that a count check. Then the exclusive copy at the drained boundary is after every write of the
  old version, and every later write goes to the new one. This is the rule that finding 9's prepared-ahead tickets need,
  and versioning gives it for free.

### 14.5 Migration, incrementally

1. **The backing version object inside `BackedResource`** (no API change): `PixelBuffer` and `BufferBase` hold their
   backing as a version. `AdoptRelocatedBacking` becomes "store the new version". The generation is the version number.
2. **Pins replace leases:** `CaptureAllocationLease`, the publication cache's backing keys and `MovedFrom` become version
   pins and pointer compares. `PersistentRecordingBackingsCurrent` keeps its meaning.
3. **Ticket pins and the written-resource rule** (finding 12), with the worker building versions (finding 8). This is the
   phase 4-5 work, which then needs no special type.
4. **`VersionedResource` on the same object:** `ResourceVersion` holds a backing version, and the versioned types keep
   their public API (`Make`, `Publish`, `Adopt`, `PublishLate`, `IResourceVersions`). Users (`GrowableBufferSet`,
   streaming windows, swapchain images, late-bound buffers, ORGModuleServices' growth helpers) do not change.
5. The separate "declare it versioned to relocate it" requirement disappears after step 3. The versioned types remain for
   owner-produced versions selected per revision, which is their purpose today.

Each step lands alone and keeps the build and the lab green.

**Steps 1-2 as implemented (phase 3):**
- `BackingVersion` (`BackedResource.h`) is one backing generation's allocation snapshot, immutable once made, with a
  moved-away flag. `BackedResource::CaptureBackingVersion` returns the current generation's version, made at its first
  capture; `CapturePublishedBackingAllocation` shares its ownership.
- `AdoptRelocatedBacking` (textures, buffers, external backings) calls `MoveBackingVersion(from)`: the version it leaves
  is marked moved away and the next capture makes the new one. Versions are made lazily, so a resource nobody publishes
  holds no extra lease.
- Publications pin the version (`ResourceBindingSnapshot::backingVersion`), which also owns the allocation lease.
  `PersistentRecordingBackingsCurrent` reads each pinned version's flag; `Service::MovedFrom` and its 16-generation
  history are removed, so a recording older than 16 moves is no longer taken as current.
- Steps 3-5 are not built. The census in section 12, item 5 shows what they would free.
- The relocation batch holds the versions of both backings until the GPU is done with it (`SubmitExclusive`).
- Not yet: `GetAPIResource` and the binding paths still take the backing lock (the lock-free load of 14.3).

**Recommendation:** adopt the steer in this form. Every backed resource holds an immutable backing version, pinned by its
users. Keep `VersionedResource`'s per-preparation selection for the resources that need it, rather than turning every
resource into one, which would put the overlay cost on every binding. Steps 1-2 go before phase 4; phase 4's worker and
phase 5's written moves are built on them. `ContentLifetime` (phase 2) does not depend on it.

## Runs and measurements cited

- `1211-000533-bufmove-native-vulkan-vram-defrag-bm-base-nvk`.
- `1211-002939-bufmove-native-vulkan-vram-defrag-bm-buf-nvk`.
- From vramtrim: `1210-233845-vramtrim-native-vulkan-vram-defrag-vt-df-on-nvk`.
- Recording timings: `1210-210801-water-native-vulkan-water-save105-fix2-vk`.
- Phase 4: `1211-110949-bufmove-native-vulkan-vram-defrag-p4d-trav-move` and `-p4d-trav-base`, the census
  `1211-112209-bufmove-native-vulkan-vram-defrag-census2-nvk` and `1211-112209-bufmove-native-d3d12-vram-defrag-census2-d12`,
  `1211-110636-bufmove-reloc-sync-p4d-sync`, `1211-110636-bufmove-native-vulkan-quick-p4d-nvk`,
  `1211-110749-bufmove-native-d3d12-quick-p4d-nd3d12`, `1211-110749-bufmove-guest-quick-p4d-guest`, and the failure
  `1211-051111-bufmove-native-vulkan-vram-defrag-p4-trav-move`.
- Phase 5's census: `1211-182925-relocwritten-diag-native-vulkan-vram-defrag-d1` and
  `1211-183119-relocwritten-diag-native-d3d12-vram-defrag-d2`, on the RX 7800 XT. The runs above are from the RTX 5080.
- Copy cost: `C:\Users\matth\source\repos\SARP\external_refs\org-port-worktrees\_notes\relocation-copybench.cpp`, run
  2026-12-11 on the RTX 5080.
