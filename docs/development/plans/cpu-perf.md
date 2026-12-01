# cpu-perf: CPU pass over the game, render and submission threads

Lead `cpu-perf`, branch `perf/cpu-perf` (base `org_integration` aa5ac61fd), stages `cp-base` (the base) and `cp-fix2` (the fixes).
RTX 5080, Ryzen 7 9800X3D (16 logical CPUs), 1920x1080 lab slots, /O2 builds (`build/Opt`, Dev-Fast preset with
`SC_DEVFAST_OPTS=OFF`). cs-test's default `DXVK_DEBUG=hang` was on in every run (crash markers and checkpoints; they show up
in the samples, see section 5).

## 1. The answer in plain terms

- **CPU performance is fine on this machine.** In every mode the GPU is the limit at 1080p. The native render thread is busy
  about 1.5-2.4 ms a frame and the submission thread 2.2-3.8 ms, against a 7.8 ms frame at 127 fps; the rest is waiting for the
  GPU. The game thread does 2-2.5 ms of work per 60 Hz update (about 15% of one core). Guest's game thread, which also draws the
  frame, is busy 2.6 ms a frame at 122 fps and waits on the GPU for the rest.
- **CS, DCLF and ORG behave well.** No thread waits on another in steady play except for the GPU, no logging or per-frame file
  work runs on the hot paths, and allocations are a small share (1-2% of the samples per thread). The costs are diffuse: no single
  function is above about 5% of any thread's busy time.
- **Where the CPU time goes** (busy samples, native Vulkan, still scene):
  - game thread: engine 43%, CS 25%, DCLF 21%, other plugins 11%; ORG about 0.
  - render thread: CS's frame integration 48% (frame anchors, the native drivers, image space, the UI replay), ORG 34%, DCLF 15%.
  - submission thread: driver 51% (vkQueueSubmit alone is about 22% of its busy time), ORG 45% (recording, admission ledgers).
  - async epoch host thread: ORG 75%, about 0.5 ms a frame.
  - guest: game thread CS 35%, engine 23%, DCLF 19%, ORG 15%; DXVK's CS thread 1.6 ms a frame, half of it ORG's recording.
- **What was unnecessary** and is now fixed (section 3): DCLF rebuilt two large per-update tables on the game thread (water shapes,
  texture transforms), an INI setting was found by name twice per update, engine global addresses were binary-searched on every
  use, PhysicalSky formatted two JSON keys every frame, and BasicRHI took a shared lock for every handle lookup while recording.
- **What is not CPU but looks like it**: plain D3D11 runs at 43 fps in perf-taa (31-36 in crowd-anim) with the game thread 75%
  blocked in Main::Update's `WaitForJobTask(0, 1)` (AE +0x646758). It has been like this since at least 11-27 and is not a CPU
  cost; it is noted for later (section 4, item 7).

## 2. Survey (cp-base)

Thread CPU from GetThreadTimes over the measured window (the sampler at 1 s, so it does not walk stacks), divided by the frame
rate (render-side threads) or by the update rate (the game thread). One sample each; quiet CPUs (no other process above 4.5 CPUs).
Attribution from separate stack-sampled runs (1-3 ms).

| Run | fps | updates/s | game thread ms/update | render ms/frame | submission ms/frame | async host ms/frame | DXVK CS thread ms/frame |
|---|---|---|---|---|---|---|---|
| native-vulkan perf-taa (T1) | 127.1 | 60.1 | 2.51 | 1.87 | 2.86 | 0.56 | - |
| native-vulkan perf-taa (T2) | 127.8 | 60.0 | 2.80 | 1.34 | 1.77 | 0.72 | - |
| guest perf-taa | 122.3 | 122.3 | 2.62 | - | 0.34 | 0.39 | 1.62 |
| native-d3d12 perf-taa | 85.8 | 60.1 | 2.47 | 1.55 | 3.37 | 0.50 | - |
| d3d11 perf-taa (s0, CPUs busy) | 43.2 | 43.2 | 7.0 (75% blocked) | - | - | - | 6.7 |
| native-vulkan crowd-anim, 80 bandits, uncapped | 127.1 | 363 | 1.98 | 2.41 | 3.78 | 0.77 | - |
| guest crowd-anim, 80 bandits | 128.8 | 128.8 | 4.00 | - | 0.57 | 0.45 | 2.34 |
| d3d11 crowd-anim, 80 bandits | 36.2 | 36.2 | 10.2 (75% blocked) | - | - | - | 8.8 |
| native-vulkan judder-walk (CPUs busy) | 114.9 | 60.0 | 4.3 | 2.4 | 3.1 | 1.0 | - |

- The render and submission threads' CPU time swings 30-40% between runs of the same build (T1 against T2). NVIDIA's timeline
  host wait spins (post-perf section 5), so part of their "CPU" is waiting. Their per-frame numbers are an upper bound.
- The crowd's uncapped game thread: main-only pass 1.51 ms at 0 bandits, 1.72 ms at 80 (lane pass 4.0 and 4.5 ms).
- Guest judder-walk and guest crowd-anim with the stall probe fail at load (`copy group: SetJobTaskEvent ... is not the engine's
  code`): the stall probe in guest is fixed on move-stalls' branch (e2cc5b7f3), not on this base. Guest crowd ran without it.

