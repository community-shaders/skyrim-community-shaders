# particle-camera: native particle quads faced by the drawn camera

Lead `particlecam`, 2026-12-10, branch `fix/particle-camera` from 8b8e1d8dd0. Builds decision 491's design
(`plans/tree-clocks.md`, item 2).

## Cause

Natively, `ParticleRows` `SampleChunk` expanded each particle system's quads (`ParticleSnapshots::Expand`: `FrameOf`,
`OrderBackToFront`, `DistanceFade`, the aligned axes) in the frame values' sampling job, a game-half copy-group member run once
per ticket, with the kick's camera. The render half's camera (`FrameCamera::View()`) differs from it under late look, a pinned
camera and the presentation blend, and a repeated render of one ticket got no new expansion. Pinned with the game camera
turned about 90 degrees, a torch's and a fire pit's flames drew as edge-on slivers.

## Fix

-   **Contract.** `PaletteRowsContribution::expand` (render half, every upload, concurrent on disjoint blocks) and
    `PaletteRowsChunk::renderExpands`. Where the chunk allows it, a sampling write hands over an immutable copy
    (`PaletteRowsWrite::held`) instead of rows. `renderExpands` is `FrameCamera::Owned()` and the class has `expand`: guest and
    D3D11 keep the sampling job's expansion.
-   **Sampling job.** `ParticleSnapshots::Hold` exchanges the newest slot as `Expand` did, and makes one
    `shared_ptr<const Slot>` copy per new snapshot sequence (a frozen system hands out the same copy). The placement row is
    written as before, so bounds and culling are unchanged. `FinishDeferred` stages a `HeldBlock` (offset, rows, class,
    first-person flag, copy) and leaves the sampled rows. A write without a snapshot stages a null copy, which drops the held
    one, and its zero rows are staged even when the sampled rows match, since the drawn rows hold the last expansion.
-   **Upload job.** `ApplyOne` keeps the newest copy per block in `heldBlocks`. A block retired, reused by a skin, or overlapped
    by a recycled block is dropped. `ExpandHeld` runs after `BlendDrawn`, every render, with `Job::drawnCamera`
    (`FrameCamera::View()` at `Kick`). The first-person camera is the drawn rotation at the ticket's first-person eye from the
    frame globals. `ExpandSlot` is reused unchanged on the copy, with thread-local order and depth scratch.
-   **Skips.** A block whose copy and camera are those of its last expansion keeps its rows: a frozen system seen from a still
    camera costs nothing.
-   **Live rows.** Each block tracks the rows past which its drawn rows are zero. An expansion writes and marks only
    `[0, max(before, now))`, not the block's capacity bucket. Without this the first build zeroed and sent about 57,000 rows a
    frame for 1,200 particles.
-   **Fan-out.** Past 32 blocks a render's expansion runs on DCLF's pool (`SharedExecutor().ParallelFor`, grain 32).
-   Diagnostics: the frame values report adds "class blocks expanded per render" (blocks, rows, kept, by repeat renders, us).
    The particles report adds holds and copies.

Motion halves, DrawStill and the presentation blend are untouched (class blocks have no previous rows and never enter
`drawnMovingBlocks`). Menu scenes (`ExpandNow`) are unchanged.

## Evidence

Configs: `particle-camera` (Dragonsreach fire pit, lit torch, third person. Pinned with the game camera turned 1970 counts,
about 90 degrees, then a late look sweep), `particle-camera-d3d11`, `particle-load` (300 `FXfireWithEmbersHeavy` and 100
`BFXSmokeBurningVolHeavy`).

-   **Facing**, `pc-before3-nvk` against `pc-after2-nvk` and `pc-final-nvk`, `pc-d3d11` for reference. The pinned turned shot's
    torch flame box (1070,490)-(1170,620) has 25 hot pixels in 9 columns before, 146 in 23 after (`pc-after2-nvk`) and 335
    in 26 on the final build (`pc-final-nvk`). Still shots: before 403/24, after 453/32, d3d11 138/17 (d3d11 draws a smaller
    flame at rest; not this defect). Montage: `pc-after2-nvk/particle-camera-montage.png`.
-   **Late look sweep** burst: before, spike 138 and 1013 flickering tiles; after, spike 28 and 19 with 4 tiles
    (`pc-after2-nvk`, `pc-final-nvk`).
-   **native-d3d12** `pc-after-nd12`: passed, full torch flame while turned (651 hot px, 33 columns).
-   **Repeated renders** re-expand: "expanded by repeat renders" is 80,000-96,000 blocks per report interval under load.
-   **Guest** `pc-after-guest` against `pc-before-guest`: the old path (0 holds), same error kinds.
-   **Errors**: native-vulkan error and warning kinds are identical before and after (`pl4-before-nvk`, `pl4-after-nvk`,
    `pl5-after-nvk`, `pc-before3-nvk`, `pc-after2-nvk`).

## Cost

native-vulkan, `particle-load`, steady intervals (about 285 frames each):

| run | expansion per render | sampling job | sending | sent a frame |
| --- | --- | --- | --- | --- |
| `pl4-before-nvk` (sampling-job expansion, ~520 particles a ticket) | in sampling | 650-820 us | 490-560 us | ~1,190 KB |
| `pl4-after-nvk` (serial, ~500 blocks, ~1,400 particles a render) | 102-111 us | 430-510 us | 530-560 us | ~700 KB |
| `pl5-after-nvk` (fan-out, ~500 blocks, ~1,500 particles a render) | 65-75 us | 460-560 us | 510-565 us | ~800-835 KB |

Once the look turn stops, about 440 of 510 blocks are kept and expansion drops to 31-41 us. Before, sampling expanded only
the ~170 systems that changed per ticket. After, every render expands every changed or newly faced block, but the sampling job
no longer expands, so the CPU total is lower. A serial fit (45 intervals) gave 8 us + 67 ns a block + 48 ns a particle:
10,000 particles in 500 blocks is about 0.5 ms serial, above the design's 0.3 ms estimate, hence the fan-out. The copies cost
64 bytes a particle per changed system per ticket.

## Decisions taken without the user

-   Live-row tracking and the forced write of a dropped copy's rows, beyond the design: both needed for correctness or cost.
-   The fan-out on DCLF's pool at 32 blocks, as the sampling job's chunks do.
-   The first-person camera is the drawn rotation at the ticket's first-person eye; the design named the eye offset only.
-   The skip compares the camera field-wise and the copy by pointer; a recycled block or a class change resets it.

## Left

-   Pinned with the game camera turned, the whole frame's brightness changes in both builds (`pc-before3-nvk`,
    `pc-after2-nvk`): another game-camera dependency, not particles. Not chased.
-   No run with `snapshot.cadence=repeat:3`; repeat renders are shown by the counter only.
