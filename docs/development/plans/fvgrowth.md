# fvgrowth: growable data out of the frame values (plan, 2026-12-08)

Lead `fvgrowth`, branch `refactor/frame-values-growth`, base `913f0bb18e`. Approved by the user 2026-12-08 (section 8).

## The ask

The frame values (`Core/Gpu/FrameValues.{h,cpp}`, `Core/Extensions/FrameValuePools.*`, `Api/FrameValues.h`) lease a fresh copy of each
pool's backing on the render thread every frame (`FrameValues::Kick` -> `Impl::LeaseBackings` -> `Impl::LeasePool`). When the rows
needed pass the capacity, `org::services::FitCapacity` raises it and `BackingPool::Acquire` makes the bigger backing there and then.
That is a second growth path beside the scene set's async one (`SceneBufferSet` over OMS `GrowableBufferSet`).

User direction: do not make the frame values growable. Move everything growable out of them into the scene set's version path, and
delete their growth path. Whatever stays must have a size that cannot change.

## Findings that shape the plan

1. **The overflow path is already dead.** `MakePool` makes every pool uncapped and without `reuseBound` (`maxPerClass = 0`, since
   8ec9f96430). `BackingPool::Acquire` then never hands back a bound backing, so `AcquireInfo::writeAfter` is always 0. The second
   lease pass in `LeaseBackings`, the overflow pools, `ReusedCopyPoint`, `BoundGpuPoint` and `SafeProducerWait` never run. The
   "Scene copies" paragraph of dclf-architecture.md ("Pooled versions and the retirement clock") still describes the capped design.
2. **Reused copies deadlock.** The capped design (three copies a class, `reuseBound`, copy-queue GPU waits) hung the graphics and
   copy queues. A strict sealed-point check did not fix it: work the last present sealed can still wait for a later frame-values
   signal (pascal-d3d12-stability.md in 8ec9f96430). So "a fixed number of copies of each version, reused in turn" brings that hang
   back, unless every copy it reuses is provably complete.
3. **Memory and traffic today** (stats run `1205-074424-guestdraws-native-vulkan-first-load-draws-gd-nvk-stats`, native Vulkan,
   first load, 256 frames). This run already had the numbers, so the plan needed no measurement run:
   - Every pool holds 4 live copies, about 60 MB in all, about 15 MB per copy. Palettes are 21.2 MB, placements 7.5 MB,
     animated-material-rows 14.5 MB and shading 6.0 MB.
   - About 1.1-1.2 MB is sent each frame, in about 375 runs. Palettes are 868 KB of it, placements 143 KB, texture transforms
     133 KB and fade-root-bounds 7 KB.
   - The pool thread spends about 1.1 ms sampling and 1.1 ms sending each frame.
   - crowd-anim with 80 bandits sends 2.35 MB a render (decision log, presentation blend entry).
4. **Every growable size is known on the snapshot builder, or can be posted to it.** Object slots and `BoneCapacity` are in the
   publication's tables. The plan carries the same values (`Coordinator::PublishPlacementPlan`). Fade roots and trees are table
   families. Feature captures (seams, water and skin materials) keep high-water counts that only grow.
5. **Hidden cross-references.** Three shading fields name a row of another pool, and the GPU does no bounds check on them:
   - `LandscapeSeamsTextures[0].y` names a row of `DCLFSeamQuads`.
   - `WaterMaterial` names a row of the water materials.
   - `SkinMaterial` names a row of `DCLFSkinMaterials`.

   The same goes for `fadeStates[root]` in BuildDrawsCS and DCLFObjects.hlsli. All four are safe today only because the pool and the
   referencing value are sized in the same kick. Once the pool's size comes from a version, the referencing value must wait for it
   too.
6. **Adoption comes before Kick.** The frame adopts its scene and set at its Begin. `FrameValues::Kick` runs later, in
   `FrameDriver` `BF.FrameValuesKick`. So the render's upload job can know which version of each buffer its frame reads.

## 1. Inventory

Writers: "game half" is the ticket's sampling job on DCLF's pool (`KickSample`, kicked from `FrameDriver::GameFrameStart`).
"Render" is the render's upload job (`Kick`, render thread at `BF.FrameValuesKick`, run on the pool). "GPU" means a pass writes
the rows through `DeclarePoolWrite`.

