# Reflection face gaps

The water reflection cube's faces against D3D11, following `plans/native-tint.md` and decision 490. D3D11 is the reference.

## How it was measured

`tools/cs-test/configs/reflect-gaps.toml`: Whiterun's outskirts, 13:00, SkyrimClear, timescale 0. It shoots the frame, then
each of the six faces of the water reflection cube (shot targets `cube0`..`cube5`, which also log the face's mean colour),
three times: as set (`cube`), with `bReflectLODLand`, `bReflectLODObjects` and `bReflectLODTrees` off (`nolod`), and with
the LOD back on and `bReflectSky` off (`nosky`). `tools/cs-test/configs/reflect-post.toml` is `native-tint-e11` (Effects11,
NAT 3.1.1C) with the camera pitched up at the sky; it shoots each stage's final frame and kMAIN.

Face means are linear HDR, R/G/B, from the `[TEST] cube face` log lines. Stages: `reflect0` (the shot targets only),
`reflect` (the fixes).

## 1. Native ignored bReflectLOD*

**Cause.** `TESWaterReflections::Update` (AE 32160) adds LOD land, LOD objects and LOD trees to the cube camera only while
their setting is on (and the reflection lacks flag bit 12 and the worldspace has LOD). DCLF's reflection view drew every
LOD-technique slot and the tree LOD faces regardless.

**Fix.** The add-root hooks note which roots each update adds; native records them with each face. The reflection view leaves
the land techniques (LODLand, LODLandNoise) and object techniques (LODObjects, LODObjectHD) of a missing root out of its
slots, and its tree faces draw nothing without the tree root. The slots that are drawn are resolved by the revision's view
shapes, not per frame, so the left-out techniques are a per-view revision input (`SetViewTechniquesLeftOut`). A left-out
slot counts as ready, so it never holds coverage.

**Evidence** (`nolod`, faces 0 / 4 / 5):

| run | face 0 | face 4 | face 5 (down) |
| --- | --- | --- | --- |
| d3d11 (`b-d11`) | 1.89 / 2.60 / 4.05 | 1.82 / 2.62 / 4.67 | 0.08 / 0.11 / 0.18 |
| native-vulkan before (`b-nvk`) | 1.83 / 2.04 / 2.30 | 2.31 / 3.14 / 5.10 | 1.37 / 1.17 / 0.62 |
| native-vulkan after (`a3-nvk`) | 2.28 / 2.98 / 4.37 | 2.13 / 2.97 / 5.01 | 0.22 / 0.24 / 0.31 |

Before, `nolod` equalled `cube` (the LOD stayed); after, the land is gone and the faces hold the sky alone, as in D3D11. The
log shows `reflection faces draw LOD roots 0x0` at the settings change and `0x7` when they come back. The first attempt gated
only the per-frame slot list, which feeds readiness, and changed nothing (a2).

## 2. With bReflectSky=0, native never updated the cube

**Cause.** Without the sky the update renders its faces in mode 0x19 (no sky). Native records the faces and draws only plain
(mode 0) ones, and it never runs the engine's face render, so the cube kept its last plain faces. Native also skips the
update's two clear colour calls (`FUN_140e44bf0` sets the renderer's clear colour, `FUN_140e44c60` restores it).

**Fix.** Native records no-sky faces with their clear colour, made as the update makes it: the sky's lower colour
(`Sky::skyColor[kSkyLower]`, Sky +0xfc) times `BSShaderManager::State::invFrameBufferRange` (+0x9c), alpha 0. Each such face
is cleared to it and DCLF's reflection view draws its LOD. Guest is unchanged: its no-sky faces are the engine's.

**Evidence** (`nosky`):

| run | face 3 | face 4 (clear colour only) | face 5 (down) |
| --- | --- | --- | --- |
| d3d11 | 1.49 / 1.55 / 1.44 | 0.59 / 0.71 / 0.88 | 0.09 / 0.09 / 0.06 |
| native before | 2.85 / 2.80 / 2.55 (= `cube`) | 2.31 / 3.14 / 5.10 (= `cube`) | 1.37 / 1.17 / 0.63 |
| native, the renderer's clear colour (a2) | 2.41 / 2.16 / 1.50 | 0.52 / 0.63 / 0.80 | 1.20 / 0.96 / 0.46 |
| native after (`a3-nvk`) | 2.43 / 2.17 / 1.51 | 0.52 / 0.63 / 0.80 | 1.21 / 0.97 / 0.46 |

The cube now updates and its sky-free faces take the engine's clear colour (face 4, 0.52 / 0.63 / 0.80 against 0.59 / 0.71 /
0.88). a2 read the renderer's clear colour, which native never sets; its face 4 was grey (0.22 / 0.24 / 0.23).

