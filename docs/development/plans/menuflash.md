# menuflash: the grey world after a freezing menu (2026-12-01/02)

Lead `menuflash`, branch `fix/d3d12-menu-flash`, base org_integration cc3a2fc3d. The item: `native-d3d12+menu-scenes` failed on
burst `exit-journal` frame 1, the player, rocks, plants and cart flat pale grey.

## What it is

- **Not D3D12-only, not a regression.** Native Vulkan draws the same grey after the journal in every `menu-scenes` run checked,
  back to 2026-11-28 (`1128-175304-dir-...`: about 20 frames; `1201-202935-dir3-...`: 12 frames). It passed only because the
  flicker check looks for a spike that comes back at once, and a state that holds for many frames is no spike. On D3D12 it holds
  2 frames, which the check calls a flicker. Guest and d3d11 are clean (`1201-201821-dir3-guest-...`).
- **The look.** Non-terrain objects (rocks, plants, actors, the cart, the chicken) go a flat pale blue-grey. A per-pixel fit of
  the grey frame against the settled one gives a lerp of 0.65-0.95 toward about (143, 148, 155). Faint normal detail and the
  sun's shadows on the ground stay. Terrain, distant object LOD and blood decals are normal.
- **The trigger.** A paused menu that does not freeze the world (the console or the inventory), opened and closed at any time
  before a freezing menu (the journal). The journal alone never shows it (`mfj`, `mfjlate` with the journal 600 frames later:
  clean). Console then journal shows it every time (`menu-console-journal`).
- **It follows game snapshots.** In every burst the grey frames are the renders of the first 2-6 game updates after the
  journal closes, repeats included; it ends at a snapshot boundary. That is why Vulkan (more repeats per update) shows more grey
  frames than D3D12.

## Ruled out (each A/B against the same config, still grey unless said)

- Texture streaming off (`CS_DCLF_TEX_STREAM=0`); DCLF's animated material rows bypassed (probe build); texture transforms
  (logged values: no zero scales, unchanged across the exit); FrameGlobals, the vanilla and hook material frames and the
  pipeline frame (logged per snapshot: only timers move); `CS_DCLF_SCENE_COPIES` 2 and 5; sim lane lockstep (still grey, longer).
- Features off one at a time: Skylighting, Physical Sky, Exponential Height Fog, SSGI, Dynamic Cubemaps, Atmosphere and Fog,
  Upscaling, Camera Latency Fix. Groups off: {IBL, Linear Lighting, Wetness, SSS, TruePBR, Extended Materials and Translucency,
  Skin, Hair Specular, LLF, Cloud Shadows, Screen-Space Shadows, Volumetric Shadows}; {Terrain Blending, Helper, Shadows,
  Variation, LOD Blending, Grass Lighting, Collision, Optimizations, Tree Wind, Horizon Fix}; {Effects11, Interior Sun,
  Procedural Aurora and Sun, Rain Refraction, Sky Sync, Volumetric Lighting, CS Editor, Developer Tools, Performance Overlay,
  Scene Manager, VRAM Budget, Unified Water, Water Effects}.
- **All features off but DCLF and Graphics API: no grey** (`1202-...-mfcj-alloff`). So a feature makes it, or two features each
  do (an OR survives every single and group test above). Not yet tested alone: Post Processing (the group with it never
  loaded), HDR Display, Screenshot.

## Where in the frame

Two D3D12 DCLF pass captures in one run (`mfcap2` config, `CS_DCLF_CAPTURE`, armed during the journal so the first world frame is
taken, and again 90 frames later; dumps in `C:\Modding\CS-AB\replay\mfcap2`): the main opaque pass has the same 89 pipelines and
~600 draws, identical views, textures (338 of 338 shared textures byte-equal), material rows (262 of 950,272 words differ),
pixel rows (0.1%) and frame constants (73 words: timers, the eye, skylighting's matrices). `Engine::kMAIN Copy`, taken at the
post stage's start, is already grey in the first capture. So the grey is added after DCLF's main opaque and before post: the
deferred+water, water, forward, sun or first-person stages.

## Changes

- `fix(test)`: bursts get `unsettled` (from frame 1 on, the share of tiles more than 20 luma off the burst's last frame) and
  `expect.flicker` gets `max_unsettled`. `menu-scenes` sets it to 0.1 on `exit-inventory` and `exit-journal` (the stats menu fades
  in from black in every mode, so `exit-stats` has none). Checked offline against old runs: old native-d3d12 and native-vulkan
  `menu-scenes` fail (46% of the frame off, 2 and 12 frames), guest passes (0.3-2%). New config `menu-console-journal`, the
  shortest repro. Unit test in `tests/test_flicker.py`.
- `fix(native)`: `Util::GetEyePosition` returns the frame camera's eye (`CameraPosAdjust`) on native's render owner. It read the
  engine's renderer shadow state, which is per thread and which nothing updates on native's render thread: there it held the
  load's eye for the whole session (logged: 32020, -16886 against the camera's 32379, -16659). Every render-ownership change
  flipped Skylighting's probe-grid cell, so `ValidMargin` reset slabs of probes (9, 6, 4 cells) at each menu open and close.
  The same stale eye fed Dynamic Cubemaps' previous eye, Light Limit Fix's light positions, Terrain Blending and Grass
  Collision. Not the grey (still grey with it), but a real defect it exposed.

## Left

- The grey itself. **Next:** test Post Processing, HDR Display and Screenshot alone, then pairs from the passing set (an OR of
  two causes fits every result); or extend the pass capture to the deferred+water stage of a grey frame and diff it.
- One D3D12 hang at `Journal Menu=show` on a probe build (run `1202-001724-menuflash-native-d3d12-mfcj-mfcj5`), filed under open
  hangs in `dclf-open-defects.md`.

## Runs

- Repro on cc3a2fc3d: `1201-225941-menuflash-native-d3d12-menu-scenes-mf-base` (fails as before).
- Trigger: `...-mfj` (journal alone, clean), `...-mfij`, `...-mfinj`, `...-mfcj*` (inventory or console first, grey).
- Feature A/Bs: `...-mfcj-no<Feature>`, `...-mfcj-g1off`, `-g2off`, `-g3aoff`, `-alloff`.
- Captures: `...-mfcapg`, `...-mfcapn`, `...-mfcap2`.
- Final checks (label `mf-final`, build e0d26441f): d3d11, guest, native-vulkan and native-d3d12 `quick` pass; `guest+menu-scenes` passes with the new `max_unsettled` limits.

## Proposed decision-log line

- menuflash: the grey world after a freezing menu is native's, old, and follows game snapshots; it needs a paused non-freezing
  menu first and comes from a feature between main opaque and post. Burst checks gain `max_unsettled` so held wrong states
  fail. Native's eye comes from the frame camera, never the engine's per-thread renderer state.
