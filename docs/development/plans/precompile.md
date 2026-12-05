# precompile: the cold DCLF pipeline step on AMD (2026-12-05)

Lead precompile, branch `fix/cold-precompile` (wt-c), from sweep6600's docs commit `f2f61588d` with org_integration merged
(decision 438). Defect 3 of [sweep6600.md](sweep6600.md): on the RX 6600 a cold startup pipeline step held the main menu
for native Vulkan 277 s (1687 keys, 2737 pipelines), guest 733 s, native D3D12 83 s; warm 0.8 s.

## Causes

- **Width.** The build pump ran every build as a Preparation job. The scheduler runs at most `Workers(Preparation)` = 4 of
  those at once on this 16-CPU machine (8 workers, half of them), and the host threads take more only while no worker is
  free. `SetBuildFullWidth` raised the pump's own runner count to 8, but the pool under it stayed 4 wide: the log line
  `at once: 2 frame-critical, 4 preparation, 8 background (8 while no world frame renders)` says so. D3D12's driver time over
  wall time (351 s / 83 s = 4.2) matches.
- **Saves.** `PipelineCache::Tick` saved only after 5 s with no new pipeline (`kQuiet`). A cold step makes one every
  100-300 ms, so nothing was saved until it ended, and an interrupted first launch kept nothing.
- **Blocking.** `XSEPlugin.cpp` held the main menu (kDataLoaded) until the step ended.
- **Harness.** `boot` exited at shaders-ready, before the step started, so warm-ups did not warm pipelines.

## Changes (`14fc9f5eb`)

- **Build pump: two runner pools** (`BuildExecutor.cpp`). Foreground runners stay Preparation jobs, `BuildWidth()` (4) at
  once, and take shader stages and pipeline builds. Background runners are the scheduler's Background jobs, as many as
  `BackgroundLimit()` allows (every worker while no world frame renders: the main menu and loading screens; a quarter in
  play), and take every kind, background builds last. The startup step's main and shadow builds are background builds
  (decision 383), so at the menu they use 6 of the 8 workers (every worker less the frame-critical jobs' 2: with all 8 in
  builds, held frames took up to 1.2 s each in pc-vkcold1; with 6 they stay at 60 fps), at low priority, and in play at most 2. Background is already where
  CS's own shader compile runs. `SetBuildFullWidth` is gone. The step's done line now logs builds at once on average.
