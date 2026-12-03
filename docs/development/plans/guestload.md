# guestload: guest+sun-glare never loaded

Branch `fix/guest-sunglare-load`, from org_integration 60054c695. Defect entries in
[dclf-open-defects.md](../dclf-open-defects.md): "A load after a feature change held its loading screen until every startup
pipeline was built" (built, not confirmed) and "Guest draws no sun glare" (Graph-mode port gaps).

## Cause

- sunglare's three kill dumps (deleted since) showed no deadlock. The main thread ran engine code, and the render side kept
  rendering at 60 fps under the loading menu: `paused true, loaded false`, DCLF tables full. The last milestone was `held-frame`:
  DCLF's load hold (`LoadHold.cpp`) never released. Its log had no release or stall line.
- A probe in `LoadHold::OnFrameEnd` (removed) showed the hold counting frames normally, with objects waiting on pipelines and
  shadow pipelines, a draw family waiting (tree LOD and grass), and progress reset every frame because builds kept finishing.
  So no stall release (`kBuildStallMs`) could fire.
- The builds were the startup pipeline step (`PipelinePrecompile.cpp`): 1,622 keys from the manifest. Physical Sky off changes the
  Lighting programs, so every one missed the driver cache (95 s at full width). cs-test runs with background compilation
  (`CS_DISABLE_FEATURES`), so `XSEPlugin.cpp` does not wait for the step before the main menu and the load starts at once. The
  build pump (`BuildExecutor.cpp`) had one FIFO for pipeline builds, so play's builds for the loaded scene queued behind all
  1,622, and draw families requested after the step's keys came last.
- Before the fix the hold ended 0.1 s after `pipeline precompile: done` in both runs that finished: 1203-1036 `gl-repro` (hold
  84 s, step 95 s, longer timeout) and 1203-1043 `gl-quick-nops2` (guest+quick with Physical Sky off: hold 31.8 s, step 40.7 s).
  So it is not specific to sun-glare's steps or save. Any feature change that misses the pipeline cache does it.
- Why it repeated in the lab: a killed run saves no cache, and cs-test drops a slot's shader cache when another run updated the
  shared one during the run ("Shader cache: slot N's not kept"). So a cold combination can stay cold. Once one PS-off run
  finished and its cache became the shared one, guest+sun-glare loaded with a 0.8 s hold.

## Change

- `BuildExecutor`: a third, lowest queue, `BuildKind::Background`, and `BackgroundBuild`: a handle that queues the task as
  background and can queue it again as a normal pipeline build (`Promote`). Whichever queue reaches it first runs it once.
- The startup step's main and shadow builds use it (`MainPipelines.cpp`, `ShadowPipelines.cpp`). When play asks for a key the step
  asked for first (the lane's request drain), the build is promoted, or marked so that it queues normally when requested
  (its program still on its way). Forward, draw family and refraction builds stay normal: there are few of them, and every scene
  with trees or grass needs the families. The `pipeline precompile: done` line counts the keys moved ahead, and the build pump
  stats line shows the background queue.
- Users without background compilation wait for the step before the main menu, so nothing else is queued then and they see no
  change.

## Runs (C:/Modding/CS-AB/runs, stage `guestload`)

| run | build | config | result |
| --- | --- | --- | --- |
| 1203-1036 `gl-repro` | probe | guest+sun-glare | passed (longer timeout); hold 84 s, ended with the 95 s step |
| 1203-1043 `gl-quick-nops2` | probe | guest+quick, Physical Sky off | passed; hold 31.8 s, ended 0.1 s after the 40.7 s step |
| 1203-1048 `gl-fix-cold`, 1203-1052 `gl-fix-cold2` | fix | guest+sun-glare, Skylighting off too | never-loaded: a cold 1,200-variant shader compile (not pipelines) |
| 1203-1056 `gl-fix-cold3` | fix | the same, 420 s load timeout | passed; hold ended 3 s after the shader compile, while the step still built |
| 1203-1101 `gl-final` | fix | guest+sun-glare | passed; hold 0.8 s (warm) |
| 1203-1101 `gl-d3d11` | fix | d3d11+sun-glare | passed; reference |

Rings (mean luminance at 15-40 / 40-80 / 80-150 / 150-250 px from the sun, shot "sun"): d3d11 `gl-d3d11` 173.2 / 153.9 / 137.2 /
113.3 (sunglare's sg-nops3: 173.7 / 153.6 / 137.0 / 112.8); guest `gl-final` 177.5 / 147.9 / 119.2 / 93.3, the same in
`gl-repro` and `gl-fix-cold3`. Guest has the disc but no glare halo: it matches native before its glare client. Entered as a
separate defect.

## What is left

- Confirm the fix with a cold-pipeline load that has no shader compile: the hold should end well before
  `pipeline precompile: done`, with a "moved ahead" count above 0. The runs above could not show it cleanly: PS-off became warm,
  and the Skylighting-off combination was dominated by a cold shader compile.
- A cold shader compile under background compilation still holds the load for minutes (`gl-fix-cold*`: DCLF's on-demand SPIR-V
  stages waited 75 s behind Community Shaders' compile). Not chased.
- cs-test: a slot's cache is dropped when another run updated the shared one, so a cold combination stays cold. Merging the
  slot's new entries would end the repeat. That is tooling, outside this branch.
- Guest draws no sun glare (defect entry).

## Proposed decision-log line

guestload (2026-12-03): the startup pipeline step's builds queue behind play's and are promoted when play asks for their key, so a
load after a feature change (cold driver cache, background compilation) waits only for its scene's pipelines, not all 1,622.
