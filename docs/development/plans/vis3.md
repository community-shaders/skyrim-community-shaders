# vis3: native's dusk water and the storm haze

Lead vis3, branch `fix/vis3` from org_integration `7677d9500`. Build: /O2 (`build\Opt` through `tools\lab-build.cmd`). Stage `vis3`
(base AIO `CS AB nfg`, the DXVK and Streamline DLLs and every `features/*/SKSE` folder copied in), deleted at the end. The changed
.cpp compiles on its own (cl with the unity object's flags). Submodules untouched. No strings changed.

The items are vis2's items 3 and 4 ([vis2.md](vis2.md), [vis-defects.md](vis-defects.md)).

## Commits

| Commit | Component | What |
| --- | --- | --- |
| `b97a22678` | DCLF | The water port's game half takes Linear Lighting's switch without the render-side shader test (item 1) |

## 1. Native's milky white water at dusk (fixed)

Cause: the water colours of DCLF's scene path stayed in sRGB in native. The water port's `ReadHooks` (WaterPortCapture.cpp) set
`FrameInputs::linearLighting` from `IsLinearLightingActive() && State::customPixelShader`. `customPixelShader` is render state: the
D3D11 path sets it when a CS pixel shader is bound. The material pool's rows (`WaterSceneRows`, `KickMaterials`) are evaluated in
the game half with that frame. In guest the render thread had bound a CS shader, so the test happened to pass; in native nothing on
the D3D11 path runs, so it was false and `EvaluateMaterial` skipped Linear Lighting's working-space rewrite of ShallowColor,
DeepColor and ReflectionColor. Those colours, about 14 times too bright at dusk, are the refraction's diffuse colour (73% of the
river's colour at that angle): the milky white. `WaterNative`'s own batches already took `IsLinearLightingActive()` alone.

Fix (`b97a22678`): `linearLighting = IsLinearLightingActive()`. DCLF always draws water with CS's shader, so Linear Lighting's upload
hooks always apply to it.

How it was found (river-sunset, Improved Camera off in every mode). vis2's lead was the water blend, but a native shot with
`NativeWaterBlend` skipped (temporary `CS_VIS3_SKIP`) shows no water at all: the blend only composites kRAW_WATER. The white was in
kRAW_WATER itself (`CS_ORG_SHOT_TARGET=88`: near river 12 13 20 in native, 0.6 0.6 1.1 in guest). Then a temporary Water.hlsl wrote
terms into kRAW_WATER, four per run (one per quadrant of the near river), native against guest:

| Term | native | guest |
| --- | --- | --- |
| SSR fraction, SSR alpha | 59 62 | 59 62 |
| skylighting specular, reflection cube | 1.0, 22 18 17 | 0.82, 23 18 18 |
| PostWaterComposite, opacity | 1, 1 | 1, 1 |
| pre-fog colour | 3.6 3.4 4.7 | 1.3 0.9 0.9 |
| refraction diffuse colour x16 | 42 47 74 | 1.1 1.2 2.2 |
| ShallowColor (material row) | 14 14 9 | 1 1 0 |
| DeepColor (material row) | 2 5 6 | 0 0 0 |
| frame row WaterLighting | 0.365 | 0.37 |

The water lighting matched; the material rows did not: native's were sRGB times the lighting, guest's working-space.

Evidence after the fix, mean RGB of the river (x 0.65-1, y 0.35-1 of the `river` shot):

| | d3d11 | guest | native-vulkan | native-d3d12 |
| --- | --- | --- | --- | --- |
| before | 21.9 19.0 19.5 | 20.9 17.8 18.1 | 39.3 38.2 45.3 | |
| after | | 22.8 19.7 20.1 | 26.1 22.7 23.4 | 25.4 22.2 23.1 |

`river-east`: d3d11 8.9 9.5 11.1, guest 10.0 10.8 12.6, native 10.4 11.2 13.0 (before 12.9 14.0 16.9). Native still reads about 3
brighter in the near crop than D3D11; the shot looks like D3D11's (dark water, the sunset's reflections), within the spread
eye adaptation gives between runs. Not chased further.

## 2. The storm haze (narrowed, not fixed)

vis2's narrowing to Volumetric Lighting was a confound. The default packs set `VolumetricLighting.ExteriorEnabled` false (the
Physical Sky and Post Processing baseline presets, no weather preset turns it on), so no VL renders in storm-tamriel in any mode:
the guest log has no VL client registration at all. vis2's "Volumetric Lighting off" row was the feature not loaded, which hands
VL back to the engine: the engine's own VL then brightens every mode alike and hides the difference.

