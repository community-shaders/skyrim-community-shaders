# armpose: the after-load arm pose

Lead `armpose`, 2026-12-03, branch `fix/after-load-arm-pose` from `org_integration` 298400542. Entry in `dclf-open-defects.md`:
"The player's arm and sheathed sword jump to another pose for one frame after a load, when two games load at once" (from texpop
and loadframes, `plans/loadframes.md` section 1a).

## Result

Not a CS defect. Moved to "Accepted differences" in `dclf-open-defects.md`. No code change.

## Cause

- **What moves.** The war axe on the player's hip (`WarAxe:0` under `Weapon (00013790)`), not the arm. A difference image of the
  defect frame against its neighbours lights up only the axe head behind the forearm and the end of its handle. The scabbard
  (`Scb` under `WeaponAxe`) and the body's palette blocks run smoothly.
- **Where it comes from.** For one game update the axe's world transform is about 3.4 units off: (+1.4, -2.3, -2.2) from its path.
  The offset is the same in every run. The player's record (source `Player3D`, main clock) holds that value, and so does the live
  node at the sampling job. So the engine puts it there, and FrameValues draws what it sampled.
- **When.** Every few seconds: native sampling job 224 (226 in one run) after the load in every native run, pairs and alone;
  guest jobs 60 and 305.
- **D3D11 draws it too.** `d3d11` with a 600-frame grid burst: spike 22.9 at the axe's tiles (1040-1120, 720-1000), the same
  spike map as native's defect frame. With ImprovedCameraSE off: 20.1. With CBPC and Faster HDT-SMP off: 40.4. With XP32 off the
  save does not load. So it is the content (an animation or the skeleton's weapon node), not CS.
- **Why only with two games at once.** The pairing changes the render rate, not the pose:
  - Under two loading games the render rate falls to the update rate (one render a snapshot), so the twitch shows in one or two
    frames. That is the hold the flicker score counts.
  - Alone, two or three renders a snapshot blend the twitch over about five frames. The spike is 4.3 (`nv-alone`, axe jump at job
    226).
  - The 150-frame load burst often ends before job 224: `p5-a`'s covered snapshots 111-206, while its axe jumped at job 224 all
    the same.

## Ruled out on the way

- **FrameValues' staging, journal and backings.** A temporary CPU mirror of every leased backing applied each send's upload
  ranges, then compared the mirror with the drawn rows (and the late copies' overrides) after the send. Not one row differed, in
  12 runs and about 50,000 sends.
- **Applied tickets.** Per ticket, the axe's applied value is exactly the sampled one. Its previous value is what the last upload
  drew (mode 1, main clock).
- **The blend.** With motion interpolation on, the blend spreads the one bad sample over two renders. With it off, the bad
  snapshot draws as it was sampled. Both match the record.

## Runs

- Stage `armpose` (298400542 plus temporary logging, not committed). Overlapping pairs of `native-vulkan+loadframes`:
  - `p1`: b spiked 18.5, snapshot 235.
  - `p2noi` (`cs.motion_interp=false`): none in the burst window.
  - `p3`: b spiked 19.1, snapshot 234.
  - `p4`: b spiked 28.8, snapshot 235.
  - `p5`: b spiked 15.3, snapshot 234; a's burst ended at snapshot 206, and its log shows the same jump at job 224.
- Long bursts, with steps replaced: `tai`, `tcai`, `burst load:600:grid`, exit.
  - `d3d11` runs: `d11-600g`, `d11-noic`, `d11-nophys`, `d11-noxp32` (never loaded).
  - `native-vulkan` alone: `nv-alone`.
  - `guest`, with `load:400`: `g-long` failed because its PNG burst took more than 60 s to save. Its log still shows the jumps.
- Runs and the stage deleted.

## Proposed decision-log line

armpose: the after-load "arm pose" is the war axe on the player's hip twitching for one game update. The engine places it there:
the record and the live node agree. D3D11 draws it too (600-frame grid bursts, spike 20-40 at the axe), so it moved to accepted
differences. Two games loading at once only lower the render rate to the update rate, so the twitch scores. A CPU mirror of every
frame-value backing matched the drawn rows after every send (12 runs).
