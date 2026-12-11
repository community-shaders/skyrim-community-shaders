# FlickerScope: an instanced, reprojected A‑B‑A flicker detector

## Context

The fork has two automated flicker modes, and neither works well:

- **`burst`**: `ScreenshotBurst`, `Features/Screenshot/Burst.*` and `ScreenshotFeature::StepBurst`, scored offline by `tools/cs-test/cstest/flicker.py`.
  - It reads back and PNG-encodes every frame of a fixed window. You have to know in advance when the flicker will happen, and it uses a lot of disk.
- **`flicker-watch`**: `ScreenshotBurst::Observe`, `Burst.cpp:236`.
  - It reads back the **full frame** every frame (up to 60% of frame time in guest mode) and reduces it on the CPU to a 240×135 luma grid.
  - It tests 1–2 frame holds over a 6-frame window.
  - It **drops every event while the camera moves** (`kFast`, `CameraReturned`). This is one reason it misses real flicker.
  - It has a single luma channel and no per-region noise model, so foliage and TAA noise get through.

The replacement is a self-contained module. You point an instance at any per-frame texture. Each instance:

- keeps a short sliding window of that texture on the GPU and aligns the window to one view by reprojection;
- runs a return-to-baseline (A→B…→A) test per pixel, then gates the results per cell against a learned noise floor;
- reads back almost nothing while nothing flickers, and only small crops of the affected rects when something does;
- writes events with keys that let two runs be lined up and diffed.

## Algorithm (with sources)

The core test comes from film-restoration "dirt and sparkle" detection.

**Return-to-baseline test.** Kokaram's Spike Detection Index (SDI), plus Schallauer's return-to-baseline condition (see the BMVC 2005 survey, bmva-archive.org.uk/bmvc/2005/papers/25). For a hold of h frames starting at s, with baseline frames b = s−1 and a = s+h:

```
spike(h) = min_{i∈hold} min(|x_i − x_b|, |x_i − x_a|)   − |x_b − x_a|   − unsteady
           (same sign on both sides required: SDIp)
unsteady = max(|x_b − x_{b−1}|, |x_{a+1} − x_a|)      (motion just outside the hold, as the old watch does)
```

Monotonic change, such as a pan, a walk or an exposure fade, gives |x_b − x_a| ≥ the in-hold differences, so the spike is ≤ 0. Only something that leaves and comes back scores. Holds run h = 1..H, with H set per instance (default 3, at most 8).

**Alignment (reprojection, from day one).** Every frame in the window is warped into the view of the frame under test, c.

| Mode | How it aligns | Use for |
|---|---|---|
| `mv` (default) | Backward samples chain motion vectors through the stored MV ring: c→c−1→c−2. Forward samples invert the next frames' MVs by 2–3 fixed-point iterations (the standard inverse-warp trick). | Main scene |
| `camera` | Depth plus the stored per-frame view-projection. Exact for static geometry. | Fallback, and as a check on MVs |
| `none` | No warp | Sources with no meaningful MVs, such as shadow maps, UI and cube faces |

- **Disocclusion.** Compare the reprojected depth with the stored depth of the target frame. On a mismatch the pixel is marked *unknown*, never *changed*. A cell whose valid fraction falls below a minimum is skipped for that frame.
- **MV sanity.** In `mv` mode, each frame also gets a cheap global camera-only residual on a coarse grid. If the MV-aligned residual is large but the camera-aligned residual is small, the event is reported as `reprojection_suspect` rather than dropped. Broken MVs are themselves a bug worth seeing.

**Difference function.** Per pixel, on a lightly prefiltered (2×2 box) analysis-resolution image, weighted YCoCg distance: luma plus ½·chroma. The prefilter absorbs TAA jitter. Cell features also keep the luma gradient energy, so the event can be labelled: a mostly luma/contrast change (shadow) versus a structure change (geometry). This follows the split between SSIM's terms.

**Per-cell noise floor.** This is the SuBSENSE / MOG2 idea reduced to two numbers per cell, kept in a persistent GPU state texture:

- an EMA of the aligned 1-frame residual;
- an EMA blink rate: how often the cell crossed half the threshold recently.