| Row set | Files, functions | Row | Written by, how often | Sized by (today: `needed`) | Can its size change |
| --- | --- | --- | --- | --- | --- |
| placements | `FrameValues.cpp` sampling and upload jobs, `KeptWholeArray<BindlessPlacement> rows` | 160 B | Game half: plans applied, movers and roots sampled. Render: the presentation blend of moving rows. Changed runs only. | `plan->slots` = `tables.objects.size()` (`Placements.cpp:416`) | yes, object slots (grow-only) |
| palettes | same, `KeptWholeArray<PaletteRow> palettes` | 16 B | Skins after the engine's palette update. Palette rows classes (particles) rewrite every block every frame. Render: blend. | `2 * plan->boneCapacity` (`Tables::BoneCapacity`, `PlaceBones`, `kBoneGrowRows`) | yes (grow-only) |
| shading | same, `KeptWholeArray<BindlessShading> shading` | 96 B | Game half: `ShadingItem`s and field values (`CaptureShadingFields`). Changed runs. | `max(plan->slots, item.slot + 1)` (`FrameValues.cpp:4400`) | yes, object slots |
| late placements / palettes | `Impl::LateStage`, `SetLatePoses`, `UseLatePoses` | as above | The same upload job: the frame's runs plus the late plan's rows. Only frames with a late plan (Improved Camera hides). | same as their base | yes |
| fade-root-bounds | `Features/Fades/FadeRootBounds.cpp` `RegisterRootBounds`, `BoundsKick` | `FadeRootBound` | Game half, every root walked, changed rows marked | `RootListOf(AcceptedTables()).Size()` | yes, fade roots |
| fade-seeds | `Features/Fades/FadeSeeds.cpp` `FadeSeedsFrameStart` (`TakeComponentSeeds`) | `FadeRootStatic` | Game half, on reseed only | `max(seed.row) + 1`, read at `2*slot+odd` with a `GetDimensions` check | yes |
| fade-states-cpu | `Features/Fades/FadeCpuStage.cpp:592` `CpuStatesKick` | `FadeNodeState` | Render (perRender), every root stepped, changed slots | `max(stateRows, rootList.size())`, the render's adopted tables | yes, fade roots |
| pixel-rows | `Features/Fades/FadePixelRows.cpp:186` | `kPixelObjectRowBytes` | GPU (`PixelRowsCS`), every frame, whole | `objectSlots` (`neededRows[kShading]`) | yes, object slots |
| texture-transforms | `Features/TextureTransforms/TextureTransformsPool.cpp:330` | `TextureTransformRow` | Render (perRender), every entry lerped, changed rows | `entries + animatedSlots + 1` of the installed payload product | yes |
| animated-material-rows | same file, `:337` | 1024 B | GPU (`TextureTransformsCS`), every frame, whole | `animatedSlots.size()` | yes |
| tree-seeds | `Features/TreeWind/TreeWindSeeds.cpp:143` | `TreeStatic` | Game half frame start, on reseed only | `max(seed.row) + 1`, `GetDimensions` checked | yes, trees |
| landscape-seam-quads | `Features/Landscape/LandscapeSeams.cpp:440`, `KickQuads`, `CaptureSeams` | `QuadData` | Game half, unsent rows only | `table.rows.size()` | yes (grow-only table) |
| water-frame | `Features/Water/Scene/WaterSceneRows.cpp:600` | `WaterFrameRow` | Game half or render (`FrameCamera::Owned()`), every kick, marked on change | 1 | **no** |
| water-materials | same file, `:602`, `KickMaterials` | `WaterMaterialRow` | Game half, every live material re-evaluated, changed rows | `Pool().rows.size()` | yes |
| skin-materials | `Integrations/AdvancedSkin/SkinMaterials.cpp:635`, `KickMaterials` | `MaterialRow` | Game half, unsent rows (on capture) | `state.rows` (`InternRow`) | yes |
| particles (palette rows class) | `Features/Particles/ParticleRows.cpp:106`, `ParticleSnapshots::kBlockRule` | 5 float4 a particle | Game half `sampleChunk`, every block every frame | Blocks inside the palettes (`PlaceBones`, capacity bucket) | covered by palettes |
| pshader's glow class (in progress) | `Features/ParticleShader/` | per its `BlockRule` | as particles | inside the palettes | covered by palettes |

Every registered pool is inside DCLF. Nothing outside `src/Features/DrawcallLimitFix` registers one.

## 2. Where each one goes

### The model: one version, written in place each frame

Each growable row set becomes a buffer of the scene set: a `SceneBufferSet::Make` registration with `Fresh` contents. Each new
version holds `units` rows. The frame's producer writes into **the version its frame adopted**, in place. There are no per-frame
copies.

