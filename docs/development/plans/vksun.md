# vksun: Vulkan sun region brighter than D3D11 and D3D12

Branch `fix/vulkan-sun-region`, from org_integration d2eeca665. Defect entry: "Vulkan sun region brighter than D3D11 and D3D12"
(now under "Fixed and confirmed in game") in [dclf-open-defects.md](../dclf-open-defects.md). Background: [sunglare.md](./sunglare.md),
[guestglare.md](./guestglare.md).

## Cause

BasicRHI's Vulkan backend kept a 3D texture's depth as 1. `VulkanResource::depthOrLayers` was set to 1 for a Texture3D at creation
(it served as the layer count), so every copy that takes the whole texture (zero extents: `CopyTextureRegion`, buffer-texture copies,
copy footprints) copied slice 0 only. D3D12 copies every slice.

Exponential Height Fog's graph path copies its froxel scattering volume into its history every run (`HistoryPass`,
`ORGExponentialHeightFog.cpp`), and the scattering blends about 96% history into each froxel. On Vulkan the history kept zeros in
slices 1 to 63, so the near and far volumes held only a few percent of their in-scatter. The post-water composite (Atmosphere and
Fog, with Physical Sky off the medium is the fog's volumes) then added almost no warm haze over the sky. The sky was bluer and
more saturated, and the sun's surroundings brighter, in native Vulkan and in guest (whose fog is the same graph port). It was
never the sun or glare draws.

## How it was found

Rings: mean luma at 15-40 / 40-80 / 80-150 / 150-250 px from the sun (guestglare's `rings.py`). Runs in `C:/Modding/CS-AB/runs`.

1. Baseline reproduced (1203-1201 to 1203-1203 `vs-base`): native Vulkan 180.1 / 159.1 / 142.0 / 115.6, native D3D12 173.5 /
   153.5 / 136.9 / 112.6, d3d11 173.4 / 153.4 / 136.6 / 112.4. The whole sky was bluer in Vulkan (top-left sky 58 / 82 / 119 against
   66 / 80 / 110), not just the sun region.
2. Sky dome debug bands in Sky.hlsl: the dome's own colour was the same; the difference came after it.
3. Exponential Height Fog off (`vs-nofog`, `vs-nofog2`): the rings match (182.9 / 162.5 / 145.7 / 120.4 against 182.4 / 161.8 /
   145.0 / 119.5).
4. A constant marker written by ISSAOComposite came out different, and a black marker gained a uniform brown veil in D3D12 only.
   Lens Flare, COD Bloom, DoF, Volumetric Lighting and every non-dome sky draw were ruled out one by one; ISSAOComposite's own fog
   is off here (PostWaterComposite).
5. The post-water composite's debug views (`CS_ORG_VIEW_ATMOSPHERE_DEBUG`): transmittance equal, medium luminance near zero in
   Vulkan (view 4), and the near and far fog volumes near zero (views 8 and 9, changed to show luminance); the analytic sources in
   the composite were equal (view 13).
6. A ladder in the fog's passes: a constant written by the integration, a constant scattering through the integration, and the
   material's extinction all came out equal in both backends (`vs-lad`); the normal scattering did not. With no temporal history
   (`CS_ORG_FOG_DEBUG=8`, `vs-lad8`) the normal scattering was equal too. The history copy was the cause.

## Change

- `extern/BasicRHI` (branch `fix/vulkan-3d-depth`, commit 01efb0a): `depthOrLayers` holds a Texture3D's depth, as the import path
  (`import_image`) already did; layer counts (barriers, subresource ranges, array view ranges) go through `VkTextureLayerCount`,
  which gives 1 for a 3D texture.
- Pin bump in CS.

Other 3D textures copied whole on Vulkan get every slice now too (Atmosphere and Fog's medium history with Physical Sky on).

## Runs after the fix (stage `vksun`)

| run | mode | sun | sun-fp |
| --- | --- | --- | --- |
| 1203-1326 `vs-fix1` | native Vulkan | 173.6 / 153.6 / 137.0 / 112.7 | 170.9 / 150.9 / 133.6 / 109.3 |
| 1203-1327 `vs-fix1` | guest | 173.8 / 153.8 / 137.4 / 113.2 | 173.3 / 153.3 / 136.6 / 112.4 |
| 1203-1203 `vs-base` | native D3D12 | 173.5 / 153.5 / 136.9 / 112.6 | 170.6 / 150.4 / 132.9 / 108.6 |
| 1203-1202 `vs-base` | d3d11 | 173.4 / 153.4 / 136.6 / 112.4 | 170.4 / 150.2 / 133.0 / 108.8 |

Native Vulkan equals native D3D12 within 0.7 on every shot (sky colour too: top-left 65.7 / 79.8 / 110.2 against 65.9 / 79.9 /
110.4); guest equals d3d11 within 0.6 on "sun" and "away" (guest's first-person and eave framing follow d3d11's, native's follow
each other).

Elsewhere (1203-1328 to 1203-1337, `vs-val`): `sky-native` in native Vulkan against native D3D12, image means within 1.5 per
channel on river-noon, river-sky-noon, sky-night and dragonsreach (sky rows within 1.8). `quick` passed in all four modes; native
Vulkan, native D3D12 and guest show the same frame (means within 0.5). d3d11's `quick` shot is still fading in from the load at
11 fps (mean 0 and 18 on two runs); its sun-glare shots are normal, and d3d11 does not use BasicRHI's Vulkan backend.

## What is left

- `native-vulkan+sun-glare` with `"Post Processing Mode" = "Vanilla"` never left the loading screen twice (1203-1231 `vs-van`,
  1203-1235 `vs-van2`, held frame, kill dumps in the run folders). Not chased; outside this item.
- Sunglare's eave note (native dimmer than d3d11 where the eave hides part of the sun) is native framing, as above.

## Proposed decision-log line

vksun (2026-12-03): BasicRHI's Vulkan backend keeps a 3D texture's depth (depthOrLayers was 1 for a Texture3D, so whole-texture
copies took slice 0); Exponential Height Fog's froxel history then fills on Vulkan and native Vulkan and guest draw the same fog
in-scatter, sky colour and sun region as D3D12 and D3D11.
