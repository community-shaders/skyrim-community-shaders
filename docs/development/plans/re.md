# re: native side effects and pacing (phase 2, R-E)

Lead re, branch `fix/re-pacing` from org_integration `e6293c9bf`. Build: /O2 (`build\Opt` through `tools\lab-build.cmd`). Stage `re`
(base AIO `CS AB nfg`, its DXVK and Streamline DLLs and the `features/*/SKSE` folders copied in), deleted at the end. Submodules
untouched. No user-visible strings changed. The changed .cpp files compile on their own (cl with the build's flags, objects only).
FOLLOWUPS line numbers are the survey's first commit (`60d5d25`). Survey corrections: `D:\Dev\engine-re`, branch `re/re`, `ea254f9`.

## Commits

| Commit | Component | What |
| --- | --- | --- |
| `7b4592b3c` | misc (pacing, Hooks/Upscaling) | `ExternalLimits`: bLockFramerate's 61 fps and SSE Display Tweaks' `FramerateLimit` become part of Reflex's limit |
| `e0a2f1f13` | ORG ports + native (render thread) | `EndWithoutWaits`: Renderer::End's body without its waits while Reflex paces; 50 ms renders while the game is deactivated |
| `a94eeabc6` | ORG integration (engine draw census) | the scene-view fall-through detector on `Renderer::SubmitAccumulator` |
| `01b78f866` | ORG ports + native (ImageSpace) | HDR eye adaptation by each render's wall time |
| `c363a3dc8` | ORG ports + native (water) | the native underwater mask |
| `dc0bdb496` | misc (cs-test) | `pacing-limit`, `deactivate`, `underwater` configs, `window inactive:<ms>`, pacing.py date fix, two switches |

## 1. Double frame pacing (L167, L205, L224)

**Cause.** fgcost did not touch this: it moved Reflex's markers. In the lab and in the user's setup SSE Display Tweaks is installed
(0.5.25 for 1.6.1170, `FramerateLimit=240`). It turns `bLockFramerate` off and replaces the Present call in `Renderer::End` with
its own: `FramerateLimiter::Wait` spins on `Sleep(0)` until its interval has passed since its own last wait, then presents. In
native that is CS's render thread, after the record. Without Display Tweaks, `bLockFramerate`'s own spin to 1/61 s sits in the same
place. CS's limiter is Reflex (frame limit, sleep before the frame). Both ran: at the user's 240 with ~150 fps nothing binds, but
any limit below the rendered rate (Display Tweaks at 60-144, or vanilla's lock) paced from inside End.

**Fix.** The cap the presenting thread would apply is read once (Display Tweaks' INI then its `_custom` file; or 61 fps while
`bLockFramerate` is on, which CS then turns off once Reflex can pace) and joins Reflex's limit (the tighter one; DLSS-G's limit is
on presented frames, so it is multiplied). In native, while Reflex paces, the render thread runs End's body itself: the frame timer's
start, the Present through the swap chain (CS's hook), the frame flag, the timer's end, read from End's code and checked byte by
byte. Display Tweaks' patched call site and the lock's spin no longer run there. Without Reflex (AMD) nothing changes: the engine's
or Display Tweaks' wait stays the only limiter. `CS_PACING_EXTERNAL_LIMIT=0` restores the old behaviour.

**Evidence** (`pacing-limit`, 1080p, CS unlocked, no vsync, stall probe; render parts over the last 25 s; one run each):

| Run | Present rate, median / p99 | Reflex sleep | End (DT or lock wait) | adopt -> present | input poll -> present |
| --- | --- | --- | --- | --- | --- |
| native Vulkan, DT 100, before (`dt100-off`) | 99 fps, 10.07 / 13.5 ms | 0 | 6.67 ms | 8.96 ms | 21.3 ms |
| native Vulkan, DT 100, Reflex only (`dt100-on`) | 100, 10.02 / 13.9 | 3.73 | 2.25 | 4.14 | 15.7 |
| native Vulkan, DT 100, after (`dt100-on2`) | 100, 10.02 / 11.2 | 7.09 | 0.17 | 1.38 | 11.6 |
| native Vulkan, no DT (lock), before (`lock-off`) | 58.7, 17.00 / 18.5 | 0 | 13.60 | 16.01 | 28.2 |
| native Vulkan, no DT (lock), after (`lock-on`) | 60.4, 16.56 / 18.5 | 11.23 | 0.50 | 2.90 | 15.7 |
| native D3D12, DT 100, before (`d12-off`) | 100, 10.00 / 10.3 | 0 | 8.08 | 9.27 | 19.5 |
| native D3D12, DT 100, after (`d12-on`) | 100, 10.01 / 11.9 | 6.15 | 0.23 | 1.43 | 12.1 |
| guest, DT 100, before / after (`g-off`, `g-on`) | 100, p99 12.2 / 12.6 | main thread | - | - | 8.65 / 6.78 ms |

The limit holds in every case (100 fps; the lock's 61 now 60.4 against 58.7 before). Frame rate is unchanged; latency drops by
the old wait (native Vulkan 21 -> 12 ms, D3D12 20 -> 12 ms, lock 28 -> 16 ms). Reflex alone (`dt100-on`) left Display Tweaks spinning
2.3 ms a frame: two limiters at one rate fight, hence `EndWithoutWaits`. Native D3D12's present p99 grows 10.3 -> 11.9 ms: Display
Tweaks' spin spaced presents, Reflex spaces frame starts.

**Left.**
- Guest keeps the engine's End on the main thread, so Display Tweaks still spins for frames that come in early (poll -> present
  8.65 -> 6.78 ms with its limit in Reflex). Removing it there means replacing End for the main thread too.
- Display Tweaks' per-menu limits (`UIFramerateLimit*`, the loading screen's 60) are not read; in native its Present callbacks
  (limiter, OSD, the menu-limit task queue) no longer run on the render thread. The loading screen keeps the engine's End.
- AMD has no CS limiter (Reflex only), so there the external limiter stays.

## 2. Fall-through detector (L257)

`Renderer::SubmitAccumulator` is detoured in graph modes (`Flush.cpp`). Each call is counted by caller and thread; the engine draw
census's dropped draws inside it are charged to it. First sight of a view is logged, a view whose draws were dropped is an error
line (an `EngineDraw` tap error with `CS_ORG_ENGINE_DRAW_TAP=1`), and every 600 frames `[ORG] scene views:` lists calls, falls-through
and draws per view.

- Native (every run today): `0 engine scene renders, 0 fell through`, decision 3 holds.
- Guest: the precipitation mask (26184 +0x143, 600 calls/600 frames) has no draw dropped. Fell through: the loading-screen model's
  scene (CS `MenuScenesCapture.cpp:587`, 3 draws, serving thread) and a shadow map (107604 +0x16C, 1 draw) during the load, and one
  shadow map on the main thread at the first world frame (5 draws). Runs `1201-093858-re-guest-pacing-limit-g-on`,
  `1201-100404-re-guest-deactivate-de2-g`.

## 3. Deactivation (L324-326, L337-339)

New test step `window inactive:<ms>`: bAlwaysActive off, WM_ACTIVATE inactive and the game's `GetActiveWindow` import returning no
window, then all back. So `Main::SetActive(false)` pauses the timer and the engine loop skips `Main::Update`, as on a real tab-out
(`deactivate`, background runs).

| Item | Engine | Native before | Native now |
| --- | --- | --- | --- |
| `Main::SetActive` / the loop's skip | no `Main::Update`, nothing drawn, `Sleep(50)` | game thread stops; render thread kept rendering the last snapshot at full rate: 104 presents/s for 8 s (`de2-off`) | 18 presents/s (`de2-on`), 17.9 in D3D12; d3d11 1 present, guest 0 |
| timer pause | resynced on activation | game updates resume at 57.6/s, no catch-up burst, shot after passes | same |
| occlusion queries dropped (106606) | releases the main accumulator's 3 entries | nothing to release: native's sun query is CS's slot (`SunQuery.cpp`); the drop clears flags CS's ApplyAnswers ignores | unchanged |
| decal flush (15215) | releases decal test queries | native skips the tests (decision 11): no queries | unchanged |
| menu pause flag 0x10 | `paused << 4` into the world and first-person accumulators | native draws no engine accumulator; what 0x10 changes in the batches is still unmapped (menu-state open question) | not changed |
| HDR menu adaptation | `fConstHDRAdaptTimerForMenu` while paused | reproduced (`HdrParams`, `a_f.menu`); but outside menus each render adapted by the update's frame time, so with repeats the eye adapted renders/updates times faster (pacing runs: 99 renders, 60 updates a second: 1.65x) | each render adapts by its own wall time (capped at 1/6 s) |

Runs: `1201-095554-...-de2-on`, `1201-095657-...-de2-off`, `1201-095757-...-de2-d` (d3d11), `1201-100404-...-de2-g` (guest),
`1201-100556-...-de2-12` (D3D12).

## 4. Underwater mask (L210)

`underwater`: no-clip, first person, under Riverwood's mill dock, nine heights across the waterline; d3d11 shows the mask at 365-370.
Native did not have it: `RenderUnderwaterMask` ran its mask render on the game thread, the draw was dropped (the census named
107290 <- 32225 <- 32174 <- `Main::Update`), and its render-target changes reached the render thread: `native-vulkan+underwater`
stopped on a Scaleform display into target 12 (fatal, `1201-100019-re-native-vulkan-underwater-uw3`). D3D12 never drew
`ISUnderwaterMask` either. Now the game half makes the mask's quad as the render does and records it; the render side draws
`ISUnderwaterMask` (`first ISUnderwaterMask taken by its step` in native Vulkan `uw5` and D3D12 `uw4`, then the masked fogged depth
of field, as guest). `native-vulkan+underwater` passes.

**Left.** Native's shots under the dock are brighter than d3d11's and guest's, above and below the line, and the camera sits a few
units higher (the line crosses at 365 in native, 370 in d3d11). The brightness is likely vis2's native water item 3 (milky water,
open); not chased.

