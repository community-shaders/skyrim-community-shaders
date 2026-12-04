# diagcut: lab diagnostics out of Release, one switch reader

Lead diagcut, branch `chore/release-diagnostics`, base d3ff70990 (decision 417). Sources: survey-cleanfeat.md batches E and F,
survey-cleanrg.md 3.14/6.2 (switch sources). User decisions of 2026-12-04.

## One switch reader (batch F)

- `src/Utils/Switches.h` is the only reader (moved from `RenderGraph/Switches.h`; `Utils/SwitchFile.*` deleted). A value comes
  from the environment, then a test configuration's `dclf_ini` (`SetFileValue`), then `CommunityShaders-DCLF.ini`. Reads are
  cached; `Set` writes the environment and the cache (test `[env]`, the graphics API's boot choice). `Find` tells an empty value
  from an unset one (`CS_SHADER_DXC=` still means "everything with FXC"). `Path` reads a path switch as UTF-8.
- `CommunityShaders.env` stays: it sets real environment variables, the only way DXVK and the Vulkan loader see a value under MO2.
  It moved from Testing to `Switches::ApplyEnvironmentFile`, called first in `SKSEPlugin_Load`, so Release builds keep it.
- Converted readers: GraphicsAPI (its own env reader), Native guest-mode detection, DxvkLoader `CS_NATIVE_D3D11`, RenderDoc
  (3 switches), Profiler, DxcShaderStore, FxcShaderStore, HangWatchdog, CrashDump, MemProbe, GpuEventTimers (9 reads),
  RemoteControl's three `Env()` copies (Gpa, GpuCounters, GpuCountersTrace), Testing's config writes.
- Behaviour change: every switch these read can now be set in the switches file (before, about 50 readers saw the environment
  only). `CS_ORG_NATIVE` in the ini now picks the mode, as the environment does.
- Left as raw environment reads, on purpose: DXVK's own variables CS edits for DXVK (`DXVK_CONFIG`, `DXVK_CONFIG_FILE`,
  `DXVK_DEBUG` presence in DxvkLoader/RenderDoc), `WINDIR`, `USERPROFILE`, DCLF's environment scan for unknown `CS_DCLF_*` names.
- Left, out of scope (DCLF internals): `CS_D3D12_SOURCE_DUMP` (DxilStages.cpp), `CS_DCLF_SITE_STATS` (SiteStats.cpp),
  `DXVK_SHADER_DUMP_PATH` (DrawPipelinesImpl.h). Each is a one-line change to `Switches::`.
- `CS_PACING_EXTERNAL_LIMIT` is still read (Upscaling/ExternalLimits.cpp) but its registry row was removed in 3cbfcf440; the
  reader logs it as unlisted. Whoever owns pacing should drop the read or restore the row.

## Lab diagnostics out of Release (batch E)

Release (`CS_RELEASE_PROFILE`) compiles out, with inline no-op definitions in the headers so call sites stay and constant-fold:
StallProbe, EngineZones (CallTarget still decodes the call; BeginFrame still begins EngineReads' frame), PoseWatch, GpuEventTimers
(timers, pass dropper, GPU load, SuspendThread sampler, and the Globals.cpp thunks), MemProbe, SpillLab, the texture Census,
`CS_TEST_CRASH`, `CS_TEST_HANG`, the screenshot test burst (and the `[TEST] shot` log that called DCLF diagnostics), GPU counters
(GpuCounters core, GPA backends, GpuCountersTrace, TraceStatistics; the panels say "not in this build"), and the test runner's
commands, waits and steps (Commands.cpp, Steps.cpp; LoadConfig reads no test configuration). cs-test runs Opt/Dev-Fast only
(tools/cs-test stage/run take `--preset Opt`), so Release needs no command channel. DevBench and NvPerf were already off there.

Kept in Release for field reports: the DCLF capture (it uses `ScreenshotFeature::RequestCapture`, not the burst, and SunWatch's
shadow shots), normal logs, the hang watchdog (`CS_HANG_WATCHDOG`), crash dumps, `Testing::GetCompileProgress`/`DeviceLossSeen`.

StallProbe's InstallLookHops no longer calls `report_and_fail` when AE 40522 lacks its call: it logs and skips that hook.

## VkDriverTrace

The `vkAllocateMemory` hook (a stack walk per allocation) is installed only when a switch asks: `CS_VK_DRIVER_TRACE=1`,
`CS_VK_CLIENT_PRIORITY=<p>`, `CS_VK_PRIORITY` or `CS_VK_SPILL`. Trade-off: the shipped residency fix (FG/DLSS memory at priority
1.0, vram-spill-lab.md) is now opt-in (`CS_VK_CLIENT_PRIORITY=1`). Under VRAM pressure with frame generation that is the lab's
"Before" row. If the user wants it on by default, a cheaper caller test (module ranges cached once, no per-frame path building)
is the follow-up.

## Evidence

- Opt build, stage diagcut: guest-quick, native-quick, native-d3d12-quick passed (runs 1204-145917, 1204-150301, 1204-150346);
  the start shots look right in all three. No `[VkTrace]` line: nothing hooked. The only unlisted-switch warning is
  `CS_PACING_EXTERNAL_LIMIT` (above).
- DCLF capture, native Vulkan, a 3 s window (run 1204-1510xx-diagcut-capture): the zip held 35 files with screenshot.png and the
  shadows folder (sun.csv, slots.txt, audit.txt, three mask shots); the manifest notes no failure.
- Release (CS_RELEASE_PROFILE, LTCG, unity on, Ninja; target CommunityShaders only, since the AIO target needs DXVK's DLLs) links.
  The DLL is 53.8 MB against Opt's 68.2 MB. Its PDB has none of StallProbe::OnPresent, InstallLookHops, EngineZones::Install,
  PoseWatch::OnItem, GpuEventTimers::OnPresent, PassSkipDrawIndexed, SpillLab::Command, Census::InstallGameHooks,
  GpuCounters::RequestCapture, Trace::Start, RegisterGenericCommands, StepBurst; it has the capture (DrawControls,
  RunSceneLaneWork, SunWatch, RequestCapture). The DLL has none of the log strings `[StallProbe]`, `[EngineZones]`, `[PoseWatch]`,
  `[SpillLab]`, `texture-census`, the CS_TEST_CRASH/HANG warnings, `[TEST] burst`, `[GPA]`, `queued command`; it keeps
  `[DCLF] capture ... written to` and `shadows/sun.csv`. Strings left on purpose: switch descriptions in the registry, the GPU
  counter panel's description, GpuTimingSource's `[GpuEvents] graph` lines (that path is dead in Release: it needs
  GpuEventTimers::Requested).
- switches.json regenerated from the stage's dump (two descriptions changed).
