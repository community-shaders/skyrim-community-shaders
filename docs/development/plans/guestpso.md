# guestpso: guest's cold pipeline step on the RX 6600 (2026-12-05)

Lead guestpso, worktree wt-b, branch `perf/guest-pipelines` from org_integration `30f21d1c9` (decision 449), stage
`guestpso`, Opt build, RX 6600 (driver 32.0.21045.16010), hang markers on (`DXVK_DEBUG=hang`) in every run. Problem from
[precompile.md](precompile.md) (decision 440): guest's cold DCLF pipeline step took about 3.5x native Vulkan's on the same
driver (596 s against 160 s), and its binary file was 297 MB against 172 MB.

## Measurement

BasicRHI now logs, in each binary-file save line, the pipelines built this session by kind with their mean lowering and driver
times (`built this session: N graphics (lower x ms, driver y ms each; slowest driver z ms), M compute (...)`). The driver time
is the wall time inside `vkCreateGraphicsPipelines`/`vkCreateComputePipelines` on a store miss. With
`BASICRHI_VK_BINARY_KEY_DUMP=<file>` each built pipeline also gets a `| built lower_ms= driver_ms=` line after its key.
During the investigation a temporary build also logged builds by pipeline label (removed before commit).

Cold = the stage's own device file (`pipelines-vulkan.dev<hash>.bin.binaries`) deleted; shader store warm. Runs
`C:/Modding/CS-AB/runs/1205-*-guestpso-*`, all `boot` (exits at pipelines-ready).

| Run | Mode | Step | Graphics built | Driver per graphics pipeline | Lowering | File |
|---|---|---|---|---|---|---|
| gp-ncold, gp-ncold2 | native Vulkan | 151 s, 160 s | 5194 | 181 ms | 13.6 ms | 172 MB |
| gp-gcold-dev (before) | guest | 661 s | 7338 | 526 ms | 38.3 ms | 296 MB |
| gp-gcold-core | guest, per-pipeline robustness (experiment) | 739 s | 7327 | 591 ms | 39.5 ms | 296 MB |
| gp-gcold-nogpl | guest, no graphics pipeline library (experiment) | 820 s | 7318 | 655 ms | 48.0 ms | |
| gp-gcold-fix | guest, fix | 156 s | 5173 | 186 ms | 13.5 ms | 172 MB |
| gp-gcold-final | guest, fix, final code | 164 s | 5228 | 194 ms | 14.3 ms | 172 MB |

By label (temporary diagnostic), guest before against native: the unpulled main pipelines (`DCLF vs .. ps .. color`, the CPU
pipeline's pushed lists) were built 1250 times at 2078 ms each (2598 s of driver time) against 310 at 688 ms (213 s); their
depth variants 1282 against 198; the pulled Lighting main pipelines cost 1603 ms each against 602. After the fix guest
matches native category by category (unpulled colour 324 at 650 ms, Lighting main 657 at 580 ms).

## Cause

BasicRHI renames a labelled pipeline's shader stages for capture tools (`SpirvWithCaptureNames`: the entry point, the entry
function's OpName and the OpSource file become the pipeline's label, e.g. `vs_DCLF_vs_00000000_ps_00000001_..._color`). It did
so whenever VK_EXT_debug_utils was on. Native Vulkan turns debug utils on only for real captures (crash markers use it for
address bindings alone, `debugUtilsOnlyForAddresses`), but DXVK enables the extension for every `DXVK_DEBUG` mode, including
`hang`, the crash-diagnostics mode the lab always runs. The adopted device took that as "debug utils enabled", so in guest
every DCLF pipeline got SPIR-V of its own:

- **More pipelines.** The binary store key hashes the lowered stage code. Native's 1042 unpulled colour labels shared 237 store
  keys (they differ only in runtime descriptors the unpulled stages don't read); guest's 636 labels in the first 4.5 minutes had
  636 keys. So guest built every key's unpulled colour and depth pipelines (+2000 pipelines), and its file grew to 297 MB.
- **Dearer pipelines.** AMD's driver reuses stages it already compiled in the process. With every module unique nothing was
  reused, so each pipeline paid its whole compile (unpulled colour 2.1 s against 0.69 s, pulled main 1.6 s against 0.6 s).
  Lowering also ran 3x longer (the lowered-module cache filled and evicted: "lowered module cache full" appeared only in
  guest).

Key dump evidence (gp-nkeys against gp-gkeys, the same label `DCLF vs 00000000 ps 00000001 flags 00000000 runtime 00000200
00000200 color`): identical layout, flags, source hashes, plan, target and state; only `code`, `entry` and `name` differ.

Testers without `DXVK_DEBUG` never had debug utils in guest, so their guest step should already have been close to native's (inferred, not measured: lab runs keep hang markers on);
anyone with crash diagnostics (`DXVK_DEBUG=hang`), RenderDoc's `markers`, or a capture tool paid the full cost. Every lab
measurement (sweep6600, precompile) ran with hang markers, which is where the 3.5x came from.

## Fix

BasicRHI (submodule commit on `perf/guest-pipelines`): `VulkanDevice::captureNames` = debug utils on and a capture tool in the
process (Nsight Graphics' interception or RenderDoc loaded: the modules DXVK's `isCaptureToolLoaded` checks), set on create and
adopt. Only then are stages renamed. Object names (`vkSetDebugUtilsObjectNameEXT`) stay as before. The once-per-session line
says which: `their modules' entry points: kept (no capture tool loaded)`. Native Vulkan is unchanged unless a capture tool is
loaded and debug utils are on, where it renamed before too.

Guest's device file keeps its name (`devc4dd7aef91b5b914`): the stage keys change, so a user's existing guest file serves no
pipeline once and its old entries are pruned after four sessions (or by the 512 MB cap).

## Ruled out (measured, not kept)

- **Robustness.** AMD's driver exposes `pipelineRobustness` only as a Vulkan 1.4 core feature, not VK_EXT_pipeline_robustness,
  so BasicRHI's per-pipeline robustness (`core` mode, dropping DXVK's robustBufferAccess2/robustImageAccess2) never applied on
  AMD. An experiment made DXVK ask for Vulkan 1.4 and enable the core feature without the extension, and BasicRHI accept it on
  adopt (patch kept outside git). With core robustness chained: 739 s, binaries the same size (296 MB). AMD's compile cost does
  not depend on robustness here. Not kept: no gain, and it would move every DXVK instance to Vulkan 1.4.
- **Graphics pipeline library on DXVK's device.** `dxvk.enableGraphicsPipelineLibrary = False` with the extension left off the
  device: 820 s (DXVK's own pipelines then compile in full). Not kept.
- **CPU starvation.** During the old guest step the game used 6.8-7.8 cores and the machine 28-37%: the builders were busy
  inside the driver, not waiting for CPU.
- **DXVK's compile threads** (3 here) and its shader cache were not a factor once the stages were shared again.

## Evidence

- Before: gp-gcold-dev, guest cold step 661 s, pipelines-ready 709 s. After (final code): gp-gcold-final 164 s,
  pipelines-ready 212 s, main menu at 48 s in both; gp-gcold-fix (same fix plus the robustness experiment) 156 s. Native
  gp-ncold 151 s / gp-ncold2 160 s. Guest's file 172 MB, as native's. Each figure is one run (run-to-run spread about 10%:
  native 151 against 160 s).
- Correctness: gp-gquick (guest quick, warm) passed, its shot shows the full scene (Honningbrew road, guard, NPCs, shadows);
  gp-gwalk (guest stall-walk) passed; every boot above passed. NVIDIA not run (lab GPU is the RX 6600): the change only stops
  renaming stages when no capture tool is loaded, which native Vulkan already did, so NVIDIA's guest now builds what its
  native mode builds.

## Left

- The unpulled main pipelines (`DCLF vs .. color`, drawn by the CPU pipeline's pushed lists, Direct/Recorder.cpp) are about a
  quarter of the step's driver time in both modes (native 213 s of 940 s). Whether every key needs one is a question for DCLF;
  not changed here.
- Capture names under a capture tool still unshare everything (intended: that is what the tool needs).