A cell flags when `spike > max(absFloor, ratio · noiseEMA)` and its blink rate is below a cap. A cell that blinks often (foliage, particles, water) raises its own floor and goes quiet. A static distant tree that pops out and back for one frame has a low floor and fires. That is the known load-flicker case. Using a ratio rather than an absolute floor lets a tree vanishing still fire over its own sway.

**Spatial and temporal gates** (CPU, on the tiny flagged-cell list):

- connected components with 8-neighbourhood, with a minimum area that depends on spike strength (a strong small spike may be one cell; a weak one needs several);
- isolation: if the same cells fired within the last N frames, they are treated as periodic and folded into the noise floor, not reported;
- one event per (component, c). Of the holds that fired, keep the one with the best spike.

**Full-frame classes.** A reduction over the analysis image gives mean luma, a 16-bin histogram and the flagged/valid fraction. A global A‑B‑A on mean luma, which needs no reprojection, follows the ITU-R BT.1702 flash definition. Events are classified as:

- `blank` (near-black or constant frame);
- `flash` (global luma A‑B‑A);
- `widespread` (more than X% of valid cells flagged: broken geometry, upscaler);
- `local`.

## Architecture

### Module layout (isolated)

- **`src/FlickerScope/`**, namespace `FlickerScope`. It does not depend on any Feature and is reached only through the hooks below.
  - **`FlickerScope.h`**: the public API: `Desc`, `Analyzer::Create(Desc)`, `Stop()`, `Stats()`, and a registry of named instances.
  - **`Analyzer.cpp`**: one instance's frame-anchor client, built with `RenderGraph::AnchorPasses::Builder`. Each `PassDesc` carries its own anchor (`FrameAnchors.h:220`), so a single client spans two anchors:
    - at the motion source's anchor (after `DepthDone`/`Prepass`, where MV and depth are valid): copy MV and depth into the instance's ring at analysis resolution;
    - at the color source's anchor (default `Capture`, the pre-UI clean scene that `ORGScreenshot::SnapshotCleanScene` already provides): downsample color into the ring, run the detect and emit compute passes, and copy into the readback ring.
  - **`Core.h/.cpp`**: pure C++ with no CS, ORG or D3D includes. It holds the CPU gates, event assembly, keys, JSON and dHash. This is the code to unit-test and replay offline.
  - **`Commands.cpp`**: registers the test steps through `Testing::RegisterCommand` / `RegisterFeatureCommand` and reports through `Testing::SetReport`.
- **`package/Shaders/FlickerScope/`**: `Ingest.cs.hlsl` (downsample and prefilter; global stats), `Detect.cs.hlsl` (reproject, A‑B‑A test, noise-floor update, compaction to an append list), `Emit.cs.hlsl` (writes crop tiles into the readback buffer).
- **Integration points in CS** (the only edits outside the module):
  1. `Testing::OnFrameEnd` (or the line next to it in `Hooks.cpp`) calls `FlickerScope::OnFrameEnd()`: it polls readbacks and feeds the worker.
  2. One line in `src/Testing/Commands.cpp` calls `FlickerScope::RegisterCommands()`.
  3. Shader registration and CMake sources.
  4. `CS_FLICKERSCOPE_*` switches are listed in `src/Testing/SwitchRegistry.cpp`.

  All of it sits under `#if !defined(CS_RELEASE_PROFILE)`.

### Instance description

```cpp
struct Source  { FrameAnchors::Anchor anchor; std::variant<EngineTarget /*RE::RENDER_TARGETS*/, PublishedId, CleanScene> texture; };
struct Motion  { enum Mode { Mv, Camera, None } mode; EngineTarget mv, depth; FrameAnchors::Anchor anchor; };
struct Desc {
  std::string name; Source color; Motion motion;
  uint32_t maxHold = 3;  float analysisScale = 0.5f;  uint32_t cellPx = 8;   // cell size in analysis pixels
  float absFloor, ratio, blinkCap;  uint32_t minArea, isolationFrames;
  uint32_t tileBudget = 64;  uint32_t cropTilePx = 32;                       // crops per frame, full-res tiles
  std::filesystem::path outDir;  bool fingerprint = true;  bool dumpFeatures = false;  Injector injector;
};
```

