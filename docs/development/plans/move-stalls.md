# move-stalls: game-thread stalls in the movement tests

Leads `move-stalls` and `move-stalls2` (the second picked up after the first's context filled), branch `perf/move-stalls`, worktree
`org-port-worktrees/move-stalls`, from org_integration ca292a258 and merged with 5458d1d3f (lane-hang's fixes). /O2 builds
(`build/Opt`: Dev-Fast with `-DSC_DEVFAST_OPTS=OFF -DAFTERMATH=OFF -DTRACY_SUPPORT=OFF`), AE 1.6.1170, RTX 5080, 16 CPUs. Follows
[stall-attribution.md](stall-attribution.md) and [rel-stall.md](rel-stall.md). Marks: **[V]** verified (a run, a sample set or
the code, cited), **[I]** inferred.

## Summary

- **Native Vulkan, stall-run, cap 60, lane overlap on (the default), 5458d1d3f against this branch, held lab, back to back**
  (`f7-sr-base`, `f7-sr-fix`): the setpos jump 266 -> 128 ms; the walk's terrain job wait 269 -> 94 ms in total (largest 32 ->
  9 ms); the walk's longest update 44 -> 29 ms; updates over 33 ms 4 -> 0. An earlier unheld pair gave 397 -> 131 ms and 303 ->
  69 ms. [V]
- **Plain D3D11 runs three times as many updates while walking.** A DCLF scene-writer lookup walked the process's modules on every
  terrain node update when no SceneWriterFramework provider was elected (plain D3D11). The walk's update p50 went from 20.6 to
  6.2-6.4 ms, the walk's longest update from 43.7 to 17.8 ms, and the terrain job from 23.1 s in total to 29 ms. This was the
  "15 ms D3D11 terrain cost" that [stall-attribution.md](stall-attribution.md) left as inferred. [V]
- Commits: the seam resources on a Background lane, small native buffers placed in ORG's blocks (then limited to buffers made with
  contents and freed after the GPU, which fixed an interior-load flicker they caused), the scene-writer retry limit, the land
  quadrant build fix, and a stall-probe fix for guest. Plus the stall-run config.
- **Left for later:** the synchronous whole-grid preload on jumps (52-110 ms), cell detach on jumps (13-47 ms), guest's per-frame
  "Wait For Shadow Culling" (5 ms in every guest lane pass, section 4.3), and the walking grid shift (8-14 ms).

## 1. How it was measured

- `stall-run` (new, [bff7e59d0]): stall-walk's route at speedmult 700, so the player outruns the cell preloader and the grid
  attaches cells that were not preloaded, after a setpos jump into an unloaded area. Probe on (`CS_STALL_PROBE=1`). Then coc
  Whiterun, Dragonsreach and back. `stall-walk` with `--set env.CS_STALL_PROBE=1` for the plain walk.
- Tables from `tools/cs-test/stall.py <run>` and a per-part ranking over the walk (`rank.py`, scratch). The setpos jump is the
  longest gap in the segment after the first load.
- Stack attribution: a no-admin busy-thread sampler (suspend, walk with dbghelp, resume; 3 ms period, 8 busiest threads), engine
  frames named through Ghidra (AE).
- Base stage `ms-base2` = org_integration 5458d1d3f, built in the same worktree. Runs back to back, one sample per variant unless
  marked. The lab was shared: runs whose `cpu_load` shows saturation are marked contested and not used for claims.

## 2. Attribution

### 2.1 Native Vulkan (before this work)

| Stall | Cost | Cause |
|---|---|---|
| Setpos jump | 258/199 ms (cap 60, lane overlap off), 397 ms (overlap on, ms-base2) | `TES::PreloadGridCells`, a synchronous preload of the whole grid: 57-127 ms. Land attach: the Landscape Seams Fix rebuilt each attached land's seam textures and buffers and its neighbours' in `SetupMaterial`, about 12.5 ms per cell as committed allocations (217 ms of land vertices in ms-base2's jump). Cell detach 13-25 ms. [V] |
| Walk: `WaitForJobTask #2` (the "Main update cells" list) | 14-19 waits per run, 200-306 ms in total, up to 48-60 ms each | Its Partial Terrain Manager Update job. About half of it was `BGSDistantTreeBlock::Attach` -> `AddGroup` -> `CreateSharedVertexBuffer` -> GrassOptimizations' vertex buffer hook -> native `CreateBuffer` -> a committed resource -> `vkAllocateDeviceMemory`; 26% was the device memory mutex on that path. [V] (move-stalls' samples `ms-fix2-nv-smp3/5`) |
| Walk: grid shift | 9-14 ms | Cell attach and detach (per cell, not per reference). |
| `cs.game_frame` | up to 21 ms once per coc | DCLF's scene install of attached cells ([stall-attribution.md](stall-attribution.md)). |
| "Wait For Shadow Culling" | up to 23 ms once after a load | Not attributed further in native. |

