# Unified GPU memory and relocation

**Implementation plan · OpenRenderGraph, ORGModuleServices and Community Shaders**  
Committed 11 December 2026 · Stages 1 to 5 and 7 approved · Stage 6 dropped for now

This is the plan of record for memory and relocation. It builds on the lost-write analysis in `relocation-written-resources.md`. It is intended to stand alone. Proposed API names illustrate responsibilities, not a required public ABI.

**Recommendation.** Complete ORG's existing backing version, retain one mover and one submission decision, and extend the ownership helpers that DCLF already uses. Keep shader inputs physical. Make the owner of each set of GPU-visible bytes responsible for identifying the resources those bytes can reach. Give strict replacements a private preparation phase and publish them only when every required consumer is ready.

## 1. Scope and success criteria

A renderer should be able to ask what keeps an allocation alive, what prevents it from moving, and what must change to release its block. It should get the same answer for an ordinary graph texture, a pooled buffer and an application-owned table of GPU addresses.

- Preserve raw HLSL, actual descriptor indices, native buffer addresses and the existing draw ABI. Add no dependent lookup to vertex or pixel shading and no mandatory lookup to compute.
- No device-idle wait. No synchronous re-record, worker join or wait for GPU completion caused by an optional move. Keep the existing CPU submission drain on boundaries that commit moves. A strict group drains at its own commit point. In a frame that also committed relaxed moves this is a second drain, which waits only for what was queued since the first.
- Keep the existing conservative GPU waits initially. These can serialize queues. A copy between the last write and the next read can delay that read. Zero GPU interference is **not guaranteed**. Measure it and defer moves whose cost is unacceptable.
- Optimize committed device-local bytes at a fixed workload, with a measured reserve for bursts. Count a block only when the allocator returns it.
- Keep foreign storage, untracked native exports, persistently mapped CPU memory and alias placements outside automatic relocation. Rebuild an alias plan as a unit. Retain current guest window behavior. Start new geometry support in native Vulkan.
- No CS dependency in ORG or ORGModuleServices (OMS). A standalone client can use ORG without OMS, frame revisions, a scene graph or D3D11.

**Evidence and priority.** The existing RX 7800 XT census estimated 0–3 additional blocks, at most about 190 MB, from moving written resources beyond streaming windows. The geometry result at a door load was conditional on the other occupants also being movable. These are packing estimates from one workload, not a prediction of net savings. Build the block report before deciding which expensive cohort to enable.

## 2. The boundary between libraries and features

The design puts the decision to publish in one place. It leaves the choice of how to regenerate a material or draw row with the code that understands that row.

| Layer | Owns | Must not own |
|---|---|---|
| BasicRHI | Placement constraints, compatible free ranges, drain flags, reservations, native handles, descriptor encoding, pair allocation, queue primitives | Move policy, follower knowledge, frame semantics |
| ORG | Stable resource identity, physical versions, pins and holds, eligibility, one mover, move groups, CPU publication, GPU ordering, admission and retirement, non-owning change journal, block diagnostics | Row layouts, foreign API identity, Skyrim, a required application revision system |
| OMS, optional and reusable | Owned reference values, content ownership snapshots, batched change consumption, growable set renewal, selection assembly and host retirement adapters | Decoding application tables, wrapper identity, deciding what a mesh or material change means |
| CS RenderGraph integration, shared by features | Map game objects and views to ORG versions, coordinate native wrapper and import changes, bridge DXVK, join CS frame selection with ORG, supply external completion points | Per-feature copies of the mover, lifetime rules or journal implementations |
| DCLF and other features | Logical associations, existing dirty logs and packers, content-preservation or rebuild policy, exceptional external uses | Queue fences, raw journal cursors for each feature, move planning, pointer rebasing, independent relocation epochs or per-row transaction callbacks |

### 2.1 How much machinery should a feature see?

| Feature use | Required integration |
|---|---|
| A normal pass uses a declared SRV/UAV or attachment | None beyond declaring access. ORG captures the version while recording. |
| A pass puts a descriptor or ref into frame-owned constants | Resolve through the existing preparation/commit scope. The scope retains and validates the selected dependencies. |
| A table retains indices or addresses across frames | Use the existing owned upload path or provide a batch of owners with packed bytes. Supply one dirty/invalidate operation for the table family. |
| A GPU pass generates indirect arguments or persistent references | Declare the possible resource family and how to regenerate or version its output. Reuse its existing generation pass. |
| A mod or external component keeps an uncontrolled native handle | The CS bridge issues a named hold for that lifetime. The feature has no follow code. |

A feature can always opt out by identifying an unsupported escape. Do not let the absence of a follower silently imply movability.

### 2.2 Package the integration around existing code

**ORG core.** Extend `BackingVersion`, `ResourceBindingSnapshot`, the relocation service, recording checks and version resolver. Reuse the current upload lockout and queue sequencer. Expose a narrow participant contract for owners that must prepare a replacement. Do not add a second registry of resources, a universal binary field schema, or a graph of per-field reverse references.

**OMS.** Extend `OwnedRows.h`, `ContentOwners`, `CommitUploads`, `GrowableBufferSet` and `ComposedVersions`. Use existing asynchronous revision fragments when a client already has an assembler. A small optional change reader can turn journal entries into a deduplicated set of logical IDs and an overflow flag. A reusable table adapter binds those IDs to an application's existing dirty/rebuild operation. It needs no knowledge of how rows are packed.

**CS.** Put the common adapter in `src/RenderGraph/Relocation/`. Consolidate the current Holders functions, native follow logic and DXVK source at this boundary. Keep CS wrapper registries and their existing owner threads. Expose three operations through existing resource acquisition and frame APIs where possible.

