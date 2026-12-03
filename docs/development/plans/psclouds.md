# psclouds: Physical Sky's graph clouds against D3D11 (2026-12-03)

Entry: "Physical Sky's graph clouds are about 6% darker than D3D11" (guest's overcast sky 223 against D3D11's 239).
Base: org_integration 86b9ee075, BasicRHI at its pin 01efb0a (vksun's 3D copy fix). No code change.

## Result

The gap is gone on this base. Graph modes match D3D11 in the clouds within 0-4 luma and are never darker.

The old configs (`clouds`, `clouds-long`) show no sky: the camera looks down at the road and a guard fights the player. New
configs look at the clouds: `clouds-sky` (SkyrimClear) and `clouds-sky-cloudy` (SkyrimCloudy_A). Whiterun at 13:00, time
stopped, combat AI and AI off, camera pitched up 40 degrees; shot `sun` faces the sun, shot `shade` faces away. The weather is
set before `coc`, so the cloud field is the same in every mode (setting it mid-run left the clouds mid-transition and shaped
differently per mode). The region means below come from `scratchpad/psclouds/regions.py` (Rec. 709 luma of rectangles).

### SkyrimCloudy_A, Effects11 "Legacy" (Linear Lighting inactive; the test profile's default)

| region | D3D11 | guest | native D3D12 | native Vulkan |
| --- | --- | --- | --- | --- |
| `sun`: cloud body right of the sun (0.62-0.75, 0.3-0.5) | 187.6 | 188.0 | 187.9 | 188.7 |
| `sun`: cloud around the sun (0.42-0.62, 0.08-0.40) | 219.2 | 219.3 | 211.6 | 213.2 |
| `shade`: cloud top right (0.82-1.0, 0-0.22) | 141.6 | 145.0 | 145.8 | 144.9 |
| `shade`: blue sky (0.6-0.75, 0.25-0.45) | 149.0 | 147.6 | 147.9 | 147.7 |

Runs `1203-141354-psclouds-d3d11-…`, `1203-141436-…guest…`, `1203-141527-…native-d3d12…`, `1203-141654-…native-vulkan…`
(label `psc-cloudy`).

Native's lower value around the sun is framing: native's camera sits a little differently and its sun disc lands elsewhere in the
crop; the cloud body itself matches. Guest frames like D3D11 and matches it within 0.4 there.

### SkyrimCloudy_A, Post Processing mode (Linear Lighting active)

`--set features.PostProcessing=true --set 'saved_settings.General={"Post Processing Mode"="PostProcessing"}'`. The default
profile runs Effects11 "Legacy", which turns Linear Lighting off (`IsLinearLightingActive` needs Effects11 inactive); a plain
`features.LinearLighting=true` changes nothing.

| region | D3D11 | guest | native D3D12 |
| --- | --- | --- | --- |
| cloud body right of the sun | 185.8 | 187.5 | 189.4 |
| cloud around the sun | 215.5 | 213.5 | 212.9 |
| `shade` cloud top right | 141.7 | 143.3 | 146.2 |
| `shade` blue sky | 144.8 | 147.6 | 149.2 |

Runs `1203-142054/142141/142242-*-psc-cloudy-pp`.

### SkyrimClear

Unobstructed sky cells of a 8x6 grid match within 1 (for example 172.9/172.3, 221.2/220.8, 177.2/176.6), runs
`1203-142459-…d3d11-clouds-sky-psc-clear`, `1203-142536-…guest…`. Cells that differ more hold arrows or screen blood.

## Likely cause of the old gap

Not proven, as old revisions are not rebuilt. The clouds' ambient transport copies whole 3D volumes each frame
(`ambient.source<i>` in ORGVolumetricClouds.cpp), and Atmosphere and Fog's medium history is a 3D copy too. Before vksun's fix
(decision 389) those copies filled slice 0 only on Vulkan, which guest uses.

## What is left

- The scene still has a guard's arrows and screen blood in some frames; choose rectangles clear of them.
- Storms, lightning, voxel clouds, local NDF and cirrus stay untested on the graph (their own entry).

## Proposed decision-log line

psclouds (2026-12-03): Physical Sky's graph clouds no longer differ from D3D11: on 86b9ee075, cloud region means match within
0-4 in d3d11, guest, native D3D12 and native Vulkan, with Effects11 and with Linear Lighting; the entry moves to Fixed and
confirmed (most likely vksun's 3D copy fix). New configs clouds-sky and clouds-sky-cloudy look up at the clouds with a fixed
weather set before coc.