### 2.2 Plain D3D11

The terrain job ran in **every** update (1,675 of 1,675 in the walk), 13.8 ms on average, up to 34 ms, and the main thread waited
for all of it at `WaitForJobTask #2`. 98% of the samples under `BGSTerrainManager::Update` were
`BGSTerrainNode::UpdateTerrain` -> `UnifiedWater::BGSTerrainNode_UpdateWaterMeshSubVisibility::thunk` ->
`DrawcallLimitFix::WriteHidden` -> `DCLF::SceneWriter::Api` -> `SWF_Connect` -> `EnumProcessModules`/`GetProcAddress`. With no
provider elected (DCLF off in plain D3D11), `Api()` tried to connect on every call. [V] (`f4-d11-smp`, 768 samples)

### 2.3 Guest

Guest's walk had no stall over 23 ms before or after (stall-walk p50 6.8, max 22.8 ms). Its stall-run setpos jumps are 105-148 ms:
the whole-grid preload 50-61 ms, attach 19-22 ms, cell detach 13-47 ms. The main thread's biggest steady cost is "Wait For Shadow
Culling" inside `Main::DrawFrame`, section 4.3. [V] (`f3-gu-sr`, `f5-gsr-fix`)

## 3. Changes

| Commit | Change | Effect |
|---|---|---|
| 25ffe8574 `perf(seams)` | Landscape Seams Fix builds and frees seam resources on a Background lane; a quad draws without seams until bound. | Native land attach ~12.5 -> ~1.5 ms per cell; jump 258/199 -> 161/123 ms (overlap off). |
| 685d5d6a6 `perf(native)` | Native engine buffers up to 1 MiB (not readback) are placed in ORG's allocator (`CreateAllocatedResource`, owner "Native engine buffers"). `CS_NATIVE_PLACED_BUFFERS=0` restores committed buffers. | stall-run A/B on one build: walk terrain wait 258 -> 90 ms, max 34 -> 9 ms, updates > 33 ms 4 -> 0, jump's attach 70 -> 32 ms. |
| 6819a293f `perf(dclf)` | `SceneWriter::Api` retries a missing provider at most once a second; the pointer is atomic. | Plain D3D11 stall-walk: update p50 20.6 -> 6.4 ms, p99 30.1 -> 12.7 ms, terrain job 23.1 s -> 29 ms. |
| 72a40575f `perf(engine-fixes)` | Land Quad Build Fix: `AttachQuadMeshes` (AE 18750) calls `CreateQuadGeometry` (AE 18806) for all four quadrants once per quadrant, 16 builds per attach; a repeat request inside one attach returns the shape already built. `CS_LAND_QUAD_BUILD=0` turns it off. | Jump's land vertices 17.4 and 21.6 ms -> 12.2 and 10.7 ms (two pairs, one contested). Small; kept because it is consistent and the change is local. |
| 9f540b8df `refactor(org)` | `RenderGraphRuntime::ReleaseAtFrameEnd`: any thread parks an owner on the frame-end list; the seal hands it to `ReleaseAfterD3D11`. | Used by the next commit. |
| 15c59cda3 `fix(native)` | Placed buffers only for engine buffers made with contents; a placed allocation is freed through `ReleaseAtFrameEnd`, after the GPU's work. | Fixes the interior-load flicker the first placed commit caused (section 3.1). The stall gain stays: held stall-run terrain wait 269 -> 94 ms against 5458d1d3f. |
| e2cc5b7f3 `fix(stall-probe)` | The probe detours `SetJobTaskEvent` only outside graph mode; guest's copy group thunk logs the stage hop. | Guest with `CS_STALL_PROBE=1` loads (it was a fatal). |
| bff7e59d0 `test(cs-test)` | The `stall-run` config. | |

### 3.1 Placed buffers: checks

- **Mapping:** BasicRHI's Vulkan `buf_map` maps the whole `VkDeviceMemory` and adds the resource's `memoryOffset`; D3D12 adds the
  packed buffer's offset. [V] (code)
