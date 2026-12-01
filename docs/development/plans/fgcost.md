# fgcost: DLSS frame generation halved native Vulkan's rendered rate

Lead fgcost, branch `perf/fgcost` from org_integration `712d160fe`, org_integration `7d71c8ce8` merged in (god mode in runs).
Build: /O2 (`build\Opt` through `tools\lab-build.cmd`). Stages `fgcost` (this branch) and `fgcost-rel` (the user's own
`CS AB rel` mod, Release b1b8a0842), both deleted at the end. Submodules untouched (see "Not kept"). The changed .cpp files compile on their own (cl with the build's
flags). No user-visible strings changed.

## Commits

| Commit | Component | What |
| --- | --- | --- |
| `a5da0e561` | ORG ports + native (Upscaling, native present) | Reflex's present markers around the real present, render-thread simulation markers, RenderSubmitStart at the render's start, diagnostics |
| `9df4e18ff` | misc (cs-test) | The `fgcost` and `fgcost-dlss` configs |

## The report

The user plays native Vulkan with the Release build of b1b8a0842. Turning DLSS frame generation on nearly halved the rendered
frame rate.

Their settings, from their last log and saved settings (read only):
- 1920x1080 borderless, on the 4K primary display at 144 Hz (the second display is 1440p at 170 Hz);
- vsync off and tearing (swap chain present mode 0, `vsync false, tearing true`), CS frame limit off (`frameLimitUs=0`);
- SSE Display Tweaks: vsync on and a 240 fps limit in its ini, which native's presentation does not use;
- DLSS upscaling (quality, 1280x720 internal), HDR off;
- their log: rendered 150 fps with frame generation off; with DLSS-G 88 fps at 2x (175 shown) and 89 at 3x (267 shown).

## Expected causes ruled out

- **A refresh or limiter cap.** No: the output (175 at 2x, 267 at 3x) is above the 144 Hz display and grows with the multiplier
  while the rendered rate stays at 88. A cap gives cap / multiplier.
- **The overlay's DLSS-G rate quirk** (rendered x max(mult, 2)). No: the rendered rate itself fell, and DLSS-G reported 2 and 3
  frames presented.
- **Reflex on its own.** No: DLSS-G forces Reflex low latency on, but Reflex without frame generation costs nothing (lab, the
  user's build: 143 -> 147 fps).
- **Frame generation's own cost.** Only part of it. FSR-FG in native costs 13% (147 -> 128 rendered, 257 shown). DLSS-G in guest
  at the same settings costs 13-14% at 2x and 18-20% at 3x (111 -> 97 -> 92). The driver's Reflex report puts DLSS-G's added GPU
  frame time at 1.5 ms in guest but 5 ms in native. CS's own GPU passes are unchanged with DLSS-G on (the profiler's dumps); the
  FG inputs and hudless copy cost 0.09 ms.
- **VRAM.** Not involved: 4.6 of 15.2 GB in guest with DLSS-G at 3x, no spill.

## Cause

Native Vulkan set Reflex's PresentStart and PresentEnd markers on the render thread, around the call that only queues the present.
The present itself runs later on the submission thread. Reflex and DLSS-G read the present's timing and frame from these markers.
With the markers ahead of the real present, Reflex's sleep (which DLSS-G requires) woke the render thread too late: under DLSS-G
the GPU sat idle a third of the time (nvidia-smi: 88% busy at 185 W without FG, 66% at 152 W with it), the render thread slept
6.5-8.7 ms of each 12-13 ms frame, and the driver's GPU frame period grew from 8 ms to 13-14 ms.

Evidence the sleep is what holds DLSS-G together, in both modes: with Reflex's sleep skipped (`CS_REFLEX_SLEEP=0`), DLSS-G collapses
to 40 fps at 2x and 26 at 3x in native and 37 / 22 in guest, because DLSS-G's present then blocks for 20-33 ms. So the sleep has
to be right, and native's markers were not.

## Changes