- **Writes reach the GPU on the queue that reads them, not the copy queue.** The upload job writes its changed runs, and a run
  list, into host-visible staging. A scatter pass at the start of the frame's first DCLF epoch copies them into the version
  (`cs.dclf.frame-values.scatter`, a compute dispatch). Its commands are fixed. It reads its run count and staging address from a
  per-run latch word block that the upload job writes, and dispatches indirectly. So the recording does not depend on the values.
- **Frame order replaces copies.** Frame N+1's scatter is ordered after frame N's reads of the same version by the graph's resource
  tracking, on the GPU. The producer never waits on the GPU, and the copy queue is not involved, so the copy/graphics cycle in
  finding 2 cannot form.
- **The GPU waits for the producer, the render thread never does.** The upload job signals the frame-wait timeline from the CPU
  when its staging is written. Only the scatter's batch waits for it. Every reader depends on the scatter through graph edges,
  which replaces "every declaring batch waits". This needs a host-signalled timeline in ORG and BasicRHI (Phase 1).
- **Writers fill what they did not fill.** Each buffer's producer keeps a `FilledVersion`. When the adopted version differs (a
  growth, a shrink or an address move), the upload job writes every row it holds below the new units: the `KeptWholeArray` emits
  from epoch 0. Otherwise it writes the runs changed since its last upload. A whole write is about 5 MB for palettes, once per
  growth.