Each instance declares its own client id, `FlickerScope.<name>`, and owns its resources. All resources are named `FlickerScope::<name>::<Resource>` (`Util::SetResourceName` convention). Instances share one worker thread.

### GPU memory and data flow (per instance)

- **Analysis ring.** W = H + 4 slices of color (analysis resolution, RGBA8), linear depth (R16) and MV (RG16F). At half resolution of 1080p with H = 3, that is about 7 × (2 + 1 + 2) MB ≈ 35 MB.
- **Crop ring.** W slices of full-res color, for crops only. At 1080p that is about 7 × 8 MB; `cropScale` can reduce it.
  - **Lag.** The frame under test is c = T − (H + 1), so frames c−2 … c+H+1 are all present when the detect pass runs at frame T.
- **Readback without a long ring.** The detect pass compacts flagged cells into an append list. In the same frame, `Emit` copies the dilated flagged tiles of frames c−2 … c+h+1 straight into the host-visible readback buffer, up to `tileBudget`. A `widespread`, `flash` or `blank` event emits one ¼-resolution thumbnail per involved frame instead.
  - Crops therefore never wait on CPU latency, and no long ring is needed to survive the readback delay.
- **Readback buffer.** A small header (counts and global stats, about 128 B), the cell list, and the tile payload. A ring of about 8 buffers, reused from the pattern `ORGScreenshot` uses (`org::Buffer::CreateShared(Readback)`).
  - The CPU reads a few hundred bytes per frame while nothing flickers. Payload bytes are written only for flagged tiles.
- **Persistent state.** One texture per cell holding the noise EMA and blink EMA.

### CPU worker, outputs and cross-run association

- **Output directory:** `<run>/flickerscope/<name>/`. It holds nothing until an event, apart from the optional fingerprint stream.
  - `events.jsonl`: one line per event, with:
    - `id`, `kind`, `hold`, `spike`, `ratio_over_floor`;
    - `rect_px` and `rect_norm`;
    - `frames[{role, present, render_frame, snapshot}]`;
    - `path_key`;
    - `dhash_b`, `dhash_a`;
    - `luma_vs_structure`, `reprojection_suspect`, `valid_fraction`.
  - `e<id>/<role>.png`: crops of the merged rect (padded tiles) for each involved frame.
  - `fingerprint.bin`: 8 bytes per frame, a 64-bit dHash of the whole analysis frame, plus the snapshot id. About 1 MB per 30 minutes. Used only to align runs.
- **`path_key`.** The flightpath test's own progress or time parameter when a camera-path step is running. Otherwise the snapshot id relative to the step's milestone (`at = ...`), which cs-test already anchors steps to.
- **`id`.** A hash of (quantized `path_key`, rect center on a 16×9 grid, kind).
- **`tools/cs-test/cstest/flickerdiff.py`.**
  1. Aligns two runs: by `path_key`, or by sequence alignment of the fingerprint streams when frame counts drift.
  2. Matches events greedily, scoring frame distance ≤ 2, rect IoU and the Hamming distance of `dhash_b`.
  3. Reports **deterministic** events (in both runs), **run-A-only** and **run-B-only**.

### Test steps

- `do = "flicker-scope"`, `arg = "<name>[:source=clean|<target>][:anchor=..][:motion=mv|camera|none][:hold=3][:record]"`.
- `do = "flicker-scope-stop"`, `arg = "<name>"`.
- Several instances can run at once. Example: the clean scene with `mv`, plus a shadow-map target with `none`.
- Harness gating: `[expect.flicker_scope] max_events`, `kinds`, and an optional `deterministic_vs = <run>`. These go in `tools/cs-test/cstest/` next to `flicker.py`, with README sections.

## Phases

1. **Skeleton and detection, with no crops.**
   - Module, `Desc`, client with ingest and detect, the append list, readback, the CPU gates and `events.jsonl`, the `flicker-scope` step.
   - `Core` unit tests, or offline replay through `dumpFeatures` if there is no C++ test target.
