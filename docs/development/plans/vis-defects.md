# vis-defects: the graph modes' image against D3D11

Lead vis-defects, branch `fix/vis-defects` from org_integration `d9c28021f`. Build: /O2 (`Dev-Fast` preset in `build\Opt`,
`-DSC_DEVFAST_OPTS=OFF -DAFTERMATH=OFF -DTRACY_SUPPORT=OFF`), also `-DSC_UNITY_BUILD=OFF` (`build\NoUnity`). Stage `vis-defects`
(base AIO `CS AB nfg`, the DXVK and Streamline DLLs and every `features/*/SKSE` folder copied in) and `vd-dbg` for diagnostic
builds; both deleted at the end. Both builds are clean. No strings changed, so no i18n regeneration. Submodules untouched.

The items are cleanup-open's open defects ([cleanup-open.md](cleanup-open.md)), in its order.

## Commits

| Commit | Component | What |
| --- | --- | --- |
| `fb6dedf26` | ORG (render graph engine) | Effects11 reads the chain's scene targets (item 1) |
| `46726cf5f` | cs-test | `effects11-probe` and the `fx-probe` preset: what the FX chain reads (item 1) |
| `57f20489c` | cs-test | `place` logs the player's footing; `river-footing` (item 4) |
| `420251d81` | cs-test | `place` logs the controller's contact (item 4) |

## Items

### 1. Effects11 near-black in both graph modes (fixed)

Cause: the FX chain read and wrote the wrong targets. While CS's steps draw the world post chain (`ImageSpace::SceneInMain`), the
engine's tonemap call still names its own targets: kMAIN_COPY into kIMAGESPACE_TEMP_COPY in guest (logged at the call site), and
native's route names its own too. CS's steps keep the scene in kMAIN, and the chain's later steps (TAA, the LDR slots, the
upsample) read the final target the chain's own tonemap step writes (`engine(kFinal)` in `ChainSteps.inl`). So the FX chain read a
stale kMAIN_COPY (black, or old alias contents: cleanup-open's native "streaks") and its output went to a target nothing read; the
shot showed whatever the final target held. `ChainTonemapTargets` already names kMAIN and the chain's final target, but only inside
the HDR effect's render (`inHdr`), and the tonemap call site is outside it, so it never applied.

Fix (`fb6dedf26`): `ImageSpace::ChainSceneTargets` (the same targets, without the `inHdr` condition), and `RunTonemapAnchor` hands
those to the FX runtime whenever CS's steps draw the chain. Post Processing keeps the targets it had (it reads kMAIN itself when
`SceneInMain`, and does not use the output). The adaptation publish (56c2f62b7) and the colour correction were ruled out on the way
(a build without colour correction was as dark).

Evidence: the `effects11-probe` config with the `fx-probe` preset (input on the left, preset image on the right, a magenta band at
the bottom that shows the pass drew). Before: guest and native left half 1-6, no band, the same black frame in every run. After
(p8), mean RGB of the left half (the chain's input) and right half:

| Shot | D3D11 | guest | native-vulkan |
| --- | --- | --- | --- |
| start, input | 63 60 49 | 62 59 48 | 62 59 48 |
| start, image | 61 54 40 | 62 55 41 | 62 54 41 |
| adaptation off, image | 210 205 189 | 210 205 190 | 210 205 189 |

The full `effects11` config after the fix: guest passes with all 9 shots, mean lightness start 48, no-adaptation 171, fx-back 45
(D3D11 from pp-fx: 45, 170, 44); native-vulkan passes with all 9, start 49, no-adaptation 170, fx-back 44. Same build [fin2]: D3D11 start 46, no-adaptation 175, fx-back 45; native-d3d12 49, 174, 45 (9 shots each).

### 2. Native water milky at dusk (noted)

Not fixed. The water's frame inputs are the same in native and guest at sunset (a temporary log in `CaptureFrame`, removed): camera
planes 15 / 353840, fog near 8190 far 300000 power 0.622, the fog colours, sun colour and water lighting within the frames' drift, SSR
on at 1.3, raw water on. So native's port reads the same fog and planes as guest's live reads; the snapshot planes and the game-half
fog are not the cause. Native's camera is lower and nearer the water than D3D11's in every river shot (item 4: the player sinks
through the dock to the river bed, camera z -42 against 25), so the river-sunset comparison is confounded: native looks at the water
from just above it, at a grazing angle, where the reflection fog and the Fresnel term are strongest. The native crop still shows the
wheel's mirror image (SSR works there) under a white haze.

The user's hint (texture scale) was checked for native and guest: the material constants (NormalsScroll, NormalsScale from
`uvScaleA` +0x120, amplitude +0x130, flowmap scale +0x154) match CommonLib's `BSWaterShaderMaterial` layout and the port's parity
observer. Riverwood's river is Unified Water tiles (flags 0x40C4: no flowmap, no vertex colours), so its normals' UVs are the
world position over NormalsScale (`Water.hlsl`, the non-flowmap branch), with `QPosAdjust` the frame's eye and World made relative to
the same eye: the same absolute position as the engine's. Guest's sunset crop does show larger, lower-frequency ripples than
D3D11's fine noise (scratch `water-crop.png` in the notes' runs), which supports a scale difference, but its cause is not in those
constants. Next: fix item 4 (or place the camera with `tfc` and a fixed eye) so the shots compare, then a RenderDoc capture of the
water draw in guest and D3D11 to read TEXCOORD1/2 and NormalsScale (see item 3).