Waits, sampled:
- Native render thread: 35-48% in `PaceQueuedPresent` (GPU), 19-22% in `GraphHost::Async::WaitTicket` (the epoch's published
  copies are all in flight: GPU back-pressure, not host work), 13% in the present queue.
- Native game thread at 60 Hz: 77-82% in the update cap. Uncapped crowd: 8% lane tail wait, 4% copy-group join, 3% read windows.
- The lane's read windows (rw-b5c): over a crowd-anim run the tail's writers waited 55,331 times, 38.8 s in all, and the game
  thread waited in 90% of its read windows (0.145 ms each). This is the largest cross-thread synchronisation left (section 4).

## 3. Changes

| Commit | Thread | What |
|---|---|---|
| 651e2cf88 perf(dclf) | game | Texture transforms: the game half filled a ~5,400-entry hash map every lane step and every render looked each entry up by key. Now an array in entry order, reused once the renders let go; a render of another list uses an index built once per read. |
| fa6d95f64 perf(dclf) | game | Water scene capture: copied all 1,460 census shapes under the census lock, walked each to the world root through CommonLib's relocated flag reads, and allocated a ~0.7 MB capture every update. Now the census copy runs only when its shapes change (a version), each ancestor is walked once per capture, and captures are reused. |
| 6be237bca perf(snapshot) | game | `CaptureCore` found two INI settings by name (a linear scan with strlen) every update. Found once. |
| 286d498c5 perf(native) | game, render | `Access::Global` resolved its Address Library id (a binary search) on every call. Cached in a lock-free table. |
| 65f4c633a perf(physical-sky) | render (native), game (guest) | The two cloud keys were built as JSON and dumped to text every frame (formatting every float). Compared as CBOR now; the same equality, a value's bits decide. |
| BasicRHI b8f06b2 + d499443e7 perf(rhi) | submission, DXVK CS, render | `VulkanRegistry::get` and the D3D12 `Registry::get` took the registry's shared lock for every handle lookup, so the recording threads moved its lock word between cores per command (2.5-6% of the submission and DXVK CS threads' busy time). Lookups go through an index of slot pointers that never move; writers keep the lock. |

### Before and after (one sample per variant, back to back, quiet CPUs, build hold)

| Run | Measure | cp-base | cp-fix2 |
|---|---|---|---|
| native-vulkan perf-taa (T1, T2) | game thread ms/update | 2.51, 2.80 | 2.17, 2.49 (-11 to -14%) |
| guest perf-taa | game thread ms/frame | 2.62 | 2.20 (-16%); fps 122.3 -> 125.9 |
| native-d3d12 perf-taa | game thread ms/update | 2.47 | 2.37 |
| native-vulkan crowd-anim, 0 bandits | main-only pass / main-only passes a second | 1.51 ms / 383 | 1.43 ms / 404 (+5%) |
| native-vulkan crowd-anim, 80 bandits | main-only pass / main-only passes a second | 1.72 ms / 319 | 1.60 ms / 343 (+8%) |
| guest crowd-anim, 80 bandits | game thread ms/frame, fps | 4.00, 128.8 | 3.44, 134.8 (+5%) |
| native-vulkan perf-taa | render, submission ms/frame | 1.87 / 2.86 and 1.34 / 1.77 | 1.48 / 2.22 and 2.29 / 3.08 |
| native-vulkan crowd-anim | render, submission ms/frame | 2.41 / 3.78 | 2.39 / 3.72 |

The game-thread gains are consistent across modes. The render and submission threads' changes (the registry, the cloud keys)
are inside their run-to-run swing (section 2), so no gain is claimed for them; the samples put them at 2.5-6% and about 7% of
those threads' busy time.

## 4. Noted for later (bigger designs)

