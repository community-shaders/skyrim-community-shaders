# psocache2: D3D12 and Vulkan warm start-up (2026-12-02)

Follows [psocache.md](psocache.md). The question was why D3D12's pipeline setup is slower than Vulkan's after the first run.
psocache showed the D3D12 pipeline cache works, so the gap was elsewhere. This round found three causes, fixed them, and also
bounded Vulkan's own cache file.

## Causes

1. **24 shaders recompiled on every D3D12 start.** This was a cs-test problem, not a game problem.
   - A run's slot shader cache only replaces the lab's shared cache when the game ended cleanly.
   - After it reports its outcome, the game ends itself with `TerminateProcess`. Its teardown often takes longer than the
     harness's 15 s exit wait, so the harness marked it killed and dropped its cache.
   - That happened to nearly every run, in every mode (`result.json` `lab.killed`). The shared store index did not change at
     all from 19:03 to 19:26.
   - So the shared store kept records that other stages' sources had left behind. Each D3D12 run recompiled them and then
     lost the work again. In a user's install the store saves as it goes, so users never had this.
2. **DCLF's D3D12 pipeline builds disassembled DXIL.** `FragmentDefersDepth` and `FragmentExports` (DrawPipelinesImpl.h)
   call `org::services::DxilFragment`. That runs DXC's `Disassemble` on the whole pixel stage and searches the text.
   - A main build asked five times: once for the pulled depth pixel stage, and twice for each variant's `State`.
   - This was the ~22 ms a build left unexplained after psocache's reflection fix.
3. **Every D3D12 pulled stage ran DXC's preprocess on every start.** `DxilStages::PrepareFrameSource` preprocessed with DXC's
   default include handler and rewrote the text (FrameSource), outside any cache.
   - This cost 12.8 s of stage-task CPU on a warm start. Vulkan's stage tasks took 0.6 s.
4. **Vulkan's 3.6 GB pipeline cache file was 97% stale.** A `VkPipelineCache` cannot drop entries, so the file kept every
   pipeline any build had made on this driver.
   - A native session needed 117 MB of it: a run that started empty saved 117 MB. With guest's pipelines the session set
     was 540 MB.
   - Reading the file took 5.6-8 s a start, and every warm run rewrote all 3.6 GB.
   - The ~1,080 pipelines "built" on every warm run were never added to the file. After the reset they are served from it.

## Changes

- CS `bce9b2806` perf(dclf): keep D3D12 stage work across builds.
  - `DxilStages::Fragment` keeps each module's facts for the session, by module content. `ModuleKey`/`KeyOf` moved to
    DxilStages.h and are shared with the reflection cache.
  - The rewritten frame source is a shader store artifact (format tag 3).
    - It goes through `FrameSourceBuild` (DXC `-P` through a store include handler, then `FrameSource::Rewrite`).
    - Its key holds the defines, include folders, root name, entry point, target and options, plus this plugin's and DXC's
      PE identity. The identity is there because a rewrite change must not reuse old text.
    - Its include files are its dependencies, so a warm start reads the rewritten text and skips DXC.
- CS `e18a0cdc4` fix(cs-test): keep caches of games that exit. A game that reported its outcome (`final.by == "game"`)
  keeps its slot cache even when its teardown outlasts the exit wait. `.tmp` files are never copied. The director cherry-picked
  it as `c2c23c71d`.
- BasicRHI `perf/pipeline-cache-bound` `dd8fef9`, from 16a74ff: perf(cache): cap the Vulkan cache file; skip same saves.
  - Over `BASICRHI_VK_PIPELINE_CACHE_MAX_MB` (default 1024, 0 for no cap), a start does not read the file. The cache starts
    empty, and the next save rewrites the file with this session's pipelines.
  - A save whose data has the same FNV hash and size as the file's payload leaves the file alone.
  - New `PipelineCacheStats` fields: `skippedBytes` and `unchangedSaves`. The file format is unchanged.
- CS `b6b97e086` perf(org): pin bump, the switch, and the logs.
  - `[ORG] pipeline cache: the file (N MB) is over its size cap and was not read; pipelines are built without it this start,
    and the next save replaces it with this session's pipelines`.
  - `pipeline cache saved (unchanged, not written)`.

## Before and after (RTX 5080, quick, warm, seconds from launch)

| | data-loaded | main menu | world-ready | DCLF precompile | shaders compiled | DCLF pipeline builds (p50, CPU) | stage tasks CPU |
|---|---|---|---|---|---|---|---|
| D3D12 before (psocache fin-d12b) | 17.1 | ~22.4 | 32.2 | 4.94 | 0 (24 in most lab runs) | 30.7 ms, 29.6 s | 12.8 s |
| D3D12 after (d12-d, d12-e, d12-f2) | 13.0-13.4 | 13.8-14.4 | 22.9-23.6 | 0.67-0.71 | 0 | 2.0 ms, 4.9 s | 1.0-1.2 s |
| Vulkan before (fin-vk, vk-b, vk-c, 3.6 GB file) | 19.2-24.5 | 20.7-26.4 | 29.9-36.1 | 1.15-1.62 | 0 | 2.6-3.0 ms, 8.0-9.6 s | 0.6 s |
| Vulkan after the reset (vk-w1, vk-w2, 117 MB file) | 13.0 | 13.7-13.8 | 22.9-23.1 | 0.60 | 0 | 2.2 ms, 3.7 s | 0.6 s |