1. Resolve a game buffer or view for a pinned selection, returning the physical value and owner together.
2. Deliver invalidated CS object/view identities in batches to the subsystem that already handles refresh. A late subscriber starts from an authoritative snapshot.
3. Attach a prepared set of feature outputs, wrapper changes and recordings to the frame selection. On cancellation, discard that private set.

These are responsibilities, not three new managers. Keep the foreign source adapter when it carries a real registration or completion guarantee. Remove duplicate polling and lifetime code once the shared path covers it.

**DCLF.** Keep `GpuResources::Acquire`, `GpuTextures`, geometry and material logs, the existing scene-set producer and `ExecutionOwners` as integration points. Put the ORG-specific translation behind those boundaries. A geometry packer should still copy a ref, size, stride and address. It should never ask whether a move is in progress.

## 3. One version model

A logical resource survives physical movement. Use the existing resource ID or versioned slot as its identity, including reuse protection. A whole new owner-built object must still be associated with that stable identity. Its local backing generation can restart, so a local generation alone is insufficient.

| Concept | Contract |
|---|---|
| Physical version | Owns native object or subrange, allocation lease, descriptor storage and views, buffer pair, address base and relevant imported owners. Published identity is immutable. |
| Placement generation | Changes on every replacement. Identifies what commands physically reference. |
| Compatibility generation | Shared by interchangeable replicas. Advances on a strict replacement. Old generations cannot supply ordinary work after the switch. |
| Pin | Strong reference keeping a physical version alive. Retaining an old version does not grant permission to submit it. |
| Hold | Named reason a logical resource cannot currently move. Includes owner, reason, scope and acquisition site in diagnostic builds. |
| Access and content policy | Sealed or writable, plus preserve, fully define, or regenerate. Unknown contents default to preserve. Uncovered access requires a hold. |
| Journal head | Moves on every publication, relaxed or strict. Drives re-recording, cache eviction and follower catch-up. Never decides eligibility. |
| Strict serial | Moves only when a compatibility generation advances or a version becomes revoked or abandoned. The only key for cached eligibility. A relaxed move cannot invalidate a validated bundle. |

*Selection* means an immutable set of versions that a preparation or run resolves from. *Destination* means a prepared physical version that is not published. *Candidate* is used only in ORG's existing sense: a recording a ticket may bind. *Claim* is the mover's exclusive bit on a resource.

A `VersionedResource` remains the logical resolver. A `NamedVersions` set remains a selection of versions. A backing pool remains a placement and reuse service. They all point to the same underlying physical owners. A version's last CPU pin and the last GPU use together govern reuse. Pools may keep an idle allocation for reuse, which must be visible and trimmable in diagnostics.

Capture handles, views, offsets, address and owners from one pinned version. Lazy view creation is fine if a published slot never changes its target. A missing required view or pair rejects preparation before publication. Preserve zero/null conventions and validate offsets, alignment, bounds and overflow. For a shared D3D12 buffer distinguish the native object, suballocation and logical slice. Apply the base offset exactly once. Track the shared heap's lifetime independently of the released range.

A strict replacement requires a versioned slot, because only a versioned slot lets a preparation bind a version that is not current. A written resource that is not a versioned slot carries the named hold "not versioned". ORG gains no second way to override what a recording captures.

### 3.1 State and execution permission

| State | Prepare ordinary work | Submit ordinary work |
|---|---|---|
| Prepared, private to a move | Only for the prepared selection that owns it | Never |
| Current | Yes | Yes, with the required waits |
| Superseded compatible replica | Existing pinned users may continue | Read-only, while compatible and permitted |
| Superseded incompatible or revoked | No | No |
| Abandoned | No | No |

The state is one atomic on the physical version. Stage 1 delivers it with the values prepared, current, replica, revoked and abandoned. Stage 3 adds the compatibility generation on the logical resource, which replaces per-version "revoked" for chains. "Replica" is today's moved-away flag: a reason to record again, never a reason to refuse.

Migration commands alone may initialize a private destination. Retirement follows release of all pins and completion points. Revocation stops new admission and never cancels previously submitted GPU work.

**Relaxed** means all remaining consumers can keep using an interchangeable replica. Require identical observable data and compatible view semantics, valid dependencies, retained owners, and legal source state/layout for old commands. Sealed geometry normally qualifies. A streamed mip change needs an explicit client guarantee. A sealed table containing a now-invalid pointer does not qualify merely because its bytes are immutable.

**Strict** means publish one new selection and disallow every incompatible predecessor. Use it for mutable replacements, semantic changes, incompatible views, and tables changing their dependencies when old consumers cannot continue. Discarding contents saves a copy but does not make the switch relaxed.

Example — A moves to B and then C as identical replicas in generation 7. C is replaced by D in generation 8. A and B are now ineligible even though neither was C's immediate predecessor. Compare the logical compatibility generation, rather than walking historical versions. Revoking a single replica to drain its block is deferred to stage 8. Until then a lagging follower keeps its block and is named in the block report.

### 3.2 Holds and raw access

Generalize the existing `Resource::TryBeginRelocation` lockout. The mover can claim a resource only when no conflicting hold exists. A late holder must observe the claim before resolving any physical value, then retry against the published selection or defer. A separate diagnostic count checked before a pointer swap would leave a race. Acquire group claims in deterministic order with try-and-release on conflict. Do not wait while holding the submission sequencer. The claim is the existing relocating bit, and a hold is the existing count in the same atomic. A holder that finds the claim set may wait for the commit to end only on a thread the render thread never waits for (the uploader does this today). Any other holder defers.

An internal scoped access that returns an exact pinned value and participates in admission requires no permanent hold. An uncontrolled escape does. A foreign operation that records before enqueue must acquire the hold **before resolving** and keep it until its use is in the ordered system with a pin and a known completion point. Extend the hold through completion or indefinitely if those guarantees are missing. Upload paths follow the same rule including owner-built replacements. Preserve the current uploader's in-flight copy dependency.