### 3. Guest water without SSR or haze (noted)

Not fixed. cleanup-open's two leads were read again: guest's water mask variant (`WaterDraw.cpp` `MaskVariant` ->
`WorldPass::NormalsTarget`, which in guest falls back to `EngineNormalsTarget`, the live frame counter) and the SSR ray march's
variant (`EngineNormalsParity`, the same function) both take the parity from the live `gFrameCounter`, at different moments of the
render thread's frame (the water batch, then the post chain). If the counter moves between them, the ray march reads the swap
target the water did not write. Not proven. The guest RenderDoc capture (`renderdoc.capture` on river-flicker's scene) did not
complete: under RenderDoc the guest shader cache is cold (577 of 3301 shaders in 600 s, then a second try with a 40-minute compile
limit), and the run held a lab slot that an exclusive timing run of rw-b5c was waiting for, so it was stopped. The ripple scale
difference in item 2 may be the same defect: low-frequency normals perturb the SSR lookup far more than D3D11's fine ones, which
reads as "no mirror". Next: a RenderDoc capture with a warmed cache (one long run first), then compare the water draw's normals UVs
and kSSR_RAW's alpha at the water with D3D11's.

### 4. Native player lands elsewhere after setpos (narrowed to the Havok contact, not fixed)

Cause found down to the Havok contact, not fixed. In native the player does not stand on Riverwood's dock (reference 000C052A, base
000C051E, a fixed body at z -114); it sinks through it at a steady 0.16 Havok units per second (about 11 game units/s) until the
river bed (z -220). D3D11 and guest stand on it at z -153. `river-footing` logs the footing every 30 frames:

| | D3D11 | native-vulkan |
| --- | --- | --- |
| player z after 0.5 s / 4 s | -153 / -153 | -171 / -211 |
| controller state, support state | on ground, supported (2) | on ground, unsupported (0) |
| surface normal | 0.35 0.55 0.75 | 0 0 0 |
| proxy contact (Havok units) | 275.37 -647.48 -1.63, normal 0.35 0.55 0.75, distance 0.046 | 275.48 -647.54 -1.63, normal 0.54 0.84 0.00, distance 0.11 |
| walkable z (controller +0x300) | 0.682 | 0.682 |
| out velocity z | 0 | -0.16 |

Same body, same Havok world, same walkable slope and contact point. The contact's normal z is 0.75 in D3D11, above the walkable
0.682, so `bhkCharProxyController::ProcessConstraintsCallback` (AE 0x140ed0b40) keeps it as support. In native the player is already
below the dock's top edge by the first sample, the contact is with the edge's side (normal z 0), and that callback treats it as a step
(it sets kTryStep, a hardware write watch put every kTryStep write at +0xED11E7 in that function), so there is no support and the
controller descends. It holds for: the lane in lockstep (`cs.sim_lane=lockstep`), Camera Latency Fix off, setpos 900 frames after the
load, no pitch, and drops from 3, 60 and 180 units (`setpos z -150, -140, 100`): every native landing on that dock ends unsupported.
It is older than the lane (the 11-27 native rain reference was taken with the player under water).