- **Journals trim to one point.** Each buffer has one target version, so the journal floor is the newest epoch the version holds
  (and its late twin's). The pools' `OldestContentEpoch` floors go away.
- **Rows past the version wait, and are never truncated.** The kept arrays hold every row the producer knows. An upload sends only
  rows below the adopted version's units. The rest stay pending and go out whole with the first version that holds them. No draw of
  the adopted snapshot names them: its tables' slots, blocks and roots are what the set was sealed to hold (section 5).
- **Descriptors and addresses come from the adopted set** (`NamedEntry`: SRV index, device address). They change only at an
  adoption, not every frame. Latch words that carry them (`PlacementsIndex`, `PoolIndex`, the BuildDraws latch's `animatedRows`,
  `frameRows`) are rewritten only when the set changes. That helps kept recordings.
- **Frames in flight.** Frame N's GPU still reads version V while the CPU builds frame N+1. Frame N+1 writes V only through its own
  scatter, which the GPU orders after frame N's reads. A replaced version's backing returns to the set's pool after the frames that
  bound it retire (`NamedVersions::Bind`), as for every set buffer.
- **Repeated renders.** Each render's upload job writes and scatters again into the same version. The shadow epoch's reads and the
  later epochs' reads in one frame see one consistent version, because nothing writes it mid-frame.

### Late poses

`placements.late` and `palettes.late` become set buffers in a unit group with their bases, so one requirement sizes both. The scatter
writes the frame's runs into both, and the late plan's rows into the late twin only. The rows a plan wrote last frame are marked
changed by the next build (today's rule), so the twin goes back to the base values. `UseLatePoses` points the epochs after the depth
commit at the twins' indices. The shadow epoch keeps the bases. The extra memory is about 7 MB at the measured scene. Decision
3 asks whether the twins exist always or only once a late plan has been seen.

### Per row set

| Row set | Goes to | Requirement (snapshot builder) | Unit group | Contents | Writers |
| --- | --- | --- | --- | --- | --- |
| placements, placements.late | set | `tables.objects.size()`, in `RequireSceneTables` | objects (with visibility, frustum, retests...) | Fresh, written whole by the producer | upload job (scatter) |
| palettes, palettes.late | set | `2 * tables.BoneCapacity()` | its own pair | Fresh | upload job. Particle and glow blocks too. |
| shading | set | `tables.objects.size()` | objects | Fresh | upload job. Field values that name another pool's row wait for that pool (below). |
| fade-root-bounds | set | the fade roots' family rows (`TableFamilyRows`, as `visibilityRootReported`) | fade roots | Fresh | upload job |
| fade-seeds | set | `2 * fade root rows` (seed rows are `2*slot+odd`; checked in Phase 0) | its own | Fresh | upload job |
| fade-states-cpu | set | fade root rows | fade roots | Fresh. The CPU kept array is written whole, so no GPU carry-forward is needed. | render upload job |
| pixel-rows | set | object slots | objects | Fresh, GPU-written whole every frame | `PixelRowsCS` (graph write) |
| texture-transforms | set | `entries + animated + 1` of the build's list, required by the builds ahead (the main build's `Finish` posts it before the snapshot) | its own | Fresh | render upload job |
| animated-material-rows | set | `animatedSlots` of the build's list | with texture-transforms | Fresh, GPU-written whole every frame | `TextureTransformsCS` |
| tree-seeds | set | `2 * trees` (family rows) | its own | Fresh | upload job |
| landscape-seam-quads | set | the feature's posted high-water (`table.rows.size()`) | its own | Fresh | upload job |
| water-materials | set | posted high-water (`Pool().rows.size()`) | its own | Fresh | upload job |
| skin-materials | set | posted high-water (`state.rows`) | its own | Fresh | upload job |
| water-frame | **leaves the pools: a per-run latch region** (fixed bytes, ORG `LatchBlock` PerRun) | none | - | - | Decision 2 |

**Posted high-water.** A feature whose rows come from game-half captures publishes an atomic monotonic count. The pool's `require`
callback reads it on the builder. When the producer holds a row past the adopted version, it wakes the builder
(`Draws::WakeSnapshotBuilder`) so the next make requires it.

**Field values that name a pool row.** A shading field declares the pool its value indexes (`rowsOf`). The upload job applies such a
value only when the frame's version of that pool holds the row. Until then the slot keeps its previous value, which is the older
version's data. `fadeStates[root]` needs no hold: its index comes from the adopted snapshot's rows, and the fade roots' group is
required from the same tables.

**Why water-frame's size cannot change:** it is one `WaterFrameRow` a frame by definition: the frame's water constants, not a
per-object table.

## 3. What gets deleted

From `Core/Gpu/FrameValues.{h,cpp}`:

- `Impl::Pool` (the capacity, `ShrinkWindow`, overflow pool, `overflowAcquires`, floors, stats) and `MakePool`.
- `kPoolGrowth`, the `FitCapacity` call, `LeasePool`, `LeaseBackings` and its second pass.
- `ReusedCopyPoint`, `BoundGpuPoint`, `SafeProducerWait`, `BoundPoints`, `FrameLeases`, `BindFrameLeases`.
- `registeredFrameLeases`, `noRegistered`, and `Job::leases` / `oldestContentEpochs`.
- The late-bound stand-ins (`LateBuffers`, `PublishFrameVersion`, `VersionedBuffer::CreateLateBound(..., FrameWait)`) and
  `LateStage::frameLeases/jobLeases`.
- `neededRows` and `Registered::needed`. `Registered` keeps the entry, its set buffer and the sample floor.
- `PoolBacking` and `PoolStats` / `TakePoolStats`. The set's report line and a per-buffer "held back" count replace them.
- The `reusedInFlight` counter and the "copies a class" report text.
- `WaitSignalSubmitted`, once the signal is a host signal (Phase 1 confirms it is no longer needed before Present).
- The frame values' use of the copy-queue uploader.

Elsewhere:

- `PooledBackings::PerFrameHooks` and `SceneCopies` (only `MakePool` uses them).
- The `CS_DCLF_SCENE_COPIES` switch (`switches.json`).
- The D6 pools line in `Diagnostics/Reports/DrawsFrameValues.cpp`.
- The "Scene copies" and "FrameValues' pools" bullets in dclf-architecture.md.

`FitCapacity` and `GrowthPolicy` stay in OMS: the scene set and payload use them. Nothing on the frame values' path calls them.

**What `FrameValues` becomes:** the producer (sampling job, upload job, chain, presentation blend, late-pose plan, CPU views for
`RowsIfDone`) plus the scatter, writing set buffers it does not own. It owns no backing and has no growth logic.

## 4. Api change

`Api/FrameValues.h`, `Core/Extensions/FrameValuePools.h`, `Api/Feature.h`:

- `FrameValueInput::rows` is removed. A kick only hands over its input.
- `FrameValuePool` gains:
  - `require` (snapshot builder): returns the rows the pool's version must hold. It gets the publication's tables, posted words and
    the builds ahead, like `SceneResourcesRequirements`. It is required unless the pool sets `fixedRows`.
  - `group`: one of objects, fade roots, trees, or its own. A grouped pool needs no `require`.
  - `gpuWritten`: replaces "empty sample and send" (pixel-rows, animated-material-rows). It sets UAV and declares the write.
- `stride`, `deviceAddress`, `unorderedAccess`, `perRender`, `frameStart`, `kick`, `sample` and `send` are unchanged.
- `FrameValuePoolProducer`: `BeginBuild` and `Send` keep their shape. Core clips `Send` to the version's units and writes whole on a
  version change. `SendTarget::capacityUnits` is the adopted version's units. `oldestContentEpoch` becomes the buffer's filled
  epoch.
- `FrameValues::PoolIndex`, `PoolAddress`, `PoolRef` and `PoolBytes` read the adopted set. `DeclarePoolWrite` declares a write of
  the set buffer. `DeclareReads` declares the set buffers and the scatter.
- `Api::ShadingFields`: a field gains `rowsOf` (a `FrameValuePoolId`) when its value indexes a pool's rows.
- `PaletteRowsContribution` is unchanged. Blocks stay in the palettes, sized by `BoneCapacity`, so pshader's glow class needs
  nothing from this change.

Features to change: Fades (bounds, seeds, CPU states, pixel rows), TextureTransforms (both pools), TreeWind seeds, Landscape seams,
Water (materials, and frame per decision 2), AdvancedSkin materials, and the shading-field registrations of seams, water and
skin (`rowsOf`). Particles, and pshader's class, need no change.

## 5. Ordering and waits

- **The wait is an artifact requirement.** The revision make requires each buffer's units from the publication it builds (section
  2). `Seal` names the newest ready versions that meet every requirement. Otherwise it posts one growth batch
  (`SceneGraph::PostGrowth`, the `BufferVersion` artifact) and the make waits. The snapshot is posted only with a set that holds
  it. There is no frame count, no time window and no bookkeeping beyond the requirement.
