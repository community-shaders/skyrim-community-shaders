# recinline: inline late batches on the submission thread (2026-12-05)

Lead `recinline`, branch `diag/record-inline`, base org_integration 8f0a4e221 merged up to ada5c0633. User report (2026-12-04): in
native mode the submission thread spends a lot of time in `ORG.Execution.RecordInline` (some calls take 0.6 ms) and in
`RecordOwned.Record` (some calls take 0.2 ms). The questions: which batches record there each frame and why, what each
recording spends its time on, and what to change.

## Method

- Opt build (/O2) with `TRACY_SUPPORT=ON` in the build directory, so CS's and BasicRHI's CPU zones are compiled in. The source
  default is unchanged.
- Tracy 0.15 capture of 6.1 s, using perf-tools' `trun.sh` scene: the autoloaded save, time stopped, clear weather, uncapped,
  about 143 fps. Runs `recinline-rv3` (before the fix) and `rv4` (after it) in native-vulkan, and `recinline-rd1` in native-d3d12
  (an earlier build without CS zones, 122 fps, with the CPU loaded by other sessions' builds).
- ORG's `RecordInline` zone now names its batch and the reason the list is kept or recorded (ORG bbb9c25, `InlineReason`). The
  text is "<reason> <first pass> +<other passes> [<pass the reason names>]".
- New zones: BasicRHI list reset (its checks, `vkResetCommandBuffer` and begin), list end, barriers and heap binds; the D3D12
  BeginPass, BindPipeline and ExecuteIndirect; and CS's upscaling describe and SDK evaluate.
- Scripts (`inl.py`, `kids.py`, `desc.py`, `trun.sh`) are kept in `org-port-worktrees/_notes/recinline-tools`.

## Where the submission thread's time goes (native-vulkan, rv4)

The submission thread is busy about 3.5 ms of each 7 ms frame (`ORG.Host.SubmitThread.Ticket`). `RecordInline` takes 1.43 ms of
that, over 61 calls a frame:

| Reason | Calls/frame | us/frame |
| --- | --- | --- |
| unkeyed-pass-runs (a pass not keyed by its skip answer runs, so the batch records every frame by design) | 8.1 | 892 |
| skips-changed (a pass's skip answer differs from the kept list's) | 2.7 | 210 |
| key-changed (a pass's RecordKey differs) | 0.4 | 204 |
| untouched-changed (the untouched-resource signature differs) | 3.2 | 77 |
| kept (the list is submitted again) | 46.2 | 48 |
| first | 0.1 | 4 |

Before the fix (rv3), key-changed was 1.6 calls and 246 us a frame, and the total was 1.51 ms.

On native D3D12 (rd1) all 60 calls record (keeps-off, decision 413): 3.39 ms a frame. Even a batch whose passes all skip costs
30-50 us there, for example the menu passes in the world.

## The batches (native-vulkan rv3/rv4; D3D12 rd1 for comparison)

| Batch (first pass +others) | Reason | Records/frame | us/frame VK | avg us VK | D3D12 us/frame |
| --- | --- | --- | --- | --- | --- |
| cs.dclf.forward.direct | unkeyed (CPU-pipeline draws) | 1.0 | 214 | 211 | 127 |
| cs.upscaling.evaluate | unkeyed (per-frame SDK evaluate) | 1.0 | 193 | 191 | 270 |
| cs.sky.faces.draws.i0 +11 | key-changed: Run::Hash holds the cubemap face, which changes each run of a copy | 0.32 + 0.07 (i1) | 205 | 520 | 192 |
| cs.engine.imagespace.frozen.copy.frozen +178 | unkeyed: `cs.scaleform.draw.0.masks.i8` (the HUD) runs in the interface batch of 179 passes | 1.0 | 145 | 143 | 166 |
| cs.dclf.z.focus-marks | unkeyed | 1.0 | 118 | 116 | 86 |
| cs.engine.imagespace.world.scopes.ssr.downsample.n0 +28 | skips-changed (n0/n1, h0/h1 ping-pong steps) and untouched-changed; kept 1.3 times a frame | 0.35 + 0.34 | 118 | 302 | 275 |
| cs.screenshot.clean.copy +1 | unkeyed: `cs.blood-splatter.draws` | 1.0 | 103 | 102 | 96 |
| cs.shadow-mask.world.draws | unkeyed | 1.0 | 65 | 64 | 60 |
| cs.deferred.composite | unkeyed | 1.0 | 52 | 51 | 50 |
| cs.sky.sun.occlusion.i0 +3 | key-changed: a unique key every run (**fixed**) | 1.19 | 41 -> 1 | 35 -> 1 | 43 |
| cs.engine.imagespace.facetint.facetint +4 | unkeyed: `cs.bink.tiles` | 1.0 | 40 | 39 | 46 |
| cs.dyncubemaps.filtered-mip0 / bc6h / bc6h-reflections | skips-changed (a face is filtered and encoded only some runs) | 0.68 / 0.34 / 0.34 | 56 | 32-54 | 88 |
| cs.dclf.deferred-range0.set0 +1 | skips-changed | 0.35 | 22 | 62 | 52 |
| cs.engine.skeleton.frame.rt3@image-space +6 | skips-changed (`water.blend.h0`), untouched-changed | 0.35 + 0.69 | 32 | 18-55 | 110 |
| cs.water.surface.draws, cs.water.mask.draws (+1), cs.subsurface.clear | untouched-changed | 1.04, 0.69, 0.34 | 49 | 20-39 | 90+ |
| cs.skylighting.copy-zenith | skips-changed | 0.29 | 7 | 24 | |
| 46 other batches | kept | 46 | 48 | about 1 | 1,500 (all re-recorded) |

## What a recording spends its time on (rv3, per call)

- Every recording begins its list: `CommandListPool::Begin` takes about 11 us. Of that, `vkResetCommandBuffer` is 4.7 us,
  `vkBeginCommandBuffer` (through Streamline's hook) 4.5 us, and the lifetime checks under `timelinesMutex` 0.5 us. Ending the
  list takes about 3.5 us. At about 20 recordings a frame, that is 0.29 ms a frame before any pass records.
- `cs.upscaling.evaluate` (165 us): the SDK's evaluate is 143 us and `DescribeForCommands` 17 us. This is NGX/Streamline time and
  is needed every frame.
- `cs.dclf.forward.direct` (178 us): 50 pipeline binds (42 us, about 0.85 us each, since every vkCmdBindPipeline goes through
  Streamline's interposer and `sl.common`'s hook), 2 BeginPass calls (13 us), then about 110 us recording the forward family's
  draws (DCLF's recorder, with no zones inside). `cs.dclf.z.focus-marks` (70 us) is the same kind of work: 17 binds and 3 passes,
  plus 17 us waiting for cull batches (`CS.DCLF.Cpu.AwaitBatch`).
- `cs.sky.faces.clouds.i0` and `.i1` (175 us each, in the faces batch): about 50 draws, and each draw is its own rendering pass,
  because `RasterProgram::Draw` begins and ends one. BeginPass costs 64 us, ExecuteIndirect 25, BindPipeline 15 and EndPass 12.
- `cs.blood-splatter.draws` (69 us): 22 draws, again one rendering pass each (BeginPass 26 us).
- `cs.scaleform.draw.0.masks.i8` (53 us): 20 binds and 48 indirect draws. Its batch adds 178 skipped passes, whose barrier
  folding and zones cost 33 us.
- No pipeline compiles, allocator waits, locks or logging show up in steady state. Barrier batches cost 0.1-9 us per pass.

## Why they are not kept or recorded ahead

- Inline late batches exist because their passes read what the run's commit wrote (gate entries, latched draw lists, upscaler
  work items). So they are recorded after the commit, on the thread that submits the epoch (`RecordPersistentSegment`,
  `inlineAtExecution`).
- Of these, 8 batches a frame contain a pass whose commands depend on the frame's data itself and are not keyed: DCLF's CPU
  pipeline sites, the SDK evaluate, Scaleform, blood splatter, the shadow mask, the deferred composite and Bink. They are
  recorded every frame by design. Keeping a list cannot help them; only recording them elsewhere, or more cheaply, can.
- Keyed batches keep one list. A batch whose key cycles through more than one value records at each change: the cubemap face,
  ping-pong steps, a cubemap face filtered only some runs, and untouched signatures that follow other passes' skips. Each
  published copy has its own batch, and copies are reused round-robin, so a copy rarely sees the same face or parity twice in
  a row.
- On D3D12 nothing is kept (decision 413); that costs about 1.9 ms a frame of submission time here.

## Fix made

- **The sun's occlusion batch keeps its list** (`SkyDraws.cpp` `RecordKeyAtExecution`; new `QueryRing::Resolves`). The sun parts
  returned a unique key every run, because they reset, count and resolve the run's queries. Those queries are indexed by the
  run's lease, which a stable run keeps, so a kept list issues the same commands. They are keyed by the run's revision now. A run
  whose readback is not declared yet still records every run, because only a recording marks the run unresolved.
- Measured on native-vulkan (rv3 -> rv4): the batch went from 41 to 1 us a frame, and RecordInline from 1.51 to 1.43 ms.
  `recinline-sun1` (`native-vulkan+sun-glare`): the sun, the glare and the eave look as in the director's m412 run, and the query
  counts move with the view as before (eave about 3,650 samples, away 0, sun 5,819).

## Proposed fixes, ranked by gain (native-vulkan unless noted)

1. **D3D12 kept lists** (about 1.9 ms a frame on D3D12). This needs the root cause of decision 413 (plans/listlife.md and
   switchin.md; the RX 6600 reproduction). Not this lead's work.
2. **Keep several lists per keyed batch** (up to about 0.45 ms a frame: key-changed 204 + skips-changed 210 + untouched-changed
   77). `PreparedRhiExecutionBatch` would keep up to K closed lists, each from its own pool pair, keyed by (skips, untouched
   signature, RecordKeys), and replace the least recently used one. K = 6 covers the cubemap faces; 2 covers the ping-pong steps.
   Each list was last submitted in an earlier run of the same copy, which GraphHost already waits for. The cost is more retained
   lists (one per variant per copy). This is an ORG change of medium size, so I'm asking main before doing it.
3. **Record the per-frame inline passes off the submission thread** (up to about 0.9 ms a frame: the unkeyed batches). After the
   commit, a record worker could record these batches while the submission thread submits the earlier batches, and the
   submission thread would wait only at the batch's place. Upscaling (0.19 ms) and DCLF's forward and focus-mark sites
   (0.33 ms) are the largest. This is an architecture change (record jobs after the commit, ordered per queue).
4. **Cheaper list begins** (about 0.29 ms a frame now, less after 2). Each recording pays a 4.7 us reset plus a 4.5 us begin
   through Streamline's hook. Options: begin without the explicit reset (pools created with RESET_COMMAND_BUFFER reset on
   begin; this needs a measurement on NVIDIA); skip Streamline's begin hook for lists that hold no Streamline work; and fewer
   recordings (2 and 3).
5. **One rendering pass for consecutive draws to the same targets** in `RasterProgram` (sky faces, blood splatter: about 90 us a
   frame now, and less of the sky once 2 keeps its faces).
6. **Move the unkeyed HUD pass out of the 179-pass interface batch** (about 35 us a frame of skipped-pass barriers and zones),
   or make skipped passes cheaper to fold.
7. **Pipeline binds through Streamline** (about 0.85 us each, about 160 a frame on this thread, 0.1 ms): bind through the
   unhooked entry point where Streamline does not need to see the bind. This needs a check of which plugins rely on it (DLSS-G).

## Left

- Fixes 2-7 above, waiting on main's call.
- DCLF's recorder has no zones inside its draw loops (the 110 us in `forward.direct`); add them if 3 is not done.
- rd1 ran while other sessions' builds loaded the CPU and before the CS zones existed; repeat it if the D3D12 numbers matter.
- The one native-vulkan device loss in `recinline-rv1` (780 frames after world-ready, every list idle in the crash markers, no
  device fault information; CPUs saturated by builds) did not repeat in the 3 later runs.

## Runs

`recinline-warmvk`, `recinline-warmdx` (boot), `recinline-rv1` (device loss, kept), `rv2`, `rv3`, `rv4` (native-vulkan Tracy),
`rd1` (native-d3d12 Tracy), `sun1` (native-vulkan sun-glare). Kept: `1204-235046-recinline-native-vulkan-recinline-rv1` and
`1205-001920-recinline-native-vulkan-sun-glare-recinline-sun1`; the others and the captures are deleted.
