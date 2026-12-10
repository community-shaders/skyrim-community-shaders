# tree-clocks: tree clocks across growth, particle camera, family rebuild failures

Lead `treeclock`, 2026-12-10, branch `fix/tree-clocks` from 7691967426. Three open defects from `dclf-open-defects.md`
("Graph-mode port gaps").

## 1. Tree clocks restart when their buffers grow

### Cause

`treeClocks` (`TreeWindScene.cpp`) is TreeWindCS's read-write state, one `TreeClock` per tree slot, carried from frame to
frame in place. It grows with the tree rows (`Require`'s unit group), and a grown version is Fresh: its contents are undefined.
On the first frame that adopts it, every tree's clock fails its generation check and restarts from its static row (the
node's timer, previous timer and amplitude when it was listed), so every tree's wind phase jumps at once.

The two wind buffers (`treeWindRows`, t124) grow in the same group, zero-filled. The draws of render N read the buffer render
N-1 wrote, so on the adoption frame they read a zero version no pass has written. Every tree's generation check in
`DCLFTreeWindEntry` then fails, and the frame draws each tree with its record's listing-time TreeParams and WindTimers: a
one-frame snap.

### Fix

The same carry as decision 488's fades, without new contents modes in ORGModuleServices:

-   `CarryClocks` (depth commit, once per render): `TreeWindScene` holds the clocks version TreeWindCS last stepped
    (`clocksStepped`). While the adopted clocks are another version, that one is held as `clocksCarry` for the render and its SRV
    goes in the frame row's `carryIndex` (formerly padding). TreeWindCS then takes each slot's clock from it, bounds-checked,
    before its generation check, and writes it into the new version.
-   `WindReadCarry`: per parity, the wind version TreeWindCS last wrote (`windWritten`). While the adopted read version is not
    that one, `SelectWind` answers t124 with the written version's index.
-   Held versions are let go through `Draws::LetGo` (moved out of `FadeCommit.cpp` into `Versioned.h`), which binds the lease to
    the submitted point so the backing is not reused under a frame in flight.

As with fades, the read redirect has no graph declaration of the old version. The old clocks and wind were written by the
previous render's TreeWindPass on the same compute queue, and the draws already read last render's wind undeclared.

### Evidence

Compile-checked (Opt build); no in-game growth of real tree clocks could be shown in the lab:

-   The lab's load order lists almost no trees in DCLF's tree table. On the cellfly route (120 cells, 190 s) the table held at
    most one tree slot and shrank 1024 -> 1; at Riverwood (`tcs-after`, `CS_DCLF_STATS`) the tree animation list reports
    "1764 owned trees off it" while TreeWindCS clocked 0 trees over 14,400 frames. Those owned BSTreeNodes have no geometry
    listed as TreeAnim with a tree fade node (`ListTree`), so they get the nodeless entry. See "Left".
-   A temporary GPU tracker (TreeWindCS counted reseeded and stepped clocks, read back per frame, and logged every clock
    capacity change) confirmed only capacity changes with 0-1 trees, so the carry path never ran with live clocks.
-   Two runs with that tracker built in lost the device at the loading screen's held frame (invalid write, last checkpoint
    "command list end": the signature of the open "Native Vulkan device loss at the first world frame" entry), one before and
    one after the fix. No other lab run that day lost the device. The final build without the tracker loaded cleanly twice
    (`tcr2`, `tcf-final`, the latter with `CS_DCLF_TABLE_START=small`, Riverwood and a 100 s flight). The tracker was not kept.

## 2. Native: particle quads face, sort and fade by the game's camera

Not fixed this round (director's call after the finding below). The defect entry's suggestion does not fit the pipeline.

Built after decision 491 on `fix/particle-camera`: see `plans/particle-camera.md`.

### Finding

The particle palette rows are expanded in the frame values' sampling job: `ParticleRows` `SampleChunk` calls
`ParticleSnapshots::Expand` with the kick's camera. That job is a copy-group member of the game half, run once per ticket. The
kick's camera is consumed there, not at the upload. By the time the render half has `FrameCamera::View()` (the upload job's
`job.place`, set in `FrameValues::Kick`), the quads are already faced, ordered and faded. A repeated render of one ticket
(late look, the presentation blend) also needs its own facing, and no sample runs for it. So overwriting the ticket's main
camera on the render half changes nothing.

### Design (built: `plans/particle-camera.md`)

Move particle expansion from the sampling job to the upload job, per render:

