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
