# sunglare: native sun glare

Branch `feat/native-sun-glare`, from org_integration 9dfe63c45. Defect entry: "Native draws no sun glare" (Graph-mode port gaps) in
[dclf-open-defects.md](../dclf-open-defects.md).

## Where the engine draws the glare (Ghidra, AE 1.6.1170)

- `BSSkyShaderProperty::GetRenderPasses` (AE 0x1414e6fd0) gives the glare (sky object 1) pass 0x5C006072 with no accumulation hint,
  so it sits in the batch renderer with the other sky passes.
- The pre-resolve (`FinishAccumulating`, AE 0x1414b2d90) draws the sky range 0x5C00005D-0x5C000064 only. The glare is drawn by the
  post-resolve (`FinishAccumulatingPostResolveDepth`'s callee AE 0x1414b3390), as its very last call:
  `RenderBatches(0x5C006072, 0x5C006072)`, after the water, the blended groups and the effect particles. So in third person it lands
  on kMAIN after everything else, with kMAIN's depth bound (which is why #3256 reads the Z-prepass copy at t17 there).
- `Main::RenderFirstPersonView` (AE 0x1414cb6d0): after the first-person accumulator, when the glare node (Sun+0x18) is not hidden,
  it culls that node with the world camera into the main accumulator and submits it, which draws the glare batch again over the
  first-person view. Then the second sun query.
- The glare node (Sun+0x18) is **not** under the sky root: its parent is another node, which is why first person culls it on its own.
  Sun::Update hides it (flag bit 0) while the occlusion answer says the sun is hidden (accumulator +0x68 = 1, from 0 visible
  samples) and scales it by `glareScale`.
- **Every sun billboard was unturned in native.** The sun's base node and glare node are `NiBillboardNode`s (face mode 4,
  RIGID_FACE_CENTER). The engine turns them to the camera in the cull (`NiBillboardNode::OnVisible`, 0x140d3e650), which native
  never runs: their world rotation stayed identity (logged 2026-12-03: native identity, guest the turned matrix). So the native sun
  disc and the sun's query quad lay flat and were never seen from the usual views: native drew no sun at all, and its occlusion query
  could never count it.

## The vertex stage blocker

`check-dual-target-shaders.py Sky.hlsl --stage vs -D VSHADER -D TEX -D DITHER --hlsl-version 2018` now builds and passes spirv-val
(DXC 1.9.0.5399, also with -Zi and every feature define the family uses). The VUID-10684 failure noted in primary-path.md no longer
reproduces: the shared constant reads were reworked since (the bool members and the raw FrameBuffer reads). No workaround is needed.
(The tool needs `package/Shaders/ORGModuleServices`, which only a configure stages.)

## The occlusion counts

Every graph occlusion count read 0, in guest and native, Vulkan and D3D12 (no recent run's `ring slot ... max` was above 0). A
temporary trace showed the sun's commit at the staging run's lease (111) and its recording at the submitted run's (107), with no
`MoveRun` ever called: `RunSlotsRegistry::MoveAll` asks only entries that noted a store at the staging lease
(`NoteStored`), and `QueryRing` never noted one. So the harvest read the staging lease's slots, which the GPU never wrote. With the
note, the sun's query counts (5819 samples facing the sun, 0 facing away). The harvest also waits for a seal after the run's
executed callback before trusting its point, since a stage's tap calls executed at its commit, before the stage submits. The
decal occlusion tests use the same ring, so they now get real counts too (before, every test read 0).

## Changes

- `OcclusionQueries.cpp`: the ring notes its store at commit (before the globals' lock: `MoveRun` takes it under the registry's);
  the harvest takes the first seal's point after executed.
- `SkyNative.cpp`: the root capture records billboard nodes (`Billboard`: base and face mode) and each leaf's transform under its
  billboard; native's root draws (main, faces), the sun query (`TicketSunPass`) and the glare turn those leaves to their view's
  camera (`BillboardRotation`, the CPU twin of `DCLFBillboardRotation`; checked against the engine's turned matrix in guest, equal
  to three decimals). The glare keeps its pass id; its node's subtree is captured beside the root's (no root cull visits it).
  `GlareVisible` and `BuildGlare` build its draw: technique 1 (depth off, additive, write mode 11), the group step's cull and
  alpha test for its sub-group, the frame camera.
- `SkyDraws.cpp`: a fourth sky client, `cs.sky.glare` (View::Glare, native only), at EngineDraws: kMAIN with kMAIN's depth, the
  Z-prepass copy at t17, Physical Sky's handles and the headers like the main batch, two instances. The glare's plain descriptor
  (1) is precompiled.
- `SkyHooks.cpp`: `SubmitGlare` resolves the inputs, builds the draw and submits the run.
- Native drivers: `RenderWorld`'s post-resolve ends with the glare in third person (WorldPass point SunGlare);
  `RenderFirstPersonView` draws it after DCLF's first-person colour point. D3D11 draws it once in first person (native drawing it
  at both places was brighter around the sun: rings 164 / 151 / 126 against 154 / 138 / 114).