## 4. Reusable ownership of embedded references

The essential distinction is between lifetime and validity. A submission can retain objects for deferred destruction that are forbidden as execution inputs. Do not apply a stale test to everything owned by a shared pointer.

### 4.1 Extend the existing OMS upload path

Today `OwnedRow::Bind` couples a descriptor index to an owner. `CommitUploads` sends those owners to `ContentOwners` by destination range. DCLF's `ExecutionOwners::Seal` captures a snapshot. These are the right extension points.

1. Extend the owned value pattern to a buffer ref and a checked address slice. A value carries the existing physical encoding plus a typed version dependency on the CPU. Keep opaque external owners for lifetime where necessary. A naked `shared_ptr<const void>` cannot say whether a dependency is executable.
2. Let a whole packed row, contiguous run or output family provide one deduplicated bundle. Avoid one allocation or atomic increment per field. Existing packers may supply their current import leases and version dependencies in bulk. Ownership is captured at resolution, not reconstructed by scanning pointer values.
3. Extend `ContentOwners::Snapshot` to distinguish **active dependencies** from **retirement-only owners**. Its current implementation combines recently replaced owners and current ranges. Validating the combined list would incorrectly reject a freshly corrected table because it still retains the old version.
4. Bind an immutable snapshot to the actual output used by a submission. An old table still in flight retains its own old dependencies. A prepared selection must not mutate the active ownership map. Preserve the current logical target key for carry-forward across growth, but isolate different physical contents with the selected version and destination content epoch. Share unchanged data or build only its delta.
5. Handle partial overwrites explicitly. Today `ContentOwners::Set` erases every overlapping range. Initially require complete replacement of an ownership unit, or split ranges and preserve owners of untouched bytes. A 4-byte edit must not drop ownership of unrelated addresses in the rest of a row. Reject partial edits to a pointer field unless the same operation supplies the complete replacement reference.
6. ORG defines the interface a run's content dependencies arrive through: an immutable list of version pins that ORG may stamp as validated. `SubmitEpoch` takes it beside the opaque resource owner. OMS's content snapshot implements it. ORG validates it with the direct bindings, in the same place. A client with only declared resources passes none. A reused recording may receive different latch data each run. Validate the **actual run's** input snapshot after its commit callback. Keep retirement-only owners through completion without testing them for submission.

Avoid strong ownership cycles between tables. Hold version pins in immutable execution/content bundles outside the physical targets they reference. For mutually referring tables, gather distinct targets once in the owning scene selection. Keep registration and journal links weak or numeric.

### 4.2 A small surface for feature authors

Illustrative calls below extend existing helpers. They are not current signatures.

```cpp
// Ordinary typed upload. The helper records the physical value and its owner.
auto vb = inputs.ResolveBuffer(mesh.vertices);
auto ib = inputs.ResolveBuffer(mesh.indices);
row.BindRef(&GeometryDraw::vertexBufferRef, vb.Slice(mesh.vertexOffset));
row.BindAddress(&GeometryDraw::indexBufferAddress, ib.Slice(mesh.indexOffset));
uploads.WriteOwned(geometryTable, rowOffset, row);

// Existing bulk packer. Keep its binary layout and attach owners once per run.
uploads.WriteOwnedRange(table, offset, packedBytes, resolvedBatch.Dependencies());
```

Choose one path per producer. DCLF's dense geometry store should use the bulk path when the import owners are already available. The typed form is useful for smaller subsystems. Do not require a second field-description database in either case.

```hlsl
Texture2D<float4> history = ResourceDescriptorHeap[HistoryIndex];
float4 previous = history.Load(int3(pixel, 0));

uint slot = DCLFMaterialTextureIndex(0);
Texture2D<float4> albedo = ResourceDescriptorHeap[NonUniformResourceIndex(slot)];
float4 color = albedo.Sample(materialSampler, uv);
```

Indices come from declared bindings, owned inputs or a registered GPU producer. Keep nonuniform indexing where lanes can diverge. Slices and reserved descriptor ranges may use checked arithmetic. A shader persisting references must have an owner capable of retaining and rebuilding the output. Reflection cannot infer arbitrary future pointer use. If the output cannot be regenerated or tracked, hold the targets.

### 4.3 Followers without a central reverse index

Register a **producer family**, not individual rows. Examples are a geometry store, a material lookup cache and a scene buffer set. For a small number of families, offer each the deduplicated proposed changes and let it intersect those IDs with its existing cache or active dependency bundle. A client can use one conservative domain when precise membership is too expensive. No global resource-to-field index is required.

For a strict change every family in scope must report unaffected, ready with an output, pending, or unsupported. Unknown means unsupported. A registered family that disappears must relinquish its outputs or cancel the transaction. New registrations, new raw escapes and newly reachable dependencies invalidate the readiness proof if they affect the group. Revalidate the owner/producer serial at commit. This closes the gap where a row starts referencing a target after planning.

There is one participant interface. Today's `adopt` callback and `IReversion` become its publish and prepare steps in stage 6. Sources hear what became of their moves in `EndCommit`, which stage 3 folds into the single capture. The interface, with optional revision fragments, expresses the following contract.

| Phase | Obligation |
|---|---|
| Prepare | Given the pinned old selection and the prepared one, compute affected outputs privately. Return unaffected, pending, ready or unsupported. |
| Validate | Confirm output serial, direct and indirect dependencies, required recordings and upload capacity against the final selection. |
| Publish | Install a prebuilt selection with a non-failing pointer/state change on the owner thread. |
| Cancel | Release private work behind any submitted initialization. Leave live rows and cursors unchanged. |

For a relaxed move the journal is sufficient for eventual catch-up. Store numeric stable identity, old/new placement and compatibility numbers, reason and sequence. Do not keep both versions alive through the journal. On overflow, rebuild from a current pinned selection. Coalescing repeated changes is safe only if incompatible generations remain detectable. Strict moves use preparation before publication. The journal reports the result afterwards.

