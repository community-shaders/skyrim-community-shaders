# cpu-stalls: hitches in normal play

Lead `cpuperf`, branch `perf/cpu-stalls` (base `1ce96a5c1b`), stages `cpuperf` (the base) and `cpuperf-fix` (the fixes).
RTX 5080, Ryzen 7 9800X3D, 1920x1080 lab slot, /O2 builds (`tools\lab-build.cmd`), native Vulkan. One run at a time on a
quiet machine.

## 1. The answer in plain terms

- **The flight now has 27 updates over 25 ms instead of 142, and none over 100 ms.** Two causes made up nearly all of the
  hitches on the game thread:
  - The simulation lane's idle join, a thread interaction: 94 of 142 hitches. Fixed.
  - DCLF's structure work in each cell detach, on the game thread: 30 of 142. Cut by a quarter. What is left needs a
    redesign (section 5).
- **The render thread had no hitch of its own in steady play.** Its frame gaps stayed under 25 ms, apart from one 29.7 ms
  record in the final run. What the user saw as freezes were game-thread stalls: the render thread kept presenting the
  same snapshot.
- **Pipeline compiles are their own category** (section 3):
  - Every flight saw on-demand builds of water pipelines because the precompile never recorded deferred-range keys. Fixed:
    none in the final run.
  - A cold pipeline cache (any change to the device configuration, `DXVK_DEBUG` among them) costs 170 play builds and a
    168 ms render stall. This is a harness artifact, not a play stall.
- Also in scope:
  - BasicRHI's `timelinesMutex` now stays out of the semaphore calls. That was needed for GPU-AV, not for speed: contention
    in play was under 1 ms/s.
  - DCLF's `FoldAnimatedParts` is bounded.

## 2. Method

- **Flight:** `tools/cs-test/configs/cpuperf-fly-plain.toml`, cellfly's path and pinned scene without its shot bursts and
  fade track.
  - DXVK's hang markers are off, as in play.
  - A `start` mark and a `fly-end` mark bound the window: `fly 1:2500:1500:random:1:6`, 270.7 s and about 16200 updates.
  - The random path is seeded, so every run flies the same segment. The structure walk counts matched to the geometry
    between runs (section 4.2).
- **Variants:** `cpuperf-fly.toml` adds Tracy (`[profile] tracy`). `cpuperf-fly-uprof.toml` adds AMD uProf time-based
  sampling with call stacks.
- **Stall probe (`cs.stall_probe`):**
  - `stall-updates.csv` holds one row per game update with the engine's and CS's parts, and `cs_slow` for CS steps of 4 ms
    or more.
  - `stall-renders.csv` holds one row per Present with the render parts.
- **Inventory:** an update over 25 ms is attributed to its largest part.
  - A *visible freeze* is two snapshot changes at the Present more than 50 ms apart: the user sees a frame repeat.
  - Teleports and loads are outside the window (the window starts after the load and its world-ready).
- **Tracy:** the harness's Tracy reduction (`csvexport -u` over about 145M zones) runs out of its 600 s timeout on a 277 s
  capture. Captures were therefore taken with `tracy-capture` attached at the start mark, and read with filtered exports.
- **Temporary handler timers:** two runs (`cp-diag4` to `cp-diag6`) carried a timer in DCLF's child-edit handlers and in
  `NoteStructure`'s parts, written to `cs_slow`, to split each cell detach. The timers are not committed.

## 3. Pipeline compiles during play (their own category)

**Cold cache, harness artifact (`cp-base1`).** The first capture set `dxvk.debug = ""`, which changes the enabled device
extensions and features.
- BasicRHI keys its pipeline cache file by `deviceConfigurationHash`, so the run used a new, empty
  `pipelines-vulkan.dev2764a068f5ab187d.bin`.
- DCLF's precompile built its 1116 keys in 11.6 s, and play then built 172 pipelines on demand (120 Lighting, 44 Effect,
  6 Water, 1 SPIR-V).
- `BuildMain` took up to 3.5 s. Up to 10 build threads took the workers, the frame-critical culls waited, and the render
  thread stalled in `CS.DCLF.Cpu.AwaitBatch` / `RowsWait`: 90 frames over 25 ms, max 168.7 ms, most in the first 13 s.
- Not counted as play stalls: a user's cache is warm after the first session on a configuration. Two risks remain:
  - Any setting or driver update that changes the enabled extensions empties the cache for everything. See the redesign
    notes.
  - Play builds widened to the background pool (`BuildExecutor`, bfe5247760) can take the workers from the frame-critical
    culls when many queue at once.

