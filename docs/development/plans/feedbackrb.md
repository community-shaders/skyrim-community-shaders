# feedbackrb: texture feedback in device memory, read back by the graph

Lead `feedbackrb`, branch `perf/texfeedback-readback` (base `org_integration` f3c74ef2b), stages `fbr` (branch) and
`fbrbase` (base, built in the same tree). RTX 5080, 1920x1080 lab slots, /O2 (`build/Opt`), uncapped, timing hold taken.

User decision (2026-12-02): instead of relying on ReBAR, texture streaming uses normal on-device memory and receives its
results by reading the buffer back in a readback pass.

## Design

- **The buffer** (`Core/Gpu/TextureFeedback.cpp`): one `org::Buffer` in `DeviceLocal` memory with unordered access, on both
  backends and every vendor (D3D12 DEFAULT heap, Vulkan DEVICE_LOCAL). The GPU_UPLOAD / host-cached committed resource and
  the mapped pointer are gone. It is zeroed once through the graph's upload service at creation.
- **The words carry their epoch**, so the CPU never clears or acknowledges anything. A word is
  `epoch << 16 | value`; the epoch is `(FrameCountAlwaysActive >> 6) % 0xFFFF + 1` (64 frames, the pixel pattern's period;
  0 is empty). `Lighting.hlsl` stores when the word's epoch differs or the packed value is finer. Word 0's on/off flag is
  gone: a slot's word is at the slot. The pattern and epoch use `FrameCountAlwaysActive`, because `FrameCount` is 0 without
  temporal AA.
- **The readback pass** `cs.dclf.texture-feedback-readback` (key `texture-streaming.feedback-readback`, last in the colour
  epoch, graphics queue, CPU and GPU pipelines) copies all 256 KiB into the run's region of an `org::RunReadback` region
  readback (16 regions, READBACK heap / HOST_VISIBLE|HOST_CACHED). The recording depends on the run only, so kept recordings
  replay it. It declares the buffer as a copy source and needs no order with the undeclared pixel writes: a word the copy
  misses comes with the next one.
- **The worker** reads the newest done copy. In each colour commit the run's previous execution is done, so the commit hook
  publishes that region with the frame its copy was recorded in (one atomic store). At its 4 Hz tick the worker maps that
  region if it is newer than the last one read. A word reports when its epoch is the copy's, the one before, or the one after
  (a later copy tearing the read). Nothing waits, and a torn or older read only gives older words.
- **Copy rate: every colour epoch.** 256 KiB a frame is below the GPU window's resolution (below), and a per-tick request
  could not go into a kept recording, whose commands may depend only on the run.
- `dclf:tex-stats` adds `feedback readback since the last report: N copies read, X frames old on average when read, Y at most`.

## Results

### Feedback still works (texpop, about 10 s after world-ready)

| Mode | Base: reports / upgrades | Branch: reports / upgrades | Branch copy age (frames) |
|---|---|---|---|
| native D3D12 | 54,643 / 453 | 45,685 / 463 (warm-up run: 48,481 / 464) | 4.9 avg, 5 max |
| native Vulkan | 60,500 / 662 (camera turned another way) | 54,814 / 465 | 4.9 avg, 5 max |
| guest | 58,388 / 460 | 50,686 / 451 | 4.5 avg, 5 max |

Every texpop run passed with 0 flickering tiles. Settled shots are as sharp as the base's (edge energy 31.2 vs 31.1 D3D12,
30.3 vs 30.3 guest; the Vulkan base shot faces another way). About one copy is read per tick (383-445 in the first window).

### Latency

Before, the worker read the live words at its tick: a write was seen 0-250 ms later (the tick), plus the frames in flight.
Now the worker sees a copy 4.2-5.0 frames after its copy was recorded (measured, all three modes), about 35 ms at 140 fps,
on top of the same tick wait. The run's region rotation sets the 5 frames.