## 5. One move transaction

### 5.1 Plan and prepare

1. Pick an evacuation target and reserve real compatible destinations. Group only replacements that must switch together. A block can be evacuated across several independent transactions.
2. Pin the source selection. Record the parent serial, placement, shape, compatibility, owner and producer revisions. Allocate detached native objects, descriptors, fresh buffer pairs and replacement outputs. Never repoint a live pair. A new RHI resource handle can acquire its own pair using the existing path.
3. Resolve all new values from a single immutable selection. A destination cannot become visible through an ordinary Current() call. Allocate identities before filling cross-references. Detect impossible execution cycles. Reuse the version resolver and OMS composed selections. `ComposedVersions` takes the first part that answers and cannot list its parts, so the prepared selection's part goes first.
4. Prepare the affected producers and recordings. Regenerate GPU-built streams, counts, sorting data and preprocessing when they contain physical references. Declare their reachable targets through the last consumer. Do not duplicate unrelated recordings. Reuse a command body when only its separately owned input data changes and its state contract still holds.
5. Replay logical changes since preparation or cancel on resize, destruction, ownership change, slot reuse or an incompatible graph revision. Normal GPU writes to a preserved source do not restart preparation. They are captured by the boundary copy.

**The effective boundary is a prediction.** Use an owner publication serial, separate from GraphHost's async hostFrame, which advances with individual preparations and retries. A predicted frame gives workers a target. It never grants execution permission.

Keep the ordinary active preparation path viable until the move succeeds. Stage a replacement recording for each affected reusable slot or a compatible alternative for that run. For a revision-driven epoch this is the existing mechanism: the new revision's recordings are made for every copy while the old revision's stay admitted, and the commit callback picks one recording per run. For a live ticket nothing equivalent exists (a live epoch refuses a recording, and its preparations take no selection). A resource written by a live ticket therefore carries the hold "written by a live ticket" until that is built. Do not execute side-effecting commit callbacks twice or overwrite the active run's latches. If a second binding selection cannot be staged for a run, the optional move must wait. A continuously changing pass may need a short-lived hold or a later loading transition.

A strict move is prepared as a revision of its own. It is not combined with a resize, a build or a variable change. If another revision is pending or arrives first, the move is cancelled and its destination abandoned.

### 5.2 Commit once, at a real boundary

The selection must be fixed before the next run resolves inputs, stages uploads or hands the engine any new handles. A strict group commits where the client adopts its selection. In CS that is the frame's adoption point, not the end-of-frame seal. The client calls one ORG operation that runs steps 1 to 4 below and calls the client's publish step once. Relaxed moves keep committing at the seal. ORG requires only an owner-thread point where no affected run is between resolving its inputs and being enqueued. ORG owns whether the move succeeded.

1. On the owner thread, preflight all participants. Verify the parent, coverage, reserved destinations, readiness, wrapper exports, command capacity and complete set of required slots. If anything is missing, keep running the active selection.
2. Drain already admitted old submissions once. Keep the existing ordering relative to uploader lockout. Acquire all required move claims without blocking, then recheck source generations, holds, the prepared inputs and the real submitted frontier. Abort the entire strict group on any mismatch.
3. Enqueue preserved copies after the latest accepted old writes. Order any corrective uploads or GPU regeneration after those copies. Install all required queue dependencies and establish the entry states. Check each submission result.
4. Publish the prebuilt group. Update the selected versions, compatible generation, follower outputs, wrappers and recordings together. Append non-owning journal entries using pre-reserved storage. Open the new selection to ordinary work and release claims. Workers read a pinned immutable selection, never an array of independently changing current pointers.
5. Reclaim old work through existing completion and pin ownership. Reject late worker results whose input selection no longer qualifies.

When all readers are owner-thread serialized, a short sequence of non-failing swaps is sufficient. Concurrent observers must acquire one immutable root or use the existing selection/lease discipline. Several independent atomics do not provide a group snapshot.

**Failure boundary.** A rejected preparation or a definite failure before enqueue leaves A active. A successfully submitted copy to a private B can be abandoned only if A is still in a valid state, all submitted work is accounted for and B retires behind it. If any queue's wait for the batch cannot be installed, no move with a copy is published in that commit. A needs no repair: the batch leaves it in its resting state and the ledgers order later users behind the batch. B retires behind the batch. A foreign move is the exception, because the foreign owner has already switched: it keeps its old-storage hold and its wait is tried again at the next commit. This is a defect in today's commit and is fixed in stage 1. An unknown submission result, device loss or an irrecoverable partial mutation requires stopping affected submissions and entering recovery. Logging a failed wait and continuing adoption is unsafe. No allocation, fallible wrapper creation or arbitrary application callback belongs after the first visible switch.

### 5.3 Submission decision

Make the final decision after binding the chosen candidate and committing run inputs, before the owner thread authorizes enqueue. Apply it to live, kept, candidate and revision-driven paths, including a replacement prepared after a failed check. Check the selected segments and actual run inputs, not unused candidates or displaced recordings.

```text
eligible(work, selection):
    require normal pass, graph, shape, heap and lease checks
    require every direct input and active content dependency to be
        selected and current, or an explicitly permitted read-only replica
    reject prepared, abandoned, revoked and incompatible versions
    require all selected input/output content stamps to match this run
    require the selection's GPU waits to cover its initialization
```

Eligibility is cached against the strict serial, per immutable bundle. A bundle is a list of immutable chunks. A chunk validated at the current strict serial is valid in every bundle that shares it, so a bundle built from a validated one checks only its new chunks. Runs that share a bundle pay once. A new latch selection is checked for the run that uses it. When the strict serial moves, every chunk in use is checked once. One load covers a validated recording or bundle on a steady frame. Continue normal pass revision and per-run checks.

