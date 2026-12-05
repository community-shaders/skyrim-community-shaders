# placement-design: how frame placement versions reach running recordings (2026-12-04)

Lead `placedesign`, branch `docs/placement-design`, base `acb0a7206` (decision 430). Design pass only: no code, builds or runs.
It follows `placement.md` (decision 424). There, frame placement (`ORG_FRAME_PLACEMENT`) stayed off, because adopting
placement versions per epoch, with resources moved in place, corrupts frames that mix versions.

Read for this: `placement.md`, `switchin.md`, `d3d12hang.md`, `_notes/survey-rerecsurvey.md`, `_notes/frame-revision-plan.md`, and
the old plans (`git show 13403653f:docs/development/plans/org-whole-frame-placement.md`, `org-placement-relocation-log.md`). Code
read: ORG `src/Host/FramePlacement.{h,cpp}`, `include/Render/RenderGraph/FramePlacement.h`,
`src/Render/RenderGraph/RenderGraphPersistentStructural.cpp` (the plan's frame placement step),
`RenderGraphPersistent.cpp` (the forced re-placements), `ExecutionState.cpp` (alias entry states), `GraphHost.h` (staged
builds, revision recordings), `PreparedPass.h` (`RecordingRetention`); CS `FrameAnchors.cpp` (`Schedule`, `RequestDeclared`),
`Frame/Revision.h`, `Frame/RevisionRecordings.h`, `Engine/Native/NativeDevice.cpp` (`FollowGraphTextures`).
"Checked" means I read the code. "Inferred" means I did not trace it to the end.

## 1. The problem

### 1.1 How it works today (checked)

- `FramePlacement` keeps each epoch graph's latest usage summary. It computes a `FramePlacementVersion` from them on a worker,
  or at once on the publishing thread when a summary has uncovered candidates. It publishes the version as `Current()`.
- Each graph's preparation compares `CurrentId()` with the version its last plan took (`SetFramePlacementProbe`). When they
  differ, it re-plans in a forced structural edit (`RenderGraphPersistent.cpp`, "new frame placement"). Two more triggers do
  the same: `adoptedMoved` (another graph moved a shared resource this graph bound) and `placementMoved` (another graph moved a
  resource this graph placed).
- A re-plan moves resources in place: the same `Resource` object gets a new backing (Dematerialize, then Materialize at the new
  offset). That rotates its descriptor slots and bumps `backingGeneration`. Recordings made before keep running, because they
  hold the old backing through their bindings (relocation log entry 13).
- Multi-epoch candidates are one object, matched by identity (`PlacementUse::objectId`): native engine targets (each version a
  `PixelBuffer`), declared transients, SSGI's scratch.
- Versions share heaps (`FramePlacementMemory::Acquire` takes the heap the last version used for the class and backends when
  it fits). The quiet-time trim publishes the same layout under a new id on exact heaps, so a trim moves every placed resource.
- Native D3D11 records of engine targets follow new images in `FollowGraphTextures`, called from `FollowRelocations` at the
  seal, whatever recordings the frame ran.
- While a build is staged, the attached graph freezes its alias bindings (`FreezeAliasedBindings`). The staged graph's own
  plan can still move transients that other graphs bind (`GraphHost.h`, `StageEpochGraph`).

### 1.2 Invariants that must hold

Every frame-placement design must keep all of these. Section 6 turns each one into a check.

| # | Invariant | Broken today by |
| --- | --- | --- |
| I1 | **One backing per resource per frame.** Every submission of one frame that names a resource names the same backing. | Per-graph adoption: an old recording writes the old backing, a new one reads the new backing (placement.md, cause 3). |
| I2 | **No byte overlap in time.** Two different backings whose GPU uses can overlap in time never share heap bytes, unless one ledger orders them with an aliasing barrier. This holds across versions, and across the frames in flight on every queue. | Shared heaps between versions (cause 4); a new build's arena lane over the old build's bytes (switchin.md, not settled). |
| I3 | **No read before the frame's first write.** A backing entered from Undefined is first written in that frame, by a guaranteed writer, in frame order. | A new backing entered from Undefined at a later epoch's reader (cause 3, `aliasContinues` with no ledger state). |
| I4 | **Recordings never outlive their backings' memory.** A heap lives until no submittable recording (kept, cached, published copy, in flight) can reach it. | Holds today (leases), at the cost of the leak in I5. |
| I5 | **Bounded memory.** Live heaps are the adopted version's, a pending version's while one is prepared, and those frames in flight still use. Nothing else. | Graphs that do not prepare keep old heaps; cached recordings hold them (section 4). |
| I6 | **Out-of-graph readers agree with the frame.** Native D3D11 handles, frame generation inputs and readbacks name the backing the frame's recordings name. | `FollowGraphTextures` runs at the seal (cause 5). |
| I7 | **Baked descriptors stay valid.** A slot a kept recording baked (bindless index, D3D12 RTV or DSV copy, push index) is never rewritten for another resource while that recording can run. | Holds for rotated slots; the at-idle relocation rewrites in place (rerecsurvey gap G4, off by default). |
| I8 | **Late-bound indices follow the frame.** Indices written per run (latches, DCLF's `GraphAnswers`) resolve to the backing the frame's recordings bind. | Holds only while the adopted and the current backing are the same. |

Hazards outside placement that the same invariants cover: the arena path's staged switch-ins (I2, `switchin.md`), and kept
lists on D3D12 (I7 and list lifetime, `d3d12hang.md`; rerecsurvey section 3.4 is the list-lifetime fix and is not repeated here).

### 1.3 What changes a placement

| Trigger | Today | Frequency (placement.md `churn`) |
| --- | --- | --- |
| A graph build adds or drops candidates (client registration, settings toggles, staged builds) | uncovered candidates: a version at once | most of the 31 versions in a run, during the first load |
| A heap too small for a new layout | a new heap, every candidate in it moves | 3 real moves after a load |
| The quiet-time trim | same layout, new id, exact heaps: everything moves | once per settle |
| A smaller layout (TrimSlack less than current) | published from the worker | rare |
| Versioned resource gets a new version (resize) | new key, graph re-plans | per resize |

## 2. Direction A: an atomic in-world switch

A placement change is an input of a frame revision. Every epoch whose recordings it affects records against it, and the frame
adopts it whole at one Begin. This is the frame revision model already in place for versions and staged builds
(`Frame/Revision.h`, decision 8 of the frame revision plan: "always atomic over the derived closure"). Placement is one more
bound input (rule R1 there: bound inputs change only by adoption).

### 2.1 The rule that makes it implementable: nothing moves in place

A recording cannot be made against a pending backing of the same `Resource` object while the old recordings run on it. So a
placement change never moves a resource in place. It makes new objects:

- **Graph-local candidates** (one epoch's): they move only with a staged build of that epoch. The staged graph makes its own
  transient objects and places them from the pending version. The attached graph keeps its objects until the attach.
- **Multi-epoch candidates**: they must be versioned (`VersionedTexture` or `VersionedBuffer`). A move is a new version made at
  the pending placement's heap and offset, named in the revision's version set. Engine targets in native mode and SSGI's scratch
  are versioned already. Declared transients that several epochs use become versioned, or stop being candidates (question 4).
- The forced re-placements on `framePlacementChanged`, `adoptedMoved` and `placementMoved` go away for frame-placed candidates.
  A graph's plan places from the version its build was given, and only a build changes it.

### 2.2 Data structures

ORG, `FramePlacement`:

```
struct PlacementState {
  shared_ptr<const FramePlacementVersion> adopted;   // every attached graph placed from it
  shared_ptr<const FramePlacementVersion> pending;   // the version a revision prepares, or null
  uint64_t pendingSerial;                            // the revision that carries it
};
```

- `Compute(inputs, base)` takes the adopted version as `base` and keeps every entry that did not change in size, class and
  backends at its block and offset ("stable entries", from direction B's planner, section 3.3). Only new, grown and conflicting
  entries move. `FramePlacementVersion` gets `Moved()`: the entries whose heap, offset or object differ from `base`.
- `Adopt(serial)`: owner thread, inside the adoption point. `pending` becomes `adopted`. `CurrentId()` becomes the adopted id
  only. The probe stays for logs.
- A version's blocks name heap generations. A block takes `base`'s heap only for its stable entries' bytes and for bytes free
  through the whole switch (section 2.5). Growth takes a new heap.

ORG, graphs and versions:

- `EpochGraph` build inputs gain `placementVersion` (the pending one for a staged build, the adopted one otherwise). The plan
  places from it and never reads `Current()`.
- `VersionedTexture::Make` and `VersionedBuffer` versions gain a placed form: heap generation, offset, size, from a version
  entry. The version holds the heap generation (as placements do today).
- `PersistentRecording` carries the placement version id it was recorded under. `SubmitEpoch` compares it with the adopted id:
  a mismatch is fatal (I1). One integer compare per submission.

CS, `Frame::Revision`:

- A new input kind, `PlacementInput { version, moved entries, staged epochs }`, next to texture and buffer versions.
- `FrameVersionsFor` and the version set (`IResourceVersions`) name the moved multi-epoch candidates' pending versions, so
  member recordings resolve them as they resolve any pending version.

### 2.3 Who decides, and when versions are adopted

1. **Inputs.** A summary changes (a staged build's plan, a fragment source's build), or `FramePlacement` finds a compaction due
   (section 2.6). `FramePlacement` raises a revision input, through the same event the revision lane takes for variables.
2. **Lane.** The revision lane asks `FramePlacement` for a pending version against the adopted one. It is computed on the lane,
   never on the render thread.
3. **Closure.** Derived, never listed:
   - the epochs whose staged builds are already in the revision;
   - `GraphHost::EpochsDeclaring(moved multi-epoch slots)`;
   - the epochs with graph-local entries in `Moved()`. Each gets a staged build placed from the pending version;
   - for a compaction or a heap change: every epoch with residents in a replaced heap (`FramePlacedResidents`).
4. **Record.** Every member records every frame slot that has a schedule, on its staged build, against the pending versions
   (`AdvanceRevisionRecordings`, as today). DCLF's epochs are a fragment source's: its fragment is recorded against the
   revision's versions (`FrameVersionsFor`). A member with no schedule (an epoch of another frame kind) needs a staged build and
   no recording. Its next schedule records on the attached build after the attach.
5. **Adopt.** One Begin, in `AdoptLatest`, in this order: versions `AdoptAll` (the moved candidates' new versions become
   current); `OnVersionsAdopted` listeners (native D3D11 records follow here, I6); `AttachStagedEpochGraphs(closure)`;
   `FramePlacement::Adopt`; `InstallRevisionSchedules`; then the anchor caches drop recordings of older version serials
   (`DropStaleVersionRecordings`, which already covers a serial change, since placement rides the version set).
6. **Retire.** The replaced versions, graphs and heaps go when the frames in flight that used them complete (I4).

Nothing decides per graph. The render thread never waits: a revision whose recordings are not ready is not adopted, and the
frame runs the adopted one (decision 4a: late adoption is allowed, latest wins).

### 2.4 Kept recordings and descriptors

- Old recordings never run after the adoption: their schedules are replaced, the caches drop them, and the per-submission check
  makes any survivor fatal. This covers revision copies, live kept copies, cache entries and recordings "ahead" for other frame
  kinds (`Schedule`'s first schedules).
- Inline late lists belong to the staged graph's batches, so they are new lists. Their untouched signature (indices) does not
  need to see the move.
- New objects and new versions have new descriptor slots. Old slots are freed after the frontier, once no lease holds them, as
  today. No slot is rewritten in place (I7). Rule: frame-placed resources are pinned against the at-idle relocation
  (`CS_ORG_DEFRAG`); placement owns their memory.
- Late-bound indices (DCLF's `GraphAnswers`, latches) follow the adopted version, and commits run after the adoption point. So
  they agree with the frame (I8). `GraphAnswers` drops its answers on a publish, which version adoption is.

### 2.5 Heap lifetime and byte reuse across the switch

I2 at the switch: frame N (old version) can still run on the GPU while frame N+1 (new version) starts, on another queue. Two
ways to keep it:

- **(a) Disjoint bytes.** Moved entries go only into bytes no old-version entry uses (free bytes, or a new heap). Peak memory
  rises by the moved bytes for the frames in flight. A compaction then needs a second set of heaps, up to the full need (about
  101 MB measured in placement.md) for two or three frames.
- **(b) Switch wait.** Moved entries may take old-version bytes. The first submission of the adopted frame on each queue waits
  for the last old-version submission on every queue (one timeline wait per queue, once per switch). Memory stays at the need.

Recommendation: (b) for compactions, and (a) is free whenever the moved entries fit in free bytes (the planner prefers them).
The wait is once per layout change. Whether ORG's alias ledger already orders bytes across frames on other queues must be
checked first (migration step 1). If it does, (b) needs no new wait. External epochs (guest's segments in DXVK's command
buffers) carry the wait in their segment's waits.

### 2.6 Compaction, growth and the trim

- Growth: a layout that does not fit makes a new heap for the overflow only. Stable entries stay.
- Compaction replaces today's trim and the "smaller" rule. It is due when the adopted heaps exceed the packed need by more than
  `TrimSlack` and a threshold (question 3), and the summaries have been quiet for `trimAfter`. It is a revision whose closure is
  every placing epoch. It is rate limited, since every member records again.
- Rare by design: with stable entries, a staged build that adds transients moves nothing else.

### 2.7 D3D12, Vulkan and guest

| | D3D12 | Vulkan | Guest (DXVK) |
| --- | --- | --- | --- |
| A move | new placed resource (`CreatePlacedResource`) | new `VkImage`/`VkBuffer` bound at the offset | ORG transients as Vulkan; engine targets are DXVK images, never candidates |
| First use of reused bytes | render targets and depth need Clear, Discard or a full Copy first (D3D12 rule): `barrier.discard` must become `DiscardResource` for them (to check in BasicRHI) | `UNDEFINED` initial layout | as Vulkan |
| Heaps | tier 1 (Pascal, `pascal-support.md`): one category per heap, which the memory classes already keep apart; heap creation is slow, so on the lane | `vkAllocateMemory` on the lane | as Vulkan |
| Kept lists | inline late lists not kept (`keepsList=false`); revision copies are kept | kept | kept |
| Out-of-graph readers | native D3D11 records (follow in `OnVersionsAdopted`) | same | none placed (exports are DXVK's) |
| Switch wait | queue `Wait` on the other queues' fences | timeline semaphore waits | also the external execution's segment waits |

### 2.8 Cost

- Render thread: the adoption adds the version swaps of moved candidates, the native follow (it runs at the seal today, so it
  moves rather than adds), `FramePlacement::Adopt` (a pointer swap) and the attach. Estimated under 0.2 ms, once per change.
- Submit thread: one compare per submission (I1 check). No steady cost otherwise. The removed probe re-plans also take
  forced structural edits off the host thread's preparations.
- Lane and host thread: staged builds of the closure (tens of ms each, off the render thread) and re-recordings of every member
  slot (DCLF's epochs are the large part). Only at changes, and rare once stable entries are in.
- Memory: a staged graph per member while the revision prepares. With (b), no second set of heaps.
- Latency: a layout change waits for the slowest member's recordings. Frames meanwhile run the adopted layout, which is correct.

## 3. Direction B: a reuse-aware alias planner

Each graph keeps adopting versions on its own (the probe), but a new version never moves anything a live recording binds. Mixed
frames are then safe because both versions agree on every resource either one's recordings name.

### 3.1 Pins

- A graph's plan makes one `PlacementPin` per plan: its epoch, build generation, version id and, per frame-placed candidate,
  the object identity, heap generation, offset, size and its epoch-slot interval.
- Every recording made under that plan retains the pin in its `RecordingRetention`, so the pin lives until the recording's last
  GPU work retires (I4). `FramePlacement` keeps weak references.
- **Hard pins**: recordings in a schedule, in flight, or published copies. **Soft pins**: cache entries no schedule holds
  (other descriptions, other slots, "ahead" recordings). The planner ignores soft pins. A cache entry whose pin disagrees with
  the graph's adopted version is dropped at its next `Find` (beside today's `replaced` lambda).

### 3.2 What B can move

- Every resource of an epoch is pinned by that epoch's current recordings. So under B nothing moves while it is in use. A new
  version only adds entries in free bytes, and frees an entry's bytes once its last hard pin is gone.
- Multi-epoch candidates must never move under B, even unpinned. A graph still on the old version can record against the old
  backing after another graph moved it, which breaks I1 in the next mixed frame. Their identity pins them for good.
- B is therefore a non-moving allocator over frame lifetimes: append, and free on retire.

### 3.3 The planner

- Inputs: the summaries, the hard pins, and the adopted heaps.
- Every hard-pinned entry is fixed: same heap generation and offset. Its lifetime is the union of its pinned interval and its new
  one. A pin whose epoch was rebuilt since (ranks no longer valid) holds its bytes over the epoch's whole slot.
- Everything else is packed around the fixed intervals (`PackGreedySweepLine` with pre-placed occupants; the plan's own "fit into
  free bytes" step already does this per graph). Overflow takes a new heap, so a version's block becomes a list of heaps.
- Validity at adoption: a graph adopts a version only if it honours every hard pin of that graph's epoch. Pins of one epoch are
  made on the host thread that also re-plans that epoch, so the check is local. Another epoch's pins are never moved.

### 3.4 Heaps, descriptors, readers

- Heaps live while a block or a pin names them. Nothing replaces a heap under a pin, so the old-heap leak becomes fragmentation.
- No moves means no slot rotation and no follow for pinned resources (I6, I7, I8 hold trivially). New resources get new slots.
- Out-of-graph readers: multi-epoch engine targets never move under B, so the seal-time follow sees nothing.

### 3.5 Cost

- Planner on the `FramePlacement` worker: gather hard pins (one walk over the weak pin list, about a hundred entries each).
- Submit thread: nothing. Host thread: the forced re-plan per adoption stays (a structural edit per graph per version).
- Memory: fragmentation grows with every change that is not a full re-record. It can never compact while the scene is steady.

### 3.6 Where B fails

B cannot compact, cannot trim, and cannot move a shared resource. Any of those needs every recording of the affected epochs
replaced at once, which is direction A. B alone also keeps the per-graph re-plans and the probe, which the churn fix showed to be
fragile.

## 4. The stale-holder leak (512 MB against 101 MB)

### 4.1 Most of the number is the metric (checked in code)

The line "placed from a frame placement now 512.68 MB" is `FramePlacement::LogVersion`'s `framePlaced`: the sum over every
epoch's latest summary of `PlacementSummary::framePlacedBytes`. Each graph's `framePlacedBytes` adds the full size of every
candidate it placed (`RenderGraphPersistentStructural.cpp`, `placeFrom`). So:

- it is unaliased: two resources that share bytes count twice;
- a multi-epoch resource counts once per epoch that places it;
- the 101 MB on the same line is `version.Bytes()`: packed block capacity.

These are different units. Without a leak the sum would still exceed the packed need several times over. The real holder
figure is `LogMemory`'s "placement heaps X MB current + Y MB replaced and still alive", with each heap's holders.

### 4.2 Real holders (checked, sizes not measured)

- Graphs that do not prepare: an epoch of another frame kind (menu, loading screen) adopts a version only at its next
  preparation, so its residents keep replaced heaps (relocation log entry 9).
- Cached recordings: anchor cache entries of other descriptions, slots and frame kinds hold their publications' bindings, hence
  the heap generations. `HeldOlderRevision` shows the same class for versions.
- Staged graphs and retiring graphs, until the frontier.

### 4.3 Fix in each direction

- A: the closure includes every epoch with residents in a replaced heap (a staged build, no recording when it has no schedule),
  and adoption drops stale cache entries. A check after the frames in flight retire names any replaced heap still alive and its
  holders (residents by epoch, recordings by stage). Fatal in test builds.
- B: soft pins are dropped on disagreement. Pinned bytes remain by design (fragmentation, not a leak).
- Both: replace the metric with distinct placed bytes (once per object) beside the packed need, and log replaced-heap bytes in
  the version line.

## 5. Trade-offs, combining, recommendation

| | A: atomic switch | B: reuse-aware planner |
| --- | --- | --- |
| Correctness | I1-I8 by construction: one version per frame | I1 only while shared resources never move; per-epoch pin checks |
| Compaction, trims, growth | yes, as revisions | no |
| Memory | at need, with the switch wait; a staged graph per member while preparing | fragmentation grows |
| Render thread | adoption, once per change | nothing new |
| Submit thread | one compare per submission | nothing |
| Re-recording | every member slot per change | none beyond the graph's own |
| Latency | waits for the slowest member | none |
| Fits existing design | the frame revision (versions, staged attach, fragments, `EpochsDeclaring`) | the probe path the frame revision plan wants gone |
| New mechanisms | placement input; placed versions; stable entries; switch wait | pins; fixed-occupant packing; multi-heap blocks |

**They combine, and the combination is the recommendation: B's planner policy, A's adoption.**

- Every placement change is adopted atomically (A). The probe-driven per-graph adoption is removed.
- The planner keeps stable entries where they are (B's idea, without pins: the adopted version itself is the obstacle set,
  because under A the adopted version is exactly what every live recording binds). So the closure of an ordinary change is the
  staged-build epochs the revision already carries, and nothing else re-records.
- Compactions, trims and heap changes are full-closure revisions, rate limited.
- Pins are not needed: atomic adoption makes "what live recordings bind" equal to "the adopted version", plus the frames in
  flight, which the switch wait or disjoint bytes cover.

Pure B is not recommended: it cannot reclaim memory, and its safety rests on shared resources never moving, which is the main
target of frame placement (engine targets, about 91 MB, old plan section 3).

## 6. Migration and proof

### 6.1 Steps

| # | Step | Size | Gate |
| --- | --- | --- | --- |
| 0 | Metric: distinct placed bytes, packed need, replaced-heap bytes and holders by kind in the version line | S | logs only |
| 1 | Checks behind a switch (`org.placement_check`), counted, fatal in test builds: per-submission placement id (I1); per frame, every multi-epoch resource bound at one backing generation (I1); a byte-time overlap census of frame-placed bindings per frame (I2); first access of a new backing is a write (I3); replaced heaps alive past the frames in flight (I5). Also settle whether the alias ledger orders bytes across frames on other queues (2.5) | M | reproduces the hazard with placement on |
| 2 | `ORG_PLACEMENT_STRESS=N`: in world, publish a layout with permuted offsets every N frames, so a hazard shows in seconds instead of 1 run in 3 | S | step 1 fires on today's path |
| 3 | `FramePlacement`: adopted and pending; `Compute` against a base with stable entries; `Moved()`; growth heaps; unit tests in `tests/FramePlacementTests.cpp` (same inputs give the same layout; stable entries keep offsets; moved sets) | M | tests |
| 4 | Placed versions (`VersionedTexture`/`VersionedBuffer` made at a version entry); multi-epoch candidates versioned or excluded (CS declared transients) | M | placement off unchanged |
| 5 | Revision input: closure derivation, staged builds placed from the pending version, adoption order of 2.3, native follow in `OnVersionsAdopted`, cache drop | L | placement on, stress clean |
| 6 | Remove the probe re-plans for frame-placed candidates (`framePlacementChanged`, `adoptedMoved`, `placementMoved`), the trim-as-new-id and the "smaller" publication; compaction as a revision | M | same |
| 7 | Switch wait (2.5 b) where step 1 shows it is needed; apply the same rule to arena-path staged switch-ins if step 1's census finds overlaps there | S | census clean |
| 8 | Decide the default (user), then the old plan's step 7 deletions (frame arena, positions, private pools, `DeclareTransient*`) | - | user decision |

### 6.2 Proof

- Modes: `native-vulkan`, `native-d3d12`, `guest`.
- Configs: `placement-resize` and `resize` (the original defect), `switchin-stress` (48 staged builds a run), `dynres`, `ssgi`,
  `river`, `menu` (frame kinds and idle epochs), `vram-loads` (memory), each with `ORG_FRAME_PLACEMENT=1` and the step-1 checks;
  plus `placement-stress` (a new config: river's scene with `ORG_PLACEMENT_STRESS=60` and a shot burst after each switch).
- Pass: zero check findings; consecutive-frame bursts after every switch show no dark, green or garbage frame (judged by eye
  and by the frame mean against its neighbours, since eye adaptation spreads a bad frame over seconds); Vulkan sync validation
  on `native-vulkan+placement-stress`; D3D12 debug layer with GPU-based validation on `native-d3d12+placement-stress` (reads of
  Undefined, missing discards).
- Memory: `vram-loads` alias bytes with placement on at or under the frame arena's 136 MB baseline; replaced-heap bytes zero
  once the frames in flight retire. If placement does not beat the arena, it has no reason to be on.
- Cost: `[Pacing]` submit time within 0.1 ms of off; adoption time in Begin under 0.2 ms; adoption latency in frames logged per
  change.
- The checks make one run per mode and config enough to judge correctness; the stress config gives hundreds of switches a run.

## 7. Questions only the user can answer

1. Byte reuse at the switch: one timeline wait per queue at each layout change (memory stays at the need), or disjoint bytes (no
   wait, up to twice the transient need for two or three frames at a compaction)? I recommend the wait.
2. Is it acceptable that a layout change waits for every member's recordings, DCLF's epochs included, before it is adopted
   (frames meanwhile run the old layout correctly)?
3. Compaction in world: allowed when waste passes a threshold (which: for example 25 % and 32 MB), or only when a revision
   happens anyway?
4. Multi-epoch declared transients: make them versioned so they can be placed, or keep them out of placement?
5. Remove the probe-driven per-graph adoption entirely (my recommendation), or keep pure B as a mode?
6. Step 1's checks: fatal only in test builds, or always?
7. The same switch rule for the arena path's staged switch-ins (the open question in `switchin.md`), if step 1 finds overlaps there?
8. Approve the game runs for steps 0-2 (a placement-on `vram-loads` with `ORG_FRAME_PLACEMENT_LOG` for the real holder bytes,
   and stress runs), and who runs them.

## User answers (2026-12-04)

- Byte reuse at a layout change: extra memory, no wait. The new layout goes into bytes no old recording can reach (up to
  about twice the transient memory for the two or three frames in flight after a change).
- Shared declared transients: versioned, so they take part in placement and move as new versions.
- Compaction in the world: only when a frame revision happens anyway (a staged build, a resize); never on its own.
- The placement checks (stale placement id at submission, bytes reused across versions, replaced heaps still alive): fatal in
  test builds only; Release logs and carries on.
- Per-graph adoption: removed; every placement change goes through the atomic frame revision, and a layout change takes
  effect once every member (DCLF included) has recorded against it.
- The arena path's staged switch-ins follow the same rule (nothing moves in place, switch atomically).
- Implementation: after the next test release.
