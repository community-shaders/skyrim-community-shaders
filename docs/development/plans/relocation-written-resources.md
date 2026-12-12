# Why written resources do not move during play

A relocation copies a resource's backing to new memory and switches the resource to it. During play, only resources that
nothing writes any more can move. This document explains what goes wrong when a written resource moves, what in the code
stops it today, and what is missing to allow it.

The problem in one sentence: **command lists recorded before a move name the old backing, so a write they make after the
move lands in memory that nobody reads any more.**

Status: a design problem, not a live bug. Written resources are kept in place, and phase 5 of
[relocation-design.md](relocation-design.md), which would move them, is not built (decision 543). The line numbers are from
`62631804a8` (CS) and `3c5cce1` (OpenRenderGraph). The failure described here comes from reading the code. It has not been
reproduced.

## Which resources can move

Every allocation has a relocation class
([RelocationRecord.h:41-46](../../../extern/OpenRenderGraph/include/Resources/RelocationRecord.h#L41-L46)):

| Class | May move | Examples |
|---|---|---|
| `ReadOnly` | At any frame boundary | Texture streaming windows, the terrain heightmap |
| `Written` | Only while the GPU is idle | DCLF's buffers, graph textures (history included), engine textures that ORG allocates |
| `Pinned` | Never | Engine geometry, engine render targets, mapped and per-frame memory |

A device-local allocation starts as `Written` unless its creator names a class
([DeviceManager.cpp:26-32](../../../extern/OpenRenderGraph/src/Managers/Singletons/DeviceManager.cpp#L26-L32)). `Seal` makes a
resource `ReadOnly`, and refuses one that has a writable view
([Holders.cpp:69-97](../../../src/RenderGraph/Relocation/Holders.cpp#L69-L97)).

Two places keep `Written` resources from moving during play:
- `MayMove` refuses them unless the GPU is idle
  ([Relocation.cpp:65-73](../../../extern/OpenRenderGraph/src/Resources/Relocation.cpp#L65-L73)).
- The mover only plans `ReadOnly` allocations
  ([Mover.cpp:271-273](../../../extern/OpenRenderGraph/src/Resources/Mover.cpp#L271-L273)).

This document is about `Written`. Pinned resources have other blockers (see "What this does not cover").

## What a move does

Moves are committed at the frame boundary: `GraphHost::SealSubmitted` calls `CommitRelocationsNow(false)`
([GraphHost.cpp:2089](../../../extern/OpenRenderGraph/src/Host/GraphHost.cpp#L2089)), which runs `relocation::Service::Commit`:

1. Drain the submission thread, so all work submitted so far is ahead of the copy
   ([Relocation.cpp:931-933](../../../extern/OpenRenderGraph/src/Resources/Relocation.cpp#L931-L933)).
2. Submit the copies. Both backings are taken exclusively, so the copy waits for every earlier declared access on every
   queue, and every later one waits for it
   ([Relocation.cpp:783-784](../../../extern/OpenRenderGraph/src/Resources/Relocation.cpp#L783-L784)).
3. Make every graph queue wait for the batch
   ([Relocation.cpp:1029-1057](../../../extern/OpenRenderGraph/src/Resources/Relocation.cpp#L1029-L1057)).
4. Switch the resource to the new backing. `AdoptRelocatedBacking` swaps it and marks the old version moved away
   ([PixelBuffer.cpp:285-306](../../../extern/OpenRenderGraph/src/Resources/PixelBuffer.cpp#L285-L306),
   [BackedResource.h:118-123](../../../extern/OpenRenderGraph/include/Resources/BackedResource.h#L118-L123)).

Recordings made before step 4 hold the old backing, which keeps its memory alive. That makes a late **read** safe: a
read-only resource has the same contents in both places. It does not make a late **write** safe.

## The lost write

`H` is a history texture that frame N+1 writes and frame N+2 reads.

| When | What happens | Newest contents of `H` |
|---|---|---|
| During frame N | Frame N+1's command list is recorded. It names `H`'s old backing. | old |
| End of frame N | The commit copies old to new and switches `H`. | old and new |
| Frame N+1 | The recorded list is submitted and writes the **old** backing. | old only |
| Frame N+2 | A list recorded after the switch reads the **new** backing. | It reads frame N's data |

Frame N+1's write is lost. No validation layer would report it, because every access is correctly synchronized. A barrier
or a wait can only decide whether the copy runs before or after the write; neither changes the address the write goes to.

The drain in step 1 does not help either. It covers work that was already submitted, not work that is recorded and still
waiting to be submitted.

## Where stale recordings come from

There are two sources, and they need different fixes.

### 1. Live epochs: tickets prepared ahead

ORG's host thread prepares an epoch's next ticket about one frame ahead, with its command lists already recorded
([persistent-epochs.md, "Async epochs: tickets"](../../../extern/OpenRenderGraph/docs/persistent-epochs.md)). A ticket can
therefore be ready while the commit runs.

`SubmitEpoch` checks that a ticket is still current and prepares it again if not
([GraphHost.cpp:4261-4294](../../../extern/OpenRenderGraph/src/Host/GraphHost.cpp#L4261-L4294)). **That check does not see
moves.** `Current` compares two things
([GraphHost.cpp:414-418](../../../extern/OpenRenderGraph/src/Host/GraphHost.cpp#L414-L418)):
- the passes' revision hashes
  ([RenderGraphPersistentTickets.cpp:308-316](../../../extern/OpenRenderGraph/src/Render/RenderGraph/RenderGraphPersistentTickets.cpp#L308-L316));
- the host's `backingVersion` counter, which only `NoteNewVersions` advances
  ([GraphHost.cpp:3737-3740](../../../extern/OpenRenderGraph/src/Host/GraphHost.cpp#L3737-L3740)). The relocation commit does
  not call it ([GraphHost.cpp:2123-2164](../../../extern/OpenRenderGraph/src/Host/GraphHost.cpp#L2123-L2164)).

A check that does see moves exists, `PersistentRecordingBackingsCurrent`
([RenderGraphPersistentTickets.cpp:289-299](../../../extern/OpenRenderGraph/src/Render/RenderGraph/RenderGraphPersistentTickets.cpp#L289-L299)),
but for live epochs it only decides whether the host thread may reuse a kept recording for a new ticket
([GraphHost.cpp:3610-3615](../../../extern/OpenRenderGraph/src/Host/GraphHost.cpp#L3610-L3615)). It is not applied to a ticket
that is already prepared.

### 2. Revision-driven epochs: recordings that keep running

Revision-driven epochs, which run CS's scheduled stages, submit the same recording again and again, one copy for each frame
slot. After a move, CS notices that a recording's backing moved, asks for a new one, and **keeps running the old one until
the new one is ready**
([FrameAnchorsStages.cpp:228-251](../../../src/RenderGraph/FrameAnchorsStages.cpp#L228-L251)). Each slot switches when its own
recording is ready.

For read-only resources this is the right choice: no frame waits. For a written resource it loses writes for as long as the
old recording runs, and while some slots have switched and others have not, consecutive frames write to different memory.

The same file already enforces the stricter rule for *versions*: a recording that binds a replaced version outside a frame
revision is an error
([FrameAnchorsStages.cpp:181-188](../../../src/RenderGraph/FrameAnchorsStages.cpp#L181-L188)). Moves are exempt from that rule.

## The GPU being idle is not the full condition

`Written` resources may move when the GPU is idle. The idle defragmenter drains submissions and waits for the GPU, then
commits with `gpuIdle` set
([GraphHost.cpp:2166-2218](../../../extern/OpenRenderGraph/src/Host/GraphHost.cpp#L2166-L2218)). But an idle GPU says nothing
about tickets that are prepared and not yet submitted, or about recordings that will be submitted again. From reading the
code, the same lost write is possible there.

Nothing in CS calls `DefragmentAtIdle` today, since the mover replaced it
([RenderGraphRuntimeFrame.cpp:133-141](../../../src/RenderGraph/RenderGraphRuntimeFrame.cpp#L133-L141)). Check this before
using that path again.

## What a fix needs

The rule to enforce: **after a written resource switches, nothing that names its old backing may be submitted.**

### Already built

- **Immutable backing versions.** Each backing generation is a `BackingVersion` object, and recordings pin the one they
  bound ([BackedResource.h:35-47](../../../extern/OpenRenderGraph/include/Resources/BackedResource.h#L35-L47)). Finding out
  that a recording is stale takes one load for each resource it binds.
- **The copy and its ordering.** The batch at the drained frame boundary comes after every submitted write.
- **Switching versions together with their recordings.** A frame revision adopts new versions of textures and buffers with
  the recordings that bind them, then calls `NoteNewVersions` for the live tickets
  ([RevisionAdopt.cpp:144-181](../../../src/RenderGraph/Frame/RevisionAdopt.cpp#L144-L181)).

### Missing

1. **Live tickets: reject one that names a moved backing.** Either the commit calls `NoteNewVersions` after moving a written
   resource, or `Current` also checks the ticket's own bindings. `SubmitEpoch` already knows how to replace a stale ticket.
   - The call is the smaller change, but it makes every live ticket stale. The render thread waits for each replacement, so
     each move would cost frame time.
   - The check only replaces tickets that use the moved resource.
   - The alternative in [relocation-design.md](relocation-design.md), section 14.4, is to delay the move until no prepared
     ticket pins the old version. Nothing is prepared twice, but a ticket is normally always in hand, so the move may wait
     a long time.
2. **Revision-driven epochs: move by re-version.** Waiting for pins cannot work here, because the schedule holds the old
   recording until a replacement exists, and the replacement is only asked for after the move. The order has to be
   reversed:
   1. make the new backing as a new version;
   2. record every affected stage and slot against it;
   3. at the frame boundary, copy the contents and adopt the version and those recordings together.

   Frame revisions do this for resized and grown resources. What they lack is a contents copy in the relocation batch at
   the moment of adoption.
3. **A versioned form for each resource that should move.** DCLF's scene buffers have one (`GrowableBufferSet`, where
   [`RequireNewer`](../../../extern/ORGModuleServices/include/ORGModuleServices/GrowableBufferSet.h#L228-L229) asks for a new
   version at the same size). Other graph buffers and textures need the check or a versioned slot.
4. **Addresses and indices stored in GPU data.** DCLF writes buffer device addresses into its own buffers, and the graph
   cannot see those uses. The mover leaves buffers alone for this reason
   ([RenderGraphRuntimeFrame.cpp:149-152](../../../src/RenderGraph/RenderGraphRuntimeFrame.cpp#L149-L152)): after a buffer
   move, frames were drawn before the scene set had the new addresses. Buffers that hold a buffer view ref are refused too,
   because the ref is rewritten in place
   ([DynamicBufferBase.cpp:639-644](../../../extern/OpenRenderGraph/src/Resources/Buffers/DynamicBufferBase.cpp#L639-L644)).

`ContentLifetime` already says what each resource needs: `History` and `Persistent` contents must be copied, while
`Transient` contents are rewritten before they are read, so they need no copy.

### How to test it

A stress mode that moves a written resource every frame, with the old range poisoned after the switch, would turn a lost
write into a visible error. Today's stress switch picks `ReadOnly` resources only
([Relocation.cpp:702](../../../extern/OpenRenderGraph/src/Resources/Relocation.cpp#L702)). A development check at submission
would catch the cause directly: fail when a submitted recording writes a backing whose version is marked moved away.

## Is it worth building?

Not for memory alone. The last census (RX 7800 XT, with texture windows already moving) estimated that moving every written
resource would free 0-3 more blocks, at most about 190 MB
([relocation-design.md](relocation-design.md), section 12, item 5). It becomes useful if something else needs written
resources to move.

## What this does not cover

- **Engine geometry** is read-only once loaded, so it has no lost-write problem. It is pinned because DCLF stores its device
  addresses. It is also the only class the census found to free noticeably more at a door load (about 3 blocks).
- **Engine render targets** are pinned because kept recordings expect the image to be in a certain layout
  ([GraphResources.cpp:458-461](../../../src/RenderGraph/GraphResources.cpp#L458-L461)).
- **Undeclared readers on other queues** were a separate ordering problem, solved for the texture windows
  ([window-relocation.md](window-relocation.md), "Ordering against undeclared readers", decision 539).
