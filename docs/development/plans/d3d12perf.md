# d3d12perf: native D3D12 slower than native Vulkan

Lead `d3d12perf`, branch `perf/d3d12-vs-vulkan` (base `org_integration` cc23ffbbe), stages `d3p-base` and `d3p-fix`.
RTX 5080, 1920x1080 lab slots, /O2 builds (`build/Opt`). One sample per variant, quiet CPUs under the lab's timing hold.
The only exceptions are the two warm-up runs, which ran while other leads' builds were going.

The user's report (2026-12-02): native D3D12 110 fps against Vulkan 155 at the same settings. The user plays at 1080p with DLSS at
quality 1 (720p internal), SDR. The user's own D3D12 log was overwritten by a later Vulkan session.

## 1. Same settings

Both backends run SDR, 1920x1080, 3 images, tearing on (Vulkan present mode IMMEDIATE, D3D12 flip-sequential with tearing),
frame latency 2, DLSS-G loaded and off, the same feature list and the same upscaler. D3D12 runs Shader Model 6.8
(SV_StartInstanceLocation), resource binding tier 3 and enhanced barriers.

## 2. Frame rates (/O2, uncapped, `perf-taa` and `perf-dlss`, mean over the marked window)

| Run | native-vulkan | native-d3d12 |
|---|---|---|
| perf-taa, base | 137.2 | 85.6 (slow mode) |
| perf-dlss, base | 155.6 | 176.0 (fast mode) |
| perf-taa, first boot of the stage (CPUs busy) | 117.1 | 159.5 (fast mode) |
| perf-taa, later runs | 132.5, 139.4 | 80.1, 132.5 |
| perf-dlss, later runs | 145.2 | 119.5 |

**Native D3D12 is bimodal from run to run.** In the slow mode it is about 80-85 fps; in the fast mode it matches or beats Vulkan.
Vulkan is steady. Most warm D3D12 runs land in the slow mode.

## 3. Where the time goes: GPU, one stage

All runs are GPU-bound. The GPU timer windows (`perf-taa-gpu`, 900 frames, `CS_GPU_EVENT_TIMERS`, per-pass timestamps with
`CS_ORG_RECORDING_TIMESTAMPS=passes`) differ only in DCLF's colour shading. Self ms per frame:

| Range | Vulkan | D3D12 slow | D3D12 fast |
|---|---|---|---|
| graphics queue span | 8.1-9.1 | 12.9-15.0 | 8.55 |
| cs.dclf.main-opaque (total) | 1.90-1.97 | 6.8-8.4 | 2.26 |
| cs.dclf.colour.main | 0.60 | 2.9-3.1 | 0.72 |
| cs.dclf.colour.decals | 1.27-1.33 | 3.8-5.3 | 1.53 |
| cs.dclf.z.depth (Z-prepass) | 0.12-0.27 | 0.10-0.33 | - |
| every other pass | within about 0.2 ms of Vulkan | | |

The Z-prepass draws the same geometry with the same pulled vertex stage and costs the same. The colour passes, which shade
every pixel with Lighting's full pixel stage under an EQUAL depth test, are 4-5 times slower in the slow mode.

## 4. What it is not (each one run)

- **Indirect recording:** `CS_DCLF_CPU_RECORD=serial` made no difference (main opaque 6.97 against 7.06).
- **The on-disk pipeline cache:** `org.pipeline_cache=false` made no difference (6.83 against 6.79).
- **Resolution alone:** DLSS (720p internal) lands in either mode too (176 and 119.5).
- **Present and pacing:** the frame is GPU-bound on the graphics queue in both modes, so there is no CPU or present wait to remove.
- **D3D12's `q_submit` waits** ("waited N ms for timeline 'CS frame values' ... to be submitted"): the same 32 logged waits show
  up in fast and slow runs. They are a CPU stall on the submission thread, not this gap (section 6, item 3).
