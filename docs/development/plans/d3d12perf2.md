# d3d12perf2: native D3D12's bimodal colour pass

Lead `d3d12perf2`, branch `perf/d3d12-colour-bimodal` (base `org_integration` a2f269fb2), stage `d3p2`. It continues
[d3d12perf.md](d3d12perf.md). RTX 5080, 1920x1080 lab slots, /O2 builds (`build/Opt`), uncapped. Each run took the lab's timing
hold. Some runs logged other leads' builds saturating the CPUs, but every run here is GPU-bound.

## Cause

DCLF's Lighting colour pixel stage reports texture streaming's feedback (`DCLFTextureFeedback`, Lighting.hlsl). One pixel in 64
reads word 0 of the feedback buffer, reads its material's word, and writes that word when the value is finer. On D3D12 the buffer
(`Core/Gpu/TextureFeedback.cpp`) was a committed `HostCached` buffer: a CUSTOM heap in system memory (L0, write-back), so every
such read crossed the bus. Nearly every wave has one feedback pixel, so the stalls landed on the whole colour pass. That covers
main opaque and decals, which run the same pixel stage, and not the Z-prepass, which has no feedback.

Evidence: one warm run per row, `native-d3d12+perf-taa-gpu`, fps at the end of the window.

| Variant | Runs | fps |
|---|---|---|
| base | 9 | 67-79 in 8 runs; 120.9 in 1 |
| TextureStreaming off | 4 | 122-128 |
| `CS_DCLF_TEX_STREAM_FULL=1` (full windows at load) | 3 | 124-129 |
| `CS_DCLF_TEX_STREAM=0` (no shells) | 3 | 128-130 |
| UPLOAD heaps made GPU_UPLOAD (experiment, reverted) | 4 | 67-76 |
| spill pool at normal residency priority (experiment, reverted) | 4 | 77-79 |
| **feedback buffer in a GPU_UPLOAD heap (the fix)** | 4 | 128-129 |

VRAM was never the issue. At the mark, local usage was 3.8-3.9 GB of a 15.2 GB budget, and no texture window had spilled
(`perf-taa-vram` dumps). The shader store did not explain it either: every run opened the same store and logged the same 4 DXIL builds.

The two streaming switches above drop the feedback writes, so they were fast too. The rare fast runs with streaming on are not
explained. One fast and one slow run differ only in this pass, which points to how the driver serves the GPU's reads of
snooped system memory. Either way, the fix removes the bus traffic.

## Change

| Commit | What |
|---|---|
| perf(dclf) TextureFeedback.cpp | On D3D12 the feedback buffer is `HostVisibleDeviceLocal` (GPU_UPLOAD: video memory the CPU maps) where the device has GPU upload heaps; otherwise `HostCached` as before. The Vulkan path is unchanged. |
| test(cs-test) perf-taa-vram | perf-taa-gpu with two VRAM attribution dumps before the start mark. |

## Before and after (warm runs, end-of-window fps)

| Config | Before | After |
|---|---|---|
| native-d3d12 perf-taa | 80-85 (d3d12perf, mostly slow) | 138.5, 138.4, 137.6, 138.6 |
| native-d3d12 perf-taa-gpu | 67-79 (8 of 9) | 128.8, 128.1, 128.5, 129.1 |
| native-d3d12 perf-dlss | 117-176 (bimodal) | 162.8, 160.5, 159.3, 159.5 |
| native-vulkan perf-taa | 132-139 (d3d12perf) | 129.9, 129.3 (code path unchanged) |
| cs.dclf.latched-copies list (main opaque) | 7.04 ms | 2.12 ms |

Quick: native-d3d12-quick passes against its reference (0 wrong tiles, textures sharp), and native-quick (Vulkan) passes.
Native D3D12 now matches or beats Vulkan in perf-taa.

## Risks and what is left

- The streaming worker now reads the feedback words from write-combined video memory, which is uncached for the CPU. It reads
  one word per material on each tick, off the frame's path. That is slower per word than before, but it is a background thread.
- Devices without GPU upload heaps (no ReBAR, older Windows) keep system memory and its cost. A copy to a readback buffer
  would cover them, at the price of a pass and a copy that the current design avoids.
- On Vulkan the buffer is HOST_VISIBLE | HOST_COHERENT, and its colour pass was already fast. It was not checked whether that
  memory type is device-local there.

## Runs

`C:\Modding\CS-AB\runs\1202-1855*` to `1202-1959*`, labels `base*`, `up*`, `nots*`, `prio*`, `full*`, `whole*`, `fb*`, `t*`, `d*`,
`vt*`, `q`. Compare GPU windows with the scratchpad `d3p\gpudiff.py <a> <b> pt`.

## Proposed decision-log line

d3d12perf2: native D3D12's slow mode (most runs: DCLF colour 3-4x slower, 80 vs 137 fps) was texture streaming's feedback buffer
in system memory (a CUSTOM write-back heap), which the colour pixel stage reads and writes from one pixel in 64. It is now a
GPU_UPLOAD buffer where the device has one. perf-taa is 138 fps in 4 of 4 warm runs (Vulkan 130) and perf-dlss 159-163.
VRAM, residency priority and upload heaps were ruled out.
