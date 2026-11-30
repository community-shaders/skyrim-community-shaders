# psky18: Physical Sky clouds and moon after upstream sync 18

Lead psky18, triage chunks C2 (clouds) and C3 (moon). Branch `port/psky18`, based on `org_integration` 6ce57542e.

## Commits

| Commit | Component | What |
| --- | --- | --- |
| 2367c6906 | ORG ports | Graph cloud boundary takes the trace scale (#3200 bug: `CloudBoundaryCB.traceScale` was 0) |
| 72cd261ec | ORG ports | Graph clouds follow the low-quality toggles (#3200) and keep a shadow volume history (#3279) |
| f58f92186 | ORG ports | Graph storms bump the storm revision only on discontinuities, as upstream (#3214) |
| c68c6e639 | ORG ports | Moon textures measured on a streaming job (#3250, decision D1); Sky.hlsl moon disc reads `SKY_EXTRA_DESCRIPTOR` |
| ea5412c7c | ORG ports | Graph upper-layer tile classification writes the hidden tiles' trace pixels: the black far field on Vulkan |
| ceaec48cb | ORG ports | Graph middle bounds are built again after each committed middle map update |
| 7f4efa2f6 | native | Scene settings resolve in native frames (first form: live reads on the render thread) |
| d097397d4 | ORG ports | Graph height bounds are built again after each committed NDF or noise update |
| fb7a9af26 | native | Scene settings resolve from a game-thread snapshot block in the graph modes (replaces the live reads of 7f4efa2f6) |

## Per upstream PR

- **#3200 low-quality toggles (batch 17 leftover).** Done. The boundary CB's `traceScale`. The voxel rect at the trace size
  (`lowW`, `lowH`). Programs `reproject` + `CLOUD_FAST_RECONSTRUCTION` and `filterCloudWideFast`, with gate entries and the same
  bindings as the plain ones; the schedule picks them as D3D11 does. The ambient grid is skipped under `cloudAmbientSHOnly`, and
  the SH-only branch still writes the ambient phase. Lazy ambient volumes are not mirrored (triage M5.5: needs a graph rebuild).
- **#3214 per-weather storms.** Checked end to end. The stride is 1840 in the C++ assert, the latch and the HLSL. `lifecycle`
  reaches the shaders through the whole-struct storm loads, and the secondary calibration through `CLOUD_STORM_MS_CALIBRATION`.
  The storm NDF dispatch's constants are sized by the template. One fix: the graph branch of `CloudStormManager::Update`
  still bumped `revision` on every rebuild. Upstream now bumps it only on discontinuities, so on the graph every activation
  step of a scene fade reset the cloud history.
- **#3279 soften and stabilize cloud shadows.** Done. New unpublished twin `PhysicalSky::VolumetricCloudShadowVolumeHistory`.
  Table slot `TexShadowVolumeHistory`, declared with `ORG_HEADER_SRV` at t38, with the `CS_ORG_BINDLESS` gate removed. A gated
  3D copy `shadow-volume.history` (volume to history) runs before the resample and stands in for D3D11's pointer swap. A neutral
  clear resets it, and `ShadersOK` needs the history in every mode.
- **#3276 ScreenRect (cloud parts).** The merge, 006f0e16c and 9a7bf69e1 already covered it: the accessors, and the frame camera
  in `ProjectBoxToScreenRect`. Added a `static_assert` on `Util::ScreenRect`'s layout where the rects are put into the latch.
- **#3250 / #3239 moon disc from moonlight.** #3239 is superseded inside the batch. #3250: `MoonTexture::GetMeanColor` is now a
  cache keyed by path and mode. The first request posts the read and decode to a streaming `JobLane` and returns not ready, so
  nothing waits. `UpdateMoonPhotometry` asks for both textures each frame until both are ready. The paths come from the
  game-thread capture (merge). Sky.hlsl's moon branch read `Permutation::ExtraShaderDescriptor` directly, which native and DXC
  sky draws do not fill. It now reads `SKY_EXTRA_DESCRIPTOR`.

## Found while testing

- **Black far field and black first-person weapon on Vulkan with the default packs.** Bisected with setting steps in one run:
  `cloudLayer.middle.enabled=false` cleared it; shadow volume range, fast reconstruction, blur, SH-only and cascade shadows did
  not. Cause: the graph's `upper.tiles` dispatch (`classifyUpperTiles`) bound only `RWUpperTiles`. The shader also writes the
  trace pixels of tiles hidden by the foreground, and D3D11 binds the second trace targets for it. The unwritten texels were
  then copied into the trace. Vulkan reads garbage there, D3D12 zeros. Fixed in ea5412c7c.
- **Map-generation ordering.** The graph makes cloud maps at the run that registers their steps, maybe frames after the
  manager's update. The clouds built the middle bounds and the height bounds on the update's frame, from maps not yet written.
  `ORGCloudMaps::Committed(owner)` counts committed updates, and the clouds build those bounds again in the run after each one.
- **Native clouds ignored the weather.** Scene settings (per weather, time of day, location) resolved only in `State::Draw`,
  the engine draw hook, which native never calls. So native showed one cloud look under every weather.

## Scene settings

Present design, after the director's review:

- `SceneSettingsManager::Capture`, registered by `SceneManager::PostPostLoad`, fills a snapshot block
  (`Snapshot::BlockId::SceneSettings`, `SceneSettingsManager::ContextBlock`) on the game thread at the capture point. It holds
  data and sky readiness, the player's cell, location, worldspace, region and interior flag, the current and last weather and
  the blend, the climate's period starts, and the resolver's location target chain.
- In the graph modes (native and guest), `State::Reset` calls the resolver before the features' Reset, and `State::Draw` no
  longer does. The resolver's game reads (`ResolveAndApply`, `GetWeatherBlend`, `GetPeriodStartHours`,
  `GetCurrentLocationTargetKeys`, `TryEnsure*DataLoaded`, the interior check in the provenance search) take the adopted
  snapshot's block. D3D11 is unchanged: it resolves in `State::Draw` with its live reads.
- The game hour still comes from `EditorWindow::PublishedGameView` (published by the game thread's main tick), as before.

## Decisions

1. Moon fallback: until a moon's textures are both measured it keeps its last measurement, and uses upstream's fallback (phase 1
   moonlight, vanilla disc) only before its first. Keeping the last values avoids a moonlight flash at each phase change (the
   engine swaps the texture while the disc is faded out). D1 said the fallback until ready; this follows that for the first
   measurement.
2. Moon measurement runs in every mode, D3D11 included, so the modes behave the same.
3. The shadow history copy runs before the resample, rather than after the frame's readers, because the published volume must
   stay one fixed resource.
4. Bounds rebuilds after committed map runs: a little redundant work on the update's frame, which is simpler than predicting
   which run will commit the map.
5. Scene settings: game-thread capture into the frame snapshot, resolved in `State::Reset` in both graph modes (director's
   direction).

## Runs

Stage `psky18` (Opt), base AIO `CS AB nfg`, DXVK and Streamline DLLs and the `features/*/SKSE` packs copied in. `CS_TEST_BACKGROUND=1`.
Config files in the scratchpad (`psky-quality.toml`, `bisect*.toml`, `sky.toml`, `weather.toml`, `storm.toml`).

| Run | Result |
| --- | --- |
| native-vulkan bisect (b1, b2) | black far field and first-person axe; gone with the middle layer off, not with the shadow range, fast, blur, SH-only or cascade toggles |
| native-vulkan bisect (b4), after ea5412c7c | far field and axe correct, third and first person |
| psky-quality (q1), native-vulkan and d3d11 | High, Low and wide-fast presets look alike in both modes; the moon disc draws at night in both (Raven Rock part did not load, see below) |
| sky (s1), native-vulkan, native-d3d12, guest, d3d11 | graph modes showed more low cloud than d3d11 under SkyrimClear (the scene settings bug) |
| weather (w1), native-vulkan and d3d11 | native did not change with the weather; d3d11 did |
| weather (w2, w3), native-vulkan and guest | follow clear, cloudy, clear and match d3d11 (w3 is the snapshot-block version) |
| quick (fin), native-vulkan, guest, d3d11, native-d3d12 | the four shots agree; far field fine. native-vulkan and guest "fail" only on lightness against the pre-pack refs (158/159 vs 125) |
| first-person-switch (fin), native-vulkan and d3d11 | native matches d3d11 (axe, ground shadow, third person). Native fails on lightness against the old refs (packs). d3d11 stops at its coc step, as other leads' first-person-switch runs did today |
| storm (st1, st2), native-vulkan and d3d11 | not run: `coc RavenRock` started no load in this modlist, in either mode |

## Open items

- Storms (#3214) were checked in code but not in game: `coc RavenRock` (the only shipped storm, Red Mountain) loads nothing in
  the lab's modlist. A storm check needs a working way to Solstheim, or a test storm instance in Tamriel.

- Guest's scene settings now resolve from the snapshot in `State::Reset` too. If that causes a regression, guest can go back to
  `State::Draw`, which reads live on the render thread.
- `GetCurrentGameHour` reads the main tick's published view, not the frame ticket.
- Lazy ambient transport volumes (upstream) are not mirrored. The graph still allocates them eagerly (about 30 MB).
- Native draws no sun glare (this predates the batch; #3256 only fixes D3D11 and guest).

## Proposed decision-log line

Sync 18 Physical Sky follow-up (psky18). The graph clouds take upstream's low-quality toggles (trace scale, fast reconstruction,
SH-only ambient) and the temporal shadow volume history (a copy in place of D3D11's swap). The upper-layer classification writes
its hidden tiles: that was the black far field on Vulkan. Bounds built from graph-generated maps are rebuilt after the maps'
runs commit. Moon textures are measured on a streaming job keyed by path, and frames never wait for it. Scene settings are
captured on the game thread into the frame snapshot and resolved in `State::Reset` in the graph modes; D3D11 keeps its draw-time
resolve.