- **Present markers on the submission thread** (`Streamline::PresentMarkersOnSubmit`, NativeDevice's queued present, Hooks.cpp).
  Native's queued present takes the render frame's id with it, and the submission thread sets PresentStart and PresentEnd around
  the swap chain's Present. The render thread sets them only when it presents itself. This is the fix.
- **A native render frame is one Reflex frame** (`Streamline::RenderThreadSimulationMarkers`). SimulationStart comes after the
  render thread's Reflex sleep, SimulationEnd at every render's start. The game thread's updates no longer mark anything in
  native: they run decoupled, and a repeated render had no simulation while a fresh one's started up to a lane period earlier
  ("sim start to submit end" read 10 ms; now 1.5-3 ms). Worth about 4% on its own (107 -> 111 at 2x, one sample each).
- **RenderSubmitStart at the render's start** (Main_UpdateJitter), in every mode, instead of at the post stage: Reflex counts the
  GPU work submitted after it as the frame's. Without frame generation "submit start to GPU start" was -2 ms in native; now 0.
- Diagnostics: `CS_REFLEX_REPORT=1` logs the driver's Reflex frame report every five seconds (`[Reflex] report`);
  `CS_REFLEX_SLEEP=0` skips the sleep; `CS_REFLEX_RENDER_SIM=0` and `CS_REFLEX_PRESENT_ON_SUBMIT=0` restore the old markers (the
  same-build A/B below); native logs its queued presents' wall times every ten seconds (`[ORG native] queued presents`); the
  DLSS-G state query's time is logged with the sampled state.
- cs-test configs `fgcost` (FSR-FG) and `fgcost-dlss` (DLSS-G, 2x then 3x): 1920x1080 borderless, DLSS upscaling, uncapped,
  phases off / Reflex / FG / FG 3x / after, profiler dumps. `tools/cs-test/switches.json` has the new switches.

## Results (RTX 5080, 1920x1080, DLSS upscaling, uncapped; one sample each; rendered fps)

| Run | FG off, Reflex on | DLSS-G 2x | DLSS-G 3x |
| --- | --- | --- | --- |
| User's build (`fgcost-rel`), foreground | 150 | 91 (-39%) | 88 (-41%) |
| This branch, old markers (`v-before`) | 128 | 83 (-35%) | 82 (-36%) |
| This branch (`v-fix`) | 126 | 107 (-15%) | 100 (-21%) |
| Guest, this branch (`v-guest`) | 112 | 97 (-14%) | 92 (-18%) |
| Native D3D12, this branch (`v-d3d12`) | 136 | 116 (-15%) | 110 (-19%) |

Shown rates with the fix: 213 at 2x, 299 at 3x (driver presents confirm generation in guest; DLSS-G reported 2 and 3 frames
presented in every DLSS-G run). The Opt build runs the F10 profiler in these configs, which is why its FG-off rate is below the
Release build's 150. What is left, about 15% at 2x and 20% at 3x, is DLSS-G's own GPU cost at this resolution, the same as guest.

FSR-FG in native (`v-fsrfg`, no profiler): 151 -> 130 (-14%), 259 shown, as before; FSR-FG does not use Reflex.

Quick passes, all passed, shots looked at: `d3d11+quick`, `guest+quick`, `native-vulkan+quick`, `native-d3d12+quick`, `native-fg`,
`guest+fg`.

## Not kept

- **Late swap chain acquire** for presentation-layer swap chains (BasicRHI branch `perf/fg-late-acquire`, `6c08743`, not in the
  pin, not pushed). BasicRHI acquires the next image right after a present, and its wait orders the presenting queue. No effect
  under DLSS-G (79 fps either way). Delete the branch unless someone wants it.
- **DLSS-G `eBlockNoClientQueues`** in native Vulkan: no measurable gain (82 vs 80 at 2x), and it loosens the input-lifetime
  contract. Dropped.

## Runs

All in `C:\Modding\CS-AB\runs`, date 1201. Foreground DLSS-G runs from 01:00 on had `CS_TEST_KEEP_DISPLAY_ON=1` from `late`
onwards (`late`, `late-nosleep`, `smi-*`, `marker`, `guest-nosleep`, `rsim`, `noblock`, `pmark`, `pmark-only`, `v-*`). The first
foreground batch (`fg-nv`, `fg-nv-nosleep`, `fg-guest`, `fg-rel`) ran with the user's approval and without it. From about 01:10
DLSS-G generated in "background" runs too (the user was away and the game kept the foreground); each run's log shows DLSS-G
presenting 2 or 3 frames.

- `rel-nv-warm2` (native, user's build, FSR-FG): 147 -> 128.
- `rel-dlssg-bg` (native, user's build, DLSS-G passing through, 1 frame presented): 150 -> 105.
- `fg-nv`, `fg-nv-nosleep`, `fg-guest`, `fg-rel`: the first foreground batch.
- `pt-lockstep`: simulation lane lockstep, no change (80).
- `smi-native-vulkan`, `smi-guest`: GPU busy and power per phase.
- `late`, `late-nosleep`, `marker`, `rsim`, `noblock`: the attempts above, no change.
- `pmark` (all marker changes), `pmark-only` (present markers alone: 109 / 101).
- `v-fix`, `v-before`, `v-guest`, `v-d3d12`, `v-fsrfg`, then quick passes in d3d11, guest, native-vulkan, native-d3d12 and
  `native-fg`, `guest+fg`.

## Decision (proposed log line)

fgcost: native's Reflex PresentStart/PresentEnd move to the submission thread around the real Present, a native render frame is one
Reflex frame (SimulationStart after the render thread's sleep), RenderSubmitStart at the render's start; DLSS-G in native Vulkan
1080p 126 -> 107 (2x) instead of 128 -> 83, matching guest; check: same-build A/B with CS_REFLEX_PRESENT_ON_SUBMIT=0
CS_REFLEX_RENDER_SIM=0, guest and native D3D12 DLSS-G runs, quick passes in four modes.
