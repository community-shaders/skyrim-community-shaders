# Using view sets

A view set draws "every scene object in these view bits, from these cameras" without its own culling or draw loop. DCLF keeps
one scene list; every object in it carries view bits (`kViewMain`, `kViewReflection`, ...). A set culls that list once per face
with `BuildDrawsCS`, sorts what passes into one bucket per pipeline, and records one counted indirect draw per bucket per face.
The water reflection's cube faces and first person are view sets. The contract is `src/SceneRenderer/Api/Views.h`.

What stays outside view sets: the main view (two-phase HZB, sort, device-generated draws, decal and forward ranges), the shadow
caster engine, and the ordered families (decals, forward, refraction, water). They share only the OMS primitives listed at the end.

## Registering a set

At install a feature calls `InstallContext::RegisterView(Api::ViewContribution)`. It returns the set's `Api::ViewSetId`; keep it
and pass it to every view call. Ids are handed out in registration order. An install may register `Api::kMaxViewSets` sets.

The contribution's parts:

- `shape`: the set's name and graph prefix (both unique), its view bits, its face count (up to `Api::kMaxViewFaces`), and, for
  owned targets, a face's `width` and `height`. `trees` draws the draw families' faces (tree LOD) per face. `pipeline` says how
  the faces cull and draw (below).
- `pipelines`: the rule that picks each pipeline slot's material (below). Null draws every slot with its own descriptors.
- `targetImport`: where the faces draw (below).
- `phase`, `membership`, `covered`, `captureRoot`, `forwardDecals`: engine ownership. Leave `phase` at 0 for a set that takes
  nothing from the engine.
- `cpuPipeline`: the CPU pipeline draws the set in CPU frames too (below).

### Ownership or query

A set with a `phase` takes objects away from the engine. Its phase and its single view bit must be its own, and its `covered`
callback decides each frame whether DCLF draws its members. Phases are scarce (8 bits, 1 free), so only a set that hands engine
work back takes one.

A set without a phase only queries: its `viewBits` name existing owners' bits, such as `kViewMain | kViewReflection` for "opaque
and alpha-tested members, plus the LOD". Core covers it whenever its epochs have recordings and its target exists. The install
refuses a query of the ordered families' bits (`kViewDecal`, `kViewForward`, `kViewRefraction`, `kViewWater`): a set draws
unordered buckets, and those need ordinal slots or sorted ranges. A query set may not have a forward part, depth `Main`, `cpuPipeline`
or a category root either.

Rule of thumb: a phase only for engine hand-back, a new view bit only for a new eligibility rule, a material only through the
pipeline rule.

### The pipeline rule

```cpp
bool LodPipelines(const Api::ViewSetSlot& a_slot, Api::ViewSetPipeline& a_out)
{
	return SceneRenderer::LodLightingTechnique(a_slot.passDescriptor);  // reflection: LOD techniques only
}
```

The rule sees a slot's key words (vertex, pixel, raster and pass descriptors) and returns false for a slot the set does not draw.
Core fills `a_out` with the slot's own descriptors, the pixel descriptor without Deferred, before it asks; a rule may change them to
draw the slot with another Lighting permutation. Slots whose forward pipelines come out the same share a bucket, so a rule that folds
descriptors folds buckets too. The rule runs on the scene lane and must be pure. The slot's runtime descriptors are kept, so a rule
that changes descriptors must keep them consistent with those.

### Targets

- `ColourWithOwnDepth`: an engine colour target the feature hands to `ImportViewTarget(set, texture)`, with Core's depth. The
  faces load it, because it already holds the engine's sky (reflection).
- `DepthTarget`: the main depth copy, drawn with the main colour targets (first person).
- `Owned`: Core makes a colour array with a layer per face and a depth, both `shape.width` by `shape.height`, in the formats the
  feature gives `SetViewTargets`. Each face clears its layer (alpha 0) and its depth. Later passes read the array as the graph
  resource `"<prefix>.<target>"`.
- `OwnedDepth`: depth only. Core makes a depth array with a layer per face, `shape.width` by `shape.height`, in the main depth's
  format, with a depth read view. Each face clears its layer and draws the main Z-prepass pipelines into it: opaque slots without
  a pixel stage, alpha-tested slots with theirs. The set needs no pipeline rule, `SetViewTargets` or `ResolveViewPipelines`, and
  its `pipelines` rule is not called. Later passes read the array as the graph resource `"<prefix>.<target>"`. Only a query set
  without trees can have one.