A stale live ticket may use the existing reprepare path as a safety fallback. Count a relocation-induced wait as a scheduling failure. Don't enable strict moves by default for a family that hits this fallback. A stale revision recording is a development error. Never submit it. Keep eligibility separate from cache preference. Evict obsolete dormant entries even when they are still readable, and request prompt follower refresh when a replica is the last obstacle to releasing a block.

**No additional general admission lock** is needed while one owner orders every checked enqueue and publication, the drain covers all work already admitted, and outside paths use the hold or existing sequencer protocol. Verify this for external command recording, copies, uploads, carry/joined work, and multiple hosts sharing a device. If a resource is shared across independent owners, coordinate through their common sequencer or hold it. Owner-thread ordering in one host cannot serialize another host.

### 5.4 Worked counterexamples

**Lost write.** H7 has a prepared writer and several kept slot recordings. H8's copy runs after all submitted writes. A late H7 writer would now corrupt logical history even though its memory is alive. Strict publication makes that writer ineligible, including if it is hidden behind a table. A subsequent H8 writer and every reader use the same selection.

**Postponement.** A move from A to B targets boundary 103. A worker has already prepared a writer against B. At 103 an upload hold prevents the move. B stays private, its writer cannot run, and the normal A path serves 103. At 104 revalidate or rebuild B's inputs. Copy the latest A contents, including frame 103, before publishing. Cancellation permanently disqualifies B. Checking only whether A was marked moved would miss this case.

**Fresh list, stale table.** A newly recorded draw reads the unchanged allocation T. Some rows of T still point at an incompatible old index buffer. The active snapshot of T rejects the draw even though T's own backing is current. Corrected rows retain the old index buffer for retirement only, so the next draw passes.

## 6. GPU state, copies and retirement

ORG already defers part of this work. In `RenderGraphPersistentTickets.cpp`, admission calls `PrepareAtSubmission`. In `PersistentGraph.cpp`, the prediction path compares the selected backing and ledger state before reusing a barrier plan. This is strong evidence that a prepared command body can survive a change to its *entry* state. Test the exact path, including candidate rebindings and cached handoffs, before relying on it.

| Contents | Required action |
|---|---|
| Sealed immutable | Ensure the initial fill is complete. Preserve the source layout and ownership expected by any remaining readers. An early private copy is allowed when legal. |
| History or persistent | Copy after the last accepted old writer. Preserve all relevant ranges, mips, layers, planes and counters. Apply pointer corrections after copying. |
| Discardable | Skip the copy only with a full definition before any read. Include conditional execution, load/blend operations and partially written mips in that proof. |
| Regenerable | Order the producer before all consumers. Carry pins through indirect execution and any preprocessing. |
| Alias placement | Rebuild the placement plan and its barriers. Exclude the individual occupant from normal movement. |

Start with the current graphics copy and conservative synchronization for native work, including uploader coverage and post-copy waits. In guest mode preserve ledger ordering and the existing ban on a blanket pre-copy wait that could depend on unsubmitted DXVK work. Retain the window path's full barrier, post-copy waits and D3D11 lifetime requirements until equivalent coverage is demonstrated. Do not infer guest safety from native tests.

For a replacement prepared before its copy, bind the exact destination identity during recording. At admission use actual source/destination ledger states and the selected queue ownership. Rebuild dynamic handoffs when needed. If a body assumes a fixed initial state, explicitly establish it or re-record the body. Never postpone forever waiting for an always-present prepared ticket to disappear.

Retirement requires the last usable CPU owner to release the version and all relevant GPU points to complete. Include copies, late compatible readers, external work, pooled storage and foreign registrations. Keep OMS `GraphHostRetirement` and `RetirementJoin` as adapters while they combine graph submissions with a CPU frame timeline. Removing a second retirement policy is useful. Dropping a completion source is unsafe. Release descriptor pairs, views, native storage and allocator ranges through the same version lifetime. A pin can be held by a completion packet until progress passes. The allocator must never use a predicted free as an actual reservation.

## 7. CS migration in detail

### 7.1 Native geometry, the first end-to-end client

Current path — `Engine/Buffers/EngineBuffers.cpp` resolves an ORG buffer. `GpuResources::Acquire` caches by game object and returns a generation and lease. `TakeMoved` already filters stale DXVK notifications and erases an import before reacquisition. `Walk.cpp` calls `NoteRelocatedGeometry`, identifies affected slots, re-resolves the VB and IB, and feeds existing refresh logic.

Keep that shape. The implementation delta should be small at the feature boundary.

| Existing location | Revised responsibility |
|---|---|
| RG EngineBuffers::Resolve | Return a backend-neutral pinned slice, including native range, ref, checked address and physical identity, from a single capture. Keep foreign Vulkan details in the interop branch. |
| DCLF GpuResources | Retain the exact ORG version alongside any required game reference. Merge ORG change notifications and existing DXVK invalidations into the current moved-import inbox. Validate both object reuse generation and physical version. Evict the matching cached entry **before** Acquire can hit it again. |
| Coordinator::NoteRelocatedGeometry and ResolveGeometrySource | Consume the same moved list and existing geometry log. Preserve the current batch scan initially. Avoid a new per-row index until profiling justifies it. |
| KeptStores and PayloadVersions | Treat a changed physical binding like an ordinary dirty geometry slot. Replay to every destination since its own epoch. Rebuild fully on overflow. Bulk-attach dependencies to packed output. |
| ExecutionOwners and scene submission | Hold the selected content snapshot through execution. The acquisition cache can then refresh without releasing storage still named by older rows. |

Check shared VBs and IBs, second streams, partitions, draw templates, CPU view batches, shadow ranges, cached direct draws and GPU-generated sequences. A vertex move needs a new ref. An index move needs a new device address and any cached index refs. A copied shadow pool of unchanged index **values** may survive. Its source metadata must follow. `BuildDrawsCS.hlsl` already loads GeometryDraw by slot. Keep the vertex ref and index address ABI and regenerate affected commands with the existing producer.