### GPU cost (perf-taa-gpu, 1,830-1,930 frames per window)

| | Base | Branch |
|---|---|---|
| native D3D12, main opaque list (`cs.dclf.latched-copies`, holds the copy) | 2.09 ms | 2.12 ms |
| native D3D12, graph ranges per frame | 6.21 ms | 6.23 ms |
| native Vulkan, main opaque list | 1.95 ms | 1.98 ms |
| native Vulkan, graph ranges per frame | 6.50 ms | 6.53 ms |

The copy is inside the colour list; it costs at most the +0.03 ms the list moved. Main opaque stays at d3d12perf2's fast level
(2.12 ms).

### Frame rate (warm, mean of the [Perf] lines between the marks; the wolf scene moves the camera, so runs vary 15-20%)

| Config | Base runs | Branch runs |
|---|---|---|
| native-d3d12 perf-taa | 129.9, 151.9 | 135.5, 137.3 |
| native-vulkan perf-taa | 123.7, 129.1 | 126.9, 126.6 |
| guest perf-taa | 142.6, 116.3 | 132.4, 120.6 |
| native-d3d12 perf-dlss | 155.6, 197.6 | 158.3, 157.7 |
| native-vulkan perf-dlss | 161.6, 144.2 | 148.9, 144.6 |
| guest perf-dlss | 122.5, 150.8 | 144.6, 142.1 |
| native-d3d12 perf-taa-gpu | 123.6 | 128.4 |
| native-vulkan perf-taa-gpu | 120.5 | 133.6 |

No difference beyond the scene's noise, and no D3D12 run fell into the old slow mode (80 fps). The GPU windows above are the
firmer evidence.

## Checks

- quick passed in d3d11, guest, native Vulkan and native D3D12 (stage `fbr`).
- texpop passed in guest, native Vulkan and native D3D12, on both stages.
- Cold texture streaming: the first texpop run of each stage booted a cold Lighting shader set and streamed from base windows.
- Compiled on its own (cl with the Opt flags, objects only): `TextureFeedback.cpp`, `TextureStreamingFeature.cpp`,
  `TestHarness.cpp`, `Schedule/Frame.cpp`. The DXC/SPIR-V Lighting variants with feedback compiled at runtime in all graph modes.
- hlslkit (FXC, Lighting): 0 errors. Its 12 new X4000 warnings are all in `ExtendedMaterials::GetTerrainLayerMipLevel`
  (texpop's a62f24bb8, already on the base), none in this change.

## Risks

- With Use Shader Feedback off, the shaders still write (the on/off word is gone); the worker ignores the words. The cost is
  the 1-in-64 store, now to video memory.
- The commit hook trusts that a run's previous execution is done at its next colour commit, as the cull counter readback
  does. If a host ever broke that, a read could be torn, which the epoch tags make harmless.
- 4 MiB of readback memory (16 regions of 256 KiB).

## Runs

`C:\Modding\CS-AB\runs\1202-2027*` to `1202-2205*`, labels `fb-tp-*`, `b-tp-*`, `f-tp-*`, `f-q-*`, `b-perf-*`, `f-perf-*`,
`b-gpu-*`, `f-gpu-*`. GPU windows compared with the director's `scratchpad\d3p\gpudiff.py <base> <branch> pt`.

## Proposed decision-log line

feedbackrb: texture streaming's feedback buffer is plain device-local memory on both backends and every vendor (no ReBAR or
GPU_UPLOAD); the colour epoch's last pass copies its 256 KiB into a per-run readback region, and the worker reads the newest
copy whose run has committed again, never waiting. Words carry a 64-frame epoch in their high 16 bits, so the CPU never
clears device memory and torn or old copies are harmless. Feedback reports and upgrades match the base in guest, native
Vulkan and D3D12 (texpop, ~460 upgrades); copies are 4-5 frames old when read; main opaque 2.12 ms on D3D12 (fast level),
graph time +0.02-0.03 ms.
