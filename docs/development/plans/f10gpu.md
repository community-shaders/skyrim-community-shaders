# f10gpu: the F10 window's GPU timings graph in native mode

Lead f10gpu, branch `fix/native-f10-gpu-timings` from org_integration cc23ffbbe.

The user's report (2026-12-02): the performance overlay's GPU timings graph (the CS render passes graph) shows no data in
either native mode, on a BuildReleaseProfile build.

## Cause

- The Release profile (`CS_RELEASE_PROFILE`) set ORG's `collectPassStatistics` to false in `CreateOrgRuntime`. ORG then
  creates no timestamp pool and reads nothing back.
- In native mode the profiler has no D3D11 queries (`CS_GPU_TIMERS=graph` is forced), so the graph's pass timestamps are its
  only GPU source. With them off every row had a GPU time of 0, and the graph drew nothing. Guest's graph passes were empty
  the same way; only guest's D3D11 ranges kept GPU times.
- In Opt/Dev builds the graph works in all three graph modes. Runs with the overlay on (`f10-overlay` config, 600 frames):
  - native Vulkan: `[Profiler] frame 600 total 11.76 ms, 364 of 378 timers with GPU time` (shot shows the graph);
  - native D3D12: `total 16.85 ms, 257 of 302 timers with GPU time` (shot shows the graph);
  - guest: `total 6.40 ms, 395 of 408 timers with GPU time`.

## Cost of pass timestamps

The kept recordings (every native stage and most guest epochs) write timestamps only while the profiler has a reader
(`FollowProfilerTimestamps`, decision earlier: per pass while the overlay or the Profiling page is open). So the question
is the cost with the overlay closed, and the cost with it open.

- Overlay closed, pass statistics on: a steady-state completed frame reads back **0 timestamp pairs** (frames 16384-49152 in
  every run, native Vulkan, native D3D12 and guest). Nothing is written, so the idle cost is zero. The frame rates
  (perf-taa, two runs each, on / off) were within the scene's noise: native Vulkan 147.6, 125.8 / 130.6, 127.2;
  D3D12 80.9, 80.9 / 130.9, 72.7; guest 126.4, 133.6 / 131.8, 138.0.
- Overlay open, per-pass timestamps vs `CS_ORG_RECORDING_TIMESTAMPS=0` (overlay open, no timestamps), `[Pacing]` lines,
  two runs each, very repeatable:
  - native Vulkan: present 8.95, 9.03 ms vs 7.74, 7.79 ms; render thread 2.65, 2.73 vs 1.66, 1.71 ms a frame.
  - native D3D12: present 13.30, 13.15 vs 12.05, 12.28 ms; render thread 2.74, 2.65 vs 1.75, 1.92 ms.
  - So the open overlay costs about 1.0-1.2 ms a frame, almost all of it render-thread CPU (the GPU wait moves 0.2 ms). The
    same cost exists in Opt builds today.

## Changes

- Pass statistics are on in every build. `CS_ORG_PASS_STATISTICS=0` turns them off (any build; registered in the switch
  registry and switches.json). The Release profile's descriptions no longer list pass timestamps.
- The overlay's pass graph and the Profiling page's graph, in GPU mode, show a line in place of an empty graph when no pass
  has a GPU time: "Waiting for the first GPU times..." while the graph's timestamps start (the graphs rebuild when the
  overlay opens), or "No GPU times: render pass timestamps are off (CS_ORG_PASS_STATISTICS=0)..." when nothing can time
  them (i18n keys `menu.profiling.gpu_times_pending`, `menu.profiling.gpu_times_off`).
- `CS_PROFILER_LOG` logged nothing: it sorted and filtered on `avgMs`, which only `GetStatistics` fills. It now logs the
  rolling GPU averages and how many timers have a GPU time.
- The `[ORG] completed frame N: ... timestamp pairs read back` line is also logged for one host frame in 8192, so a run's
  log shows the steady-state timestamp count.
- cs-test config `f10-overlay`: the overlay on, `CS_PROFILER_LOG=300`, a shot after 600 frames.

## Left

- The open overlay's 1.0-1.2 ms render-thread cost. Likely the per-epoch aggregation (`RenderGraphRuntime::Aggregate`:
  a profiler name built with string concatenation and `std::format` per pass per epoch, a `std::string` map key per sample)
  and the per-pass, per-barrier-batch and sub-range queries of every kept list. Not profiled yet; a render-thread sample with
  the overlay open would name it.
- The graph's samples are bursty: graph epochs complete late and in batches, so one profiler frame can take two frames'
  samples. The D3D12 shot shows alternating tall and short bars, and the overlay's "CS Passes" row read 274% / 148% of the
  frame in the shots. Smoothing per collected frame (or averaging the rows) would fix the display.

## Runs

- Overlay: `1202-174708-f10gpu-native-vulkan-f10-overlay-f10-nvk`, `1202-174824-f10gpu-native-d3d12-f10-overlay-f10-d12`,
  `1202-175444-f10gpu-guest-f10-overlay-f10-guest`.
- Cost: `1202-18*-f10gpu-*-perf-taa-c2-{on,off}-{1,2}` and `-o2-{ts,nots}-{1,2}` (under the f10gpu hold).
- Release-profile build of this branch (`build\Rel`, CS_RELEASE_PROFILE=ON, /O2): f10-overlay in native Vulkan
  (`frame 600 total 12.75 ms, 378 of 386 timers with GPU time`, shot shows the graph), native D3D12 (`259 of 311`) and guest
  (`382 of 408`): `1202-185702-f10gpu-rel-*`, `1202-185810-f10gpu-rel-guest-*`.
- The message: native Vulkan with `CS_ORG_PASS_STATISTICS=0` shows "No GPU times: render pass timestamps are off" where the
  graph was (`1202-185920-f10gpu-native-vulkan-f10-overlay-nostats`).
- Quick in d3d11, guest, native Vulkan and native D3D12 (Opt): passed against references.
- Each changed .cpp (Profiler, ProfilingRenderer, RenderGraphRuntime, SwitchRegistry) compiled on its own with the Opt flags.

## Proposed decision-log line

f10gpu: the F10 pass graph has GPU times in Release. The Release profile turned ORG's pass statistics off, so native modes
(no D3D11 queries) had no GPU source. They are on in every build now (`CS_ORG_PASS_STATISTICS=0` turns them off): with the
overlay closed the kept recordings write no timestamps (0 pairs read back in steady state), and an open overlay costs about
1.0-1.2 ms of render-thread CPU a frame, as in Opt builds. The graph says why when it has no GPU times.
