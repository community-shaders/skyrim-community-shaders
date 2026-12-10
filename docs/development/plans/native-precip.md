# Native rain and snow (lead precip, 2026-12-10)

Branch `fix/native-precip` (base af05490046), stage `precip`. Follows `interior-rain.md` section 2 and decision 502: native drew
no rain or snow because the precipitation family takes its draws only at the engine's `DrawTriShape`, and native's RenderWorld no
longer runs the engine's grouped alphas.

Status: **done**. Native Vulkan and native D3D12 draw the rain and snow; the occlusion map still keeps them off covered ground.

## 1. Design

A frame ticket part plus the family's own client, not DCLF scene objects:

- The precipitation is one or two BSTriShapes (`Precipitation::currentPrecip`/`lastPrecip`, 2000 quads, under the "Weather"
  node) drawn with the ENVCUBE techniques. DCLF's bindless Particle build excludes ENVCUBE (`Particle.hlsl` errors on it), so a
  scene object would need a second shader path; the precipitation family already has its ORG build, its client
  (`cs.precipitation`) and its pass at the EngineDraws anchor.
- The data is small and per frame: two geometries, the cube emitter's values (occlusion projection, camera and composite offsets,
  frame velocity, rotation, cube size, density, ten instance offsets) and three globals. A ticket part
  (`TicketPart::Precipitation`) is the frame-values way to carry it: the game half reads the engine once per update, the render half
  reads only the ticket, the snapshot's `PrecipitationOcclusion` block, CS state and the renderer's targets. The ticket retires
  through the engine lane, so holding the geometry (`NiPointer`) keeps its buffers alive while the draw reads them.
- It follows the deleted effect-particle native path (`EffectParticles.cpp`, 01ac022f98): same client, same submit point.

`PrecipitationNative.cpp`:

- **Game half** (`Capture`, native only): the sky's `lastPrecip` then `currentPrecip`, each when attached and shown, with a
  `BSParticleShaderProperty` whose emitter is snow (3) or rain (4). It takes the layers as `GetRenderPasses` makes them
  (ceil(density), at most the ten instance offsets), the depth mode from the property's `kZBufferTest`/`kZBufferWrite`, and the
  source texture's view. It also takes SetupTechnique's ScaleAdjust (screen width and height, particle scale) and ColorScale (VParams).
- **Render half** (`NativePrecipitation`, called after `Forward::NativeBlendedDraw` in both of PostResolve's orders, where the
  engine's grouped alphas draw): per layer, SetupGeometry's ENVCUBE rows. These are the drawn camera's unjittered view-projection,
  the occlusion projection from the drawn eye (`PrecipitationOcclusion::DrawnProjection`), fVars0-2, the rain's Velocity, and PS
  b2 (ColorScale, the 512 map size, 1/kMAIN). The state is blend mode 2 (or Rain Refraction's alpha blend), the property's depth
  mode, no cull, and stencil 0x27/0xFF under water. Targets are kMAIN and the TAA mask; textures are t0 source, t2 occlusion map
  and t3 underwater mask.
- **Raindrops (the cause of invisible rain after the port).** With Rain Refraction on, the rain's pixel shader samples its
  raindrop texture at t80 and discards where its alpha is 0. `ResolveRunHeaders` reads t80 from the D3D11 binding, which
  `RainRefraction::ModifyParticle` sets only at the engine's rain setup. Native makes no such setup, so t80 was null, every pixel
  discarded, and the draws ran with no visible result. `ResolveRaindrops` imports `RainRefraction::GetRaindropSRV()` directly.
  `RainRefraction::RefractiveRainBlendStateFor` gives the native draw the same blend state.

## 2. Evidence

Observe run (guest, *pr-obs-guest*, about 21,500 rain draws, since deleted): the native row computation against the engine's
latched rows differed by 0 in the view-projection, occlusion, fVars0-2, Velocity and TextureSize. The only difference was VS b0
for rain, which the engine leaves at zero because the rain shader does not read ScaleAdjust. Guest snow (*pr-snow-saobs*) latches
b0 = (0.9145, 1.6257, 1, 1), the computed value exactly.

Bisecting the invisible native rain (all runs since deleted): with occlusion bypassed it was still invisible; with the depth test
off and 20x colour it was still invisible; a solid-colour pixel shader drew streaks; and banded debug outputs placed after the
refraction branch drew nothing. That last result put the discard in the refraction branch.

`interior-rain` outside burst, moving px/frame (max channel difference > 32), with max-difference images of the outside burst:

| run | outside | interior | exterior |
| --- | --- | --- | --- |
| d3d11 *ir-fix-d11* | 1208 | 157 | 3356 |
| native Vulkan before (*ir-fix-nvk*) | 22 | | |
| native D3D12 before (*ir-fix-nd12*) | 222 | | |
| native Vulkan *pr-fix-nvk* | 1113 | 10 | 1759 |
| native D3D12 *pr-fix-nd12* | 3727 (median 1447, a lightning flash) | 23 | 2662 |

Guest after the change (*pr-fix-guest*): outside 1555, interior 479, exterior 3142, against 1284 / 26 / 10197 before (*ir-fix-guest*,
same scene; the interior and exterior bursts vary with lightning and the cell load). The guest path is unchanged: the capture
returns nothing outside native, and native is the only caller of the render half.

The max-difference images show streaks of the same density and length as d3d11 in both backends. No rain falls in Dragonsreach.

Snow (`snow.toml`, SkyrimStormSnow, technique 4, 9 layers, cube 1000), outside burst, mean / 75th percentile:

| run | mean | p75 |
| --- | --- | --- |
| d3d11 *pr-snow-d11* | 41040 | 42681 |
| guest *pr-snow-guest* | 33209 | 45112 |
| native Vulkan *pr-snow-nvk* | 23823 | 38406 |
| native D3D12 *pr-snow-nd12* | 21813 | 29359 |

The native means are lower because some frame pairs repeat the game update (4,000-12,000 moving px on those frames, about 40,000 on
the rest). Guest dips the same way and d3d11 does not, so this comes from the lab's frame pacing, not the snow. The flake sizes and
trails match d3d11 in the max-difference images.

Occlusion (`snow.toml`'s `covered` burst: the player 650 units under the ground, so terrain covers the whole cube): d3d11 4463,
guest 1699, native Vulkan 2049, native D3D12 1967. The frames show no snow in any mode; the counts are distant LOD shimmer.

`native-vulkan+rain`'s references were re-accepted from *pr-rain-acc* (2026-12-10): the refractive streaks show, and lighter under
the mill's roof. Its framing differs from the 2026-12-01 references (the tree left of the camera is gone and the player fades at
the bottom), from changes before this branch.

## 3. Known approximations

- `EffectRadius` in the draw's permutation block is the geometry's world bound radius. The engine's value at the guest draw was
  larger (9563 against 625). The ENVCUBE pixel shader does not read it.
- A render frame that repeats a game update draws the same flake positions again, as every other ticket part does.