## 5. Later items (findings, no code)

- **`CellAttachDetachEvent` (L161).** DCLF's per-frame check (`FrameRequests.cpp:245`, `CategoryInputs`) hashes a handful of TES
  pointers, O(1); the deeper walk runs only when it changes. Events would save almost nothing and run inside the shift; keep the hash.
- **Reflection cube rate (L268).** The faces follow the engine's schedule (2 a game update, the cube in 3) in guest and native
  (`ReflectionFaces`, `WaterEffects` records them per update). A slower whole-cube rate needs a design for the face pairing; no
  cost measured here.
- **`AddWater` mirror (L318).** DCLF's water scene tracks shapes through the scene graph and property events
  (`WaterSceneFeature.cpp`), not the system's lists; no defect seen that a list mirror would fix.
- **LOD handover (L331).** Native takes the engine's per-node hide state from the snapshot, so the handover follows the engine.
  Applying the rule directly only matters once CS owns LOD.

## Runs (C:\Modding\CS-AB\runs, 1201)

`pacing-limit`: `090848 dt100-off`, `091110 dt100-on`, `092341 dt100-on2`, `093204 lock-off`, `093335 lock-on`, `093503 d12-off`,
`093624 d12-on`, `093736 g-off`, `093858 g-on`. `deactivate`: `de-*` (first version, without the active-window step: the loop
kept updating), `de2-*`. `underwater`: `uw` (on land), `uw2`, `uw3`, `uw4`, `uw5`. Quick: `q` (before the mask fix), `qf`
(final build). CPUs were saturated by other leads' builds during several runs (the harness's note); the A/B pairs ran back to back.

Outside the items: `1201-101140-re-native-vulkan-underwater-uw4` lost the Vulkan device about 7 s after `coc Riverwood`, before any
underwater step (crash markers: every list idle; `Async epoch submission failed`). The repeat (`uw5`) passed. Not chased; no match
checked against dclf-open-defects beyond the device-loss entries' shape (no dump).

## Decision (proposed log line)

re: one limiter governs: the engine's bLockFramerate and SSE Display Tweaks' FramerateLimit join Reflex's limit, and native's render
thread runs Renderer::End's body without their waits while Reflex paces (native Vulkan DT 100: End's wait 6.7 -> 0.2 ms, poll to
present 21 -> 12 ms, rate held); a deactivated game renders every 50 ms in native; a SubmitAccumulator detector counts engine scene
views that fall through (native 0); native adapts the eye by render time; native draws the underwater mask (game half makes the
quad, render side draws ISUnderwaterMask); check: native-vulkan/native-d3d12/guest+pacing-limit with CS_PACING_EXTERNAL_LIMIT=0/1,
native-vulkan+deactivate with CS_NATIVE_INACTIVE_PACE=0/1, d3d11/native-vulkan+underwater, quick in four modes.