- **Meanwhile the frames draw the older snapshot, with the older set.** The producer keeps writing the older version in place.
  Rows past it stay pending in the kept arrays, and field values that name rows past their pool's version keep their old value.
  Nothing the adopted snapshot draws is past its set, so nothing is truncated.
- **On adoption of the grown set**, the first upload job sees a new version, writes it whole and scatters it. The frame's draws
  wait for that signal as they wait for every upload today.
- **Producer ahead of the snapshot.** The producer applies newer plans than the adopted snapshot, as it does today (unchanged).
  Only rows below the adopted version are sent.
- **Shrinking.** Registrations take `PooledBackings::Shrink()`. A smaller version is written whole like a grown one. Object slots
  and bone capacity stay grow-only, as today.
- **Behaviour change.** A load that grows the object slots or palettes now admits its new objects once the bigger version is ready.
  Today the frame values grow synchronously, but the snapshot already waits for the scene set's other per-object buffers in the
  same batch, so the added latency should be nil. Phase 2 measures admission latency (`[DCLF] admission latency`).

## 6. Risks, perf, tests

**Risks**

- **Cross-frame write-after-read on set versions.** The scatter needs ORG to order frame N+1's write after frame N's reads of a set
  version, on every queue that reads it (async compute included). Phase 0 checks how ORG tracks imported versioned buffers across
  frames. If it does not, the scatter takes an explicit dependency on the previous frame's last reader.
- **Guest mode.** The CPU pipeline's draws in DXVK's stream read the buffers outside ORG's graph. The scatter must come after the
  previous frame's DXVK work. That is a graphics-on-graphics dependency on an earlier, presented frame, not a copy-queue wait.
  Phase 0 checks the existing frame signal (`FrameDriver::BeforePresent`) for this.
- **Host-signalled timeline.** BasicRHI's D3D12 `Dx12WaitForSubmittedSignals` waits until a wait value was submitted by a queue,
  and skips timelines it never signals. It must count host signals. Vulkan timeline semaphores allow a wait before a host signal.
  This is ORG and BasicRHI work.
- **Staging.** The upload job needs host-visible staging sized to the frame's bytes (up to a whole-write burst) without waiting.
  The candidate is ORG's upload pages (`UploadInstance`'s page ring) or the frame arena (`AcquireStaging`). Either is a transient
  upload arena, not a DCLF table. Phase 0 picks one that can be acquired off the render thread and is retired with the frame.
- **Address moves.** Set buffers can move at idle (`NoteBuffersMoved`). Today's per-frame backings are pinned. Pools that hand out
  device addresses (pixel-rows `frameRows`, animated rows) read them from the adopted set (`AddressesCurrent`).
- **Hot path.** The scatter costs GPU time on the readers' queue: 1.2 MB is about 50 µs at PCIe 4.0 x16 and about 100-200 µs on
  the RX 6600 (x8). crowd-anim's 2.35 MB doubles that. The copy-queue overlap goes away.
- **If Phase 0 fails** (no safe cross-frame order or host signal), stop and report to main (decision 1 rules out option A without the user).

**Perf: before and after, one sample per version**

- Build: `build\Opt` (optimized). Dev-Fast is /Od, so its CPU numbers do not represent the pool thread's cost. Dev-Fast is only
  used for compile checks.
