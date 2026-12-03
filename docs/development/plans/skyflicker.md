# skyflicker: the sky and distant clouds flicker while running (2026-12-03)

Lead notes for the dclf-open-defects.md entry "Atmosphere and distant clouds flicker while the player runs". Branch
`fix/sky-flicker` from org_integration 9452b9403.

## Cause

Native's presentation blend (decision 370) drew the camera between two main passes, but kept the newest snapshot's eye as
`CameraPosAdjust` and put the move into the view matrix as a translation. In camera-relative space the drawn eye therefore sat up
to one update's travel away from the origin: about 30 units at cap 30 while running, about 6 at the default rates. It is largest
on a snapshot's first render and shrinks to zero as the blend catches up.

Shaders take the eye to be at the origin: a view ray is a position, normalized. The places found are Physical Sky's AP shadow
(`ShadowAccum`, whose sky ray starts from a point at depth 0.5, a few dozen units out), the AP composite, Sky.hlsl's directions,
and the Lighting/Grass/Water view vectors. So the sky's shading followed the eye offset: the whole sky dipped on every fresh render
and climbed back over the repeats. The sky dome and cloud layers also kept the ticket's placement around the snapshot eye while the
camera moved inside them, so the clouds shifted by a few pixels every snapshot.

Evidence (interp-sky at cap 30 + lane 20, uncapped; `skystep.py`, the top 40% of the frame's mean luma change by render index):

| build | i0 (first render) | i1..i4 (repeats) |
|---|---|---|
| base, Motion Interpolation on (a7-c30) | **-8.02** | +2.7, +2.2, +2.5, +1.4 |
| base, off (a7-c30off) | +0.57 | 0.0 |
| shaders patched one by one (AP shadow, AP composite, Sky, Lighting, Grass, Water view rays; c-c30) | -6.69 | +2.5, +1.9, +1.9, +0.6 |
| experiment: `CameraPosAdjust` = drawn eye (d-eye) | +0.06 | ~0 |
| fix (e-sky-c30) | **+0.09** | -0.2, -0.1, +0.6, +0.2 |

The ground did not dip (bottom of the frame 124.3 -> 125.0 on a fresh render), so this was not exposure. The bisect also ruled
out auto exposure, local exposure, lens flare, bloom, Atmosphere and Fog, volumetric clouds and the upscaler: each still showed
the step with it turned off.

## Fix

The drawn camera's position is the frame's eye. `FrameCamera::WriteMain` writes `CameraPosAdjust` = the drawn position (the blend,
then a late look orbit), with the drawn view matrix unchanged. The previous eye is the last render's block, so motion vectors and
history compare render to render, as before. Render-side consumers already read `FrameCamera::Main().GetCameraPosAdjust()` per
render: DCLF's absolute rows (made relative in the vertex stage), shadow masks, LLF lights and clusters, particles, water,
Skylighting's probe grid, Physical Sky and Atmosphere and Fog. Guest and plain D3D11 do not own the frame camera and are unchanged.

Three values were made relative to the snapshot camera and now move with the frame eye:
- the sky root (`SkyNative.cpp`): each object keeps its place relative to the snapshot camera, around this render's eye and around
  the previous eye for motion vectors. So the dome and clouds follow the drawn camera, and their motion is the camera's turn alone.
- Grass Collision's bodies (`PresentedBlock`): shapes and box extents move by snapshot eye minus frame eye, and `NextPerFrame` takes
  the frame eye.
- Skylighting's occlusion map: placed at the frame eye, which its probe positions are relative to.

The shader patches were reverted. With the eye at the origin they are no-ops.

## Runs (stage skyfl-e unless noted)

| run | result |
|---|---|
| interp-sky cap30 on / off | i0 +0.09 / +0.54, sky steady |
| interp-sky defaults, base / fix | i0 -0.62, i1 +1.41 (n45) / i0 +0.27, i1 +0.09 |
| interp-walk defaults | cam d2 0.99 (base same day 1.18), still 0.0% |
| interp-walk cap30 + lane 20 | cam d2 1.18 (base same day 1.32), still 0.0%, grass-player 0.79 |
| interp-light cap30 + lane 20 | cam 1.17, plight 3.3, pgrass 0.94 (decision 374: lights 1.8-3.3, grass 0.9-1.8) |
| interp-walk defaults, interp off | cam d2 5.3, still 54% (as decision 375's off numbers) |
| native-quick, native-d3d12-quick, guest-quick, d3d11+quick | passed, shots look right |
| native-vulkan+camfix-turn+camfix+cap30 | passed, bursts 1.5-1.7, shots right (late look orbit now moves the eye) |
| native-river | passed, burst 1.98 |

Camera d2 on the same day is above decision 375's 0.375-0.44 in both the base and the fix (1.18 / 0.99 at defaults). It is a lab
condition of the day, not this change. The changed .cpp files compile on their own.

## Left

- The bursts show the tundra's orange grass with a flame-like red and yellow texture in every build (a7, before the fix). It is
  not this item and was not investigated.
- `decoupled-input-streaming.md` (line 249) recorded the old choice and its condition ("unless every camera-relative position is
  formed on the render side from the frame camera's eye"). The condition holds now apart from the three values above.

## Proposed decision line

**skyflicker: the drawn camera is the frame's eye (amends 370)** ([skyflicker.md](skyflicker.md)). Native's per-frame block takes the
drawn camera's position (presentation blend, then a late look orbit) as `CameraPosAdjust`, no longer the snapshot's eye with the
move in the view matrix. Shaders take the eye to be at camera-relative origin, so the sky's shading (Physical Sky's AP shadow among
others) dipped on each fresh render and recovered over the repeats. The sky root, Grass Collision's bodies and Skylighting's occlusion
map follow the frame eye. interp-sky cap 30 + lane 20: first-render sky step -8.0 -> +0.1 (off +0.5). interp-walk and interp-light
are as smooth as the base on the same day. The four quick modes, camfix-turn and native-river pass. Guest and D3D11 unchanged.