**Warm cache, every flight (`cp-base2`): 13 on-demand builds.**
- **7 Water deferred-range pipelines, missing from the precompile's key set.** `TryRequestDeferred` never recorded its keys
  in the manifest (`dclf-pipelines-vulkan.txt`), so every run built them again.
  - Fixed in `bd761831e5`: deferred-range keys are recorded under a `deferred-` tag with their winding, and the precompile
    requests them.
  - `cp-fix1` recorded them, and `cp-fix2` precompiled 6 deferred-range keys. The one water key built in `cp-fix2` (pass
    1E) had not been seen in `cp-fix1`; it is in the manifest now.
  - `cp-final` precompiled 7 and built none on demand.
- **6 Lighting pipelines, first sightings.** Facegen, hair and glowmap variants the random path had not drawn in an earlier
  run.
  - They differ from the nearest recorded key in one pass or pixel bit (for example `0x400000`).
  - Each run saw different ones and recorded them, so they are first sights, not a key mismatch or a cache miss.
  - A shipped manifest built from a long tour would cover them for users (`0 shipped` in every run here).

## 4. Inventory and fixes

### Game thread, updates over 25 ms by dominant part

| Category | Kind | cp-base2 | cp-final | Notes |
| --- | --- | --- | --- | --- |
| WaitForFrameJobs / `cs.main_tick` (idle join) | thread interaction | 94 (part p50 11.2, max 33.4 ms) | 1 | 4.1 |
| TES grid update / Cell detach | thread-local, DCLF + engine | 30 (update max 110.6 ms) | 22 (update max 71.8 ms) | 4.2, 5.1 |
| `cs.pace_wait` after an overrun | consequence | 8 | 0 | follows the idle joins |
| job 0: Partial Terrain Manager Update | engine job | 6 | 2 | engine |
| `cs.game_frame` | CS | 2 | 2 | 2.5-10.5 ms parts, scattered |
| job 3: Cell animations / Ragdoll post physics | engine job | 2 | 0 | |

| Flight totals | cp-base2 | cp-fix2 | cp-final |
| --- | --- | --- | --- |
| Update p50 / p95 / p99 / max (ms) | 16.6 / 20.7 / 24.6 / 110.6 | 16.7 / 17.1 / 18.7 / 94.4 | 16.7 / 17.1 / 18.2 / 71.8 |
| Updates over 25 / 33 / 50 / 100 ms | 142 / 46 / 15 / 1 | 40 / 19 / 9 / 0 | 27 / 18 / 4 / 0 |
| Snapshot age at Present p99 / max (ms) | 27.1 / 106.3 | 25.5 / 100.6 | 24.4 / 79.6 |
| Visible freezes (gaps over 50 ms), max | 21, 122.6 ms | 17, 110.5 ms | 14, 91.8 ms |
| Render gaps over 25 ms, max | 0, 23.9 ms | 6, 44.9 ms | 1, 29.7 ms |
| On-demand pipeline builds | 13 | 7 | 0 |

`cp-fix2` has the idle-join fix only. `cp-final` has every fix. The render gaps over 25 ms are each one `r.record`, an
isolated slow record with no pattern across runs.

### 4.1 The idle join (fixed, `fec4a0e052`)

- MainTick's idle callbacks run only on a tick with no engine job beside the main thread. They are:
  - the snapshot retire queue's engine lane;
  - the engine draw families' setup;
  - the VRAM budget, Bink and the editor.
- A simulation lane that steps every pass always has a fresh tail beside the frame-job tick. So no tick was ever idle, and
  after `kIdleStarvedMs` (100 ms) `IdleJoin(true)` waited for that tail.
- A timer on the decision (`cp-fix1-uprof`) counted 2429 joins of 1 ms or more over the flight: about 9 a second, p50
  1.4 ms, max 31.4 ms, 5.1 s in all. Every main tick over 8 ms included one.
