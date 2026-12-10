# cell-flicker: objects flickering on cell load after moving around

Lead `cellfly`, 2026-12-10, branch `fix/cell-flicker` from e153754121. Users reported objects flickering on cell load after
moving around Tamriel for a while.

## Harness

- `fly` test command (`src/Testing/Commands.cpp`): `<signal>:<speed>:<height>:x,y;...` or
  `<signal>:<speed>:<height>:random:<seed>:<legs>`. The player is carried along straight legs at `speed` units a second and
  `height` over the ground or water. Random points are drawn by splitmix64 inside Skyrim's border (cells -35..40 by -15..25),
  each leg 12 to 40 cells. A leg that the border holds back for two seconds is given up. The command logs where it is every 5 s,
  and each point reached with the number of cells entered.
- `tools/cs-test/configs/cellfly.toml` uses the native-tour scene pins (god mode, AI off, 13:00, clear weather, first person,
  `tcl`). It flies seed 1: 6 legs at 2500 u/s and 1500 over the ground, about 200 cells in 5 minutes, with four 60-frame bursts.
  `cellfly-d3d11.toml` flies the same route without the tracker.
- `dclf:fade-track=1|0|report` is DCLF's fade track (`Readback/Visibility.cpp`, `FadeTrack`). It rides on VisibilityEventsCS:
  - Per root, a word: the fade the builds draw, read through the latch exactly as BuildDraws reads it; its source (state, seed
    or row); and the InView, Serviced and Drawn verdict bits. The word is appended when it changes by 1/64 or more, or when its
    bits change.
  - A per-frame mark carrying the time step and the shorter fade time.
  - The decoder flags these as flicker:
    - state lost: a root drawn from its state drops back to its seed or row;
    - fade jump: the fade moves further than twice a full fade's step over the frames elapsed (never less than a quarter), to a
      value strictly between 0 and 1;
    - fade turned back: out and back by a tenth or more within four frames;
    - object dropped or shown for at most three frames. A fade under 1/64 counts as hidden. Drops out of the frustum, and
      flashes that end out of it, are counted apart as camera edge.
  - Totals are logged every 1800 batches.

## Cause: fade states lost when the per-root buffers grow

The root capacity grows (4096, 8192, 16384) as cells accumulate. On a growth, `fadeStates` is a Fresh version (undefined) and
both `fadeStatesOut` versions are zero-filled. On the frame the new set is adopted, the builds read
`FadeStatesRead(serial)`: a new zero version that FadeStateCS has not written. Every root's generation check fails, so all of
them fall back to their seed: the node's fade sampled when the root was listed. A faded-in scene blinks for one frame to its
listing fades (often 0 to 0.2), then comes back.

- a2 (the flight before the fix), frame 988: 7,738 roots lost their state at the 8192→16384 growth.
- The 100 fade jumps and 13 turns logged alongside were that blink, for example 1.000 → 0.069 → 1.000.

This is the open defect "Fade states and tree clocks restart when their buffers grow". It grows with distance travelled, which
matches the report.

## Fix (c1648c2e62)

A DCLF-side carry, chosen over the defect entry's suggestion (a carry-forward contents mode in ORGModuleServices). The data
already exists one frame back: the published output FadeStateCS wrote last frame, whose old version is still alive. Nothing
needs copying.

- `FadeScene` holds, per parity, the published version FadeStateCS last wrote (`fadeStatesWritten`), until it writes that
  parity again.
- While the adopted `fadeStates` is a version FadeStateCS has not stepped roots in, `CarryStates` puts the last-written version's
  SRV into `FadeFrame::carryIndex` (formerly `reserved1`). On a generation mismatch, FadeStateCS takes the root's row from it
  (bounds-checked, generation-matched) and writes it into the new step states.
- `FadeStatesReadCarry`: while the adopted read version is not the one written for that parity, `SelectRootStates` (latch,
  shadow epochs) and `SelectStatesBinding` (draws, t120) answer with the previous version's index. Declarations still name the
  versioned buffer. `FrameBindingSelect` gained `adopted` for this.
- A version let go is bound to `Retirement::SubmittedPoint()` first, so its backing is not reused under a frame in flight.

## Evidence

The runs with the fix did not drop any root to its seed at a growth:
- b1: the 8192→16384 growth happened during tracking with 0 lost and 0 jumps.
- b2, b3 and c1: 0 state lost.

All runs fly seed 1 (cellfly.toml). The tracker read every harvested batch: 0 unread regions, and 0 lost to overflow except
1 list in c1. "Steps without a batch" are game steps with no render.

