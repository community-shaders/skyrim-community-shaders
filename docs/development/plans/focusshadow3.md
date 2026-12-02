# focusshadow3: DCLF draws the focus marks

Continues [focusshadow2.md](focusshadow2.md). User decision (2026-12-02): make focus shadows visible, then the switch ships. The read
side was done in focusshadow2; the graph modes had no stencil marks, so no pixel took the focus maps.

## How the marks are drawn

The engine marks each focus target in Main::RenderDepth: after the world's depth it draws the target again into kMAIN with depth test
on, no depth write and stencil reference index + 1 (AE `0x1414ccb30`). DCLF now does the same for its own draws, in both pipelines,
through the CPU pipeline's depth site.

- **Targets.** The Focus shadow source gets `focusTargets` (`Api::ShadowSourceContribution`): FocusViews lists the board's targets for
  the frame (guest: the board BSShadowDirectionalLight::sub filled on the render thread; native: the copy the light set carries). No
  engine read on the render thread. Each target's root is `RootListOf(tables).Find(target)`, as ShadowEpochs finds a focus view's
  root. Zero targets (Focus Shadows off) adds no views.
- **Views.** At the depth commit (`Direct::DepthCommitted`), one view per target: the main list with the main camera's latch
  (`MainCullView`), `focusRoot` = root + 1, `noStamp`, and `CullView::focusMark`, which culls by the frustum alone (no portal test,
  fade verdicts or stamps) and leaves out focus-only lanes. `SiteView::focusMark` is the stencil reference, index + 1. The cull runs
  on DCLF's pool like every site view.