Geometry that is never revisited needs explicit treatment. Grass and tree LOD mirrors that cache a single import must either join the shared refresh path or be reported as long-lived holders. If a holder cannot refresh, mark the resident as an evacuation blocker before paying to duplicate it. A relaxed move is safe with a permanent old pin but may reclaim nothing.

### 7.2 Materials and other texture consumers

Use `GpuTextures::RelocatedViews` as the existing client-facing model. Its current consumers include MaterialBindings, SharedBindings, AdvancedSkin, LandscapeSeams and GrassTables. Preserve their dirty logic and overflow fallback. Move generic cursor handling and deduplication to the shared layer where it reduces duplication. Keep the mapping between a game view and its internal resource in CS. A raw ORG resource ID is insufficient to identify every derived SRV variant.

Re-resolve ordinary, feature, projected, animated and pipeline shadow-mask entries. Include feedback refs, nulls and frame overrides. The existing `MainBuild::PackMaterialTextures` output contains physical indices. Supply bulk dependencies for those rows even where OwnedRow is bypassed. A texture move dirties its lookup and dependent rows. A row-buffer move changes the base stored in frame data. Those events need different work. Keep the pulled shader and depth flat-attribute shortcut unchanged.

### 7.3 Written scene sets and history

Use `GrowableBufferSet::RequireNewer` at the same capacity and connect the allocation request to the reserved hole. Seal the prepared selection as NamedVersions before constructing refs, frame records, payload parts, latches, shadow arguments and direct bindings. Compose it with the rest of the selected frame. Helpers that query the active object instead are invalid. For a preserved replacement, ordinary growth initialization cannot substitute for copying the final GPU contents.

Use existing versioned row destinations or an unused frame slot when safe. Never patch a GPU table that an old reader may still use. If a contiguous duplicate is necessary, reserve and charge its full size. When both table and targets move, initialize the table from the latest source and apply corrected fields afterwards. Discard or replay stale pending uploads so they cannot restore old addresses. Retain AddressesCurrent as a migration assertion until no post-move repair is needed.

For ping-pong history, publish the complete logical pair and parity-dependent recordings as one selection. Initially move both halves together. A later optimization may keep one physical half unchanged if every slot still binds a consistent pair. Compute parity from the actual execution boundary. Avoid embedding CS parity policy in ORG.

### 7.4 CS frame and foreign boundaries

Reuse the current frame assembler and staged build path. Separate collecting a ready selection from activating it. Do not call an operation that changes the active revision merely to test readiness. Prebuild wrapper records and exports, and make the final redirect part of the same selection. Worker lookups must acquire a stable mapping plus its version pin in one operation. A worker holding the previous mapping can finish only under its recorded access contract.

Audit `ExternalWork::SubmitInOrder` between recording and enqueue, immediate-context work, native present callbacks with empty access lists, imported image registries, published SRV queries and wrapper-returning functions. A full barrier alone does not validate a cached handle. Retain a hold wherever the bridge cannot prove ordering. Keep foreign DXVK storage registrations and old-storage leases until the foreign owner releases them. Do not move wrapped guest geometry behind a mod's back.

For standalone renderers, the equivalent of the CS bridge can be as small as the host's boundary callback and a material-table producer. A client with only declared pass resources requires neither OMS nor a follower.

## 8. One planner, real block release

Extend BasicRHI's spill draining and no-new-block placement constraints to other eligible pool vectors. ORG chooses the sources using its knowledge of holds and followers. BasicRHI alone can reserve an exact compatible range under its allocator synchronization. Avoid fighting planners or overlapping campaigns.

1. List residents, free intervals, alignment and placement limits, including shared ranges. Classify active, prepared/reserved, retiring, retained by obsolete users, and idle pool storage. Track holds as annotations on these bytes so totals do not double-count them.
2. Start with sparse blocks. Distinguish a temporary upload, bounded retirement, dormant cache, unrebuildable export and permanent pin. A temporary blocker can justify beginning a drain. Moving unrelated occupants of a permanently stranded block rarely helps.
3. Mark sources draining so ordinary allocations avoid them. Reserve compatible destinations in existing non-draining blocks. Include buffers, textures, placement flags, granularity and the extra memory for alternative recordings, duplicate tables, GPU scratch and descriptors. Use largest and most constrained first. If full reservation is too expensive, bound the number of partial drains and reassess after each batch.
4. Limit moves per frame, bytes copied, adjacent pairs consumed, preparation time, outstanding duplicate bytes and GPU delay. Coalesce geometry notifications. Avoid opening a new block to perform a move. Release idle pool allocations and request follower refresh when those are the remaining blockers.
5. Replan after churn, return reservations on cancellation and stop repeated zero-release campaigns. Keep a reserve based on measured allocation bursts over preparation and retirement latency. Reduce streaming demand or trim caches before increasing duplication under pressure.

**Example.** Three 64 MiB blocks contain 12, 54 and 58 MiB of active data. An 8 MiB and a 4 MiB resident can leave the sparse block if the other two contain compatible holes of 10 and 6 MiB. After release, committed space falls from 192 to 128 MiB. Four 4 MiB holes have the same aggregate capacity but cannot accept the 8 MiB resident. An old 4 MiB replica retained by a dormant pass can also prevent the entire 64 MiB release. Report both failure causes.

**Block report.** Include occupied and free bytes, largest compatible hole, draining duration, current pin/hold owners, oldest retained version, pending completion points, idle pool bytes, reserve pressure and next failed placement. A shared pointer count cannot identify an owner. Attribute pins at existing ownership boundaries such as recording cache, execution snapshot, import, pool and move batch. Use optional detailed tracking on diagnostic runs. Report unknown ownership explicitly during migration.

