# densecloud: Physical Sky's dense clouds brighter on the graph (2026-12-03)

Entry: "Physical Sky's dense clouds are 8-16 brighter on the graph (guest and native alike)." Base: org_integration
9b398e11a, branch `fix/physsky-dense-clouds`.

## Cause

The graph's cloud programs added the aerial perspective (the air between the camera and the cloud) themselves, and Atmosphere
and Fog's post-water composite added it again. The cloud shaders skip their own air when `ViewAtmosphere::Enabled()` is true,
because the composite then puts the air in front of the clouds. On D3D11 that test reads the view medium (t125-t127) and is true
whenever the composite runs. The graph's cloud programs do not bind the view medium, so `ViewAtmosphere.hlsli` compiles them
with `VIEW_ATMOSPHERE_ABSENT` and `Enabled()` is always false. Four places then blended the air into the cloud a second time:
the NDF main view (`Volumetrics.cs.hlsl`), the voxel view (`CloudVoxelView.hlsli`), the middle and cirrus view
(`UpperCloud.hlsli`) and the lightning channel (`LightningView.hlsli`).

The air term is `lum * ap.a + ap.rgb * opacity`, so it grows with the cloud's opacity. Open sky and thin clouds hardly change;
the dark cores of dense clouds are lifted toward the haze colour, which looked like missing self-shadow.

## How it was found

The shadow volume does not light the clouds: the self-shadow is a local light march (`CloudLighting.hlsli`), plus the voxel
lighting cache for voxel clouds. Runs `densecloud-diag` (a temporary config: lighting toggles after the voxel shot) and shader
edits with box means on `clouds-assets`, d3d11 against guest:

| Test | d3d11 | guest |
| --- | --- | --- |
| baseline voxel | 156.9 | 170.3 |
| sun extinction 0 (no self-shadow) | 244.8 | 244.3 |
| MS off, ambient off, sun extinction 0 (direct light only) | 217.5 | 218.1 |
| shape noise off | 159.4 | 170.9 |
| no voxel cache term | 232.9 | 232.1 |
| cache rebuilt every frame (C++) | | 170.7 |
| cache = constant 8 | 215.8 | 216.5 |
| cache = constant 24 | 177.6 | 185.9 |
| cache = 24, MS and ambient off | 147.6 | 164.8 |
| voxel radiance forced to 0 | 148.7 | 147.8 |

The cache build, its slices, its sun direction and its read all matched (constant, ramp and direction-error tests). With the
same constant cache, MS and ambient off, D3D11 drew the cloud at its black level (148) and guest 17 brighter, evenly: an
additive term in the voxel radiance. Lightning removed: no change. The per-step air (`!ViewAtmosphere::Enabled()`) was the
last term left, and the black test (radiance 0, so no per-step air) matched.

## Fix

`CloudAirFromViewAtmosphere()` (Volumetrics.cs.hlsl): on the graph, `SharedData::PostWaterComposite != 0`, which State sets
from `ViewAtmosphere::CompositeEnabled()` (the adopted ORG composite on the graph); on D3D11, `ViewAtmosphere::Enabled()` as
before. The four sites use it. D3D11 is unchanged.

## Result

`clouds-assets`, label `fix-a` (same session as the baseline runs `dc-c`: d3d11 157.2, guest 170.0):

| Box | d3d11 | guest | native Vulkan | native D3D12 |
| --- | --- | --- | --- | --- |
| voxel cloud (`voxel`) | 156.1 | 156.8 | 157.2 | 157.1 |
| local deck (`local`) | 169.2 | 169.0 | 168.9 | 168.9 |
| open sky | 105.8 | 104.8 | 104.9 | 105.8 |

Before the fix (`dc-c`, same session): voxel 157.2 / 170.0, deck 169.0 / 176.2 (d3d11 / guest). The voxel-noise shot matches
the same way (156.1 / 155.8 / 156.0).

`clouds-sky` (`fix-a`, `fix-b`): every cloud and sky cell of the 8x6 grid within about 1.5 of D3D11 in guest, native Vulkan
and native D3D12 (medians -0.6 to -1.2, as before the fix); cells that differ more hold the guard, arrows or blood.

`clouds-layers` (`fix-b`, `fix-c`; top sky, rows 1-2 and columns 3-7 of 8x6): layers 169.4 / 169.9 / 172.3 / 173.0, the middle
layer's share -1.2 / -1.3 / -1.2 / -2.7 (d3d11, guest, native Vulkan, native D3D12). Native Vulkan without the upper-view
change read 173.7 (`fix-d`), so the change moves it toward D3D11; the rest of native's +3 is its framing (psclouds).

Runs that failed outside the item, dumps kept: `1203-205644-densecloud-native-d3d12-clouds-sky-fix-a` (hang: the native render
thread in `NativeState::PaceQueuedPresent` / `tl_timelineHostWait` for 15.3 s, like the open "Native D3D12: a GPU stall as the
journal opened" entry, without the journal) and `1203-210321-densecloud-native-d3d12-clouds-layers-fix-b` (device removed,
0x887A0006). Both configs passed on the retry with the same build.

## Left

- The cloud cubemap (`CLOUD_REFLECTION`) and other graph passes built with `VIEW_ATMOSPHERE_ABSENT` keep their own tests
  (`ReflectionEnabled()` is always false there). Not measured here; `clouds-water` matched in pswx.
- The diagnostic configs (lighting toggles after the voxel shot) were temporary and are not committed.

## Proposed decision-log line

densecloud (2026-12-03): Physical Sky's dense clouds were brighter on the graph because the graph's cloud programs, which do
not bind the view medium, always added the aerial perspective themselves while Atmosphere and Fog's composite added it again.
They now leave it to the composite whenever PostWaterComposite is on (CloudAirFromViewAtmosphere), as D3D11 does; voxel cloud
and local deck match D3D11 within 1 in guest and native.