- **Fix:** the lane pass start has just joined the last tail (`Tail::Join(LanePass)` in LaneSites' ClearLists) and starts
  no engine job before the frame jobs. `MainTick::RunIdle()` runs the idle callbacks there, and the tick skips them for
  that update.
- The joins of 1 ms or more fell to 3 (9 ms in all).
- The retire queue now drains every pass and so in small batches: its slow drains fell from 64 to 2.
- The one 70 ms drain left (7356 entries) is paused, at the load before the flight.

### 4.2 The cell detach (reduced, `a36e387aa9`)

- The handler timers (`cp-diag3`) put DCLF's child-detach handler, `SceneTracker` -> `ScenePublish::NoteStructure`, at
  **85% of Cell detach's time**: 1354 of 1586 ms over the flight's 153 detaches, 87% of the detaches over 20 ms.
- The worst detach removed 24747 geometries from the world in 30 child detaches.
- `NoteStructure` on an in-world detach:
  - `LeaveWorld` (28% of the handler) drops the subtree's records and placements that no kept set watches. The kept set
    being drawn holds most of them, so they stay.
  - `Restructure` (70%) walks again every geometry still indexed under the detached child: 22095 of the 24747. Each walk
    ends at the child (`WalkChain`, 19%) and is linked into the indexes (`LinkWalked`, 41%).
  - Linking unlinked the whole old chain, keys and sort nodes from `g_under`, `g_placementKeys` and `g_sorted`, and linked
    the new ones. Yet a detach's new chain is a prefix of the old one.
- **Fix:**
  - `RelinkStructure` moves a structure's links by difference, with the same index contents.
  - `LeaveWorld` takes each geometry record's world mark, values and drop under one lock instead of four.

| Same flight, handler timers | cp-diag4 | cp-diag5 (relink) | cp-diag6 (+ leave) |
| --- | --- | --- | --- |
| Link time (ms, flight) | 562 | 183 | 177 |
| LeaveWorld (ms, flight) | 369 | 368 | 346 |
| Handler (ms, flight) | 1354 | 970 | 941 |
| Cell detach total / worst (ms) | 1584 / 82.3 | 1201 / 61.2 | 1168 / 61.6 |
| Detaches over 25 ms | 13 | 8 | 8 |

The walk and its counts (425822 walks, 213565 sort nodes) are the same in the three runs. What is left in the worst
detach is about 19 ms leaving, 14 ms walking, 9 ms linking, 6 ms of ordinals and 11 ms of the engine's own work. Section
5.1 has the redesign that removes the walk.

### 4.3 The other threads

- **Render thread.** Steady: p50 6.5 ms, p99 11-12 ms, at about 150 fps. Nothing over 25 ms in `cp-base2`.
- **Window-relocation pickup.** It runs on the render thread at the frame boundary.
  - The flight does relocate: the mover makes 6-21 batches every 10 s.
  - In `cp-base2`, `ORG.Relocation.SubmitCopies` ran 112 times, mean 1.3 ms, max 7.5 ms. None made a render gap over
    25 ms.
  - The 2.5-3 ms per 64-move commit and its two redesign routes are in `window-relocation.md` ("What is left"). It matters
    at loads and warps, where commits come in bursts.
- **Submission and async epochs threads.** No stall. Timeline calls in `cp-base-uprof`:
  - `timelinesMutex` acquisition: 0.21 ms/s on the render thread and 0.58 ms/s on the submission thread.
  - `vkGetSemaphoreCounterValue`: 1.6 ms/s on the submission thread.
- **Simulation lane.** Its tail (Havok step, cell animations) overlaps the next main pass. The engine jobs' rare 10-21 ms
  parts (Partial Terrain Manager Update, Cell animations) are the engine's own work.
- **Steady game-thread costs (not hitches),** from uProf, main thread:
  - DCLF's water `CaptureSceneShapes` 14.8 ms/s inclusive (about 0.25 ms an update);
  - `TextureTransforms::FrameStart` 5.3 ms/s self;
  - SWF's dispatch of scene events 17.6 ms/s inclusive.

### 4.4 BasicRHI `timelinesMutex` (fixed, BasicRHI `feat/content-lifetime`)

- **Contention measured first:** it is negligible in play.
  - `cp-base-uprof`: lock acquisition inside `tl_timelineCompletedValue` costs 0.21 ms/s on the render thread and
    0.58 ms/s on the submission thread. The other threads are under 0.02 ms/s.
  - The defect is the GPU-AV deadlock (decision 539): a layer or driver that blocks in `vkGetSemaphoreCounterValue` while
    `timelinesMutex` is held stops `tl_timelineHostSignal`.
- **Fix:** `tl_timelineCompletedValue` and `tl_timelineHostSignal` pin the timeline (`activeHostWaits`, as the host waits
  already did) and call the driver without the mutex. `d_destroyTimeline` waits for the pins to end.
  - The pins notify `timelinesCondition` only when a destroy waits (`timelineDestroyWaiters`).
  - The completion poll pins from the lookup its integrity check makes: one lookup per lock.
- Cost: the second lock and lookup per call. The submission thread's time in the timeline calls went from 3.7 ms/s
  (`cp-base-uprof`) to 5.5 ms/s in the first version (`cp-fix1-uprof`), which notified on every call and looked the
  timeline up three times. In the final version (`cp-final-uprof`) it is 5.2 ms/s, under 1% of that thread's busy time.
  The render thread's is 1.5 ms/s against 1.2.
- **GPU-AV check** (`cp-gpuav2`, the start location only, `org.device_generated=false`):
  - The run reached the world and drew about 9000 frames at a median of 51 fps. With the lock held across the call
    (gpuav5), frames had fallen to a handful a second.
  - The layer still timed out 3 times inside `vkGetSemaphoreCounterValue`, but only the polling thread waited.
  - It ended in a driver crash in `vkCreateGraphicsPipelines` under GPU-AV, logged in `dclf-open-defects.md`. No thread was
    in a timeline call at the hang. The pipeline was being made from module identifiers; BasicRHI no longer uses them when the
    validation layer is on.
  - An earlier attempt (`cp-gpuav`, the reloc-sync tour) ran into reloc-sync's 120 s load limit during GPU-AV's slow
    load, with no hang report.

### 4.5 DCLF `FoldAnimatedParts` (bounded, `c12eee4285`)

- Each superseded ticket's animated fade roots were appended to the next ticket's, so a long render stall copied an
  ever-growing list (208 GB in the GPU-AV run).
- A folded batch now holds each root once, keyed by node, with its update count. The fade counts still add the updates.
- It never showed as a stall or an allocation cost in normal flights.

## 5. Redesign suggestions (not built)

### 5.1 DCLF structure work at an in-world detach

- **Root cause.** A cell detach walks again every watched geometry the kept set holds (20000 and more for a city cell), on
  the game thread, inside the engine's detach. It does this only to cut their chains at the detached node, and the
  geometries are leaving the world. The prune drops them once no kept set reads them.
- **Suggestion:** at an in-world detach, record the detached root as left, at a ticket. A structure whose chain passes
  through a left root then reads as cut there:
  - its index entries above the root are dropped once, by node, not per geometry;
  - `g_under` of the nodes above the root loses the subtree's geometries in one pass on a worker;
  - the kept set reads the cut chain from the root's mark.
- The walk is made again only for a geometry that is attached again, which an attach does anyway.
- This removes the walk and link (about 60% of what is left) from the game thread.
- It needs a rule for out-of-world edits inside the left subtree. A reference's 3D is taken apart after it leaves, and
  `Restructure` finds those geometries through `g_under` of the subtree's own nodes, which stay valid.

### 5.2 Engine cell detach and attach

- The engine's own detach work (about 11 ms in the worst detach) and `Attach the entering cells` (max 20.9 ms) run on the
  game thread inside the TES grid update.
- Spreading a grid shift's detaches over several updates, one cell per update, would bound each update. It changes the
  engine's grid update order, and Cell Free Defer Fix already defers the frees. This is engine-level work.

### 5.3 Idle callbacks

- MainTick's idle callbacks are "run when nothing runs beside the main thread". With the lane overlapping every pass, that
  point exists only at the lane pass start, which is where they run now.
- A callback that needs to run while engine jobs are paused should say so explicitly (a pass-start callback list), rather
  than rely on an idle test that the lane makes almost never true.

### 5.4 Pipeline cache keyed by device configuration

- The BasicRHI cache file is chosen by the hash of the enabled extensions and features. Any change empties the whole
  cache, and play then builds 170 or more pipelines on the frame-critical workers.
- Driver-level caches survive extension changes poorly anyway, but DCLF's own manifest does not depend on them. Two
  options:
  - Precompile the whole manifest before the world is shown whenever the BasicRHI cache file is new.
  - Keep play builds off the frame-critical workers (cap the width while a frame waits on a culled batch).

## 6. Runs

| Run | What |
| --- | --- |
| `1211-155121-cpuperf-native-vulkan-cpuperf-fly-cp-base1` | base, Tracy; cold pipeline cache (section 3) |
| `1211-160936-cpuperf-native-vulkan-cpuperf-fly-plain-cp-base2` | base, timing (the baseline) |
| `1211-161858-cpuperf-fix-native-vulkan-cpuperf-fly-uprof-cp-fix1-uprof` | idle-join timer, fold, deferred keys, BasicRHI v1; uProf |
| `1211-162540-cpuperf-fix-native-vulkan-cpuperf-fly-plain-cp-fix2` | + idle-join fix, timing |
| `1211-163611-cpuperf-fix-native-vulkan-cpuperf-fly-plain-cp-diag3` | handler timer: 85% of Cell detach is DCLF's |
| `1211-164344-cpuperf-fix-native-vulkan-cpuperf-fly-plain-cp-diag4` | handler split, before the relink |
| `1211-165047-cpuperf-fix-native-vulkan-cpuperf-fly-plain-cp-diag5` | handler split, relink |
| `1211-165711-cpuperf-fix-native-vulkan-cpuperf-fly-plain-cp-diag6` | handler split, relink + leave |
| `1211-170404-cpuperf-native-vulkan-cpuperf-fly-uprof-cp-base-uprof` | base, uProf (timeline contention before) |
| `1211-171151-cpuperf-fix-native-vulkan-cpuperf-fly-plain-cp-final` | every fix, timing |
| `1211-171716-cpuperf-fix-native-vulkan-cpuperf-fly-uprof-cp-final-uprof` | every fix, uProf (timeline cost after) |
| `1211-172638-cpuperf-fix-gpuav-start-cp-gpuav2` | GPU-AV at the start location: no lock cycle, driver crash in pipeline creation |