**Performance report.** Compare identical door-load and steady-flight traces. Record peak and settled committed bytes, actual returned blocks, bytes copied per MiB returned, zero-release batches, duplicate lifetime, dirty rows, discarded preparations, replacement waits, CPU p95/p99, submission drain time and GPU critical path. Measure broad GPU waits separately from CPU waiting. Trial packing, more sophisticated scoring and narrower queue waits are follow-ups only when the measurements justify them.

## 9. Implementation order and removal gates

Each stage must preserve existing behavior for unsupported clients. Enable new eligibility by family and backend. A migration switch may stop planning new work at any time. It must finish or cancel prepared moves safely and keep already admitted pins alive.

| Stage | Deliver | Remove only after the gate |
|---|---|---|
| 1. Submission and state experiment | **1a (ORG).** The version state of 3.1 in its smallest form. One check after the bind on live, kept, candidate and revision paths. The failed-wait fix. Tests with an injected strict replacement: lost write, private destination with a postponed boundary, failed wait, and entry states of a body recorded before the copy. **1b (OMS, with tests and no client change).** Active and retirement-only owners in `ContentOwners`, partial overwrite, and a measured check of 10,000 dependencies. No DCLF change in either. | Remove divergent stale rules after all paths reject the same invalid work. Do not enable general written moves. |
| 2. One mover | Retire the unused ORG idle path and its idle-only mode that rewrites descriptors and buffer refs in the same slots. The mover's in-place switch with new slots stays until stage 3. Rename the generic external source. Audit standalone BasicRHI clients and allocator smoke tests. | Remove BasicRHI's public defrag pass only if its other users and useful tests are migrated. Removing ORG's second planner does not require deleting an independently useful allocator API. |
| 3. Complete the version | Single capture of physical identity and views, fresh pairs, compatibility generation, owner-built publication, journal and cache eviction. | Remove separate descriptor/follow leases once every lifetime is represented. Remove the global host invalidation counter last, after JoinSlot, frame revisions, prepared tickets and dormant copies pass coverage tests. |
| 4. Named holds and census | Atomic exclusion for every upload and external resolve, per-block ownership, coverage audit, diagnostics. | Replace Pinned/Written/ReadOnly and missing-record conventions only after every allocation has a known policy or explicit unsupported hold. |
| 5. Reusable OMS and CS pilot | Extend owned values and active content snapshots. Implement CS bridge. Native Vulkan sealed geometry first, then D3D12 subranges. Coordinate with async detach work. Exercise a non-DCLF consumer. | Retire FollowAtIdle and bespoke listeners per migrated family. Keep foreign registration semantics. |
| 6. Strict publication (**dropped for now**) | Readiness and cancellation of prepared selections, fallback active selection, groups, latest-copy ordering, scene-set pilot, histories and parity. Revision-driven epochs and versioned slots only. Largest CS item: split `RevisionAdopt` into a preparation that builds exports and wrapper records and a publish step that cannot fail. | Remove post-move address epoch repair when all producers use the selected version. Remove the blanket written exclusion only for proven families. |
| 7. Drain all eligible pools | Factor placement constraints and reservations from spill-only policy. Can start after stage 4 in parallel with 5–6. | Remove misplaced speculative destinations and special planner paths after equivalent window results and real block release. |
| 8. Optional reach | Engine targets with fixed-layout contracts, foreign wrapper handshake, narrower waits for fully covered resources. | Remove a permanent hold only with an explicit replacement guarantee and corresponding test. |

Stages 5 and 6 can share OMS work without making written history depend on geometry. A synthetic history test needs no DCLF. Stages 1 to 5 and 7 are committed. Stage 5 moves the engine's geometry in native Vulkan first, then in native D3D12, and gives it memory blocks of its own if measurements support that. Stage 6 is dropped for now: with everything written able to move, the block report releases one more 64 MB block of about 2.4 GB, both in a stress tour and after ordinary loads. "Known limitation: resources the graph writes don't move" in `render-graph.md` describes what that leaves. Parts of this plan about strict moves (3.1, 5.1 to 5.4, 7.3) are kept as the design to start from if the numbers change. The same report says that the engine's static geometry (95 to 175 MB, spread over about 20 blocks) releases no block when it alone may move, because other memory that stays shares its blocks. That is one world: geometry is expected to grow, as DCLF allows many more objects than the engine. Guest support for new work comes last (stage 8). Allow public renames at the stage replacing an API, updating in-tree clients and tests together. Avoid maintaining parallel old and new protocols indefinitely.

## 10. Verification plan

Use native Vulkan, native D3D12 and guest runs in the existing core-validation, quick and reloc-sync configurations. Run paired performance comparisons on the same GPU. For guest-only exclusions, confirm no new unapproved moves. Use deterministic counters and dependency assertions in addition to validation layers, poisoning and visual comparison.

| Test | Required observation |
|---|---|
| Lost history | Write a frame ID and checksum on graphics or compute, read the exact predecessor next run. Pause preparation across a move. Every live, kept, candidate and scheduled path either executes the selected work or rejects stale work. |
| Prepared destination | Delay a follower, inject an upload hold, cancel, resize or exhaust pairs after preparation. No ordinary command uses the private version. The active run proceeds without relocation-induced synchronous preparation. |
| Ledger and handoffs | Record against B before copy. Vary source layout, queue, handoff cache hits, rebindings and predicted state. Capture barriers and read back content. No stale entry state or unintended discard. |
| Indirect dependency | Leave a stale address in an otherwise current table. Reject use. Replace the row, retain the old owner for retirement, and accept the corrected table. Verify partial writes cannot drop untouched references. |
| Replica chain | Move A to B to C compatibly, then replace C strictly. Reject all three predecessors. A dormant pass releases its obsolete replica without another draw. |
| Geometry and materials | Exercise shared VB/IB, second stream, shadow reuse, direct and generated draws, animated/feature rows, newly recycled object pointers, nonzero offsets, log overflow and delayed slot replay. Compare emitted values with the selected versions. |
| External and failure | Pause external work after resolving but before enqueue. Exercise a late upload, a late registration, a failed post-copy wait, a failed owner prepare and device recovery. No half-publication or premature reuse. |
| Resource pressure | Cancel drains, delay foreign release, exhaust descriptor pairs and force fragmented holes. Verify no move opens a block, no leaked reservations, and real release or a named blocker. |
| Reusability | A standalone graph with a history and a small owned material table uses no CS headers. A second CS consumer reuses the bridge without writing a relocation scheduler or its own journal. |