| run | mode | flight | tracker over the flight |
| --- | --- | --- | --- |
| a2 (before the fix) | native-vulkan | 155 cells in 222 s, then held at the border (fixed since) | first 1800 batches: 7,738 lost, 100 jumps, 13 turns, 28 dropped, 50 flashed |
| b3 | native-vulkan, 600 high | 201 cells in 298 s | 11,370 batches: 0 lost, 0 turns, 0 dropped, 0 flashed, 2 jumps (actors, below) |
| c1 | native-vulkan, 1500 high | 200 cells in 298 s | 8,278 batches: 0 lost, 0 turns, 0 dropped, 0 flashed, 119 jumps (below) |
| d-native-d3d12 | native-d3d12 | 201 cells in 298 s | 14,474 batches: 0 lost, 0 turns, 0 dropped, 0 flashed, 4 jumps (actors) |
| e-guest | guest | 202 cells in 273 s | 16,845 batches: 0 lost, 0 jumps, 0 turns, 0 flashed, 1 dropped (actor) |
| c-d3d11 | d3d11 | 202 cells in 279 s | (no DCLF) |

- c1's 119 jumps all fell on one frame (2248), during a 187 ms stall. Every root that was fading stepped forward by the same
  0.28 (for example 0.241 to 0.521): a fade going the same way, only further over a long frame, as the engine's does. The track
  now skips steps that continue the last step's direction from the same source (d4e4087b11); d-native-d3d12 and e-guest ran
  with that rule.
- The remaining finds are all new listings of actor skeletons (`skeleton.nif`, `skeleton_female.nif`, `skeletonbeast.nif`):
  - the jumps are drawn from a seed of 0 for 1 to 3 frames after listing, then from the state at about 0.95, so the actor
    shows up to 3 frames late;
  - the guest drop is a relisted actor that was fade-hidden for 3 frames at listing.
  Both come from the one-frame-ahead lag in the accepted entry "A root seen again is drawn for one frame with its old fade".
- Bursts by eye: c1 against c-d3d11 at fly1 (Fort Dunstad) and fly2 (Raldbthar) show the same buildings, trees and clutter,
  with nothing missing or popping between saved frames. A burst saves only frames that changed, so fade-in speed could not be
  compared frame by frame. The burst flicker counter flags the whole screen in every mode, d3d11 included, while the camera
  moves at this speed.

## Stability

- Engine crash in two of seven graph-mode flights (b1 native-vulkan, c-native-d3d12). Both crashed about 52 s in, at the same
  place (cells (15, 11) to (18, 10)). The access violation is in
  `bhkConvexVerticesShape`, under `bhkMultiSphereShape::CreateClone`, called from the cell animations job (AE 39067). That job
  ran on CS's simulation lane (`Simulation/PhysicsHooks.cpp:140` `TimedJob`, `LaneTail.cpp:289`). There is no DCLF frame on the
  stack. The other graph-mode flights over the same route and the d3d11 flight passed. Not chased here: it is the lane's
  physics jobs, not fades. It may be the accepted "fast flight crashes under Havok" entry, but this one has a CS frame on the
  stack.
- No hang. Process memory was about 21 GB private in every graph-mode flight, VRAM was over budget, and other leads' games
  shared the GPU.

## Decisions taken without the user

- Fixed in DCLF (Fades), not by a new ORGModuleServices contents mode. That mode would copy the predecessor at the time of
  growth, which is several frames stale by adoption.
- During the adoption frame, the read redirect has no graph declaration of the old version. It relies on the builds being
  ordered after this frame's FadeStatePass (declared UAV on both outputs), which follows last frame's FadeStatePass on the same
  queue.
- Object drops and flashes drawn at a fade under 1/64 are not counted, since they do not show.

## Left

- Tree clocks (`treeClocks`, TreeWindScene) still restart on growth. That is a wind-phase reset, not an object flicker, and it
  was not chased here.
- The actor-listing finds (b3 2, d3d12 4, guest 1), all actor skeletons: drawn from a seed of 0 for 1 to 3 frames after listing,
  then from state at 0.97. The
  actor appears up to 3 frames late, with no out-and-back. This is the one-frame-ahead lag of the accepted entry "A root seen
  again is drawn for one frame with its old fade".
- The cell-animations-job crash on the simulation lane (Stability above). **Next:** fly cellfly with the Havok split or the
  lane off, to see whether running the engine's cell animations job on the lane is what races cell attach.