- **The main menu no longer waits for the step** (`XSEPlugin.cpp`). The step starts at kDataLoaded as before and builds
  behind the menu. A load holds its world (DCLF's load hold, new condition `PrecompileHoldsLoads`) until the step ends, unless
  the skip key was pressed (then decision 383's behaviour: the load waits only for its own pipelines, promoted ahead). So a
  user's first world still shows every listed object, and the time spent in the menu is building time. The overlay card shows
  the step's progress over the menu and the loading screen, and its skip text now says that loading waits.
- **Periodic saves** (`PipelineCache.cpp`). Besides the 5 s quiet rule, a save runs 30 s after the first unsaved change, so a
  burst that never goes quiet saves every 30 s. The files are written to `.tmp` and renamed (BasicRHI), and cs-test keeps a
  stopped run's cache without `.tmp` files, so an interrupted start keeps up to the last save.
- **Testing: `pipelines-ready`** (`Testing/Lifecycle.cpp`, cs-test `config.py`/`outcome.py`). Recorded after the main menu
  once the step is not pending and no pipeline cache save is pending (`PipelineCache::SavePending`). `boot` exits there, so a
  lab warm-up warms the pipelines and saves them. The compile timeout covers shaders-ready -> pipelines-ready and the load
  timer starts at pipelines-ready, in the game and in the harness, since the first load now holds for the step.

## Evidence (RX 6600, stage `precompile`, runs in `C:/Modding/CS-AB/runs/1205-*-precompile-*`)

Cold = the stage's `pipelines-vulkan.bin(.binaries)` or `pipelines-d3d12.bin` deleted; the shader store stays warm.

| Run | Mode | Step | Builds at once | Main menu | World ready | Notes |
|---|---|---|---|---|---|---|
| sweep6600 (before) | native Vulkan, cold | 277 s before the menu | ~4.2 | after the step | - | |
| pc-vkcold1 | native Vulkan, cold, 8 wide | 123 s | 8.6 | 48.7 s | - | 5404 pipelines; held frames 1-1.2 s each |
| pc-vkcold2 | native Vulkan, cold, 6 wide (final) | 160 s | 6.6 | 50.9 s | 210.7 s | held frames 60 fps; shot fine |
| pc-boot1 | native Vulkan, warm | 0.86 s | 6.6 | 11.7 s | - | boot exits at pipelines-ready 12.5 s |
| pc-dxcold1 | native D3D12, CS file cold | 1.5 s | 8.2 | 10.5 s | - | AMD's own D3D12 cache (DxcCache, 1.5 GB) is warm: 0.21 ms per pipeline |
| sweep6600 (before) | guest, cold | 733 s before the menu | | after the step | - | |
| pc-gcold1 | guest, cold, boot at the menu | 596 s | 6.0 | 55.8 s | - | menu at 60 fps throughout; pipelines-ready 652 s |

- Correctness: pc-vkcold2 and pc-vkint2 (native Vulkan quick) and pc-dxq1 (native D3D12 quick, warm: step 1.2 s,
  world-ready 20.6 s) passed; their shots show the full scene (pc-dxq1's has the save's combat hit blur). pc-gcold1 stayed at
  the menu (Start On Save off) to keep guest away from its first-world device fault (sweep6600 defect 2).
- In pc-vkcold2 the load started at the main menu (autoload); its hold lasted 150 s, the step's rest, with 325 keys moved
  ahead because play asked for them. Saves landed every ~30 s during the step (binary file 60, 95, ... 168 MB).
- **Interrupted start keeps its work.** pc-vkint1 (cold, `run.timeout_s=105`, stopped 55 s into the step): two periodic saves,
  the stage kept a 77 MB binary file with 3689 entries. pc-vkint2 continued: 8595 pipelines made from the file, 1630 built,
  step 133 s against 160 s. The saving is smaller than the share of entries suggests: the step's slow builds (up to 5 s) come
  last, and those were what remained.
- The cold D3D12 driver cost could not be measured: AMD keeps a user-wide D3D12 cache that other leads' runs use, and clearing
  it would slow their D3D12 repros. sweep6600's cold 83 s at ~4.2 builds at once suggests about 55-60 s at 6.

## Decisions made (user away)

- **Menu first, the first load waits for the whole step** (task 3). Two options were open: the load waits only for its own
  pipelines (decision 383's promotion, the skip-key path) and the rest pop in during play, or the load waits for the whole
  step. I took the second as the default: the world never shows with objects missing, and the menu time is building time,
  so it is never slower than before. The skip key still gives the first behaviour. Building on demand without the step is
  not hitch-free on AMD (builds of 0.2-5 s).
- **6 of 8 workers, not 8.** 8 was 23% faster (123 s against 160 s) but held frames ran at about 1 fps, which would also make a
  menu during the step stutter. The frame-critical jobs' workers stay free.
- **30 s save cadence.** Each Vulkan save writes the whole binary file (up to ~170 MB native here) on the blocking lane; 30 s
  keeps that to a handful of writes per cold start and loses at most 30 s of building.
- **A new milestone** (`pipelines-ready`) rather than moving boot's exit to `main-menu` or `world-ready`: the main menu now
  comes before the step, and a world load would make warm-ups slower and riskier on this card.
- The binary file cap (256 MB, guest and native evicting each other) is crash6600's change (1 GiB on `fix/rx6600-crashes`);
  not touched here.

## Left

- Guest builds cost about 3.5x native's per pipeline (596 s against 160 s at the same width): DXVK's device and its own
  compiler threads. Not chased.
- With the skip key, play's promoted builds queued up to 13-15 s (pc-vkcold1's pump stats, `pipeline builds queued p50 13 s`):
  the 4 foreground runners were busy with stages and long builds. Only matters for skip-key loads.
- Cold native D3D12 not measured (AMD's shared driver cache, see above).
- A cs-test run started from a stage built before this change never records `pipelines-ready`, so its load timer does not run
  (the run timeout still does).