- Configs: `native-vulkan+perf-taa`, `native-d3d12+perf-taa`, `guest+perf-taa`, `rx6600-perf` (AMD, `DXVK_DEBUG=hang`),
  `crowd-anim` (palette volume), `perf-taa-vram`.
- Read:
  - frame time and GPU time;
  - the frame values line: µs sampling and sending, KB sent;
  - the scatter's GPU zone;
  - VRAM: about 60 MB to about 15 MB plus 7 MB of late twins expected;
  - the "frame data through the render thread" line: frame-values latch words should drop.

**Tests: configs per mode, and what proves it**

- Growth on every path: `CS_DCLF_TABLE_START=small` with `quick`, `lane-tour` and `first-load-draws` on native-vulkan, native-d3d12
  and guest.
  - Proof: the set's report shows growths of every new buffer.
  - The new "rows held back past the version" and "field values held back" counters go above zero during growth and to zero after.
  - Consecutive-frame bursts show no one-frame defects.
- No truncation: a GPU guard in the scatter that counts writes past the version's units, which must stay at zero. A debug switch
  also fills the bytes past the units with a marker and fails the run if a draw reads it.
- Late poses: `fp-body-ic` and `first-person-switch` (Improved Camera hide), with shots of the first-person view after the depth
  commit.
- Particles and palettes: `effects11` and `crowd-anim` shots. Particles rewrite every block every frame.
- Field cross-references: `land-cocs` (seams), `guest-river` / `native-d3d12-river` (water materials), and an Advanced Skin scene
  (`compat-actors`).
- Hang regression: `stall-run` and `focus-shadow` on native-d3d12 and rx6600, which watch for the copy/graphics cycle.
- Refactor-only phases are compile-checked only (lab rule).

## 7. Phases (each a buildable commit)

0. **Spike, no behaviour change.** Settle the four risks: cross-frame order, guest order, host signal, staging. Confirm the
   fade-seeds and tree-seeds row rule and the builds-ahead path for texture transforms. Write the answers into this file. This step
   needs no game run, unless a throwaway probe build has to show ORG's cross-frame barrier.
1. **ORG / OMS / BasicRHI.** A host-signalled frame-wait timeline, counted by D3D12's submitted-signal wait. The staging
   acquisition off the render thread, if it is missing. Compile check, then one `native-d3d12+quick` and one `native-vulkan+quick`.
2. **Built-in row sets on the set.** Placements, palettes and shading (with their late twins) become set registrations, with
   requirements in `RequireSceneTables`. The upload job targets the adopted versions. The scatter pass and the per-run latch are
   added. `Kick` stops leasing the built-ins. Registered pools stay on the old path for this commit.
   - Tests: growth configs on three modes, the late poses configs, and perf.
3. **Api and feature pools.** Add `require` / `group` / `gpuWritten` / `rowsOf`, move the ten growable pools, and hold back
   field values. water-frame moves to a per-run latch region (decision 2).
   - Tests: field cross-reference configs, growth configs, quick on three modes.
4. **Delete.** Remove the leasing path, pools, overflow, `FitCapacity` use, `neededRows`, `needed`, `FrameValueInput::rows`,
   `PerFrameHooks`, `SceneCopies`, the switch and the reports. Compile check only.