- **Pipelines.** Each main key's pulled depth pipeline gets a mark variant (`Built::pulledMark`, `IndirectState::zMarkPipelines` by
  Z group): depth LessEqual, no depth write, stencil Always / Replace, masks 0xFF, and a constant depth bias of 8 steps toward the
  camera, so a member whose main depth came from another vertex build of it (CPU frames' pushed pipelines) still passes.
- **Recording.** `RecordPass::FocusMark` (`RecordContext::markRef`): BeginList binds the main Z layout and sets the stencil reference;
  buckets bind `zMarkPipelines`. Each view is a depth-only pass over the main depth with depth and stencil loaded and stored
  (`RecordFocusMarks`), then the reference goes back to 0.
- **CPU-driven frames.** The depth site records main depth, the families, the focus marks, then the hosted views (reflection, first
  person): after the main depth and before first person, as the engine orders them.
- **GPU-driven frames.** The depth commit opens a depth run for the mark views (beside first person's forward part), and hands it to
  the depth epoch's late pass `core.z.focus-marks` (gpuLate, before `fp.depth/view.depth` in `Schedule/Frame.cpp`), as the forward
  family's run is handed to its epoch (`HandOffRunNow`). The marks cull with the newest cull frame of the slot's view batch set,
  often the last frame's: this frame's is published on the pool after the depth commit in about 16% of frames (diagnostic run
  fs3-diag: 629 of 3915), and the late pass must not wait. So mark views skip the frustum test (`frustumCull = false`, both pipelines),
  which would read the cull frame's sphere parity; an old cull frame then only feeds their LOD partitions. Without a cull frame of the
  same set the frame has no marks (counted as skipped).
- **GPU-driven sets.** Their view batch sets are forward-only. They now also hold the main lanes of every root with a skinned main
  member (an actor's), the focus marks' candidates (`ListBuilder::FindActorRoots`). Weapons and other parts under an actor's root come
  with it.
- **Native RenderDepth.** Its comment names DCLF's depth epoch as where the marks come from.

The report's `[CPU]` line counts them: "focus marks in N frames (T targets a frame, S GPU-driven frames without a cull frame)". Mark
culls and draws are counted under the main view type there.

Not taken: a GPU-driven view kind (a hosted epoch with BuildDrawsCS per face). Its draws are bucketed by Z group (256 to 512 buckets
in the focus-shadow scene), so four faces would record 1000-2000 indirect draws a frame, nearly all empty; the CPU site draws only the
targets' few dozen members.

## Runs (Opt, stage fs3)

Mean absolute difference (0-255) on crops of the focus-shadow shots (animation frozen): player, guard, background.
`scratchpad/fs3diff.py`. Before (focusshadow2): guest on/off 0.83 / 0.90 (no marks), d3d11 2.94 / 2.24.

| run | on/off player, guard | on/on-again (noise) | note |
| --- | --- | --- | --- |
| 1202-141313 fs3-d3d11 | 2.80, 1.77 | 0.68, 0.74 | engine marks |
| 1202-140642 fs3-guest | 2.82, 1.69 | 1.26, 1.17 | first build |
| 1202-144838 fs3-b guest | 2.58, 1.72 | 0.88, 0.92 | final build |
| 1202-144542 fs3-b native-vulkan | 2.57, 1.76 | 0.90, 1.09 | final build |
| 1202-145755 fs3-b native-d3d12 | 2.23, 1.76 | 0.83, 1.30 | final build |

The on/off difference images light up the player and the guard only (back, arms, shield, armour), as in d3d11. On-minus-off
correlation with d3d11 on the player crop: guest 0.79, native 0.25-0.30; native's guard stands in another pose than in d3d11 and
guest, which explains the low figure there (same parts lit in the difference images).

Regressions (first build, fs3-q): quick passed in d3d11, guest, native-vulkan, native-d3d12; guest-interior passed;
native-vulkan+lane-tour2 passed. native-vulkan+menu-scenes, native-interior (load-out, load-save) and guest+menu-scenes (final
build, fs3-b) **fail on flicker at the player** (x 1000-1040, y 920-960) for one or two frames after a menu closes or a load ends:
the player's self-shadowing switches for a frame (bursts of 1202-142626 and the fs3-b guest+menu-scenes run). Other leads' runs of
these configs pass, so it is new with visible focus shadows. Not caused by skipped marks: the final build never skips them and
still flickers. Likely a frame where the mask's focus inputs (focus maps drawn, projections, fades) and the marks disagree, which
was invisible while the focus branch never ran. Not narrowed yet.

Changed .cpp files compile on their own (cl with the build's flags and PCH). No shader changed.

## What is left

1. **The post-menu flicker** (blocks shipping): find which side changes for that frame. Suggested check: log per frame, in
   ShadowMaskNative, whether the focus technique ran with which focus count and whether the shadow epoch drew the focus views,
   next to the mark views' count, over a menu-scenes exit burst. If the focus maps are missing for the frame, the mask should
   drop the focus bits that frame (as the engine does when drawFocusShadows is off).
2. **Cost**: crowd-anim not run. Expected small: four CPU culls over the main list's actor lanes (GPU frames) or the whole main
   list (CPU frames) on the pool, a few dozen draws per target, and one mark pipeline per main key at build time.
3. Pipelines: the mark variant doubles the pulled depth pipelines built per main key (cold build time).

## Tooltip to ship (once 1 is fixed)

"Gives the player and nearby actors their own high-resolution shadow maps, so their shadows stay sharp. When off, they cast
shadows from the regular shadow maps only. Applies immediately."

## Proposed decision line

focusshadow3: DCLF draws the focus stencil marks in guest and native: per focus target (the Focus source's new focusTargets, no
engine read) a main-list view with focusRoot, no frustum test and no stamps, recorded by the CPU pipeline's depth site with mark
pipelines (pulled depth, LessEqual, no depth write, stencil Replace, bias 8) and SetStencilRef(index + 1); CPU frames in the depth
site before first person, GPU frames through a gpuLate pass core.z.focus-marks whose forward-only sets now carry actors' main lanes.
Not a GPU view kind: 256-512 Z buckets make four faces 1000-2000 mostly empty indirect draws. Focus shadows now show in all four
modes; a one-frame flicker after menus and loads is left.