1. **Fewer queue submissions per frame (ORG).** vkQueueSubmit is about 22% of the native submission thread's busy time (0.5-0.6
   ms a frame), and each ticket also pays FinishTicket, admission and command-list reset costs (about 14 tickets a frame: the
   host's message count rises 14 per present). Native already groups the commits of one TryExecuteEpoch (SubmissionGroup); merging
   whole frame regions into one ticket each, as the native frame redesign's region subgraphs plan, would remove most of it.
   Expected: 0.5-1 ms a frame of submission-thread CPU. Only CPU-bound systems would see frames from it.
2. **Parallel recording still needs a pipeline.** submit-render-thread-perf's finding holds: the render thread's busy time is
   1.3-2.4 ms and the submission thread's 1.8-3.8 ms, both well under the GPU's frame here. Recording on workers only buys
   latency or helps CPU-bound machines, and needs commit-at-admission plus an ordered submit stage.
3. **The lane's read windows (CS).** 38.8 s of writer waits per crowd run, 90% of the game thread's windows wait. rw-b5c's
   snapshot records (B3/B4, the user's planned replacement of the reading lock) remove both. Expected: the tail no longer stalls
   on CS's capture; the game thread gains about 0.15 ms per window.
4. **DCLF's water scene capture is still per update.** It copies all ~1,460 tracked shapes (material bytes and object inputs,
   ~0.5 KB each) while the render side uses only the few its epochs do not claim (5 wading shapes here). Capturing only unclaimed
   shapes needs the game half to know the render frame's claims, and claims can leave a set (a member stops being ready), so it is
   a design change: a claim snapshot published with the ticket, or a refusal-only capture with a one-frame claim hysteresis.
   Expected: about 5-8% of the uncapped game thread (0.1 ms an update).
5. **PhysicalSky's settings keys.** Still built as JSON every frame, only compared differently. A settings revision bumped by
   the UI and the scene-settings writers would skip the build. Expected: about 0.1 ms a frame on the render thread.
6. **Engine read sites** (`Snapshot::EngineReads::Site::Count`) count every live read with a TLS lookup and atomics. In D3D11
   mode one site (`PixelConstant` in `WriteRGB`) is per draw. Making the census a diagnostic switch would remove it; small.
7. **Plain D3D11's frame rate** (43 fps perf-taa, 31-36 crowd) is the game thread blocked in `WaitForJobTask(0, 1)`. Not
   investigated here; frame-timing saw the same (44-50 fps, main thread 25-29% busy).
8. **Measurement**: `DXVK_DEBUG=hang` (cs-test's default) adds crash-marker registration under a mutex with a string-set lookup
   per command list (`VkWriteCrashMarker`, `VkRegisterCrashMarker`) and DXVK checkpoints with string formatting on DXVK's CS
   thread. Timing runs measure them; user installs without the switch do not pay them.

## 5. Runs

Survey (cp-base): `s0-*` perf-taa sampled at 3 ms (CPUs partly busy), `d1-nv`, `d1-g` at 1 ms (quiet), `c0-native-vulkan-n0/n80`,
`c0-guest-n80`, `c0-d3d11-n0/n80` crowd-anim at 2 ms, `w0-native-vulkan` judder-walk at 3 ms. Timing: `T1-*` (five configs,
base and fix back to back), `T2-*` (native-vulkan perf-taa again). Checks on cp-fix2: quick in native-vulkan, native-d3d12, guest
and d3d11 passed; perf-taa (4 modes) and crowd-anim (native-vulkan, guest) passed; judder-walk and crowd-anim native-vulkan
re-run as checks and passed. Non-unity check: every changed .cpp (and the native passes that include EngineAccess.h, BasicRHI's
rhi_vulkan.cpp and rhi_dx12.cpp) compiled cleanly in a -DSC_UNITY_BUILD=OFF build (objects only, stopped before the link by the
new lab rule).

Tools (scratchpad `cpu-perf/`): `sampler-multi.py` (now records thread names and CPU deltas, and picks the game by its slot's
folder), `srun.sh` (a run plus the sampler from a log mark; symbols from the stage's PDB through `_NT_SYMBOL_PATH`), `cls.py`
(per-thread owner split: CS, DCLF, ORG, engine, driver, DXVK, waits), `busy.py`, `callers.py`, `waits.py`, `alloc.py`,
`orgincl.py`, `timing.sh` + `tsum.py` (the before/after table), `fps.py` (the 5 s `[Perf]` averages between marks).

Traps:
- `perfwindow.py` reads the `[Perf] rendered N fps (M ms)` lines, which are instantaneous; the `rendered N fps | game M
  updates/s` lines are the 5 s averages (`fps.py`).
- Several games run at once in different lab slots; a sampler that picks `SkyrimSE.exe` by name can attach to another lead's.
- A rebuild in the worktree replaces the PDB the stage's DLL names, so samples of an older stage lose CS symbols unless the stage's
  own PDB is on the symbol path.
- /O2 with identical-code folding names some frames after a folded twin (`StallProbe::RenderScope::RenderScope` above the present
  is SSE Display Tweaks' hook breaking the walk).

## 6. Decisions

- Render- and submission-thread CPU is judged from stack shares, not thread CPU time, because NVIDIA's spinning host waits make
  the latter swing 30-40% per run.
- The water capture keeps capturing every reached shape; filtering by claims is noted for later (section 4, item 4), since claims
  can leave a set between the game half and the render.
- The registry change goes on BasicRHI branch `perf/registry-reads` (b8f06b2, on top of the pinned dec3bd0); not pushed.

Proposed decision-log line:

310. **cpu-perf: CPU pass over the game, render and submission threads** ([cpu-perf.md](cpu-perf.md)). Every mode is GPU-bound
     at 1080p on the 9800X3D/5080; the native render thread is busy 1.5-2.4 ms a frame, the submission thread 2-3.8 ms, the game
     thread 2-2.5 ms an update. Game-thread fixes (DCLF texture transforms by index, the water capture's census copy, memoized
     ancestor walks and reuse, the core frame's INI lookups, cached engine globals) cut it 11-16% (guest crowd-anim 129 -> 135
     fps, uncapped main-only passes +5-8%); PhysicalSky's cloud keys compare as CBOR and BasicRHI's registry lookups take no lock.
     Noted for later: fewer queue submissions per frame, the lane's read windows, a claims-aware water capture.