The new Vulkan baseline for lab runs: native warm quick reaches the main menu at ~13.8 s and world-ready at ~23 s. Its
pipeline cache file is ~117 MB native-only, 540 MB after a guest run. All 9,643 pipelines are served from the file and none
are built.

**With all three fixes in, the warm gap is gone.** D3D12 and Vulkan both reach the main menu at ~14 s and world-ready at
~23 s. Before, D3D12 was ~5 s behind Vulkan from its own costs, while Vulkan lost ~6 s to reading its file.

**Cold starts** (empty slot shader store and pipeline cache; the driver's own disk cache stays), one run each:

| | data-loaded | shaders-ready / main menu | world-ready | shader store |
|---|---|---|---|---|
| D3D12 (`1202-202442-d12-cold`) | 35.5 | 290.6 / 291.1 | 335.6 | 8108 requests: 3099 compiled, 5001 absorbed |
| Vulkan (`1202-203027-vk-cold`) | 71.0 | 352.5 / 352.8 | 431.2 | 7408 requests: 2773 compiled, 4633 absorbed |

A cold start is dominated by the shader store's compiles on both backends. D3D12 is about 60 s faster to the menu and 95 s to
the world, so no cold gap against D3D12 remains either. Cold pipeline creation is small on both: D3D12 2,551 created at
0.17 ms each, Vulkan 569 built and 2,094 served by the driver's own cache.

## The cap for users

- A user whose file is over the cap loses the file's benefit once.
  - That start builds every pipeline through the driver's own cache. The log line above says so.
  - The next save writes a file holding only that session's pipelines, and later starts are warm again.
- Cost of the reset start here:
  - Native: precompile 2.0 s against 0.6 s warm, and 12.6 s of driver CPU in the background. The main menu still came sooner
    (15.2 s against 20.7-24.4 s), because the file was not read.
  - Guest recovered on its next run (`1202-2038-guest-g`): precompile 1.27 s against 4.26 s before, world-ready 38.5 s
    against 48.2 s, with all pipelines served from the 540 MB file.
  - Guest, when the reset happened in a native session: the guest's pipelines were gone too. Guest's next start built 4,467
    pipelines (precompile 35.0 s against 4.3 s, world-ready 58.7 s against 48.2 s). The start after that is warm again (see
    Runs).
- The default of 1024 MB is about twice the native + guest session set seen here. A user who switches modes or updates CS
  often resets about every second update. Raise the default if that is too often; reading costs ~1.7 s per GB.

## Runs

All on stage pc2, `CS_DCLF_STATS=1`, in `C:\Modding\CS-AB\runs`:
- `1202-1916..-d12-w0` and `-d12-a` (old merge policy: everything recompiled again).
- `1202-1926..1927-d12-c/d/e` (new policy: c merged; d and e compile nothing).
- `1202-1932/1940-vk-a/b`, `1202-2000-vk-fresh` (started empty, saved to the scratchpad), `1202-2001-vk-c` (unchanged
  save), `1202-2011-vk-reset`, `1202-2012-vk-w1/w2`.
- `1202-2013/2014-d12-f1/f2` and `1202-2014-guest-f`.

`1202-2042-vk-g` (main menu 26.0 s, world-ready 40.0 s) ran while another game and 8 fxc.exe were busy on the machine
(`cpu_load`). Its cache read took 1.2 s for the 540 MB file, but its numbers are not a baseline.

Checks, all passed on pc2: native-d3d12 quick (d12-c..e, f1, f2), native-vulkan quick (vk-w1, vk-w2, vk-g), guest quick (guest-f,
guest-g), d3d11+quick (d11-g), and native-d3d12+menu-scenes (d12menu-g: inventory, journal, loading model, stats and world shots).
The changed .cpp files (DxilStages, SpirvReflection, PipelineCache) compile on their own. SwitchRegistry is not in a unity batch.

## Lab note

Before the reset I renamed the shared `pipelines-vulkan.bin` to `pipelines-vulkan.bin.bak-20261202` and hard-linked it
back under its own name. The reset run's merge deleted the `.bak`, because cs-test mirrors the slot onto the shared cache,
deleting files the slot does not hold. The warm runs after the reset were right, so it was due for deletion anyway.

## What is left

- Teardown after `TerminateProcess` often takes more than 15 s. This was not looked into: it is probably the device and
  memory release.
- The module identifier store prunes identifiers unused for 8 sessions. The lab file went from 7,537 to 1,093 identifiers
  after a run of native-only sessions, and guest then lowered 48 modules again. This is harmless but worth knowing.
- A save with no new pipelines can still write the file: NVIDIA's data for the same pipelines does not always hash the same
  (guest-g wrote 540 MB twice with 0 built). The skip covers the runs where it does (vk-c).
- D3D12's `ID3D12PipelineLibrary` file (154 MB) also never drops entries. A cap like Vulkan's would need a library rebuilt
  from the live keys, which D3D12 allows. It is small for now.

## Proposed decision-log line

psocache2 (2026-12-02): D3D12's slower warm start was DCLF's per-build DXIL disassembly (facts kept per module) and an
uncached DXC preprocess per pulled stage (the rewritten frame source is now a shader store artifact). The 24 recompiles were
cs-test dropping the cache of every game whose teardown outlasted the exit wait (now kept when the game reported its
outcome). Vulkan's 3.6 GB cache file was 97% stale, so it is capped at 1024 MB (BASICRHI_VK_PIPELINE_CACHE_MAX_MB): over the
cap, one start skips it and the save rewrites it. Warm quick start: D3D12 world-ready 32.2 -> 23.2 s, Vulkan 29.9-36.1 ->
23.0 s.
