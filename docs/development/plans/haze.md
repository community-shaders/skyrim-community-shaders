# haze: the storm haze in the graph modes

Lead haze, branch `fix/haze` from org_integration `712d160fe`. Build: /O2 (`build\Opt` through `tools\lab-build.cmd`). Stage `haze`
(base AIO `CS AB nfg`, the DXVK and Streamline DLLs and every `features/*/SKSE` folder copied in), deleted at the end. The changed
.cpp is its own object in the build (not in a unity file), so the build compiled it alone. Submodules untouched. No strings
changed.

The item is vis3's item 2 ([vis3.md](vis3.md); vis2's item 4 in [vis2.md](vis2.md)).

## Commits

| Commit | Component | What |
| --- | --- | --- |
| `77a5f8365` | ORG ports | Exponential Height Fog's settings block keeps `volumetricFogEnabled` while Atmosphere and Fog's shared volume replaces the fog's volumes |

## Cause

D3D11 was the right one. In the graph modes the fog's volumetric switch was cleared in the shaders' settings block for the whole
storm.

With the default packs, Atmosphere and Fog's shared volume (`ORGViewAtmosphere::SharedVolumeActive`, `ViewAtmosphere::IsPrepared`
on D3D11) replaces Exponential Height Fog's own volumes in every mode. Its scattering pass (`LightScattering.cs.hlsl`) computes the
fog's source in one of two ways, chosen by `SharedData::exponentialHeightFogSettings.volumetricFogEnabled`:

- on: `ComputeLightScattering`, the volumetric fog (sun, sky, local lights, shadows);
- off: `AnalyticalFogSource`, the plain height fog.

`ExponentialHeightFog::GetCommonBufferData` set that field to 0 in graph mode whenever `ORGExponentialHeightFog::NearSRV()` was
null. That guard is for the fog's own volumes: their readers must not sample them before a run wrote them. But while the shared
volume is active, the fog's volumes are off (`ORGExponentialHeightFog::VolumesOn` is false), so `NearSRV()` is always null and the
field was always 0. The shared volume then scattered the analytic fog in guest and native, and the volumetric fog in D3D11, where
the guard never applies.

This explains vis3's sweep exactly:

- guest with the switch on matched D3D11 with it off;
- turning it off in guest changed almost nothing (about -1).

The guest log of vis3's run shows the order: the fog's own client ran for a few frames ("far off" was only its first observation,
before any Prepass), then "the medium with the shared volume" and "the first shared volume run ... fog 1" from frame 818 on. The
far volume and DCLF's t19/t22 binds were not involved: no reader samples them while the shared volume runs, in any mode.

## Change

`77a5f8365`: the guard also requires that the shared volume is not active. With the shared volume active, the field follows the
setting, as on D3D11. Both checks read the adopted revision on the render thread, where `UpdateSharedData` builds the block.

## Evidence

storm-tamriel's supercell shot, mean RGB: the right half, and the haze at the top right (x 1250-1920, y 0-300). The haze is the
item's measurement.

| Run | right half | haze |
| --- | --- | --- |
| before (vis3 [stN]): d3d11 | 125.6 124.2 117.5 | 193.3 193.2 191.9 |
| before (vis3 [stN]): guest | 126.4 122.8 110.2 | 192.5 191.4 187.7 |
| after [fix]: d3d11 | 133.0 130.7 121.1 | 195.6 195.5 194.1 |
| after [fix]: guest | 133.9 131.1 120.3 | 196.5 196.0 193.6 |
| after [fix]: native-vulkan | 132.8 131.1 121.2 | 194.4 194.6 193.1 |
| after [fix]: native-d3d12 | 130.0 129.5 121.5 | 191.1 192.2 192.0 |
| after, `volumetricFogEnabled=0` 60 frames before the shot [voloff]: d3d11 | 128.8 125.3 113.4 | 188.8 188.4 186.3 |
| after, `volumetricFogEnabled=0` [voloff2]: guest | 128.4 124.1 109.9 | 190.5 189.5 185.9 |

- The blue gap in the haze was 4.2 (guest bluer by -4.2); it is now 0.5 in guest and 1.0 in native-vulkan.
- Turning the volumetric fog off now moves guest by -6.0 -6.5 -7.7, as it moves D3D11 by -6.8 -7.1 -7.8 (vis3: guest about -1).
- The whole frame is about 7 brighter in every mode than in vis3's runs: eye adaptation between sessions. The comparison is
  within each session.
- native-d3d12's haze reads about 3 lower in red than the others, with the same blue. Within the spread between runs (one run per
  mode); the colour cast matches.

## Runs

Stage `haze`, `CS_TEST_BACKGROUND=1`. Labels in brackets.

| Run | Result |
| --- | --- |
| d3d11, guest, native-vulkan, native-d3d12 +storm-tamriel [fix] | passed; the table |
| d3d11 +storm-tamriel with the switch-off step [voloff] | passed; the table |
| guest +storm-tamriel with the switch-off step [voloff] | passed, but the shot framed another view (the free camera was placed elsewhere); not used |
| guest +storm-tamriel with the switch-off step [voloff2] | passed; the table |
| quick [fin]: d3d11, guest, native-vulkan, native-d3d12 | all passed against their references |

## Decisions

1. D3D11 is the reference: its shared volume scatters the volumetric fog as the setting asks. The graph modes now do the same.
2. The guard that hides unwritten fog volumes stays, for the case it was meant for (the fog's own volumes on and not yet written).

## Open items

None for this item.

## Proposed decision-log line

haze: the storm haze was the graph modes' shared Atmosphere and Fog volume scattering the analytic height fog instead of the
volumetric fog: Exponential Height Fog cleared volumetricFogEnabled in the settings block whenever its own volumes were unreadable,
which is always while the shared volume replaces them. The guard now skips the shared-volume case, and guest and native match
D3D11's haze and its response to the switch.