- **D3D12 packed offsets:** `DescribeBuffer` takes the packed range through `D3D12BufferRangeOf` into `record.offset`, which the
  vertex and index bindings pass on; copies go through RHI handles, which apply it. native-d3d12-quick renders the same image as
  native Vulkan. [V]
- **VRAM attribution:** the owner row "Native engine buffers" appears in the VRAM report: 2,185 allocations and 23.9 MB after the
  first load, 1,690-1,692 allocations and 18.1 MB after each later load (no growth). They sit in system memory, as the committed
  upload-heap buffers did. [V] (`f4-vram`, native-vulkan+vram-loads)
- **Defragmenter:** an allocation with no relocation record is never moved (`Defragmenter.cpp`, `MayMove`), so these stay where
  they are. They can pin blocks; the VRAM report shows no growth. [V]
- native-d3d12-quick fails its lightness check (159-160 against the reference 124) with the switch on, off, and on the base
  build (158.6), so the reference is stale, not this change. [V] (`f3-d12-q`, `f3-d12-q-off`, `f5-d12q-base`)
- **Flicker, found and fixed.** native-tour's Dragonsreach load burst flickered (56-79 over a limit of 20, 208-261 tiles) in 2 of
  5 runs with the first placed commit, and a third had a 6.0 spike; base and placed-off runs had 0.36. Two causes were possible. ORG
  frees a range at once, while BasicRHI defers a committed buffer's deletion until the GPU is done. And a placed range is not
  zeroed as a new device allocation is. Deferring the free alone still flickered (1 of 3). Placing only buffers made with contents
  as well: 4 of 4 clean (spikes 0.38-0.65). So an empty buffer drawn before the engine filled it was the cause [I]; the deferred
  free stays because ORG's contract needs it. [V] (`f5-ntour*`, `f6-tour1-3`, `f7-tour1-4`)

## 4. Left for later

### 4.1 The synchronous whole-grid preload on jumps

`TES::PreloadGridCells` loads the whole 5x5 grid on the main thread in one update: 52-110 ms in every mode. Making it
asynchronous means the grid is not whole for a few updates after a jump, which scripts, AI and physics assume; a design question
for the engine-threading plans. Expected gain: most of the remaining 105-150 ms jump.

### 4.2 Cell detach on jumps

10 cells detached in one update, 13-47 ms. Spreading detach over updates is medium-high risk (references that outlive their cell's
attach state). Expected gain 10-40 ms per jump.

### 4.3 "Wait For Shadow Culling" in guest

In guest the main thread waits in the frame job "Wait For Shadow Culling" (list 3, inside `Main::DrawFrame`) in **every** lane pass:
1,717 of 1,717 in the stall-walk, 5.3 ms on average, up to 11 ms, 9.0 s of the walk's 31.8 s of `Main::Update` (`f5-gw`). Plain
D3D11 on the same build: 7 updates over 4 ms in the whole walk (`f5-d11w-smp2`). So it is guest-specific. It is a steady per-frame
cost, not a movement stall. [V] (numbers) Cause not attributed. A candidate is guest's copy group, which detours `SetJobTaskEvent`
for stages 5-9 (`Snapshot/CopyGroup.cpp`), the events that job waits on. [I] Expected gain: up to 5 ms of every guest lane pass.
For the guest-pacing lead.

One plain D3D11 walk on the fixed build (`f5-d11w-fix`) had seven 100-370 ms "Wait For Shadow Culling" updates. Two later walks on
the same build (`f5-d11w-smp`, contested, and `f5-d11w-smp2`, quiet) had none: max 41.7 and 17.8 ms. Not reproduced; noted only.

### 4.4 The remaining native terrain wait

