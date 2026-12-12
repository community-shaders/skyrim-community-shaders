# One GPU memory and relocation model, owned by OpenRenderGraph

Status: **plan for review, nothing built.** It comes from reading the code at CS `f7c942a364`, OpenRenderGraph `3c5cce1` and
BasicRHI `32b603b`. Line links are to those versions. Statements about the code were checked by reading it. Section 3 and
everything after it is a proposal. Open points are collected in section 9.

This plan builds on *Relocation without a global GPU drain* (design proposal 1, 11 December 2026), called "proposal 1" here and
cited by section (P1 §5B). Proposal 1 isn't in this repository, so each citation also says what it refers to. Section 8 lists
what this plan keeps, changes and drops from it.

Related documents:
- [relocation-written-resources.md](relocation-written-resources.md): why a written resource can't move during play today.
- [relocation-design.md](relocation-design.md): the current system, with the block census.
- [window-relocation.md](window-relocation.md): how texture streaming windows move today.

## 1. Goal

OpenRenderGraph (ORG) is a general-purpose framework for real-time rendering, and Community Shaders (CS) is one client of it. We
want one answer, in ORG, to three questions about any GPU memory:
- Who keeps this memory alive?
- May it move, and if not, why?
- Who has to know when it moves?

Today CS and ORG answer them in many different ways (section 2). A single model is worth building for its own sake: it removes
mechanisms, makes "why is this block still here" answerable, and lets later clients move memory safely. The memory it saves in CS
today is small. The census on an RX 7800 XT puts written resources at 0-3 blocks, at most about 190 MB, beyond the windows that
already move. So the census sets the order of the work, not whether to do it.

**Not goals:** moving memory the CPU writes through a pointer, moving aliased transient memory, moving memory a foreign allocator
owns, and narrowing today's conservative GPU waits.

### Constraints

- Shaders keep reading direct descriptor indices and addresses. No extra lookup in vertex or pixel shading (P1 §1).
- No device-idle waits, and no waits on the render thread beyond the submission drain that a commit with moves already does.
- No new locks or cross-thread synchronisation where an ordering that already exists will do.
- A resource whose native handle the game or a mod holds doesn't move behind its back.
- No CS, Skyrim, D3D11 or DXVK concept in ORG.

### Terms

| Term | Meaning |
|---|---|
| Version | One placement of a resource in memory, with everything that names that placement: native object, views, descriptor slots, buffer ref, device address |
| Pin | A counted reference that keeps a version's memory alive |
| Hold | A named reason why a resource may not move now |
| Sealed | Nothing writes the contents any more |
| Boundary | The point between two frames where the owner thread commits moves |
| Ticket | A prepared run of a graph epoch. A *live* ticket is prepared from current state every run. A *revision* ticket runs a recording made ahead, as part of a frame revision. |

## 2. Where we are

ORG already has the core: a version object, a commit transaction, a mover that plans on a worker, and resources whose owner
publishes new versions. The trouble is what has grown beside them.

