# placement: ORG frame placement corruption and churn (2026-12-04)

Lead `placement`, branch `feat/frame-placement-default`, base `4d46081dd` (decision 420). Background reading: the plans removed in
the docs cleanup, readable with `git show 13403653f:docs/development/plans/<name>.md`. They are `org-whole-frame-placement.md`,
`org-relocation.md`, `org-placement-defrag-2.md` and `org-placement-relocation-log.md` (entries 24-38).

The task was to fix the corruption, make placement the default and delete the non-placement transient paths. User decision
(2026-12-04, after the diagnosis below): keep `ORG_FRAME_PLACEMENT` off and keep the non-placement paths. Land the churn fix
only. Record the cross-version hazard as an open ORG gap. The proper fix gets its own full design pass later.

## What landed

**Version churn fix** (OpenRenderGraph, `RenderGraphPersistentStructural.cpp`). With placement on, the host published a new
frame placement version 10-78 times a second throughout the world: 1,280 versions in one 3-minute `native-vulkan` run
(`pr-on1`). Consecutive versions had the same layout. Only their ids and pool ids changed, yet every graph re-planned in a
structural edit for each one.

Cause: a candidate that several epochs use, and that the version declines to place, counted as "uncovered". Examples are
`Engine::kMAIN Copy` and `Engine::Depth::kPOST_ZPREPASS_COPY` (previous-frame reads) and `kSHADOW_MASK`, `kSNOW_SWAP` and
the SAO temps (gated first writers). A summary with uncovered candidates makes the host compute a new version at once. The
plan's closing summary then reported 0, so the epoch's summary hash flipped on every plan. Epochs 8/9 and 1/5 ping-ponged
for the whole session.

The fix: a candidate the version knows and declined to place (`versionDeclined`) no longer counts as uncovered, since no
newer version would place it either. With placement off, `uncoveredCount` never runs, so nothing changes there. Measured with placement on (`native-vulkan+placement-resize`): 1,280 versions and 1,211 forced re-placements in `pr-on1`, against
31 versions and 59 re-placements after the fix (`churn`), all of them during the first load. The shots and bursts are clean.
Placement off, quick runs pass in all three graph modes and the shots look right (`*-quick-fin`).

## The corruption: cause (open gap in ORG)

The image goes wrong after a frame placement change. This was seen as a dark or green `grid` shot in `resize`
(defects entry, log entry 35). It comes from adopting placement versions per epoch while resources move in place:

1. **Every native epoch is revision-driven** (`[ORG] async epochs ...; revision-driven: 2,0,1,8,9,5,7,10..19`). Each one runs
   pre-made recordings. FrameAnchors switches each epoch's recording on its own: a recording whose backings moved keeps
   running until its replacement is ready (`FrameAnchors.cpp`, `Schedule` / `RequestDeclared`, "keeps running: it holds the
   old backing").
2. **Versions are adopted per graph, at any time.** `FramePlacement::Publish` and its steps publish versions from any thread.
   A graph takes the new id (`SetFramePlacementProbe`) at its next preparation, which for a revision-driven epoch is its next
   recording request. The re-placement moves resources in place (`Dematerialize` + `Materialize` at the new offset), so a
   frame can run recordings made under several versions.
3. **Resources shared by several epochs** are frame-placed in native mode: the engine targets (`kINDIRECT`, `kRAWINDIRECT*`,
   `kREFRACTION_NORMALS Copy` and others) and the declared transients. In a mixed frame, one epoch's old recording writes the
   old backing, and a later epoch's new recording reads the new backing. That backing enters from Undefined, because the
   ledger has no state for the new handle (`ExecutionState.cpp`, `aliasContinues`), so the reader sees garbage.
4. **Versions share heap bytes** (`FramePlacementMemory::Acquire` reuses a heap that fits; log entry 8 accepted "content may
   glitch for that frame"). An old recording still writes offsets that the new layout gave to other resources.
5. **Out-of-graph readers lag too.** `Native::FollowGraphTextures` points D3D11 handles of engine targets at the new image only
   at the seal, whatever recording the frame ran.

Eye adaptation and lens flare take the garbage frame and spread it over seconds: the dark (mean 45 against 94) or green
sparkly `grid` shot. The `adoptedMoved` / `placementMoved` re-plans and the AttachStagedEpochGraphs ordering only order graph
*plans*. They do not make the switch of *recordings* atomic. A staged build that re-places a shared resource has the same
hazard (`d3d12hang` area: replaced graphs giving back placements). That hang was traced to kept late lists on D3D12, which
is a different defect, so this gap does not explain it.

### Evidence

- Log of `1204-163601-placement-native-vulkan-placement-resize-pr-on1` (`ORG_FRAME_PLACEMENT=1`, `_LOG=1`): `Persistent alias plan:
  epoch N places from frame placement V` lines show epochs taking versions at different times, from different threads'
  publications. 1,211 forced re-placements came from the churn. 3 real moves came at heap growth after the load, with
  `[ORG native] graph textures: N engine target versions have new images` following at the seal.
- `placement-resize` (resize's grid steps with a burst after each, `tools/cs-test/configs/placement-resize.toml`): 5 native
  Vulkan runs with placement on (`pr-on1`-`pr-on5`) did not show the corruption on today's build. The grid change no longer
  changes the layout (the fog volumes are not candidates now). Moves happen only at heap growth, mostly during loads, so the
  defect is now rare in this config rather than gone. The burst "flicker" scores in those runs are the guards' fight
  animation (frames checked by eye).

### Fixing options (user, for the later design pass)

- **Atomic in-world switch:** a new placement version is adopted as one frame revision over every epoch. Every epoch records
  every slot against it, and every epoch switches in the same frame, native D3D11 handles included. Versions must then get
  memory that no recording of the old version can reach.
- **Reuse-aware alias planner:** resources that pre-recorded commands still use are locked to their previous alias layout
  (offset and heap). New resources are aliased elsewhere, around them. A locked resource moves only once nothing recorded
  against the old layout can run.

An "adopt only at idle points" variant (loading screens, every graph re-placed at once) was sketched and not landed, per the
user decision.

## What is left

- The design pass above. `ORG_FRAME_PLACEMENT` stays off by default until it lands, and the frame arena, frame positions, private
  pools and `DeclareTransient*` stay.
- With placement on, ORG's own log reported "placed from a frame placement now 512.68 MB" against a 101 MB packed need. Look at
  this in the design pass (replaced heaps kept alive by stale holders).