2. **Reprojection modes.** `mv` (chain and inverse), `camera`, `none`, disocclusion, the MV sanity flag.
3. **Crops and association.** The `Emit` pass and thumbnails, the fingerprint stream, `path_key`/`id`, `flickerdiff.py`.
4. **Injector, then tuning.**
   - Injector (debug, per instance). It modifies only the instance's *analysis copy*, never the presented frame. A seeded schedule of artifacts at known frames and rects:
     - a blank frame;
     - a global flash;
     - a rect vanishing for 1..H frames;
     - a small 8×8 blip;
     - a "shadow drop" (a luma scale inside a rect).
   - It writes `injected.jsonl`. The scorer reports recall, precision and localisation IoU.
   - Tune thresholds on: the existing **camera flightpath test** that reproduces several real flicker sources (the implementing session knows which config); clean scenes with heavy foliage and wind; NPC animation and combat; the `mouse sweep` camera paths.
5. **Migration.**
   - Port the `[expect.flicker]` users (for example `dragonsreach-bursts.toml`, `flicker*.toml`) to `flicker-scope`.
   - Compare against `burst`/`flicker-watch` on the same runs.
   - Once the new system is better on recall and false positives, delete:
     - the burst/watch code (`Burst.*`, and the burst/watch parts of `ScreenshotFeature` and `Testing/Commands.cpp`);
     - `flicker.py` and `revisit.py`;
     - their tests and README sections.
   - Keep `ORGScreenshot` (single shots still use it).

## Reused code

- `RenderGraph::AnchorPasses::Builder` with `Dispatch`, `Copy` and `Clear` (`src/RenderGraph/AnchorPasses.h`), and `FrameAnchors::ClientDesc`/`PassDesc` (`src/RenderGraph/FrameAnchors.h`). Example ports: `ORGCloudShadows.cpp`, `ORGScreenSpaceShadows.cpp`.
- The clean-scene source and readback-ring pattern: `ORGScreenshot` (`src/Features/Screenshot/ORGScreenshot.h`). Use the source import logic of `ScreenshotFeature::SelectCaptureSource` (`ScreenshotFeature.cpp:305`).
- Camera per frame: `Snapshot::FrameCamera::Main()` (`src/Snapshot/FrameCamera.h`). Frame ids: `State::frameCount`, `Snapshot::CurrentId()`, `RenderGraph::FrameClock`.
- Testing API: `RegisterCommand`, `SetReport`, `RunDirectory()` (`src/Testing/Testing.h`). Switches: `Switches::Value` plus `SwitchRegistry.cpp`.
- Event JSONL, PNG writing and the per-frame upscaler trace: borrow from `ScreenshotBurst::RecordEvent`/`EventPng` (`Burst.cpp`) before deleting them.

## Verification

1. **Build.** `./BuildDevFast.bat`, then shader validation with `hlslkit-compile` on `package/Shaders/FlickerScope/`, and `hlslkit-buffer-scan`.
2. **Injector recall and precision** on a static scene, a camera sweep and the flightpath. Targets:
   - at least 95% recall on blank, flash and vanish with h ≤ H;
   - at least 80% recall on small blips while the camera moves;
   - fewer than 1 false event per minute in the foliage and wind scenes.
3. **Real flicker.** The flightpath test reports the known flicker sources. Record which the old `flicker-watch` missed.
4. **Determinism.** Run the flightpath twice: `flickerdiff.py` marks the real sources as deterministic. With the same injector seed, 100% of injected events match.
5. **Cost.**
   - GPU time of FlickerScope's passes under 1 ms at 1080p, measured with `GpuCounters`/`FrameRecorder`.
   - Readback under 1 KB per frame when idle.
   - The output directory empty apart from the fingerprint file when there is no flicker.
6. **Isolation check.** `git diff --stat` outside `src/FlickerScope/`, `package/Shaders/FlickerScope/` and `tools/cs-test/` touches only the integration lines listed above.

---

# Implementation notes (lead flickerscope, 2026-12-10/11)

Branch `feat/flickerscope` from becd8aeb12 (decisions up to 524). The plan above is the user's; this part records what was built,
the decisions taken where the plan was underspecified for this codebase, and the measurements.

## Layout as built