5. **Docs and measurement.** Update dclf-architecture.md (FrameValues, pooled versions, the scene's set) and the plugins API doc.
   Run the perf configs, write the results here, and update dclf-open-defects.md.

## P0 results (2026-12-08)

None of the four unknowns breaks the design.

1. **Cross-frame order is automatic.** One persistent sequencer serves every epoch graph. Its access ledger
   (`BackingAccessAdmissionLedger::AppendIncomingWaits`, ORG `ExecutionState.cpp:1297-1314`) makes a write wait on every earlier
   reader and writer of the backing on another queue, across frames. Its state ledger gives the entry barrier
   (`ExecutionState.h:69-72`). Same-queue waits are left to queue order. `visibility`, `frustum`, `retests` and `fadeStates`
   (written on async compute) already rely on this. Conditions:
   - The scatter declares `UnorderedAccess` on the set's `Versioned` buffer.
   - Every reader declares the `Versioned` buffer, not a late-bound stand-in. A stand-in puts only the stand-in in the ledger.
   - No reader reaches the backing through a raw ref the graph does not see.
2. **Guest order needs nothing extra.** The CPU pipeline's draw sites are ORG passes (`Direct/SitePasses.cpp:57-73`). They declare
   the frame values' reads (today through `DeclareReadsExcept`), so they are in the ledger once they declare the set buffers.
   Guest mode also puts full barriers around each in-stream epoch (`RenderGraphRuntime.cpp:579`).
3. **The host signal is missing, and small to add.**
   - BasicRHI has no CPU signal (`TimelineVTable`, `rhi.h:2772`). Phase 1 adds `hostSignal`:
     - D3D12: `ID3D12Fence::Signal`.
     - Vulkan: `vkSignalSemaphore`.
     - Both raise `lastSubmittedSignalValue`, so hang reports stay right.
   - D3D12's submitted-signal guard (`Dx12WaitForSubmittedSignals`, `rhi_dx12.cpp:7210`) skips any timeline no queue ever
     signalled. The frame-wait timeline then only has host signals, so the guard does not spin on it. It must not CPU-wait for host
     signals: that would block the submitting thread on the job.
   - A GPU wait on a CPU-signalled fence is legal on D3D12. Vulkan timelines allow a wait before the signal.
   - ORG needs no new API. `GraphHost::Desc::scopedFrameWait` already limits the frame wait to batches that declare the
     `LateReady::FrameWait` stand-in. Only the scatter declares it.
   - Every job must signal, including refused or failed jobs and teardown. A missing signal hangs the queue.
   - The job must never wait on the render or submission thread, or a Present behind the scatter forms a cycle. Today's
     `writeAfter.Resolve` does that wait. It goes with the copies.
   - Vulkan memory model: host writes made after the submit are not covered by the submit's host domain operation. Upload memory is
     host-coherent and read over the bus on the target GPUs. The validation run checks this (synchronization validation).
4. **Staging: ORG's `FrameArena`** (`include/Render/FrameArena.h`):
   - Any thread can acquire from it (it has a mutex).
   - It is host-visible and persistently mapped. Each chunk has a ByteAddressBuffer SRV, so the scatter reads it directly.
   - It grows and never waits. A freed region's chunk returns once the GPU passes the free's frontier.
   - The job keeps the frame's regions until the frame retires.

   `UploadInstance` pages have no views, so they are copy sources only.
5. **Row rules.** Fade seed rows are `2*slot + odd` with the slot a fade root row (`Records.h:414`), so they stay below
   `2 * FadeRootRows`. Tree seed rows are `2*t + odd` (`TreeWindTables.cpp:196`), so they stay below `2 * TreeRows`.
6. **Texture transforms are sized after the seal.** The list product is built in `MainBuild::Finish`
   (`MainBuild.cpp:1834-1848`), inside `RunAhead`. That runs after `MakeRevision` has sealed the set (`Snapshot.cpp:568`), so
   `RequireSceneTables` cannot see it. One material slot can need several entries (`TextureTransformsList.cpp:47-61`). Phase 3
   counts the entries and the animated slots before the seal, or makes the two buffers payload versions that the product requires.

## 8. Decisions (user, 2026-12-08)

The user approved this plan (def8135ed3) and answered the open questions:

1. **Design:** one version, written in place by the GPU scatter. No copies per version. The copy queue is no longer used for frame
   values.
2. **water-frame:** moves to a per-run latch region. The frame-value pool mechanism goes entirely.
3. **Late-pose twins:** always present.
4. **Name:** rename `FrameValuePool` (for example `FrameRows`), in the deletion phase (Phase 4).
5. **Shrinking:** the moved buffers follow `CS_DCLF_SHRINK`.
6. **(Main) Overlap with pshader:** pshader's palette rows class needs no change. A new frame-value pool from pshader waits for
   Phase 3's `require`/`group`.

## Implementation notes (2026-12-08)

**Phase 1.** BasicRHI `Timeline::HostSignal` (D3D12 `ID3D12Fence::Signal`, Vulkan `vkSignalSemaphore`), both raising
`lastSubmittedSignalValue`. Submodule branch `fvgrowth`.

**Phase 2.** The five built-in buffers (placements, palettes, shading, and the two late twins) are scene-set buffers.
- `RequireSceneTables` sizes them: the object group, and `2 * BoneCapacity` for the palettes pair.
- The upload job gathers what each version lacks into a `FrameArena` region: a chunk table, then the rows.
- `FrameValuesScatterCS` copies them in. It runs first in the shadow and main depth schedules.
- The scatter finds its header through a 16-byte per-run latch. `LatchScatter` writes it right before the first submitting commit
  after Kick, so other runs read zero and copy nothing.
- An upload confirms the previous upload's epochs only when Kick saw that upload's header taken by a submit. A frame that no epoch
  scattered is sent again.

**Deviation:** the frame wait stayed on the copy-queue signal in Phase 2, because the registered pools still uploaded there. The
host signal and the scoped frame wait came with Phase 3.

**Phase 3.** The pools moved to the set, with the following Api and behaviour.

`require`, `postRows` and `gpuWritten`:
- Every pool registers `require`, which returns the rows its version must hold. It reads the revision's tables, or `posted`: the
  pool's `postRows`, which the render thread posts with the revision inputs (`RevisionInputs::poolRows`). Seams, water materials,
  skin materials and both texture-transform pools post a count.
- **Deviation:** `group` was not added. A pool whose `require` returns the same count as another buffer seals with it anyway.
- `gpuWritten` pools (pixel rows, animated material rows) have no sample or send, and the scatter does not declare them.
- `FrameValuePoolProducer::rows` is the version's rows during the upload. Sends clip at it.

Texture transforms:
- Their list is built after the seal, so the set grows for a new list a revision later (`postRows` from the installed list).
- Until then the list does not fit, and the frame patches nothing: the header says 0 entries and the animated-row count is 0, so
  the draws read their installed rows.
- This is a one-or-two-frame lag in animated texture transforms during a growth, never an out-of-bounds read.

Field holds:
- A shading field registers `rowsOf` and `rowWord`.
- While the frame's version of that pool lacks the row, the upload sends the field's earlier bytes instead, as an override of the
  shading gather. Once the row is in, the slot is sent again.
- The report counts held field values and rows past their version. Both are non-zero during growth and zero after it.

water-frame:
- It is a one-row buffer in water's scene resources.
- The depth commit writes it through `LatchedUploads` (`SceneResources::latched`), so the latched copies give each run its own row.
- The shader still reads it through t59, unchanged.
- **Deviation:** this uses DCLF's latched copies, whose per-run region is an ORG latch block, rather than a raw `LatchBlock` that
  would need a second record word for the offset.

Frame wait:
- The upload job signals the frame-wait timeline from the CPU (`HostSignal`). `GraphHost::Desc::scopedFrameWait` is on.
- Only the scatter declares the late-bound `FrameWaitBuffer`, so only its batches wait. Every reader follows the scatter through
  the buffers it declares.
- `WaitSignalSubmitted` and its call before Present are gone, because the job takes no queue lock.

**Deviation:** the leasing path (`LeaseBackings`, `LeasePool`, `BindFrameLeases`, `SendRows`, the late-bound stand-ins) went in
Phase 3 rather than Phase 4, because nothing called it once the pools had moved.

**Perf (build\Opt, one sample per version, background runs).** perf-taa on all three modes hit the same cap of about 121 fps for
the base (1da599c658) and Phase 2. Native Vulkan was 121.5 vs 121.2, D3D12 about 125 vs 128, guest about 118 vs 119. So no
regression above the cap, and no finer measurement. The frame-values line on native Vulkan with small tables reads 1560 µs
sampling and 1270 µs sending, about 1.8 MB a frame, in the first-load burst.

**Phase 4.** Deleted the `Pool` struct (now per-buffer `Sent` counters), `MakePool`, `kPoolGrowth`, `FrameValueInput::rows`,
`deviceAddress`/`unorderedAccess`, `SendTarget::lease`, `reusedInFlight`, `PooledBackings::SceneCopies` and
`CS_DCLF_SCENE_COPIES`. The D6 pools line is now one line of runs and bytes per buffer (`TakeBufferStats`).
- **Deviation:** `neededRows` became one `shadingSlots` count, because the pixel-rows kick (perRender) still needs the object
  slots the frame's shading rows hold.
- **Deviation:** `PerFrameHooks` stays: PayloadVersions and ViewBatches use it.
- **Name:** `FrameValuePool` is `FrameRowSet` (`Api::FrameRows` already names a pass's rows), with `FrameValues::RowSet*`
  accessors and `Core/Extensions/FrameRowSets.*`.
- `switches.json` lost its `CS_DCLF_SCENE_COPIES` entry by hand. No run dump was collected to confirm it with `check-schema`.

**Phase 5 / validation.** All on build\Opt, stage `fvgrowth2`:
- P3: 13 configs over three modes (quick, small-table growth with eager shrink, land-cocs, river on native and guest,
  compat-actors, d3d12 stall-run and focus-shadow). All passed. Growth held rows and fields only while the set grew.
- P4: compile check, plus one native-vulkan quick run.
- **Perf:** background perf-taa runs are capped near 121 fps on every build, including the base, so they cannot separate the
  builds. No regression was visible at that cap (native-vulkan 121.5 base vs 121.2; d3d12 ~125 vs ~128; guest ~118 vs ~119).
  A foreground GPU-bound measurement is still owed.