After placed buffers the walk's terrain wait is 69-94 ms over 10-14 updates, max 9-13 ms. Native samples of the fixed build put 4
of 12,482 samples under `BGSTerrainManager::Update` (`f5-nsr-smp`), so the job is no longer CPU-bound in the allocation path. The
one larger call left is AE 31915 at +0x398, 20-23 ms once after the first load. No clear target. Small textures through the
placed path (the brief's step 5) were not done: no sample puts texture creation on a waited path.

### 4.5 The walking grid shift

8-14 ms per shift (`TES grid update`: attach the entering cells 4-9 ms, IO 2-6 ms in `WaitForFrameJobs`). Spreading attaches over
updates is the same design question as 4.2. Expected gain about 10 ms per shift.

## 5. Runs

Run folders are `C:\Modding\CS-AB\runs\1130-*-<label>`. Stages: `ms-base2` (5458d1d3f), `ms-fix3` to `ms-fix7` (this branch as
it grew; `ms-fix7` is the final code). "Contested" = `cpu_load` shows other processes saturating the CPUs; not used for claims.

| Label | Stage, config | Result |
|---|---|---|
| f3-gu-sr | fix3, guest+stall-run | passed (probe fix: guest loads with the probe) |
| f3-sr-a/b/c | fix3, native stall-run: placed and quad off / placed on / both on | terrain wait 258 / 90 / (c contested) ms |
| f4-vram | fix4, native-vulkan+vram-loads | passed; owner rows in 3.1 |
| f4-d11-smp | fix4, d3d11 stall-walk + sampler | the SceneWriter lookup (2.2); contested |
| f5-d11w-base / fix | base2 / fix5, d3d11 stall-walk + probe | p50 20.6 / 6.4 ms; fix had the unreproduced spikes in 4.3 |
| f5-sr-base / q0 / q1 / q1b / q0b | native stall-run | jump 397 / 131 / 133 ms; land vertices for the quad fix; q0b contested |
| f5-gw, f5-nw | fix5, guest and native stall-walk + probe | passed; max 22.8 / 21.3 ms |
| f5-gsr-base / fix | guest stall-run | base fatals with the probe (the bug e2cc5b7f3 fixes); fix passed |
| f5-dsr-fix / base | d3d11 stall-run | fix passed (contested); base hung 15.9 s without a Present under saturation |
| f5-d11w-fix2 | fix5, d3d11 stall-walk | died silently in the load, no crash log, while other runs started; not repeated as a crash |
| f5-d11w-smp2 | fix5, d3d11 stall-walk + sampler | passed, p50 6.2, max 17.8 ms |
| f5-nsr-smp | fix5, native stall-run + sampler | passed; 4.4 |
| f5-ntour, f5-ntour2, f6-tour1-3 | native-tour with the first placed commit | flicker in 2 of 5 (3.1) |
| f5-ntour-base, f5-ntour-p0 | native-tour, base / placed off | passed, 0 flickering tiles |
| f7-tour1-4 | fix7, native-tour | 4 of 4 passed, 0 flickering tiles |
| f7-sr-base / fix | held lab, native stall-run | the summary's numbers |
| f5-q-* , f6-nq, f7-* | quick in d3d11, guest, native Vulkan, native D3D12 | d3d11, guest and native Vulkan pass; native D3D12 fails only the stale lightness reference, as base does |

Changed files compile on their own, objects only (the director's rule instead of a full `-DSC_UNITY_BUILD=OFF` build): all nine,
no errors, no warnings.

## 6. Decisions

- Placed buffers stop at 1 MiB and skip readback heaps: the hot path is many small LOD and grass buffers, and large buffers keep
  their own allocations (cheaper to free, nothing to pin).
- The scene-writer lookup is throttled, not cached as "absent": a provider elected late by another host is still found within a
  second, and every caller already handles a null provider.
- The land quad fix is kept: the gain is small (5-10 ms per jump) but consistent in two pairs, and Ghidra shows
  `CreateQuadGeometry` reads only the asked-for quadrant's data, so reusing the first build within one attach changes nothing
  else.
- Guest A/B against the base is not measured with the probe: the base fatals in guest with `CS_STALL_PROBE=1` (the bug
  e2cc5b7f3 fixes). Guest gets only the seams lane and the quad fix from this work.

- Placed buffers only for engine buffers made with contents: the hot path always has them, and empty ones can be drawn before the
  engine writes them.
- The land seams draw without seams until their lane job binds them (25ffe8574): one or two frames at a new cell's edges.

## 7. Proposed decision line

**move-stalls: movement stalls attributed and cut** ([move-stalls.md](move-stalls.md)). Native engine buffers of 1 MiB or less made
with contents are placed in ORG's blocks and freed after the GPU (`CS_NATIVE_PLACED_BUFFERS=0` restores committed buffers). Landscape
Seams Fix builds on a Background lane, the Land Quad Build Fix builds each land quadrant once (`CS_LAND_QUAD_BUILD=0`), and DCLF's
scene-writer lookup retries a missing provider once a second. Native stall-run against 5458d1d3f: jump 266 -> 128 ms, walk terrain
wait 269 -> 94 ms, no update over 33 ms. Plain D3D11 walk p50 20.6 -> 6.2 ms. Left: the whole-grid preload and cell detach on
jumps, guest's per-pass shadow-culling wait, the walking grid shift.