What is not found: why the first contact in native is already past the edge. Next step: log the footing on every frame for the first
10 frames after a `setpos z -150` (the proxy's contact and position before and after the Havok step), and compare the controller's
step input (`stepInfo.deltaTime` was 0.016-0.017 in native, 0.036 in D3D11 at the sample) and the integration order on the native
main thread.

### 5. Storm tint (confirmed, not fixed)

Confirmed on a quieter run of the same build (runs `vd5`; native's run had builds of another lead on the CPU, D3D11's and guest's
did not), not fixed. Mean RGB of the supercell shot: D3D11 123 120 111, guest 123 119 105, native 123 118 102; the plume shot matches
(121 123 114 in all three). The difference is in the haze over the distant cliffs (top left, D3D11 187 186 184, guest 183 181 175,
native 181 179 173); the open sky matches (194 193 191 against 195 194 191). So the storm's distant fog is warmer in both graph
modes. Native's camera also sits 8 units lower than D3D11's there (item 4's footing, a slope this time). Next: a sweep with the fog
features off one at a time (Exponential Height Fog, View Atmosphere, Volumetric Lighting, Skylighting, Cloud Shadows) in guest and
D3D11, to name the feature whose haze differs.

## Runs

Stage `vis-defects` unless noted, `CS_TEST_BACKGROUND=1`, shared lab. Labels in brackets.

| Run | Result |
| --- | --- |
| effects11-probe, before the fix: guest [p1-p7], native-vulkan [p4, p5], d3d11 [p1, p2, p4] | guest and native black (input 1-6, no magenta band); d3d11 input 63 |
| effects11-probe after the fix [p8]: guest, native-vulkan | match d3d11 within 1-2 (table in item 1) |
| effects11 [fin]: guest, native-vulkan; [fin2]: d3d11, native-d3d12 | passed with 9 shots; lightness matches d3d11 (item 1) |
| quick [fin]: d3d11, guest, native-vulkan, native-d3d12 | all passed against their references |
| storm-tamriel [vd5]: d3d11, guest, native-vulkan | passed; graph modes warmer in the supercell haze (item 5) |
| river-footing [p2-p5, f6-f9, nolat, lockstep]: native-vulkan, d3d11; river-drops [d1], river-watch [w1, z1] on `vd-dbg` | item 4's table |
| river-sunset [wf] on `vd-dbg`: native-vulkan, guest | water inputs equal (item 2) |
| guest+river-rdoc [rd1, rd2] | RenderDoc capture: cold cache, stopped (item 3) |

The `vd-nfg` stage (CS AB nfg's 11-26 DLL) was tried first for the footing probe while the build waited; its DLL has no `place`
command, so nothing came of it.

## Decisions

1. Effects11's FX chain takes the world chain's own tonemap targets (kMAIN and the chain's final target) whenever CS's steps draw the
   chain, in both graph modes, not the engine's named targets; Post Processing's tonemap targets are left as they were.
2. Items 2-5 are noted with evidence rather than fixed: item 4 needs a per-frame Havok trace, and items 2 and 3 cannot be compared
   until item 4 puts native's camera where D3D11's is and a RenderDoc capture with a warm cache exists.
3. The RenderDoc capture was stopped rather than left holding a lab slot that an exclusive timing run waited for.
4. The probes stay as cs-test configs (`effects11-probe`, `river-footing`) and the `place` step keeps the footing fields; the
   hardware write watch and the water and tonemap logs were temporary and are not committed.

## Open items

- Native water haze at dusk (item 2), guest water without SSR mirror or haze and with larger ripples (item 3).
- Native's player sinks through Riverwood's dock (item 4): the first contact is already past the edge; per-frame trace next.
- Storm haze warmer in both graph modes (item 5): a fog-feature sweep next.
- `Snapshot::Current()` read off the render thread during adoption from `Effects11::GradeSkyColors` (Effects11.cpp:781), logged as an
  error in a native effects11 run; not looked at.
- A RenderDoc capture needs its own warm shader cache (one long run first): under RenderDoc the guest shaders compile cold.

## Proposed decision-log line

vis-defects: Effects11's graph FX chain reads kMAIN and writes the world chain's final target whenever CS's steps draw the post chain
(ImageSpace::ChainSceneTargets), as the chain's own tonemap step does, since the engine's tonemap call names targets those steps
neither fill nor read; this fixes the near-black Effects11 image in guest and native. Native's player sinking through Riverwood's
dock (unsupported on a slanted edge contact that D3D11 supports), the dusk water haze, guest's water ripple scale and SSR, and the
warmer storm haze are noted with evidence for later work.
