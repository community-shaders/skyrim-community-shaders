# grasscol: grass bends ahead of a running player

Lead notes. Branch `fix/grass-collision`, base 77ec79fb5 (decision 407).

## Defect

On the graph (native Vulkan, the user's mode), grass several paces ahead of a running player bent while the player was still
behind it. d3d11 bends only the grass under and around the body.

## Cause

Grass Collision's texture is a clipmap: `PerFrame.PosOffset` and `ArrayOrigin` place each texel in the world relative to the eye of
the frame that wrote it. A grass draw must use the same frame's values. Otherwise it reads each cell where the eye was when those
values were made, and the bend moves forward by the distance the eye has moved since then.

On the graph path, `GrassCollision::EarlyPrepass` stages the update and publishes `lastPerFrame` to GrassShared, which DCLF's depth
commit copies into the grass draw row (`GrassTables.cpp`, `BindFrameTextures`). The publish was gated on
`GrassShared::DclfOwned()`. In native that flag is set by the game half (`FrameDriver::GameFrameStart` -> `DecideDrawFamilies` ->
grass `Owned`) and cleared by every render's `BeginFrame` (`ServeDrawFamilies` -> grass `Serve`). So on the render thread, at
EarlyPrepass, it was true only on the frames where the game half decided in between. Most frames published nothing, and DCLF's grass
drew with values 14-28 frames old during the run (437 frames in a row while standing).

Measured with a temporary per-frame trace (EarlyPrepass values against the draw row's values, run `nv1` below): the draw row's eye
lagged the frame eye by p90 241 units, max 1950, more than 50 units on 30% of frames. The player's sphere centres themselves were
right: the presented bodies sat on the live player (within a few units, the presentation blend), and the trace showed the shapes
relative to the frame eye that the update used.

## Fix

`GrassCollision::EarlyPrepass` publishes every frame. DCLF reads the published values only when it draws grass, so the gate was not
needed. The depth commit runs later on the same thread, so each draw row now carries its own frame's values.

## Evidence

Config `tools/cs-test/configs/grass-run.toml` (new): grass-fire's tundra place, a short still burst, then a run west-north-west at
speedmult 300 with two 8-frame bursts.

| Run | Result |
|---|---|
| 1204-020602 grasscol-nv1 (trace, first route) | draw row's per-frame values changed only every 14-28 frames |
| 1204-021605 grasscol-nv-base (gate kept) | run1 f004: a flattened patch of grass ahead and to the right of the player |
| 1204-021030 grasscol-nv-fix (trace) | draw row equals that frame's EarlyPrepass values on 881/881 frames; grass ahead stands |
| 1204-021330 grasscol-d3d11 | reference: grass ahead stands, as in the fix |
| 1204-021812 grasscol-guest, 1204-021949 grasscol-native-d3d12 (trace) | 920/920 and 2135/2135 rows match; grass ahead stands |
| 1204-022205 grasscol-final (clean build) | grass ahead stands |

## Left

- `GrassShared::DclfOwned` still flips on the render thread in native (set by the game half, cleared by the render's Serve).
  Its other readers are Grass Optimizations (off in native) and the stood-down update, which runs on the game half where the flag
  is fresh. It is a cross-thread flag that should belong to one side; not changed here.