**Left.** The LOD in D3D11's no-sky faces is much darker than in its sky faces (face 5: 0.09 against 0.96); native draws it
as in its sky faces. Mode 0x19 registers its passes through `FUN_1414b2b90` into the accumulator's group renderer (hints 6
and 7) instead of the normal batches; what darkens them there was not found. Silhouette faces (mode 0x1B,
`bAutoWaterSilhouetteReflections`, off by default) are still not drawn in native.

## 3. The faces' DirLight and DALC against the engine's

**What differs.** cp1 (time passing) showed PS PerGeometry DirLightDirection (3), DirLightColor (4) and DirectionalAmbient (5)
differing in most face draws. `cp2` (guest, capture parity with reflect-gaps, timescale 0) shows them all matching once time
stops. Only its first window, which holds the load and the step that forces SkyrimClear, differs (DirLightColor 1 against
2.3, DALC 0 against -0.015, DirLightDirection in the fifth digit).

**Why.** The engine draws its faces in `Main::RenderWaterEffects` (AE 36560, called from `Main::Draw` before the main pass),
and the sun and DALC change in the Sky update job (AE 36584, `Sky::Update`), which runs as a post-render job. The faces
therefore see the lighting from before that update and the main pass sees it after. DCLF's faces use the main pass's frame
lighting (its rows are the main rows; the view latches `FrameCapture::lighting`). The difference is one sky update: the sun's
motion over one frame, or one frame of an instant weather change.

**Not changed.** Matching it needs per-view frame lighting sampled at the face update (a lighting override in the view's
commit, `LatchFrameRows`), and capture parity cannot check it, since it compares the faces against the main rows. In native
it would also depend on where the capture runs the sky job. The difference is below what a reflection shows, so it is left
as an accepted difference.

**Also seen.** VS PerGeometry TextureProj (6) differs in about 40% of the face draws in the last float bit (65536 against
65535.996); not lighting.

## 4. Effects11's sky after post

**What differs.** The native-tint finding (final frame's sky R/B 0.723 against D3D11's 0.765, kMAIN matching) came from small
sky patches. With the camera pitched up (`reflect-post`, a 2.67 Mpx sky mask), the sky differs before post:

| run | kMAIN sky R/G/B | R/B | final sky R/G/B | R/B |
| --- | --- | --- | --- | --- |
| d3d11 (`p-d11`) | 65.1 / 83.5 / 126.6 | 0.514 | 96.4 / 139.5 / 197.0 | 0.489 |
| native-vulkan (`p-nvk`) | 88.7 / 116.5 / 172.5 | 0.514 | 130.3 / 171.1 / 213.2 | 0.611 |

The same in the noibl, nocs, noadapt and nobloom stages: kMAIN does not move with them. Native's kMAIN sky has D3D11's hue but
is brighter, by a roughly constant +24 / +33 / +46 (8-bit units) at every height of the gradient (ratio 1.47 at the top, 1.27
lower down). That is an added bluish term, not a scale, and not Sky.hlsl's grey `skyScale`. Post then compresses the brighter
sky, which leaves native's final sky less saturated than D3D11's. The post chain is not the cause. The reflection faces' sky
shows the same: native's sky-only faces (`nolod`) are 10-20% brighter than D3D11's.

**Left.** The sky family's Effects11 output is brighter than the engine's sky by an additive term. The next step is to
bisect the sky family's layers (sky dome, gradient, clouds, horizon fade, sun glare, stars) under Effects11 with kMAIN shots
in both modes.

**Found.** The added term was Effects11's volumetric rays built with `ENABLE_LL`; see [e11-sky.md](e11-sky.md).

## Runs

In `C:\Modding\CS-AB\runs`: `1210-122920-reflect0-d3d11-reflect-gaps-b-d11`, `1210-124634-reflect0-native-vulkan-reflect-gaps-b-nvk`,
`1210-125437-reflect-native-vulkan-reflect-gaps-a3-nvk`, `1210-125929-reflect-guest-dclf-capture-parity-reflect-gaps-cp2`, `1210-125728-reflect-d3d11-reflect-post-p-d11`,
`1210-130622-reflect-native-vulkan-reflect-post-p-nvk`. The stage is `reflect`.

## Decisions

- The LOD roots a face draws are the ones the engine's update added, observed at the add-root calls, not re-derived from the
  settings: the update's other conditions (flag bit 12, a worldspace without LOD) come along.
- The left-out techniques are a revision input, because the revision's view shapes choose the slots' pipelines; a per-frame
  mask does not reach them.
- The faces' one-update lighting lag (3) is accepted, not fixed.