| Question | Mechanisms today |
|---|---|
| What stands for "this version"? (4) | [`BackingVersion`](../../../extern/OpenRenderGraph/include/Resources/BackedResource.h#L39), which holds only the allocation; [`VersionedResource`](../../../extern/OpenRenderGraph/include/Resources/VersionedResource.h), whose version is a whole resource; the named versions of [`GrowableBufferSet`](../../../extern/ORGModuleServices/include/ORGModuleServices/GrowableBufferSet.h#L103); DCLF's [`GpuResources`](../../../src/Features/DrawcallLimitFix/Core/Gpu/GpuResources.cpp#L103) entries |
| What keeps memory alive? (5) | Allocation lease, descriptor lease, follow hold, a D3D11 reference, a registration with DXVK |
| What says "don't move"? (4) | The class `Pinned`, an allocation with no record, the memory group, an upload hold |
| How is a move announced? (4) | The relocation journal, the moved-away flag, the owner's re-version callback, a listener in CS |
| Who moves things? (2) | The [`Mover`](../../../extern/OpenRenderGraph/src/Resources/Mover.cpp#L214), and the older [`DefragmentAtIdle`](../../../extern/OpenRenderGraph/src/Host/GraphHost.cpp#L2166), which nothing calls |
| What is a move? (2) | An in-place switch of a resource's backing, and a re-version its owner builds. The re-version writes no journal entry and marks no version. |

### 2.1 What is wrong, beyond the number of mechanisms

1. **A recording made before a move can still be submitted after it.** Three ways of binding a recording follow three rules:
   - A revision ticket and a live ticket that takes a candidate recording return
     [before the check for moved backings](../../../extern/OpenRenderGraph/src/Render/RenderGraph/RenderGraphPersistentTickets.cpp#L191-L217).
   - Kept live recordings are [checked](../../../extern/OpenRenderGraph/src/Render/RenderGraph/RenderGraphPersistentTickets.cpp#L225).
   - A live ticket already prepared is checked only for pass revisions and
     [one global version counter](../../../extern/OpenRenderGraph/src/Host/GraphHost.cpp#L414-L418), which a relocation doesn't
     change.

   If the recording writes, its write lands in memory nobody reads any more. Nothing breaks today, because the only moves that run
   are of sealed contents.
2. **The existing check can't simply be applied everywhere.** It calls any moved backing stale. Sealed contents are identical in
   both places, so it would redo tickets after harmless moves, with the render thread waiting for them. It also doesn't see
   re-versions.
3. **The classes are set by hand and give no reason.** A block kept by one `Pinned` allocation doesn't say who pinned it or why.
4. **A buffer whose address was given out goes back to "idle only".**
   [`FollowAtIdle`](../../../src/RenderGraph/Relocation/Holders.cpp#L48) does this because nobody is told which GPU data contains
   the address.
5. **A DCLF lease on an ORG buffer doesn't keep its memory.** It holds the
   [D3D11 object](../../../src/Features/DrawcallLimitFix/Core/Gpu/GpuResources.cpp#L118-L127), on the assumption that ORG buffers
   never move.

## 3. The model

All of this is in ORG.

1. **Resource.** The logical thing. Its identity doesn't change when it moves.
2. **Version.** Today's `BackingVersion`, completed: it owns the native object, the allocation, views, descriptor slots, the buffer
   ref and the address. It is immutable once published, except for its state:
   - *current*
   - *superseded, contents still good*
   - *superseded, must not run*

   Growing, streaming and moving all produce a version. They differ only in who asked and whether the shape changes.
3. **Pin.** A shared reference to the version, and the only way to keep memory alive.
4. **Hold.** A named, counted reason why a resource can't move: upload pending, mapped, aliased, native handle given out, address
   given out with no follower.
5. **Follower.** An owner of GPU data that contains addresses or descriptor indices. It pins the versions its data names, reads the
   change feed, updates its data through its own log, and then drops the old pins.
6. **Change feed.** Today's journal, with every kind of move in it: resource, old version, new version, reason.
7. **Move.** One transaction: prepare a new version, copy if the contents matter, switch, retire. An owner that has to build the
   new version itself, such as a streaming window whose size also changes, takes part by supplying it.

### 3.1 Who pins what

| Holder | Pins | Until |
|---|---|---|
| Recording | Every version it binds | The recording is dropped |
| Ticket or submission | Its recording's versions | The GPU is done |
| GPU data (rows, tables) | Every version its rows name | Every copy of the rows is up to date, and the frames that read the old rows are done |
| Application handle (a wrapper) | The version it wraps, plus a hold if the native handle can escape | It is repointed or destroyed |
| Move batch | Both versions | The copy is done |

Memory is freed when its last pin is gone and the GPU queues are past it. This is the split P1 §1 asks for: an old recording may
keep memory alive without being allowed to run.

### 3.2 Two ways to switch

| | Relaxed, for sealed contents | Strict, for written contents |
|---|---|---|
| Why | Both copies hold the same bytes | Two copies would drift apart |
| Copy | At any boundary after the first fill | At the switching boundary, after the last write to the old version |
| Old recordings | May still run | Must never be submitted again |
| Followers | Catch up when they can | Everything that names the resource switches at the same boundary |
| A late follower | Keeps the old block alive, and shows in the report | The move isn't made |

Contents declared discardable skip the copy but still switch strictly.

**Strict moves without making the render thread wait.** A move gets an *effective frame*, later than any ticket already prepared.
Once it is announced, preparations for that frame or later bind the new version, and preparations for earlier frames keep the old
one. `VersionedResource` already lets each preparation choose its version, so this extends something that exists. At the effective
boundary the owner thread drains submissions, copies and switches. If anything needed isn't ready, the move is postponed.

Two rules come from cases that broke an earlier form of the model:
- **Groups.** Ping-pong histories are bound by the
  [parity of the frame slot](../../../src/RenderGraph/FrameAnchorsStages.cpp#L210-L212), so both halves move together or not at all.
- **Everything that can fail runs before the first switch.** The switch itself only stores pointers. Otherwise a failure could
  leave half a group moved.

### 3.3 What makes a recording stale

One check at submission, the same for live, candidate and revision tickets: **does it pin a version that must not run?**
- A live ticket that fails is prepared again, through the
  [path that exists](../../../extern/OpenRenderGraph/src/Host/GraphHost.cpp#L4261).
- A revision ticket that fails is an error, like any other mismatch there. The strict switch has to make sure it never happens.
- With nothing moved, the check costs one atomic load per recording.
- It needs no admission gate. The check and the commit both run on the owner thread, and the commit
  [drains the submission thread first](../../../extern/OpenRenderGraph/src/Resources/Relocation.cpp#L931-L933). Work submitted
  outside the graph hasn't been checked for this (section 9).

### 3.4 What stays separate, and why

- **Transient aliasing:** making a new placement plan is cheaper than moving memory that overlaps.
- **Memory groups:** they choose a place, not a lifetime.
- **Mapped and per-frame memory:** the CPU writes it through a pointer.
- **DXVK's allocator:** ORG doesn't own that memory. It hears of those moves from an external source.

### 3.5 Does it fit a client that isn't CS?

Take a standalone city viewer: streamed meshes and textures, a bindless material table, temporal history, GPU-built draws, no older
graphics API and no mods.

| Need | Served by |
|---|---|
| Stream a mesh in, compact later | A sealed version and a relaxed switch |
| A mesh table that holds addresses | A follower with its own log. ORG knows whether it has caught up, never what a row means. |
| Temporal history | A strict switch at an effective frame |
| A screenshot library that keeps a native image | A named hold |
| A video decoder that owns its textures | An external source |
| No frame revisions at all | Live tickets bind the new version from the effective frame on. ORG must not require revisions. |

What leaks today is small: the source named [`Dxvk`](../../../extern/OpenRenderGraph/include/Resources/Relocation.h#L42), which
becomes `External`, and comments that explain general mechanisms in terms of DXVK or of CS documents.

## 4. What goes where

| Piece | Home | Why there |
|---|---|---|
| Version, pin, hold, change feed, stale check | ORG | Any renderer needs them |
| Move transaction, both switches, copies | ORG | Mostly there already |
| Planning, by one planner | ORG | Two planners would fight over the same blocks |
| The report of what keeps each block | ORG | It owns the holds and pins. CS only shows it. |
| Draining and reserved destinations, for every pool | BasicRHI | Only the allocator can reserve a hole. Today only the spill pool drains. |
| One ref per native buffer | BasicRHI | Exists. A new native buffer gets its own ref by asking, so repointing a live one goes away. |
| Sets of buffers that switch together | ORGModuleServices | A useful helper, not core |
| What a geometry or material row means, the geometry log, row copies | CS (DCLF) | Application data. DCLF is a follower. |
| Frame revisions | CS | One application's way of preparing ahead |
| D3D11 wrappers, native records, the image registry | CS | D3D11 |
| Tracking DXVK's moves | CS | A foreign allocator, reported to ORG as an external source |
| Window contents and mip choice | CS | Streaming policy |

### Per mode

- **Native Vulkan** goes first, and everything applies.
- **Native D3D12** uses the same ORG code, with one fix first: CS resolves an engine buffer
  [through a Vulkan-only query](../../../src/RenderGraph/Engine/Buffers/EngineBuffers.cpp#L300-L311). It should ask the BasicRHI
  device, which both backends answer.
- **Guest** (DXVK beside D3D11 mods): ORG memory that isn't wrapped behaves as in native. Wrapped memory, static geometry included,
  keeps the hold "native handle given out" until DXVK can repoint a wrapper.

## 5. What each part of today's system becomes

- **Replaced:**
  - the classes `ReadOnly`, `Written` and `Pinned`, and allocations without a record
  - `DefragmentAtIdle` with its idle mode and in-place descriptor rewriting, and BasicRHI's defragmentation pass
  - repointing a live buffer ref
  - separate descriptor leases and follow holds
  - `GrowableBufferSet`'s "buffers moved" epoch, and CS's `Pin`, `FollowAtIdle` and move listener
- **Clients of the model:** versioned resources, buffer sets and backing pools, streaming windows, engine buffers, native D3D11
  records, DCLF's geometry leases and follow path, its row logs, the scene buffer set, frame revisions and the image registry.

DCLF can already follow a moved buffer: for DXVK memory it
[re-acquires the buffer, keeps the old lease for the frames in flight and logs the change](../../../src/Features/DrawcallLimitFix/Core/Scene/Coordinator/Walk.cpp#L880-L943).
ORG memory never takes that path today. This plan feeds it from the change feed.

## 6. Stages

Each stage lands alone, leaves every mode working and removes something. Sizes: S is days, M about a week, L several weeks.

**Standard runs** means native Vulkan, native D3D12 and guest in the `core-validation`, `quick` and `reloc-sync` lab configs, the last
with stress moves, poisoning of old memory and the overlap check on. They pass with no new validation message, overlap miss or
poison hit. Compare timings only as pairs on the same graphics card.

| # | Stage | Size | Risk | Needs |
|---|---|---|---|---|
| 1 | One submission check | S | Low | - |
| 2 | One mover | S-M | Low | - |
| 3 | Complete the version object | M | Medium | 1, 2 |
| 4 | Named holds and the block report | M | Low | 3 |
| 5 | Move sealed buffers, geometry first | L | Medium | 3, 4, and the async detach work |
| 6 | Strict moves for written resources | L | High | 1, 3, 4 |
| 7 | Draining for every pool | M | Medium | 4 |
| 8 | Guest wrappers and engine targets (optional) | L | High | 5, 6 |

Stages 1 to 4 can run beside the [async detach work](async-detach.md). Stage 5 changes the same geometry holders, so it waits for it.
Stages 5 and 6 don't depend on each other, and the report from stage 4 decides which goes first.

### Stage 1: one submission check

- **Delivers:** the check of section 3.3 on all three ways of binding a recording. The moved-away flag gains "must not run", set from
  the resource's class when it moves.
- **Removes:** three rules for the same question.
- **Accept:** a new ORG test writes a counter into a history buffer every frame, and moves the buffer through a test source while a
  ticket is prepared. It fails before the change for live, candidate and revision tickets, and passes after it. Standard runs. The
  number of redone tickets on a short flight doesn't rise.

### Stage 2: one mover

- **Delivers:** the `Mover` as the only one. The hole of section 2.1, item 1, also exists in `DefragmentAtIdle`: an idle GPU doesn't
  make a prepared recording current. Nothing calls it, so it goes instead of being fixed. ORG's DXVK wording goes here too.
- **Removes:** about 670 lines of defragmenter, the idle mode, in-place ref and descriptor rewriting, and the allocator's
  defragmentation pass.
- **Accept:** every configuration builds, ORG's tests pass, standard runs, and `vram-defrag` ends with the same number of blocks
  within the spread between runs.

### Stage 3: complete the version object

- **Delivers:** views, slots, ref and address in the version. Pins replace leases. Versioned resources share the object. Owner-built
  versions write to the change feed and mark the old version.
- **Removes:** separate descriptor capture, follow holds, and the global counter that makes every live ticket stale after any version
  change.
- **Risk:** that counter may protect something besides moves and growth. It goes last, in a commit of its own.
- **Accept:** standard runs, ORG's version and rebinding tests, fewer redone tickets on a short flight, no change in p99 frame time.

### Stage 4: named holds and the block report

- **Delivers:** a record for every ORG allocation, and reasons with owners instead of classes. Every upload path takes a hold, and so
  does every function that hands out a native handle. A permanent report says, per block, what keeps it.
- **Removes:** hand-set pins and allocations without a record.
- **Accept:** the report explains every partly used block in a `vram-defrag` run with a door load, with no "unknown". No measurable
  frame cost while nobody asks for it. Standard runs.

### Stage 5: move sealed buffers, geometry first

- **Delivers:** sealed buffers that move while the GPU runs. `GpuResources` pins the version, and hears of moves from the feed. Windows
  use the same transaction, supplying their own version.
- **Removes:** `FollowAtIdle`, the assumption that ORG buffers never move, the Vulkan-only query, and the separate path for
  re-versions in the commit.
- **Order inside:** native Vulkan, then D3D12, each behind a switch. [Grass](../../../src/Features/DrawcallLimitFix/Features/Grass/GrassMirror.cpp#L502-L514)
  and [tree LOD](../../../src/Features/DrawcallLimitFix/Features/TreeLod/TreeLodMirror.cpp#L218-L235) look their buffers up once and
  never again, so they keep their pins and show in the report until they follow.
- **Watch:** thousands of small buffers. Moves per frame need a cap, and a log that overflows causes a full rebuild of the rows.
- **Accept:** stress moves of geometry with poisoning on, in `reloc-sync` and a short flight, with no flicker that a run without moves
  lacks. A real block is released at a door load, or the report names what kept it. No change in p99 frame time.

### Stage 6: strict moves for written resources

- **Starts with a test** of the main unknown: does a ticket prepared before a strict copy start from the right resource states after
  it? If not, a move is postponed until no ticket names the old version, or only the tickets that do are redone.
- **Delivers:** effective frames, groups and the copy at the boundary. CS's frame revisions can already renew a resource at the same
  size. They gain the copy of its contents and become a client. First one member of a `GrowableBufferSet`, then graph textures and
  ping-pong pairs.
- **Removes:** the rule that written resources never move, and the "buffers moved" epoch.
- **Cost:** one more submission drain, only in frames with a strict move. Today's drain at the commit costs 0.3-0.4 ms.
- **Accept:** stage 1's counter test with the mover making the moves, on graphics and compute and across every frame slot. Standard
  runs with stress moves of written resources. No render-thread wait beyond the drain. No ghosting that a run without moves lacks.

### Stage 7: draining for every pool

- **Delivers:** an allocator that can drain any pool and reserve destinations, so a block no longer has to be entirely movable before
  the planner starts on it (P1 §8).
- **Removes:** planning that is special to the spill pool, and moves that are prepared and then dropped because they landed in the
  wrong block.
- **Accept:** `vram-defrag` frees at least as many blocks as before, with no misplaced move and no block opened for a move.

### Stage 8: guest wrappers and engine targets (optional)

- **Delivers:** a way for DXVK to repoint a wrapper, or static geometry kept off ORG in guest. Then engine targets, whose recordings
  expect a fixed layout.
- **Removes:** two of the remaining permanent holds.
- **Accept:** standard guest runs with wrapped resources among the stress moves.

## 7. Cases tried against the model

| Case | Result |
|---|---|
| A ticket is prepared while the commit runs | Holds. It pins the version it saw, and the submission check decides. |
| Recordings of a revision are replaced one slot at a time | Fine for relaxed moves. A strict move needs every slot's recording first, or it is postponed. |
| One half of a ping-pong pair moves | Broke. Pairs move as a group. |
| A revision replaces a resource the mover is preparing | Holds. The move is dropped and its memory retires. |
| An upload is queued, then the resource moves | Broke for owner-built versions, because the upload still names the old object. Every upload path takes a hold. |
| A copy fails to submit | A relaxed move is dropped. After a strict one, tickets already bound to the new version are prepared again, so **this rare case does stall the render thread**. |
| A switch fails half way through a group | Broke. Everything that can fail runs before the first switch. |
| A follower never catches up | Memory stays correct, but the block is never freed. The planner skips blocks with such pins. |
| An old address is reused while a row still names it | Holds, because the row pins the version. |
| A worker reads the current version without a lock | Broke: the pointer can outlive the version. Workers use versions pinned for them. |
| Guest: the copy waits for DXVK work that isn't submitted yet | Could wait on itself. Today's rule stays: no wait before the copy in guest, a wait after it in every mode. |
| No free descriptors, or no hole | Holds. Preparation fails and the move is dropped. |

## 8. Compared with proposal 1

| Proposal 1 | Here | Why |
|---|---|---|
| §1 Direct addresses in shaders, "keep alive" apart from "may submit", blocks before resources | Kept | |
| §1 Ship the geometry pilot first | Later (stage 5) | The census figure for geometry assumes every other class already moves. A block empties only if everything in it can move. |
| §2 Where the current model breaks | Kept, with one correction | Moved geometry can be followed today, through DCLF's path for DXVK memory |
| §3 Physical version, access and contents as separate properties | Kept | They become the version, its holds and its content lifetime |
| §3 Resource and view keys, use sets | Dropped as new types | The resource, its view description and the recording's pins already do this |
| §4 Field recipes and a reverse index in ORG | Dropped | They would duplicate DCLF's logs. What stays is the rule that whoever writes an address pins what it names. |
| §4 Patching a shared GPU table in place | Dropped | It needs every old reader finished and can't be undone. Versioned rows with a log do the job. |
| §4 A fresh ref for each new buffer | Kept | |
| §5A Prepare while the old revision runs | Kept, simpler | Frame revisions are one client of it, not a requirement |
| §5B Admission gate | Dropped | Graph tickets have no race that needs it (section 3.3) |
| §5B Marker in the submission queue | Dropped | An upload could wait for a batch queued behind it. The drain stays. |
| §5C Check at the last submission boundary | Kept, and built first | |
| §6 Conservative ordering of the copy | Kept | Narrower waits can come later |
| §7 DCLF, owner by owner | Changed | DCLF follows through its existing path. Published descriptor indices still need an owner. |
| §8 Draining, reserved holes, a report of what blocks a release | Kept | Scoring and trial packing can wait until picking the sparsest block isn't enough |
| §9 Tests | Kept | The lost-write test opens stage 1 |
| §9 Rollout order | Replaced by section 6 | |

## 9. Open points

Not checked yet, most important first:
1. The states a ticket starts from when it was prepared before a strict copy (stage 6).
2. What the global version counter protects besides moves and growth (stage 3).
3. Whether anything outside the graph submits work on these resources from another thread while a commit runs (section 3.3).
4. The full list of places that hand out native handles or plain descriptor indices (stage 4).
5. Whether importing a D3D12 heap's shared buffer delays that heap's release. Small D3D12 buffers are ranges of one.
6. Whether a D3D11 wrapper can be repointed while a worker resolves it (stage 5).
7. Whether ORGModuleServices' retirement can join ORG's.

## 10. Decisions needed

| # | Question | Proposed |
|---|---|---|
| 1 | Must guest get the same moves? | Not for now. Window moves keep working there, and stage 8 waits. |
| 2 | Delete `DefragmentAtIdle` or fix it? | Delete it |
| 3 | Does ORG move a resource itself, keeping its identity, rather than each owner doing it? | Yes, except where only the owner can build the new version. This is what makes it one system. |
| 4 | What may a strict move cost the render thread? | The submission drain, in frames that have one. If anything isn't ready, postpone. A failed copy is the one exception. |
| 5 | Build strict moves although they free little in CS today? | Yes, after stages 1 to 4 |
| 6 | May ORG's public names change without a compatibility layer? | Yes, each in the stage that replaces it |

Questions for a reviewer:
- Is the effective frame enough to keep strict moves from making the render thread wait, or is a case missing?
- Is "relaxed for sealed, strict for written" the right line, or does some sealed resource need a strict switch?
- Does any part of section 3 assume something only CS does?