### The pipeline

`shape.pipeline` (`Api::ViewPipeline`) says how the faces cull and draw, and Core derives the set's stages from it:

| Field | Values |
| --- | --- |
| `cull` | `None` draws every member untested (first person). `Frustum` tests each face's frustum and cull shape. `TwoPass` adds each face's depth pyramid (below). |
| `depth` | `None`: colour writes depth. `Own`: a depth stage into the set's per-face depth (depth-only sets). `Main`: a depth stage into the main depth (first person, `DepthTarget`). |
| `colour` | `None`: a depth-only set (`OwnedDepth`). `Direct`: the colour pipelines with depth writes. |
| `hzbSlots`, `hzbMaxBase` | `TwoPass` only: the pyramid's layers (0: one per face) and the cap on its mip 0's longer side (512). |

Today's sets: reflection is `Frustum`/`None`/`Direct`, first person `None`/`Main`/`Direct`, a depth-only set
`Frustum`/`Own`/`None`. The install refuses a config its target cannot take: `OwnedDepth` is exactly depth `Own` with no colour,
`DepthTarget` exactly depth `Main`, only a depth-only set has depth `Own`, and `TwoPass` cannot draw into the main depth.

`CS_DCLF_VIEW_OCCLUSION` overrides `cull` per set for measurement: `reflection:twopass`, `reflection:frustum`, or `0` for every
set's frustum only. Reflection is `Frustum` because its faces are small and open: two passes cost about 0.03 ms more on the
5080 and saved no colour time.

`Api::ViewPipelineStages(pipeline)` gives the stages' pass keys in order:

| Stage | Key | When |
| --- | --- | --- |
| Cull | `view.build-draws` | always |
| Depth | `view.depth` | depth `Own` or `Main` |
| Faces | `view.faces` | no depth stage, with colour |
| Pyramid | `view.hzb` | `TwoPass` |
| Retest | `view.retest` | `TwoPass` |
| Depth, second range | `view.depth-phase2` | `TwoPass` with a depth stage |
| Faces, second range | `view.faces-phase2` | `TwoPass` without a depth stage, with colour |
| Colour | `view.colour` | a depth stage and colour |

### Two-pass culling

With `cull` `TwoPass`, Core makes the set a depth pyramid in its `DepthPyramidStore` (main is entry 0), an array with a layer per
`hzbSlots` (a face draws into the layer `ViewFace::slot` names), its mip 0 capped at `hzbMaxBase`. The set's depth is then an array
with a layer per face. Each frame:

1. `view.build-draws` tests each face against its frustum and then against last frame's pyramid layer, with the camera that
   built it. What the pyramid rejects goes on a retest list (OMS `RetestList.hlsli`, 65536 entries) as an (input, face) pair.
2. `view.faces` (or `view.depth`) draws what passed.
3. `view.hzb` builds this frame's pyramid from the faces' depth.
4. `view.retest` runs over the list through an indirect dispatch and tests each pair against the new pyramid. The rescued fill a
   second count range, which `view.faces-phase2` (or `view.depth-phase2`) draws over the first, loading its targets.

A face tests the pyramid only when it was drawn last frame and the pyramid layer holds its depth; otherwise phase one keeps
what the frustum keeps. Where there is no pyramid (no gpu-occlusion feature, `CS_DCLF_CULL` below `occlusion`, or a CPU-pipeline
frame) `TwoPass` culls by the frustum and the extra stages make nothing. Tree LOD faces draw in the first range only.

### Faces and their cull

Each frame the feature fills a `Draws::ViewFace` per face: `drawn`, the camera's `viewProj` relative to `eye` (as
`LatchCullCamera` takes them), an optional per-face `VS_PerFrame` block, and a `cull` shape (`org::cpu::CullShape`):

```cpp
face.cull = org::cpu::CullShape{}
	.WithSphere(probe.x, probe.y, probe.z, probe.radius)  // bounds wholly outside the reach are dropped
	.MinProjected(2.0f, 0.5f * faceSize * projectionYScale); // bounds under 2 pixels of radius are dropped
```

Absolute planes go in 0-4 (`WithPlane`); plane 5 carries the sphere. A face that is not drawn culls nothing and draws nothing,
so a set keeps one shape (and its recordings) while the number of faces it fills changes: give it a fixed face count and fill up to
it.

## Scheduling

A set's epochs are schedule rows of shape `View` that name the set by its shape name:

```cpp
{ .id = "reflection", .label = "reflection", .trigger = "depth.committed", .segment = SegmentOf(Segment::ZPrepass),
  .shape = Api::EpochShape::View, .viewSet = "reflection", .hostedBy = "main.depth" },
```

Hosting a set's epoch in an existing Main epoch (`hostedBy`) adds no entry or exit barriers. The host's pass list names the set's
passes as `"<epoch>/view.build-draws"`, `"<epoch>/view.faces"` and so on, and the host's latched copies copy the set's lists too.
An epoch of the set's own lists `view.latched-copies` first. The rows name the set's stages (`Api::ViewPipelineStages`): the
install fails unless each is named once, in order across the set's epochs in frame order, with a hosted epoch's at its place in
the host's list. A row may name other view keys too; their passes make nothing for the set, so a switch that changes a set's
config needs no second schedule. First person splits its stages over two epochs: `view.depth` hosted by the depth epoch, and
`view.colour` in its colour epoch, which shares the depth epoch's build (`sharesWith`).

## Each frame

The feature registers view work (`RegisterViewWork`) at a `ViewPoint` and makes the calls reflection makes
(`Features/Reflection/ReflectionView.cpp`, `ReflectionEpoch.cpp`):

1. Prepare, at `FrameStartAfterTreeLod`: `SetViewTargets`, `ResolveViewPipelines` (or `DropViewPipelines` while off),
   `ResolveViewFaces` for a trees set, `SetUpView`, `DecideViewFaces`.
2. Execute, at the host's commit (`DepthCommitted` for a set hosted by `main.depth`): `TakeViewInputs`, `SetUpView`,
   `ImportViewTarget`, `ViewCovered`, then `SubmitViewEpoch` with the faces. Map its `ViewSubmit` result to the set's report.

## CPU frames

A CPU-pipeline frame (`dclf:pipeline=cpu`, and Auto in interiors) records none of the view epochs' GPU passes: the revision has no
recordings for them. A set without `cpuPipeline` therefore draws nothing in a CPU frame and should say so in its report.

With `cpuPipeline`, the CPU pipeline gives the set a list of its own (`Direct::ViewTypeOfSet`), filled from the set's view bit,
and culls each face from the values the view's latch has, the face's `CullShape` included. Its depth site draws the set:

- A set without depth `Main` (reflection) draws face by face into the target the feature imports (`ColourWithOwnDepth`), with a
  depth of the site's own, then its tree LOD. An `Owned` target is refused: the graph makes it, and a CPU frame records no graph
  passes for the set.
- A set with depth `Main` (first person) draws its depth into the main depth after main depth, then its colour and forward part at
  the first-person site. The site has room for one such set.

## Drawing buckets in a pass of your own

A pass that adds its own clears or extra draws records a face's buckets with OMS's `org::services::RecordBuckets`
(`ORGModuleServices/Passes/BucketedDraws.h`), as `view.faces` does:

```cpp
org::services::RecordBuckets(commands, PlainBucketSource(signature, sequences, counts), face * frame.sequenceDraws, frame.buckets,
	[&](rhi::CommandList& a_list, const ViewFrame::Bucket& a_bucket, std::uint64_t a_record) {
		a_list.BindPipeline(a_bucket.colour);
		PushBucketDrawWords(a_list, sequencesRef, a_record);
		return true;
	});
```

## Shared primitives in OMS

- `Passes/BucketedDraws.h`: one counted indirect draw per bucket, for any GPU-culled draws.
- `Passes/BucketPlan.h`: grouping slots into buckets and sticky power-of-two bucket ranges.
- `Cpu/CullShape.h` and `shaders/ViewCull.hlsli`: a view's cull shape and its sphere tests (planes, projected frustum, sphere,
  paraboloid, least projected size), with a fixed operation order and no fused multiply-adds.

## Limits

- The cull scans the scene list once per set (BuildDrawsCS's `ViewFaces`): each thread reads an input once and tests it against
  every face's latch in turn, writing the faces' bucket counts face-major into one buffer (face f's counts start at f times the
  latch layout's bucket count). The per-face work still grows with the face count; only the scan is shared.
- Each face has its own bucket count buffer, so faces x buckets indirect calls are recorded. A rule that folds slots into few
  buckets keeps this small.
- The pipeline rule chooses among Lighting permutations; a set that needs its own pixel program (a G-buffer for probes) needs a
  forward pipeline catalog entry for it first.
