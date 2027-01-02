# GPU hardware counters

The **Nsight Perf** tab of the menu's Developer Tools measures the GPU's hardware counters per render graph pass: unit throughput, and why
shaders wait. Use it to learn why a pass is slow, not how long it takes: the profiler waits for the GPU around each range, so small passes
look dearer than they are. For times, use the menu's profiler or a [diagnostic capture](./debugging.md#the-diagnostic-capture).

It works on Vulkan only, and not in Release builds. NVIDIA GPUs need a build with the Nsight Perf SDK. Intel GPUs use the driver's own counters:
set `CS_INTEL_GPU_CAPTURE=1` before the game starts.

## Building

The [Nsight Perf SDK](https://developer.nvidia.com/nsight-perf-sdk) needs an NVIDIA login, so the build never downloads it. Extract it, and
configure with `NVPERF_SUPPORT=ON` and `NVPERF_SDK_ROOT=<the folder that holds include/nvperf_host.h>`. The `ALL-WITH-NVPERF` preset in
`CMakeUserPresets.json.template` does that.

If a capture fails for lack of privileges, allow all users to read GPU performance counters in the NVIDIA Control Panel
([NVIDIA's page](https://developer.nvidia.com/ERR_NVGPUCTRPERM)).

## Captures

- **Ranges** are pass names, such as `cs.dclf.main-opaque`. A trailing `*` matches a prefix.
- **Metrics** are written `name[:kind]`, such as `gpu__time_duration:counter` or `sm__throughput:throughput`. The tab's defaults cover throughput and
  the reasons for shader stalls. Keep `gpu__time_duration` when you choose your own: averages are weighted by it.
- **Only the graphics queue is measured**, and of nested ranges only the outermost.
- **A sample takes several frames**, because the chip counts only a few things at once. Keep the picture still.

Every range of every sample is appended to `CommunityShaders-GpuCounters.csv`, beside the log. DevBench has the same captures as the tool
`communityshaders.nvperf`.