The difference is Exponential Height Fog's volumetric fog. The storm weather (0010A23C) preset raises `fogDensity` from 0.005 to
0.12. A sweep with a setting step 60 frames before the supercell shot (scratch configs; mean RGB, right half of the supercell shot,
which the overlay below does not cover):

| | d3d11 | guest |
| --- | --- | --- |
| all on | 146.8 145.1 137.8 | 147.3 143.3 129.4 |
| `ExponentialHeightFog.volumetricFogEnabled=0` | 141.9 139.3 129.4 | 146.4 142.2 127.9 |
| `ExponentialHeightFog.useSkyIBL=0` | 146.6 145.0 137.6 | 145.0 141.0 128.4 |

Haze top right (x 1250-1920, y 0-300): d3d11 193.3 193.2 191.9 against guest 192.5 191.4 187.7; with the volumetric fog off d3d11
186.3 185.6 183.5. So in D3D11 the volumetric fog adds a bluish +5 +6 +8 to the frame; in guest it adds about +1. With it off the
two modes match. Sky IBL is not it. Guest's volumetric fog runs (its log: the client, the first graph frame, "a run wrote the
volumes"), but its result barely reaches the frame under the storm's density. The density is read from the shared constants in
both builds (`VolumetricFogCommon::GetHeightFogDensity`), so it is not the setting itself.

Next: read the graph's fog volumes (`ExponentialHeightFog::IntegratedLightScattering`, and the far one, range 8000-60000) with a
readback at the supercell, against D3D11's t19/t22, to see whether the volume is empty or is not applied. Suspects: the far volume
(the first client said "far off"; the distant cliffs are beyond the near grid), and the frame texture binds of DCLF's draws (fog-vl
moved them to published ids). Native was not swept; vis-defects measured it as guest.

## Runs

Stage `vis3`, `CS_TEST_BACKGROUND=1`. Labels in brackets.

| Run | Result |
| --- | --- |
| river-sunset: native [base], d3d11/guest with Improved Camera off [noic] | native milky (item 1's table) |
| native river-sunset [skip1] blend skipped, [skip2] blended draw after water skipped | skip1: no water; skip2: as milky |
| native/guest river-sunset with `CS_ORG_SHOT_TARGET=88`/`89` [t88, t89], and debug Water.hlsl [ssr88, refl88, cube88, flagb88, quad88, comp88, fog88, pre88, litb88/litc88, mat88] | item 1's term table |
| river-sunset after the fix [fix1]: native-vulkan, guest; native-d3d12 [fin] | water matches |
| storm-tamriel / scratch variants N, A, B, d3d11 and guest [st, stN, stA, stB] | item 2's table (d3d11 [st] crashed once at the loading screen, CrashLogger first-chance faults; the rerun passed) |
| quick [fin]: d3d11, guest, native-vulkan passed; native-d3d12 failed lightness once (138.8 vs 159.2, overlay on, the guard in another spot), passed on [fin2] | |

Every shot of this round shows the performance overlay over the left half (the shared SettingsUser.json main reported; still on in
my last runs at 23:03). The measurements above use the right side or engine-target shots, which it does not cover.

## Decisions

1. Linear Lighting's water rewrite in the port follows `IsLinearLightingActive()` only, in every mode: DCLF's water always uses CS's
   shader. The render-side `customPixelShader` test stays in LinearLighting's own D3D11 upload hooks, where it is the render thread's.
2. Item 2 is left narrowed: the haze is Exponential Height Fog's volumetric fog under a dense weather preset, not Volumetric
   Lighting; the volume readback is the next step.

## Open items

- Item 2: guest's (and likely native's) volumetric fog adds almost nothing at storm density where D3D11's adds +5 +6 +8.
- `ReadHooks` also reads `PhysicalSky::IsRendering()` and `State::isMapMenuOpen` in the game half; not checked for the same kind of
  render-side read.

## Proposed decision-log line

vis3: native's milky dusk water was DCLF's water material rows left in sRGB: the port's game half read Linear Lighting's switch
through the render-side customPixelShader, which native never sets; it now takes IsLinearLightingActive() alone (as WaterNative
does), and native's river matches D3D11 and guest. The storm haze is not Volumetric Lighting (off in exteriors in the default packs):
it is Exponential Height Fog's volumetric fog, which adds a bluish haze at the storm preset's density in D3D11 and almost none in
guest; narrowed for later work.