- Recipe: a `cs.sky.glare` step at EngineDraws in the sun and sun-water stages (before the sun query) and in the post stage.
- New cs-test config `sun-glare`, with Physical Sky off: its procedural sun zeroes the glare (Sky.hlsl: the glare carries IsSun),
  so with it on every mode shows the same disc and no glare.

## Runs (C:/Modding/CS-AB/runs)

Rings: mean luminance at 15-40 / 40-80 / 80-150 / 150-250 px from the sun.

| run | mode, stage | sun | sun-fp |
| --- | --- | --- | --- |
| 1203-0638 `sg-nops3` | d3d11, dir3 (org_integration 46692a7e0) | 173.7 / 153.6 / 137.0 / 112.8 | 174.2 / 154.4 / 138.0 / 113.7 |
| 1203-0638 `sg-fix1` | native Vulkan, no glare drawn (counts 0) | 177.8 / 147.2 / 118.4 / 91.2 | 174.4 / 143.0 / 114.1 / 87.4 |
| 1203-0649 `sg-final` | native Vulkan | 179.9 / 159.1 / 141.8 / 115.2 | 176.7 / 155.8 / 138.0 / 111.0 |
| 1203-0649 `sg-final` | native D3D12 | 173.6 / 153.5 / 136.8 / 112.5 | 170.5 / 150.6 / 133.0 / 108.7 |

Before (1203-0606 `sg-before`, native Vulkan and D3D12 on dir3, Physical Sky on): no sun disc and no glare at all; d3d11 and guest
drew both. Native Vulkan's uniform +5 is exposure (the "away" shot is +3 too). The eave shot, where the eave partly hides the sun,
is a little dimmer in native (159 / 148 / 118 against 167 / 155 / 128).

## What is left

- guest+sun-glare with Physical Sky off never loaded twice (1203-0631, 1203-0634 `sg-nops*`, kill dump in the run folder);
  guest with Physical Sky on ran fine. Not chased.
- The eave shot's partial occlusion: native's glare is a little dimmer than D3D11's.
- `check-dual-target-shaders.py` needs `package/Shaders/ORGModuleServices`, which only a configure stages.
- Sky-native has no references for its shots. Against dir3 (1203-0659 `sg-base` vs 1203-0651 `sg-final`): river, night and
  Dragonsreach unchanged (night mean channel difference 0.6); river-sky-noon now shows the sun disc, and the lens flare's ghost is
  brighter now that the sun's query counts.

## Proposed decision-log line

Native sun (sunglare): native's sky draws turn billboard leaves to their view's camera from the root capture (the engine turns
them in culls native does not run); the sun glare is a native-only sky client at EngineDraws, drawn at the post-resolve's end in
third person and over first person in first person (once, as D3D11); query rings note their stores with RunSlotsRegistry so a
stage's counts are read from the run it submitted.
