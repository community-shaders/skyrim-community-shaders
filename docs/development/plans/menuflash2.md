# menuflash2: the grey world after a freezing menu (2026-12-02)

Lead `menuflash2`, branch `fix/menu-grey`, base org_integration f24b83701. It continues `menuflash` (`plans/menuflash.md`).

## Cause

- **The grey is kMAIN's clear colour, not something added.** With the main clear forced to magenta (probe), the grey objects
  went magenta. The faint shading on them is the deferred composite's specular. Terrain (drawn by another pass with the
  default features), water and blood decals were normal.
- **DCLF's colour epoch drew nothing.** A probe logged the Z-prepass's and the colour epoch's shapes per frame. In every
  grey frame, and in no other, the colour shape's depth range was [0, 1] while the Z-prepass's was [0, 0.999998]. The
  colour epoch tests EQUAL against the Z-prepass depth, so no opaque colour was written.
- **Why [0, 1].** `WorldPass::CaptureBlock` took the depth shift block only for `World` snapshots. The frame that captures
  a freezing menu's background draws the world from a `MenuOverWorld` snapshot. With no block, `WorldPass::DepthRange` gave
  [0, 1], and that frame's colour capture posted it as a DCLF revision input. After the menu the inputs went back to
  0.999998, but the world frames drew on the old colour shape until a revision adopted the new one (2 frames on D3D12,
  up to 20 on Vulkan). That is why the grey followed snapshots and ended at a snapshot boundary.
- **The trigger.** Any freezing menu. The journal alone looked clean only because that burst waited 19 frames for the
  readback ring (`1201-235712-...-mfjlate`: "19 frames waited"), past the grey frames.

## Corrections to menuflash's notes

- "All features off but DCLF and Graphics API: no grey" was a black capture: with Screenshot off every shot and burst frame
  is black (`1202-011210-...-alloff`, mean 0.0). With only DCLF, Graphics API and Screenshot on, everything opaque greys,
  terrain too (`1202-024232-mf2-...-scr`). No feature is involved.
- The main opaque pass's output is normal in both captures (`pascal-fetch-bench replay --check` on `mfcap2`). Its equal
  inputs did not prove the output was drawn: the capture replays the pass with its own shape.

## Changes

- `fix(native)`: a freezing menu's snapshots take the depth shift block (`WorldPass.cpp`). The capture frame draws the
  world with the world's range, so DCLF's shapes do not change.
- `fix(dclf)`: DCLF warns (first eight frames) when the colour epoch's depth range is not the Z-prepass's for the same frame.
- `fix(test)`: `menu-console-journal` has no `max_unsettled` on `exit-console` (the console's fading lines and the walking
  guard move 15-30% of the frame there).

## Ruled out on the way

- Holding feature observations (`Observed<T>`) in frozen frames: the fog and cloud registrations no longer flipped, still grey.
- The SAO composite's fog (`tfog`), world membranes (`CS_DCLF_WORLD_MEMBRANES=0`), the ImageSpace block's world inputs and
  range: no change.

## Runs (C:/Modding/CS-AB/runs)

- Before: `1202-023057-mf2-native-vulkan-menu-console-journal-base` (grey, 7 frames over 5%).
- Probes: `*-mf2-*-hold`, `-onA2`, `-onB2`, `-scr`, `-scrpp`, `-probe1..4`, `-nofog`, `-nomem`, `-magenta`.
- After: `*-fix1` (native-vulkan), `*-fix1d` (native-d3d12): exit-journal frame 1 is 1% off the settled frame (was 43-50%).
  `*-fix2` passes `menu-console-journal`. `native-vulkan` and `native-d3d12` `menu-scenes` pass (`*-mf2-ms`), as does guest's.
  `quick` passes in d3d11, guest, native-vulkan and native-d3d12 (`*-mf2-q`; shots looked at, the d3d11 one is dark from eye
  adaptation at start, as before).

## Proposed decision-log line

- menuflash2: native's grey world after a freezing menu was DCLF's colour epoch drawing nothing: the menu's background
  capture frame had no depth shift block, so it posted [0, 1] to the colour shape while the Z-prepass kept 0.999998, and the
  EQUAL test failed until a revision adopted. A freezing menu's snapshots take the block; DCLF warns when the two ranges differ.