Poison only after legitimate old reads and the copy complete. Quarantine old ranges and descriptor slots briefly in development. Verify unchanged direct accesses in representative shader disassembly. Track unexpected synchronous reprepare separately from ordinary frame revision churn. Require zero lost writes, invalid admissions, overlap misses and poison hits. Set throughput and latency budgets from baseline traces before enabling a cohort by default.

## 11. Why these choices replace the earlier proposals

| Review question | Resolution |
|---|---|
| Can the simplified plan achieve the same flexibility? | Yes for tracked ORG storage. Correctness depends on executable dependency coverage and private preparation. Uncontrolled references remain held. Broad waits limit overlap until measured and refined. |
| Is a predicted frame enough? | No. Keep a usable active path and prevent private or abandoned destinations from executing. |
| Does any sealed resource require strict handling? | Yes. Semantic replacement, incompatible state or invalidated embedded targets can make an immutable object unusable. |
| Must ORG discover each GPU pointer field? | No. Application producers already know their dirty sets. OMS captures active dependencies and supports typed or bulk emission. A conservative family or explicit hold closes coverage gaps. |
| Is a second admission gate needed? | No for one ordered owner with a complete drain and external exclusion. Shared or uncontrolled submission needs equivalent coordination before enabling moves. |
| Does every client need CS-style revisions? | No. ORG requires an ordered publication boundary, selected physical versions and ready participants. CS frame revisions are one way to supply them. |
| What should remain separate? | Foreign lifetime registrations, alias placement, pooled reuse and joined completion sources when they describe real constraints. These should feed the same eligibility and retirement rules. |

**Smallest useful implementation.** First demonstrate one pre-recorded history replacement, including a postponed boundary and a failed wait. In parallel, prove that a packed table can replace one binding while retaining the old owner without rejecting the corrected output. Those experiments settle the two highest-risk contracts before restructuring DCLF.

## 12. Source map and evidence limits

Reviewed CS `267a8a7a68` (the plan was added over `f7c942a364`), ORG `3c5cce1`, BasicRHI `32b603b`, OMS `199f86b`. Paths below are relative to the CS checkout. The repo plans are under `docs/development/plans/`. The memory figures come from `relocation-design.md` §12. See also `window-relocation.md` and `relocation-written-resources.md`. The plan comes from reading the source. Its timing figures are estimates until a stage measures them.

| Area | Files and useful entry points |
|---|---|
| ORG identity and bindings | `extern/OpenRenderGraph/include/Resources/{BackedResource,VersionedResource,Resource}.h`, `include/Render/PublicationBindingBundle.h`, `src/Render/{RecordingContext,BindingTable}.cpp`. Reuse binding ownership where already present. Do not require DCLF to maintain both ORG BindingTable and OMS ContentOwners for the same bytes. |
| ORG execution | `src/Host/GraphHost.cpp` Current, SealSubmitted, CommitRelocationsNow, SubmitEpoch and liveKept. `src/Render/RenderGraph/RenderGraphPersistentTickets.cpp` BindPersistentTicketRecording, FirstMovedBacking and PrepareAtSubmission call. `PersistentGraph.cpp` prediction and ledger validation. Paths relative to ORG. |
| ORG movement | `src/Resources/{Relocation,Mover}.cpp`, `src/Resources/Buffers/DynamicBufferBase.cpp`, `src/Render/Runtime/CopyQueueUploadService.cpp` under ORG. In particular check the post-copy wait failure path before adoption in Relocation.cpp around 1047–1075. |
| BasicRHI | `extern/BasicRHI/rhi.h` BufferViewRef, `rhi_vulkan.cpp` VkViewRef, `rhi_dx12.cpp` Dx12ViewRef, `rhi_allocator.cpp` PlanSpillDrain, `tests/AllocatorDefragmentSmoke.cpp`. |
| OMS | `extern/ORGModuleServices/include/ORGModuleServices/` OwnedRows, CommitUploads, GrowableBufferSet, ComposedVersions, GraphHostRetirement, RetirementJoin and Async/RevisionAssembly. See also `extern/ORGModuleServices/src/ContentOwners.cpp` Set and Snapshot. |
| CS host | `src/RenderGraph/` Frame/RevisionAdopt, FrameAnchorsStages, GraphResources::JoinSlot, ExternalWork, Engine/Native, Engine/Buffers/EngineBuffers, PublishedResources, BufferRefs, Relocation/Holders and DxvkSource. |
| DCLF | `src/Features/DrawcallLimitFix/Core/` Gpu/GpuResources, Gpu/GpuTextures, Scene/Coordinator/Walk, MaterialBindings, SharedBindings, Render/Payload/Geometry, KeptStores, PayloadVersions, MainBuild, Render/Epochs/ExecutionOwners, Render/Resources/SceneBufferSet, FrameRecords and Render/Revision/Assemble. |
| Shader consumers | `package/Shaders/Common/DCLFObjects.hlsli`, `features/Drawcall Limit Fix/Shaders/DrawcallLimitFix/BuildDrawsCS.hlsl`, DCLF Core/Gpu/Pipelines/PulledSource.cpp. |
