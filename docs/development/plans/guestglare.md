# guestglare: guest draws no sun glare

Branch `fix/guest-sun-glare`, from org_integration 5cb0a5ed2. Defect entry: "Guest drew no sun glare" (Fixed and confirmed) in
[dclf-open-defects.md](../dclf-open-defects.md). Background: [sunglare.md](./sunglare.md), [guestload.md](./guestload.md).

## Cause

- The engine draws the glare in the post-resolve's last call, `RenderBatches(0x5C006072, 0x5C006072)` (SE 99939 +0x616, AE 106584
  +0x605). First person culls the glare's node into the main accumulator and submits it, which reaches the same call again.
- In graph mode the engine's context drops every engine draw, guest included (`Tripwire.h`, `Flush.h`: it keeps binds and drops
  draws). The comment "guest leaves the glare to the engine's D3D11 draw" (SkyDraws.cpp) was out of date: nothing drew it.
- No sky claim withheld the pass: the sky family is not a draw family with an engine shape vtable, and the sky batch's thunk and
  detach cover 0x5C00005D-0x5C000064 only. The glare pass was registered every frame and dropped at the draw. No RenderDoc capture
  was needed once the context's drop was found.
- The billboard: in guest the engine's cull turns the glare's node (sunglare checked the turned matrix in guest), so the registered
  pass's world transform is already right.

## Change

- `SkyHooks.cpp`: `GlareBatch`, a thunk on the post-resolve's glare call (guest only; native's driver makes no engine call). When
  the accumulator holds a glare pass, it reads the glare's inputs (`GlareRun`, shared with native's `SubmitGlare`), builds the
  draw from the registered pass, takes the glare's sub-groups out (`DetachGlare`) so the engine's call draws nothing, and submits
  the run to the `cs.sky.glare` client. When the client cannot draw, the engine's call goes ahead as before.
- `SkyNative.cpp`: `BuildBatch` and `DetachBatch` take a pass range internally (`BuildRange`, `DetachRange`);
  `BuildRegisteredGlare`, `HasRegisteredGlare` and `DetachGlare` use the glare's pass id. The draw uses the shadow state's modes,
  the call's render flags and the group step, as `RenderBatches` does.
- `SkyDraws.cpp`: the glare's client is made in guest too. `Sky.h`: `Address::kGlareBatch` and `kGlarePass`.
- Docs: engine/sky.md, recipe comments.

## Runs (C:/Modding/CS-AB/runs, stage `guestglare`)

Rings: mean luma at 15-40 / 40-80 / 80-150 / 150-250 px from the sun's centre (script in the session scratchpad,
`guestglare/rings.py`; it reproduces sunglare's numbers for `sg-nvk` and `sg-nd12`).

| run | mode | sun | sun-fp |
| --- | --- | --- | --- |
| guestload's `gl-final` (before) | guest | 177.5 / 147.9 / 119.2 / 93.3 | |
| 1203-1134 `gg-fix1` | guest | 180.5 / 159.6 / 142.5 / 116.1 | 177.0 / 155.6 / 137.8 / 110.9 |
| 1203-1137 `gg-fix2` | guest | 180.0 / 158.9 / 141.7 / 115.3 | 177.2 / 155.8 / 138.1 / 111.3 |
| 1203-1137 `gg-nvk` | native Vulkan | 180.0 / 159.0 / 141.9 / 115.4 | 177.4 / 155.8 / 138.0 / 111.1 |
| 1203-1139 `gg-nd12` | native D3D12 | 173.5 / 153.5 / 136.8 / 112.6 | 170.4 / 150.2 / 132.6 / 108.4 |
| 1203-1135 `gg-d3d11` | d3d11 | 174.3 / 154.2 / 137.8 / 113.7 | 172.2 / 152.0 / 134.9 / 110.7 |
| 1203-1138 `gg-d3d11b` | d3d11 | 174.1 / 154.0 / 137.6 / 113.5 | 174.4 / 154.3 / 137.7 / 113.6 |

- Guest's halo is drawn once in third and first person, same shape as d3d11's (side-by-side crops checked). Guest's sky is a
  little bluer around it; that colour difference was there before.
- Native is unchanged: both backends equal sunglare's `sg-final` within 0.2.
- Guest equals native Vulkan within 0.3. Both Vulkan modes are about 5 brighter near the sun than d3d11 and native D3D12, while
  the "away" shot matches (guest 153.1 / 89.4 / 94.5 / 83.4, d3d11 150.8 / 89.6 / 93.3 / 84.3). Sunglare read native Vulkan's
  offset as exposure; the away shot says it is local to the sun. Entered as a separate gap ("Vulkan sun region brighter").
- The changed .cpp files compile on their own (objects only, with the Opt tree's flags).

## What is left

- The Vulkan-wide brightness near the sun (defect entry, with a next step).
- Native's eave shot is still dimmer than d3d11's (sunglare's open item); guest's eave matches d3d11 within run-to-run spread.

## Proposed decision-log line

guestglare (2026-12-03): guest draws the sun glare with the `cs.sky.glare` client too, built from the engine's registered pass at
the post-resolve's last RenderBatches (the engine's context drops the engine's draw in graph mode); native keeps drawing it from
the frame ticket.