- **Non-uniform DeviceRef loads (`DEVICE_REF_ASSUME_UNIFORM`, AMD-only before this lead):** on for NVIDIA D3D12, the slow mode
  stayed (3 of 4 warm runs). It trims main opaque from 8.4 to 6.8 ms in the slow mode, so it is landed for every D3D12 vendor
  (director, 2026-12-02), but it is not the cause. It is correct by construction:
  - Pushed refs and backing slots are constants.
  - Per-sequence refs come from the draw's single sequence. Lighting draws have instance count 1 (BuildDrawsCS, ForwardSortCS),
    and a grass draw is one bucket and tier, so one mesh.
  - Per-instance texture indices (DistantTree, Skin, Utility, RunGrass) keep NonUniformResourceIndex explicitly.
  - DCLF already indexes material textures and samplers per draw without NonUniformResourceIndex on every vendor
    (PulledSource.cpp).
  - Uniform within a draw is the API contract on D3D12 and on Vulkan, so the define would be valid for every vendor, not a list.
  - Vulkan does not need it: its colour pass is already 1.9-2.3 ms.

## 5. Change

| Commit | What |
|---|---|
| perf(dclf) ShaderPrograms.cpp, DeviceRef.hlsli | `DEVICE_REF_ASSUME_UNIFORM` for every D3D12 vendor, not only AMD (section 4). Slow mode main opaque 8.4 -> 6.8 ms; the fps change is within the bimodal noise. It changes DCLF's D3D12 shader keys, so the first run after it compiles them again. |
| fix(dclf) MainViewPasses.cpp | DCLF's colour sub-ranges (`cs.dclf.colour.main`, `.decals`, `.decal-depth`, the groups) needed a Vulkan command buffer, so D3D12 never timed them. They now record through the kept recording's own sub-range timestamps on both backends. Diagnostic only. |
| test(cs-test) configs | `perf-taa-gpu` (perf-taa with a GPU timer window 'pt') and `perf-dlss` (perf-taa with DLSS, the user's upscaler). |

## 6. What is left, ranked by expected gain

1. **The slow mode of D3D12's colour pass (4-6 ms a frame at 1080p TAA, the whole gap).** It is per-pixel work in the colour
   shading only, and it changes between runs of the same build and caches. Leading guess: the material textures' memory
   placement. A D3D12 committed or placed texture that the driver keeps in system memory would slow exactly the
   texture-heavy colour passes and leave the Z-prepass alone, and placement depends on allocation timing. Next steps:
   - Log `QueryVideoMemoryInfo` local and non-local usage at the mark in both modes.
   - Take an Nsight or NvPerf capture of `cs.dclf.colour.main` in each mode: L2/sysmem throughput versus shader instruction
     issue. `org:nvperf` exists for this; check that it works on D3D12.
   - Try `SetResidencyPriority` MAXIMUM on the texture heaps.
   If the capture instead shows shader-bound work, compare the DXIL of the colour programs between a fast and a slow run (the
   shader store's artifacts).
2. **D3D12's `q_submit` CPU wait for unsubmitted signals** (`Dx12WaitForSubmittedSignals`, 2-12 ms, logged 32 times a run).
   It sleeps on the submission thread until another thread submits the signal. It does not cost frames while the GPU is the
   limit, but it does in CPU-bound scenes.

## 7. Runs

`C:\Modding\CS-AB\runs\1202-17*-d3p-*` and `1202-18*-d3p-*`. Compare GPU windows with the scratchpad `d3p\gpudiff.py <a> <b> pt`.

## 8. Proposed decision-log line

d3d12perf: native D3D12's gap to Vulkan (user 110 vs 155) is GPU time in DCLF's colour shading only, bimodal from run to run
(main opaque 6.8-8.4 ms slow, 2.3 fast, Vulkan 1.9). It is not recording mode, the pipeline cache, resolution or present.
DEVICE_REF_ASSUME_UNIFORM now applies to every D3D12 vendor, as the API contract allows (slow-mode main opaque 8.4 -> 6.8 ms).
DCLF colour sub-ranges now time on D3D12. Next: memory placement or residency of the colour pass's textures (QueryVideoMemoryInfo,
an NvPerf capture per mode).
