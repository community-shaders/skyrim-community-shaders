# texxform: texture transforms before the Z-prepass (2026-12-03)

Entry: "Texture transforms reach epochs before the Z-prepass a frame late" (dclf-open-defects.md, payload and table defects).

## Result

Not a defect in the current code. Nothing changed in the source. The entry moved to "Accepted differences" as a not-a-defect
note.

## Evidence

- Schedule (`Schedule/Frame.cpp`). `texture-transforms.apply` is the second pass of `main.depth`, after `core.z.latched-copies`.
  The reflection (`reflection/view.build-draws`, `reflection/view.faces`) and first-person depth (`fp.depth/...`) are hosted by
  `main.depth` and listed after it. Their epochs have `.hostedBy = "main.depth"` and the `ZPrepass` segment.
- Frame order: shadow, main.depth, main.colour, water.mask, water.surface, forward, fp.colour. Only the shadow epoch comes first.
- The shadow epoch, Skylighting's occlusion map included, reads the shadow rows (`ShadowPayloadLatch`, `ShadowMaterialRow`). Its
  latch has no animated rows, and `Recorder.cpp` skips them for `RecordPass::Shadow`. It never reads the main rows or the copy.
- The `Reflection`, `SkyOcclusion` and `FirstPersonDepth` segments have no epoch. The logged epoch order is the same in every mode:
  `[ORG] epoch order: 10,2,11,0,12,1,13,8,14,9,15,5,16,17,7,18,19` (segment 0 = ZPrepass, 2 = ShadowView; 3, 4 and 6 are absent).
  Runs: `1203-101528-dir3-guest-actor-blood-ab-guest`, `1203-101615-dir3-native-vulkan-actor-blood-ab-nvk`,
  `1203-101207-dir3-native-d3d12-sun-glare-sg-nd12`. CS stages 10 (start) and 11 (pre-depth) come before the Z-prepass, but nothing
  outside DCLF reads the material rows (`PayloadPart::MaterialRows` appears only in DCLF's Payload and Snapshot code).
- The CPU pipeline (guest's external epochs and native's) records the pass too (`cpuPipeline = true`) in the same list, before
  `core.z.direct`. The depth site draws the hosted reflection and first-person depth there (`ViewSites.cpp`
  `RecordHostedDepthViews`).
- `ScheduleExecutor.cpp` `ResolveSchedule` fails the install unless the animated-rows pass is in the `ZPrepass` main epoch before
  `core.z.build-draws`. Moving a reader earlier would also need a new epoch before it, which this check would make someone notice.
- Blending (decision 374). The pool samples once per render (`Sample`, the presentation pair on the lane clock) into one
  `animated-material-rows` backing. Every main and view latch takes that backing through `PassAnimatedRows` (`PayloadLatch` in
  `Uploads.cpp` and `ViewEpoch.cpp`), so the reflection draws the same blended values as the main view.
- The stale comments were already fixed: `git grep RefreshMaterialTransforms` finds only the defect entry itself.

## Left

- No GPU readback of the copy's bytes. It is the same work as the open "No readback check of the material row bytes" entry, so
  that entry now names the copy too. It was not cheap enough to add here: it needs a readback of the per-render backing and a
  CPU mirror of the expected rows.
- Shadow rows take an alpha-tested caster's texture transform from the newest buffer at the shadow build, not blended to
  presentation time. At most one lane step on an animated alpha-tested caster's shadow. Not visible, and not worth a pool.
- Speculative: `AnimatedRowsAddress` does not check that the pass ran this render. A render whose depth shape has no latch while
  its colour shape draws would read a stale ring slot. Nothing shows this happens (the engine always runs RenderDepth before the
  main pass in world frames).

## Proposed decision-log line

texxform (2026-12-03): "texture transforms before the Z-prepass" is not a defect. No epoch before main.depth reads the main
material rows in guest, native Vulkan or native D3D12. The reflection and first-person depth are hosted after
texture-transforms.apply, and the shadow/occlusion epoch reads the shadow rows. ResolveSchedule already enforces the placement.
Entry moved to accepted differences; the copy's readback joins the material-row readback entry.