-   **Sampling job** (game half): `SampleChunk` no longer expands. For each particle write it takes the record's newest slot
    (the triple-buffer exchange stays the producer's) and copies it into an immutable `shared_ptr<const ParticleFrame>`: the
    `Slot` fields the expansion reads (particles, world, worldBound, modelCentre, fadeDistances, rotations/aligned/aspect flags)
    plus the block's offset, quad count and first-person flag. It still writes the placement row (`PlacementOf` needs no camera),
    so rows, bounds and culling are unchanged. The copies go on the job's staged output, keyed by block offset; a newer ticket's
    copy replaces an older one.
-   **Upload job** (render half): keeps the latest copy per live particle block (dropped when the block's owner goes,
    by the existing block-owner generation). Every render, it expands each live block with the drawn camera (`job.place` for
    the main camera, the first-person eye offset from the frame globals as `Kick` does now) into the drawn palettes, and marks
    the ranges. The camera-dependent parts are exactly `FrameOf`, `OrderBackToFront`, `DistanceFade` and the aligned axes, so
    `ExpandSlot` is reused unchanged on the copy. The per-record `order`/`depth` scratch becomes per-upload-thread scratch.
-   **Motion halves and DrawStill:** unaffected. A class's palette block has no previous rows (`FinishDeferred`: "A class's block
    has no previous rows"), the rows are written with `kNoClock`, and DrawStill only replays `drawnMovingBlocks`, which class
    blocks never enter. The presentation blend does not touch class blocks either.
-   **Cost per render:** every live particle block is re-expanded and re-sent every render, not only when its snapshot changed.
    A particle is 5 rows (80 bytes): 10,000 live particles is 0.8 MB of staging and about 0.3 ms of expansion per render, on
    the upload job (parallelisable by block). Today a frozen system (`kFrozenRuns`) is skipped by the memcmp in
    `FinishDeferred`; that saving is lost unless the camera did not change since the block was last sent (a cheap check: same
    `job.place` and same copy). The copies cost one particle array per changed system per ticket (68 bytes a particle).
-   **Guest and D3D11:** guest has no render-owned camera (`FrameCamera::Owned()` false): the upload keeps the sampled
    expansion, or expands with the kick's camera, as now.
-   **Menu scenes** (`MenuScenesNative.cpp`, `ExpandNow`) are unchanged.

Open question for the director: whether the per-render cost is acceptable, or whether expansion should go to the GPU instead
(a compute pass per particle block reading the copies, writing the palette rows from the frame camera). The GPU route also
removes the CPU cost and sorts per view, but needs a GPU sort per system (systems hold up to 0x3FFF quads).

## 3. Engine-draw family rebuild failure

### Cause

`Family::RebuildAll` (decision 490) posts a rebuild of every key after a shader cache clear. The rebuild was queued like a
first build: a build that returns nothing or throws sets the program slot's error, and the program service's next `Collect`
reports it through CS's fatal handler, which ends the session. A shader edit that breaks one family permutation would end
the game at the reload, while the previous program was still drawing.

### Fix

`QueueRebuild` wraps the rebuild's build: on a null program or an exception it records why in a `RebuildFailure` and
returns that object in place of a program, so the slot has no error and the service does not end the session. `TakeRebuild`
recognises the failure, logs it once per key (`Util::ReasonLog`, error level, with the compiler's reason), drops the rebuild
and leaves the entry drawing its previous program. A key's first build (`Queue`) is unchanged: its failure stays fatal.

### Evidence

`tcr2` (native-vulkan, fx-natenb, with a temporary build that made every rebuild throw): Effects11 off then on cleared the
shader cache, the sky (31) and shadow mask (17) families posted rebuilds, all 48 failed, each was logged and dropped, and the
session went on to the "on" shot and a clean exit (before the fix this ends the game at the next `Collect`). The final code
logs only each family's first failure; the forced failure was removed before the commit.

## Decisions taken without the user

-   Tree clocks and wind carry in DCLF (as 488), not in a new ORGModuleServices contents mode.
-   The carry takes the old clock for every slot while it is present, not only on a generation mismatch: a growth's contents are
    undefined, so a mismatch test on them could pass by chance.
-   Item 2 is a design, not a patch (director, 2026-12-10).
-   A failed rebuild keeps its key on the old program until the next shader cache clear rebuilds it again; it is not retried.

## Left

-   **Near trees are not in the tree table in the lab's load order** (`tcs-after`: 1764 BSTreeNodes owned by DCLF and taken
    off the tree manager's list, 0 clocked). Either those trees' geometry is not TreeAnim (then the engine would not sway them
    either, and nothing is wrong), or `ListTree` misses their tree fade node and they draw the nodeless entry (timer 0: no
    sway). Not chased. **Next:** compare tree sway at Riverwood native-vulkan against d3d11 (a burst), and if they differ log
    why `ListTree` takes the nodeless branch.
-   The tree clock carry has not run with live clocks in game (above). It mirrors decision 488's checked carry.
-   Item 2's design waits on the director.