- `src/FlickerScope/`: `FlickerScope.h` (Desc, Start, Stop, OnSceneReady, RegisterCommands), `Analyzer.cpp` (the graph client per slot,
  the commit, the injector), `Core.h/.cpp` (pure C++: readback layout, gates, keys, JSON, feature dump records), `Output.h/.cpp` (one
  worker thread per instance: decode, gates, files), `Commands.cpp` (the steps).
- `package/Shaders/FlickerScope/`: `Common.hlsli`, `Reset.cs.hlsl`, `Ingest.cs.hlsl`, `Detect.cs.hlsl`.
- `tests/FlickerScopeCore/`: the Core gates as a ctest, and `--replay <features.bin>` (offline replay of a run's dump).
- `tools/cs-test/cstest/flickerscope.py` (summary, injector scoring, `[expect.flicker_scope]`), `cstest/flickerdiff.py`,
  configs `flickerscope-static.toml`, `flickerscope-sweep.toml`.
- Integration lines: `Testing/Commands.cpp` (RegisterCommands), `Features/Upscaling.cpp` (the tap), `Frame/RecipeTable.h` (client names).

## Decisions

1. **One anchor, FrameGeneration.** The UI stage's FrameGeneration step is where kFRAMEBUFFER holds the finished scene before the UI
   (ORGScreenshot's clean copy and the hudless copy read it there), and the main depth and motion vectors are still the frame's
   (frame generation reads them there). So colour, depth and motion are ingested in one client at one anchor; the plan's two-anchor
   client (DepthDone + Capture) is not needed. An engine target source is read as it stands after the ImageSpace chain.
2. **Own copy of the source.** Each instance copies its source into its own `Current` texture (a gated Copy) and samples that. The
   Screenshot feature's clean scene is copied only while a capture asks for it, so reusing it would couple the module to that feature;
   and the swap chain's image is not sampled through an SRV.
3. **Fixed slots.** The recipe names every client a step holds, so four slot clients `cs.flickerscope.0`..`3` are named at the
   FrameGeneration step (a constexpr table: the names are there in Release too, where nothing registers them). An instance takes a free
   slot; its registration key is the instance's serial (an Observed value), so a start or stop is a frame revision.
4. **The tap.** `FlickerScope::OnSceneReady()` runs the FrameGeneration anchor after `SnapshotCleanSceneOnGraph()` in Upscaling's
   Main_PostProcessing hook, when an instance's registration is drawn. That line and the recipe names are integration points the plan
   did not list. There is no OnFrameEnd hook: readbacks are read in the instance's own commit, and no `CS_FLICKERSCOPE_*` switch:
   every setting is a key of the step's arg. Steps run at Present, which in native-vulkan is not the thread that owns rendering,
   while the slots' declarations and Observed serials are render-thread state: `Start`/`Stop` queue a request and `OnSceneReady`
   applies it (a failed start is logged there and frees its name). The exit report finishes the files from whichever thread it runs on.
5. **Reference view b.** Every role is aligned to b = s - 1 (the frame before the hold), not to the first held frame: when the held
   frame is the broken one (a tree gone), its depth is the background's, and aligning to it would mark the event unknown. Baselines
   (b - 1, b, a, a + 1) are depth-tested against b; held frames are not (a flicker may change depth).
6. **Readback.** ORG's RunReadback **part** scheme, one part: the list whole, a 192-word header (768 B: counts, stamp, newest
   frame's luma sum, dark count, 16-bin histogram, 9x8 dHash grid) and 2048 32-byte items (66,304 B). The commit stamps the run
   (`Commit`, the Stamp in the latch) and takes the newest harvested copy (`Take`); `executed` marks the run submitted. The list
   scheme was tried first and never read anything: the UI stage commits on its staging run, `MoveStagingRun` moves only part
   readbacks' commits, so the list's region was the staging lease's while the recording copied into the real run's. Reading the
   real run's region from the commit is not safe either (the copy's last run may still be in flight until the stage takes the
   ticket). The part harvest happens in that move, after the copy's last run is done. Cost: the GPU copies 66 KB a run and the
   host memcpys it at the harvest; the gates read the header and `count` items (about 1 KB a frame in the static and sweep runs).
   An ORG fix (list commits following `MoveStagingRun`) would let the list scheme work in a staged stage; not done here (submodule).
7. **Cell score.** A cell's score is its best 4x4 quadrant's mean positive spike, so a small blip that straddles cells still scores;
   its noise floor is the same statistic of the aligned 1-frame residual (b - 1 to b). A cell first measured takes its residual as
   its floor; the first `warm` tested frames only learn floors.
8. **No SDIp sign test.** The weighted YCoCg distance is a metric: by the triangle inequality min(D(i,b), D(i,a)) - D(b,a) > 0
   already requires the held value to be away from both baselines and the baselines close.
9. **Keys.** `path_key` is game frames since the instance started. Events also carry the camera's eye; flickerdiff aligns a flight
   by the eye (each frame of A to B's nearest-eye frame from fingerprint.bin), a still scene by `path_key` or the dHash stream.
   The fingerprint record is 32 bytes (dHash, serial, snapshot, eye x and y), about 3.5 MB per 30 minutes at 60 fps.
10. **Graph modes only.** D3D11 is the visual reference and is being removed; `flicker-scope` fails the step outside the graph modes.
11. **Frame-level events veto their neighbours' local events.** A baseline that is itself an outlier breaks the return-to-baseline
    test: with b blank, D(b, a) falls to a's luma and stops cancelling the reprojection error between the hold and a, so textured
    ground scored in every window next to an injected blank or flash (26 of the 32 false events of the first sweep run). The gates
    hold each local event back for maxHold + 2 tests and drop it when a blank, flash or widespread event covers any frame of its
    window, before2 to after2 (`dropped_baseline`). The same applies to a real 2-frame blank. Local events come out 5 frames late.
12. **Association.** One window's flagged cells can form several components (a shadow's edges, the two ends of a quad), each
    an event of its own. Components whose cell boxes are at most `mergeGap` (2) cells apart are joined (union-find) into one local
    event, whose box spans them. The scorer counts a leftover local event that touches an injected artifact and whose test serial
    is within the artifact's hold as a fragment, not a false event.
13. **Crops.** Ingest also writes the newest frame's RGB into a 16-slot `CropRing` (RGBA8). Once a readback flags a window, the
    CPU asks for up to 4 windows a run (`PlanCrops`): the `Crop` pass packs the event's rect from up to 7 roles (before2 to
    after2) into 64x36 tiles in a crops buffer with its own part readback, stamped only when there are requests. The output
    worker holds each event until its crop arrives (or 12 frames go by) and writes a 2x PNG strip next to events.jsonl
    (`crop` key). That's how the sweep scene's real flickers below were identified.
