# Interior rain and native precipitation (lead interiorrain, 2026-12-10)

Branch `fix/interior-rain` on `feat/render-camera` 7b6025a966. Two questions: why rain fell inside Dragonsreach in d3d11
and guest (`cloud-shadows`), and whether native draws precipitation at all.

## 1. Rain inside Dragonsreach: the CS weather lock

**Cause.** The test's `weather` step is the CS Editor's weather lock (`EditorWindow::LockWeatherForUser`). Its game tick
(`MaintainWeatherLock`) forces the locked weather back whenever the sky's current or override weather differs. Entering an
interior, the engine sets the cell's own weather (unhooked path). Dragonsreach shows the sky (TES's sky mode setter,
AE `FUN_14019eb30`, picks mode 3, full sky, for an interior with "show sky" and "use sky lighting"), so `Sky::Update` keeps
running `UpdateWeather` and `Precipitation::Update` there. The lock's next tick saw the cell's weather, called
`ForceWeather(SkyrimStormRain)`, and the storm's precipitation drew indoors.

Evidence (temporary sky log per tick, d3d11, `interior-rain` config):

| run | forcing | after the coc into Dragonsreach |
| --- | --- | --- |
| `1210-155335-...-ir-d11-lock` | CS lock | the engine sets another weather, the lock forces 000C8220 back the next tick, new `currentPrecip` visible; rain on screen (interior burst 1457 moving px/frame) |
| `1210-155355-...-ir-d11-fw` | console `fw 000C8220` | the climate replaced the storm within a second outside (fw does not hold); the cell's weather FE041A8A, no precipitation |
| `1210-155554-...-ir-d11-none` | none | the cell's weather FE041A87, no precipitation |

Vanilla never rains in this interior: the cell's weather always replaces the exterior one. The lock is the bug, not the config.

**Fix** (13b7515411). The lock holds the exterior sky only. `GetHeldLock()` is the locked weather unless the player's parent
cell is an interior; `MaintainWeatherLock` and the SetWeather/ForceWeather thunks use it, so indoors they leave the engine's
weather alone (the thunks pass the engine's call through), and the first tick outside forces the lock back.

Decisions taken without the user:

- "Interior" is the player's parent cell (`IsInteriorCell`), not the sky mode: Dragonsreach is mode 3 like an exterior.
- A weather locked while indoors applies when the player steps out. The editor can no longer preview a weather inside a
  sky-showing interior through the lock; that preview was also what put rain indoors.
- With the lock's override set at the door, the engine moves to the cell's weather by a transition (last = the storm, about 10
  s), not at once as after `fw`. The storm's `lastPrecip` fades out in it; no rain is visible in the interior burst (d3d11
  interior 188 moving px/frame, guest 30). Left as the engine's behaviour for a forced override.

Checks (fixed build, `interior-rain`): d3d11 `1210-155836-...-ir-fix-d11` outside 1043 / interior 188 / exterior 3158 moving
px/frame; guest `1210-160058-...-ir-fix-guest` 1146 / 30 / 9683 (the exterior burst holds a lightning flash). The interior
frames show no drops. Native runs passed with the cell's weather indoors too.

## 2. Native draws no rain or snow

Same scene and weather, the `outside` burst (40 frames): d3d11 1043 moving px/frame, guest 1146, native Vulkan 27, native D3D12
284. A max-over-frames difference image shows rain streaks across the sky and buildings in d3d11; native D3D12's is TAA and
edge shimmer only, no streaks (native Vulkan's is flat). No rain falls in native in either backend.

**Cause (from the code).** The precipitation family (`Features/Precipitation`) takes its draws only at the engine draw families'
`DrawTriShape` taker, when the engine's grouped alphas (AE 107673) draw the rain's `BSParticleShader` ENVCUBE geometry. Native's
RenderWorld calls no engine resolve function since 92a8422266 (2026-11-26): its blended points run DCLF's forward epoch
(`Forward::NativeBlendedDraw`), not the engine's blended draw, so the grouped alphas never draw and the taker never fires. The
particle shader port (`ParticleShaderPort.cpp`, `ParticleShaderSnapshots.cpp`) leaves a property with an emitter (`+0x190`, rain
and snow) to the precipitation family, and the old native ticket path (`EffectParticles.cpp`) was deleted in phase 7 of
particleshader.md. The precipitation occlusion map, wetness and rain ripples still run in native; only the particles are gone.
`native-vulkan+rain`'s references (accepted 2026-12-01) were taken without rain.

Not fixed here: it needs a native path for the precipitation geometry (`Precipitation::currentPrecip`/`lastPrecip`, a
BSTriShape whose quads `Precipitation::Update` rebuilds each update, with the density and cube size it passes), captured on the
game side as a ticket part or DCLF scene object, and BSParticleShader's ENVCUBE constants (VS b0 ScaleAdjust, the 23 VS
geometry rows with the occlusion projection, PS b2) computed without the engine's setup, drawn through the precipitation client
after the forward epoch. Logged in `dclf-open-defects.md` (Graph-mode port gaps).

## What is left

- The native precipitation port above.
- `native-vulkan+rain` references need re-accepting once native draws rain.