14. **minRatio.** A local event's strongest cell must pass its threshold at least 2x (`minratio=`). The weak false events of
    the sweep runs scored 1.09 to 1.98x; a replay of fs-sweep6rec's feature dump shows the gate costs no injected blip. An
    absolute `strongSpike` bypass was tried in replay, made no difference, and is off (1e9).
15. **Moving objects are out of scope (no motion veto).** In a fight, swinging weapons, arms and their shadows crossing still
    ground are true per-pixel A-B-A patterns: 1094 local events a minute in a 30 s fight. A per-pixel veto (motion vector
    against the camera-only motion of the pixel's surface, in role 1 and the hold) plus a coarse moving-cell grid that dropped
    local events next to moving pixels took that to 0, but it also marked most still pixels as moving in the sweep and static
    scenes, so valid cells fell to about 3% and every local injected artifact was missed. The user then ruled combat out as a
    signal (moving actor and spell-light shadows are expected noise), so the veto was reverted, not debugged, and the combat
    config dropped. The flight is the scene to judge on.
16. **Validity counters.** summary.json's gates carry `valid_cells` and `raw_flagged`, summed over the tested frames, so a run
    with no events can tell "nothing flickered" from "nothing was testable".
17. **Camera matrix orientation.** The detect pass applies matrices to column vectors (dot with each row). `FrameCamera::RowMajor`
    returns the engine's row-vector form (clip = p M), so the camera sample transposes it. Before that fix the inverse put every
    pixel about 5.7 units from the eye: the still and rotating test scenes passed the depth test by accident (the whole scene
    within the 4-unit tolerance), and any translation failed it. Cellfly runs A and B tested 0.2% of their cells (17 of 8160 a
    frame) and found nothing, and so did flicker-watch. A one-leg flight with the fix tests 72% of its cells (mv) and 75%
    (camera). Every result before the fix that depends on alignment under translation is void; the static and sweep scenes
    were rerun.

## Measurements (after decision 17)

Runs under `C:/Modding/CS-AB/runs/`, native Vulkan, 1920x1080, analysis scale 0.5, default tuning.

| Scene (run) | Events | Injector recall | Per kind (found/injected, IoU) | False |
|---|---|---|---|---|
| static, 60 s (`1211-020125-...-fs-static7`) | 61 | 0.968 | blank 18/18, flash 10/10, vanish 13/13 (0.72), blip 7/9 (0.15), shadow 12/12 (0.83) | 0 |
| camera sweep, 50 s (`1211-020003-...-fs-sweep8`) | 90 | 0.935 | blank 27/27, flash 15/15, vanish 16/17 (0.73), blip 13/17 (0.17), shadow 15/16 (0.83) | 3 |
| cellfly flight, 270 s (`1211-020319-...-fs-flyinj2`) | 1240 | 0.834 | blank 118/118, flash 102/103, vanish 83/93 (0.73), blip 35/96 (0.14), shadow 73/83 (0.75) | (real flicker unscored) |

- **Targets.** Blank, flash and vanish reach 95% in the still and sweep scenes; vanish is 89% on the flight. Blips while moving
  reach 76% (sweep) and 36% (flight), short of 80%. They're 8x8 display pixels, a quarter of a cell at scale 0.5: 37 of the
  flight's 96 never pass the GPU threshold, and loosening the CPU gates in replay finds at most 50 while doubling the events. At
  `scale=1` the flight finds 58 of 87 but makes 1676 events a minute (7x), so scale 0.5 stays.
- **Foliage and wind** (`1211-021418-...-fs-scenes1`, meadery, sky, Riverwood, Whiterun, Dragonsreach, 108 s): 35 events. About
  17 are wind-blown leaves near the camera (about 11 a minute against the target of under 1), about 11 come at loading screens
  and cell changes, and about 5 are post-load pop-ins. flicker.py's bursts in the same run flagged 0 flickering tiles in every
  scene. Leaves in wind, like weapons in a fight (decision 15), move in the scene; that needs a working motion veto.
- **Cellfly, real flicker** (`1211-014433-...-fs-cellfly-c`, `1211-014941-...-fs-cellfly-d`): 1025 and 1130 local events in
  270 s; flicker-watch on the same frames: 0 and 0. In 30 sampled crops: about 17 are objects that enter by distance drawn opaque
  for one frame and then fading in from 0 (a DCLF defect, now in `dclf-open-defects.md`), about 8 are thin branches passing near
  the camera (physical), and about 5 are other (a one-frame shadow band on snow, as in the sweep scene's dark band; a dark
  rectangle on a cliff; a particle-like blob). flicker-watch missed all of them.
- **Determinism** (flickerdiff, aligned by eye): 494 events in both runs, 531 only in C, 636 only in D. The pop-ins follow
  streaming timing, which varies between runs; the same instance on a recorded run replays exactly (the core tests).
- **Cost** (`1211-004506-...-fs-cost1`): detect 0.127 ms, ingest 0.033, copy 0.011, reset 0.004, readback 0.005: about 0.18 ms
  a frame at 1080p. Readback: the GPU copies 66 KB a run, and the host reads 770-1300 B a frame (under 1 KB when idle).
- **Validation.** Every shader compiles with fxc (cs_5_0) and DXC (SPIR-V, Vulkan 1.3, bindless; DXIL). hlslkit's validation
  config lists only game shaders and has no ORG bindless compute entries, so it doesn't cover these.
- **Phase 5 not done.** FlickerScope's recall is far better than flicker-watch's (it finds the flight's real flickers, where the
  watch found none), but its false events aren't lower: thin near geometry in a flight and leaves in wind both trip it. The
  brief requires both, so `burst`, `flicker-watch`, `flicker.py` and `revisit.py` stay.
